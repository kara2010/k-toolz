#include "ts_demux.h"
#include <cstring>

static const int PID_VIDEO = 0x0100, PID_AUDIO = 0x0101, PID_VIDEO_AV1 = 0x0102;

// PTS aus 5-Byte-Feld (33 Bit, Marker-Bits dazwischen)
static uint64_t parsePts(const uint8_t* d) {
    return ((uint64_t)((d[0] >> 1) & 0x07) << 30) | ((uint64_t)d[1] << 22) |
           ((uint64_t)((d[2] >> 1) & 0x7F) << 15) | ((uint64_t)d[3] << 7) | ((uint64_t)(d[4] >> 1) & 0x7F);
}

void TsDemux::feed(const uint8_t* data, size_t len) {
    // Datagramme kommen 188er-gerastert (Muxer sendet ganze TS-Pakete), aber wir puffern
    // trotzdem robust, falls UDP-Reassembly/Verluste das Raster verschieben.
    if (!sync_.empty()) {
        sync_.insert(sync_.end(), data, data + len);
        size_t off = 0;
        while (sync_.size() - off >= 188) {
            if (sync_[off] != 0x47) { ++off; continue; }   // Resync auf Sync-Byte
            packet(sync_.data() + off); off += 188;
        }
        sync_.erase(sync_.begin(), sync_.begin() + off);
        return;
    }
    size_t off = 0;
    while (len - off >= 188) {
        if (data[off] != 0x47) { ++off; continue; }
        packet(data + off); off += 188;
    }
    if (off < len) sync_.assign(data + off, data + len);
}

void TsDemux::packet(const uint8_t* p) {
    ++tsPackets;
    int pid = ((p[1] & 0x1F) << 8) | p[2];
    if (pid != PID_VIDEO && pid != PID_AUDIO && pid != PID_VIDEO_AV1) return;  // PAT/PMT/Null: uninteressant (Dialekt ist fest)
    bool pusi = (p[1] & 0x40) != 0;
    int afc = (p[3] >> 4) & 0x3, cc = p[3] & 0x0F;
    if (!(afc & 1)) return;                                // kein Payload (CC zaehlt nur mit Payload, ISO 13818-1 2.4.3.3)
    int off = 4;
    if (afc & 2) off += 1 + p[4];                          // Adaptation Field ueberspringen
    if (off >= 188) return;

    bool video = (pid != PID_AUDIO);
    int& lastCc = (pid == PID_VIDEO) ? ccVideo_ : (pid == PID_VIDEO_AV1 ? ccVideoAv1_ : ccAudio_);
    bool& broken = (pid == PID_VIDEO) ? brokenVideo_ : (pid == PID_VIDEO_AV1 ? brokenVideoAv1_ : brokenAudio_);
    std::vector<uint8_t>& pes = (pid == PID_VIDEO) ? pesVideo_ : (pid == PID_VIDEO_AV1 ? pesVideoAv1_ : pesAudio_);
    // CC-Luecke = mindestens ein TS-Paket dieser PID fehlt (Pruefbericht: frueher nur gezaehlt
    // und die beschaedigte AU trotzdem weitergereicht). Betroffen ist die gerade offene
    // PES-Einheit: bei PUSI gehoerte das Verlorene zu ihrem Ende, sonst zu ihrer Mitte (oder
    // es fehlt der Anfang der naechsten Einheit) - in beiden Faellen wird sie verworfen.
    bool ccGap = lastCc >= 0 && cc != ((lastCc + 1) & 0x0F);
    lastCc = cc;
    if (ccGap) { ++ccErrors; broken = true; }

    if (pusi) { pesComplete(pid); pes.clear(); broken = false; }   // vorherige PES-Einheit abschliessen
    else if (pes.empty()) { if (video && ccGap) dropPes(pid); return; }   // Fortsetzung ohne Anfang: nichts zu retten
    pes.insert(pes.end(), p + off, p + 188);

    if (video) {
        if (pes.size() > kMaxVideoPes) { broken = true; dropPes(pid); return; }
        // Auslieferung ohne auf die naechste PUSI zu warten (spart eine Bilddauer Latenz):
        // unser Muxer (lumora-capture writeTS) stopft NUR das letzte TS-Paket einer PES mit
        // Adaptation-Field-Fuellbytes auf. Fuellbytes = AF laenger als Flags (+6 bei PCR).
        // Passt die PES exakt ohne Fuellung, greift wie bisher die naechste PUSI.
        if (afc & 2) {
            int afLen = p[4];
            bool stuffed = (afLen == 0);                   // 1 Byte Fuellung = nur das Laengenbyte
            if (afLen > 0) {
                uint8_t flags = p[5];
                if ((flags & 0x0F) == 0) {                 // kein OPCR/Splice/Private/Extension (unser Muxer setzt nie welche)
                    int need = 1 + ((flags & 0x10) ? 6 : 0);
                    // Folgepakete bekommen bei writeTS NUR im letzten Paket ein AF (stf >= 1;
                    // bei stf == 2 besteht es nur aus Laengen- und Flag-Byte)
                    stuffed = afLen > need || (!pusi && !(flags & 0x10));
                }
            }
            if (stuffed) { pesComplete(pid); pes.clear(); broken = false; }
        }
        return;
    }
    // Audio-PES traegt PES_packet_length (Video: 0 = unbegrenzt) -> sobald vollstaendig, sofort ausliefern
    if (pes.size() >= 6) {
        size_t plen = ((size_t)pes[4] << 8) | pes[5];
        if (plen > 0 && pes.size() >= 6 + plen) { pesComplete(pid); pes.clear(); broken = false; }
    }
}

