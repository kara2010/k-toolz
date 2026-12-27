// lumora-media-relay: eigener WHEP-Relay (mediamtx-Ersatz).
// UDP/MPEG-TS-Ingest (Capture-Helfer) -> WebRTC/WHEP an Zuschauer.
// Ports = heutige mediamtx-Defaults, damit die Shell unveraendert spawnen kann.
#include "relay_core.h"
#include "ts_demux.h"
#include "ingest.h"
#include "whep_server.h"
#include "ctrl_server.h"
#include "whip_server.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>

int main(int argc, char** argv) {
    setvbuf(stdout, nullptr, _IONBF, 0);   // Shell liest zeilenweise vom Pipe
    uint16_t ingestPort = 8558, whepPort = 8889, ctrlPort = 9997, icePort = 8189, whipPort = 0;   // whipPort 0 = OBS-Eingang aus
    const char* codecMode = nullptr;   // Codec-Modus ab Prozessstart (Race-Fix, s. relay_core.h)
    bool selftestCorruptAv1 = false;   // nur selftest/stream-e2e.js --negative (s. relay_core.h)
    for (int i = 1; i < argc; ++i) {
        if (!strcmp(argv[i], "--selftest-corrupt-av1")) { selftestCorruptAv1 = true; continue; }
        if (i + 1 >= argc) break;
        if (!strcmp(argv[i], "--ingest-port")) ingestPort = (uint16_t)atoi(argv[++i]);
        else if (!strcmp(argv[i], "--whep-port")) whepPort = (uint16_t)atoi(argv[++i]);
        else if (!strcmp(argv[i], "--ctrl-port")) ctrlPort = (uint16_t)atoi(argv[++i]);
        else if (!strcmp(argv[i], "--ice-port")) icePort = (uint16_t)atoi(argv[++i]);
        else if (!strcmp(argv[i], "--whip-port")) whipPort = (uint16_t)atoi(argv[++i]);
        else if (!strcmp(argv[i], "--codec")) codecMode = argv[++i];
    }

    RelayConfig cfg; cfg.icePort = icePort;
    RelayCore core(cfg);
    if (codecMode) core.setCodecMode(codecMode);   // VOR dem ersten Lauschen - keine Session kann den Default sehen
    if (selftestCorruptAv1) { core.setSelftestCorruptAv1(true); printf("relay: SELBSTTEST - AV1-Nutzdaten werden absichtlich beschaedigt\n"); }

    TsDemux demux;
    demux.onVideoAU = [&](const uint8_t* au, size_t len, uint64_t pts) { core.pushVideoAU(au, len, pts); };
    demux.onVideoAuAv1 = [&](const uint8_t* tu, size_t len, uint64_t pts) { core.pushVideoAuAv1(tu, len, pts); };
    demux.onAudioFrame = [&](const uint8_t* p, size_t len, uint64_t pts) { core.pushAudioFrame(p, len, pts); };
    demux.onVideoLoss = [&](bool av1) { core.videoLoss(av1); };   // CC-Luecke: bis zum naechsten Keyframe nichts einreihen

    Ingest ingest;
    if (!ingest.start(ingestPort, &demux)) { printf("FEHLER: Ingest-Port %u belegt\n", ingestPort); return 2; }
    WhepServer whep;
    if (!whep.start(whepPort, &core)) { printf("FEHLER: WHEP-Port %u belegt\n", whepPort); return 2; }
    WhipServer whip;   // Eingang fuer OBS; nimmt erst an, wenn die Shell per /v3/config/whip einen Schluessel setzt
    if (whipPort && !whip.start(whipPort, &core)) { printf("FEHLER: WHIP-Port %u belegt\n", whipPort); return 2; }
    // Control-API ZULETZT starten: ihr Lauschen ist das Readiness-Signal fuer die Shell
    CtrlServer ctrl;
    if (!ctrl.start(ctrlPort, &core, whipPort ? &whip : nullptr)) { printf("FEHLER: Control-Port %u belegt\n", ctrlPort); return 2; }

    printf("relay bereit: ingest=%u whep=%u ctrl=%u ice=%u\n", ingestPort, whepPort, ctrlPort, icePort);

    // Status einmal pro Minute (landet via Shell-Pipe im Stream-Log)
    uint64_t lastAUs = 0;
    // TEMP-DIAGNOSE (AU-Stall auf AMD): alle 10s die komplette Ingest-Kette beziffern -
    // datagrams (recv) -> tsPackets (188er) -> videoAUs (PES komplett). Zeigt exakt,
    // WELCHE Stufe beim realen Stall stehenbleibt.
    for (int tick = 0;; ++tick) {
        std::this_thread::sleep_for(std::chrono::seconds(10));
        core.logSessionDiag();          // je Zuschauer alle 10s (Keyframe-Tor, Sendefehler)
        printf("relay-diag: dgram=%llu tsPkt=%llu vAU=%llu av1TU=%llu ton=%llu ccErr=%llu auDrop=%llu qDrop=%llu\n",
               (unsigned long long)ingest.datagrams.load(), (unsigned long long)demux.tsPackets.load(),
               (unsigned long long)demux.videoAUs.load(), (unsigned long long)demux.videoAUsAv1.load(),
               (unsigned long long)demux.audioFrames.load(), (unsigned long long)demux.ccErrors.load(),
               (unsigned long long)demux.droppedAUs.load(), (unsigned long long)core.queueDropped());
        if (tick % 6 != 5) continue;    // Gesamtstatus weiter nur 1x/min
        uint64_t aus = demux.videoAUs;
        printf("relay: %llu AUs (+%llu/min), %llu AV1-TUs, %llu Ton, %zu Zuschauer, ccErr=%llu\n",
               (unsigned long long)aus, (unsigned long long)(aus - lastAUs),
               (unsigned long long)demux.videoAUsAv1.load(),
               (unsigned long long)demux.audioFrames.load(), core.listSessions().size(),
               (unsigned long long)demux.ccErrors.load());
        lastAUs = aus;
    }
}
