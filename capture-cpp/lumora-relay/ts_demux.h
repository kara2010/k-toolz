// Demuxer fuer GENAU den MPEG-TS-Dialekt unseres Capture-Helfers
// (lumora-capture/main.cpp, "MPEG-TS-Muxer (bewiesen gegen mediamtx)"):
//   PAT PID 0, PMT PID 0x1000, Video PID 0x100 (H.264, PES 0xE0, PTS, AUD vor jeder AU),
//   optional Video PID 0x102 (AV1 Temporal Units, low-overhead OBU, PES 0xE0, PTS),
//   Audio PID 0x101 (Opus, PES 0xBD, Control-Header 0x7F 0xE0 + 255er-Laengenkette).
// Kein generischer TS-Parser: PIDs sind fest, PSI wird nur zur Plausibilitaet ueberflogen.
#pragma once
#include <atomic>
#include <cstdint>
#include <cstddef>
#include <functional>
#include <vector>

struct TsDemux {
    // Callbacks: Annex-B-Access-Unit (inkl. AUD) mit 90kHz-PTS / AV1-Temporal-Unit mit
    // 90kHz-PTS / rohes Opus-Paket mit 90kHz-PTS
    std::function<void(const uint8_t* au, size_t len, uint64_t pts90k)> onVideoAU;
    std::function<void(const uint8_t* tu, size_t len, uint64_t pts90k)> onVideoAuAv1;
    std::function<void(const uint8_t* pkt, size_t len, uint64_t pts90k)> onAudioFrame;
    // Video-AU wegen Verlust verworfen (CC-Luecke bzw. Groessengrenze): av1 = AV1-PID.
    // Der Relay reiht daraufhin bis zum naechsten Keyframe nichts mehr ein (RelayCore::videoLoss).
    std::function<void(bool av1)> onVideoLoss;

    // Beliebig grosse Happen (UDP-Datagramme, 1316 = 7x188) einspeisen; Restbytes werden gepuffert.
    void feed(const uint8_t* data, size_t len);

    // Diagnosezaehler: geschrieben vom Ingest-Thread, gelesen vom Haupt-Thread -> atomar
    std::atomic<uint64_t> videoAUs{ 0 }, videoAUsAv1{ 0 }, audioFrames{ 0 }, tsPackets{ 0 }, ccErrors{ 0 }, droppedAUs{ 0 };
    // Obergrenze einer Video-PES (Video-PES tragen PES_packet_length 0 = unbegrenzt). Beim
    // UI-Maximum 50 Mbit/s fallen je Sekunde ALLER Bilder zusammen 6,25 MB an - ein einzelnes
    // Bild liegt darunter. Ohne Grenze wuchs der Puffer bei fehlender PUSI (Verlust, fremder
    // Sender am Loopback-Port) unbegrenzt.
    static constexpr size_t kMaxVideoPes = 8u << 20;

private:
    void packet(const uint8_t* p); // genau 188 Bytes
    void pesComplete(int pid);
    std::vector<uint8_t> sync_;          // Restbytes bis zum naechsten 188er-Raster
    void dropPes(int pid);
    std::vector<uint8_t> pesVideo_, pesVideoAv1_, pesAudio_;
    int ccVideo_ = -1, ccVideoAv1_ = -1, ccAudio_ = -1;
    // Aktuelle PES-Einheit hat eine CC-Luecke -> beim Abschluss verwerfen statt ausliefern
    bool brokenVideo_ = false, brokenVideoAv1_ = false, brokenAudio_ = false;
};