// Beschaedigte/zu grosse Video-PES verwerfen und den Relay informieren
void TsDemux::dropPes(int pid) {
    std::vector<uint8_t>& pes = (pid == PID_VIDEO) ? pesVideo_ : (pid == PID_VIDEO_AV1 ? pesVideoAv1_ : pesAudio_);
    pes.clear();
    if (pid != PID_AUDIO) { ++droppedAUs; if (onVideoLoss) onVideoLoss(pid == PID_VIDEO_AV1); }
}

void TsDemux::pesComplete(int pid) {
    bool video = (pid != PID_AUDIO);
    std::vector<uint8_t>& pes = (pid == PID_VIDEO) ? pesVideo_ : (pid == PID_VIDEO_AV1 ? pesVideoAv1_ : pesAudio_);
    bool& broken = (pid == PID_VIDEO) ? brokenVideo_ : (pid == PID_VIDEO_AV1 ? brokenVideoAv1_ : brokenAudio_);
    // Leer + Luecke: zwischen der zuletzt (frueh) ausgelieferten Einheit und dieser PUSI fehlt
    // mindestens eine ganze Einheit -> Verlust melden
    if (pes.empty()) { if (broken && video) { broken = false; dropPes(pid); } return; }
    if (broken) { broken = false; if (video) dropPes(pid); else pes.clear(); return; }   // CC-Luecke: nicht ausliefern
    if (pes.size() < 9) { pes.clear(); return; }
    if (pes[0] != 0 || pes[1] != 0 || pes[2] != 1) { pes.clear(); return; }
    uint8_t streamId = pes[3];
    int hdrLen = pes[8];
    size_t payloadOff = 9 + hdrLen;
    if (pes.size() <= payloadOff) { pes.clear(); return; }
    uint64_t pts = 0;
    if ((pes[7] & 0x80) && hdrLen >= 5) pts = parsePts(pes.data() + 9);

    const uint8_t* pl = pes.data() + payloadOff;
    size_t plen = pes.size() - payloadOff;
    if (video && streamId == 0xE0) {
        if (pid == PID_VIDEO_AV1) {
            // Payload = komplette AV1-Temporal-Unit (low-overhead OBU), direkt durchreichen
            ++videoAUsAv1;
            if (onVideoAuAv1) onVideoAuAv1(pl, plen, pts);
        } else {
            // Payload = AUD (00 00 00 01 09 F0) + Annex-B-AU, direkt durchreichen
            ++videoAUs;
            if (onVideoAU) onVideoAU(pl, plen, pts);
        }
    } else if (!video && streamId == 0xBD) {
        // PES_packet_length einhalten (writeTS stopft den Rest des 188er-Pakets mit 0xFF auf)
        size_t declared = ((size_t)pes[4] << 8) | pes[5];
        if (declared >= 3 + (size_t)hdrLen) { size_t maxPl = declared - 3 - hdrLen; if (plen > maxPl) plen = maxPl; }
        // Opus-TS-Control-Header entfernen: 0x7F 0xE0 (11-Bit-Prefix 0x3FF, keine Trims) + 255er-Laengenkette
        if (plen >= 3 && pl[0] == 0x7F && (pl[1] & 0xE0) == 0xE0) {
            size_t i = 2, sz = 0;
            while (i < plen && pl[i] == 0xFF) { sz += 255; ++i; }
            if (i < plen) { sz += pl[i]; ++i; }
            if (i + sz <= plen) { ++audioFrames; if (onAudioFrame) onAudioFrame(pl + i, sz, pts); }
        }
    }
    pes.clear();
}
