// RTP-Empfang fuer Fremdquellen (OBS per WHIP): Reihenfolge herstellen, fehlende Pakete
// nachfordern, H.264-Bilder und Opus-Pakete zusammensetzen. Ohne Bibliotheksabhaengigkeit,
// damit test/whip_test.cpp ihn direkt pruefen kann.
//
// Warum nicht die Empfangsbausteine von libdatachannel (v0.23.1): RtcpReceivingSession fordert
// nichts nach (kein NACK), und H264RtpDepacketizer liefert Bilder mit fehlenden Paketen
// kommentarlos aus. OBS schickt auf Anfrage kein Vollbild (whip-output.cpp wertet PLI nicht aus)
// und sendet in der Voreinstellung nur alle 250 Bilder eines - ein verlorenes Paket kostete also
// bis zu gut 4 Sekunden Bild. Deshalb: nachfordern, und wenn das scheitert, den Verlust MELDEN.
#pragma once
#include <cstdint>
#include <cstring>
#include <functional>
#include <map>
#include <vector>

struct RtpPaket {
    uint8_t pt = 0; bool marker = false; uint16_t seq = 0; uint32_t ts = 0, ssrc = 0;
    const uint8_t* daten = nullptr; size_t len = 0;   // Nutzdaten ohne Kopf, Erweiterung, Auffuellung
};
// false = kein gueltiges RTP-Paket (auch: RTCP, dessen Pakettypen 192..223 auf PT 64..95 fallen)
inline bool rtpLesen(const uint8_t* d, size_t n, RtpPaket& p) {
    if (n < 12 || (d[0] >> 6) != 2) return false;
    p.pt = d[1] & 0x7F; p.marker = (d[1] & 0x80) != 0;
    if (p.pt >= 64 && p.pt <= 95) return false;
    p.seq = (uint16_t)(d[2] << 8 | d[3]);
    p.ts = (uint32_t)d[4] << 24 | (uint32_t)d[5] << 16 | (uint32_t)d[6] << 8 | d[7];
    p.ssrc = (uint32_t)d[8] << 24 | (uint32_t)d[9] << 16 | (uint32_t)d[10] << 8 | d[11];
    size_t k = 12 + (size_t)(d[0] & 0x0F) * 4;
    if (d[0] & 0x10) {
        if (k + 4 > n) return false;
        k += 4 + (size_t)(d[k + 2] << 8 | d[k + 3]) * 4;
    }
    size_t pad = (d[0] & 0x20) ? d[n - 1] : 0;
    if (k + pad > n) return false;
    p.daten = d + k; p.len = n - k - pad;
    return true;
}

// 32-Bit-Zeitstempel fortlaufend auf 64 Bit erweitern (90 kHz laeuft nach gut 13 h ueber)
struct RtpUhr {
    uint64_t wert = 0; bool gesetzt = false;
    uint64_t weiter(uint32_t ts) {
        if (!gesetzt) { gesetzt = true; wert = (1ull << 32) + ts; }
        else wert += (int64_t)(int32_t)(ts - (uint32_t)wert);
        return wert;
    }
};

// Pakete in Reihenfolge ausliefern; Luecken nachfordern, nach kWarteMs aufgeben.
class RtpReihe {
public:
    static constexpr int64_t kWarteMs = 200;        // so lange auf eine Nachlieferung warten
    static constexpr int64_t kNackAbstandMs = 40;   // Nachforderung wiederholen
    static constexpr size_t kMaxVorrat = 4096;      // Pakete hinter einer Luecke
    std::function<void(const RtpPaket&)> paket;
    std::function<void()> verlust;                  // Luecke endgueltig
    std::function<void(const std::vector<uint16_t>&)> nachfordern;
    uint64_t verloren = 0, nachgeliefert = 0;

    void rein(const uint8_t* d, size_t n, int64_t jetztMs) {
        RtpPaket p; if (!rtpLesen(d, n, p)) return;
        if (!laeuft_) { laeuft_ = true; naechste_ = (1ull << 32) + p.seq; }
        const int16_t delta = (int16_t)(p.seq - (uint16_t)naechste_);
        const uint64_t nr = naechste_ + (int64_t)delta;
        if (delta < 0) return;                      // doppelt oder zu spaet
        if (delta == 0 && vorrat_.empty()) { ++naechste_; paket(p); return; }   // Normalfall ohne Kopie
        if (vorrat_.empty()) lueckeSeit_ = jetztMs;
        if (nr < hoechste_ && !vorrat_.count(nr)) ++nachgeliefert;
        vorrat_.emplace(nr, std::vector<uint8_t>(d, d + n));
        const bool neueLuecke = nr > hoechste_ + 1 || vorrat_.size() == 1;
        if (nr > hoechste_) hoechste_ = nr;
        leeren(jetztMs);
        if (vorrat_.empty()) return;
        if (jetztMs - lueckeSeit_ > kWarteMs || vorrat_.size() > kMaxVorrat) {
            const uint64_t erste = vorrat_.begin()->first;
            verloren += erste - naechste_; naechste_ = erste;
            verlust();
            leeren(jetztMs);
            if (vorrat_.empty()) return;
        }
        if (neueLuecke || jetztMs - letzteNack_ >= kNackAbstandMs) {
            std::vector<uint16_t> fehlt; uint64_t i = naechste_;
            for (auto& [k, v] : vorrat_) { for (; i < k && fehlt.size() < 256; ++i) fehlt.push_back((uint16_t)i); i = k + 1; }
            letzteNack_ = jetztMs;
            if (!fehlt.empty()) nachfordern(fehlt);
        }
    }
private:
    void leeren(int64_t jetztMs) {
        while (!vorrat_.empty() && vorrat_.begin()->first == naechste_) {
            std::vector<uint8_t> v = std::move(vorrat_.begin()->second);
            vorrat_.erase(vorrat_.begin()); ++naechste_;
            lueckeSeit_ = jetztMs;                  // naechste Luecke bekommt ihre eigene Frist
            RtpPaket p; if (rtpLesen(v.data(), v.size(), p)) paket(p);
        }
    }
    std::map<uint64_t, std::vector<uint8_t>> vorrat_;
    uint64_t naechste_ = 0, hoechste_ = 0;
    int64_t lueckeSeit_ = 0, letzteNack_ = -1000000;
    bool laeuft_ = false;
};

// NACK nach RFC 4585 §6.2.1 (PT 205, FMT 1): je Eintrag eine Nummer + 16 Folgenummern als Bitmaske
inline std::vector<uint8_t> rtcpNack(uint32_t absender, uint32_t quelle, const std::vector<uint16_t>& fehlt) {
    std::vector<uint8_t> b(12);
    for (size_t i = 0; i < fehlt.size();) {
        const uint16_t pid = fehlt[i++]; uint16_t maske = 0;
        while (i < fehlt.size() && (uint16_t)(fehlt[i] - pid) <= 16) maske |= (uint16_t)(1u << ((uint16_t)(fehlt[i++] - pid) - 1));
        for (uint16_t w : { pid, maske }) { b.push_back((uint8_t)(w >> 8)); b.push_back((uint8_t)w); }
    }
    const uint16_t worte = (uint16_t)(b.size() / 4 - 1);
    b[0] = 0x81; b[1] = 205; b[2] = (uint8_t)(worte >> 8); b[3] = (uint8_t)worte;
    for (int i = 0; i < 4; ++i) { b[4 + i] = (uint8_t)(absender >> (24 - 8 * i)); b[8 + i] = (uint8_t)(quelle >> (24 - 8 * i)); }
    return b;
}

// H.264-Pakete (RFC 6184: Einzel-NAL, STAP-A, FU-A) zu vollstaendigen Annex-B-Bildern.
// Pakete muessen in Reihenfolge kommen (RtpReihe). Nach verlust() faellt das angebrochene Bild weg.
class H264Bilder {
public:
    static constexpr size_t kMaxBild = 8u << 20;    // wie TsDemux::kMaxVideoPes
    std::function<void(const std::vector<uint8_t>& au, uint32_t ts, bool key)> bild;
    std::function<void()> defekt;                   // Bild verworfen (ungueltige Pakete)

    void rein(const RtpPaket& p) {
        if (hatTs_ && p.ts != ts_) fertig();        // neues Bild ohne Marker am alten
        if (!hatTs_) { hatTs_ = true; ts_ = p.ts; }
        if (!aus_) lesen(p);
        if (p.marker) fertig();
    }
    // Was zum Zeitstempel des naechsten Pakets gehoert, kann unvollstaendig sein -> dieses Bild auslassen
    void verlust() { au_.clear(); key_ = false; hatTs_ = false; fu_ = false; aus_ = true; }
private:
    void fertig() {
        if (!aus_ && !au_.empty()) bild(au_, ts_, key_);
        au_.clear(); key_ = false; hatTs_ = false; fu_ = false; aus_ = false;
    }
    void kaputt() { au_.clear(); aus_ = true; if (defekt) defekt(); }
    void nal(const uint8_t* d, size_t n) {
        static const uint8_t start[4] = { 0, 0, 0, 1 };
        au_.insert(au_.end(), start, start + 4); au_.insert(au_.end(), d, d + n);
        if (n && (d[0] & 0x1F) == 5) key_ = true;
    }
    void lesen(const RtpPaket& p) {
        if (!p.len) return;                         // reine Auffuellung
        if (au_.size() + p.len > kMaxBild) { kaputt(); return; }
        const uint8_t* d = p.daten; const int typ = d[0] & 0x1F;
        if (typ != 28 && fu_) { kaputt(); return; } // angefangenes Teilstueck ohne Ende
        if (typ >= 1 && typ <= 23) { nal(d, p.len); return; }
        if (typ == 24) {                            // STAP-A
            size_t i = 1;
            while (i + 2 <= p.len) {
                size_t l = (size_t)(d[i] << 8 | d[i + 1]); i += 2;
                if (!l || i + l > p.len) { kaputt(); return; }
                nal(d + i, l); i += l;
            }
            return;
        }
        if (typ == 28 && p.len > 2) {               // FU-A
            const bool anfang = (d[1] & 0x80) != 0, ende = (d[1] & 0x40) != 0;
            if (anfang == fu_) { kaputt(); return; }
            if (anfang) { const uint8_t kopf = (uint8_t)((d[0] & 0xE0) | (d[1] & 0x1F)); nal(&kopf, 1); }
            au_.insert(au_.end(), d + 2, d + p.len);
            fu_ = !ende;
            return;
        }
        kaputt();
    }
    std::vector<uint8_t> au_;
    uint32_t ts_ = 0; bool hatTs_ = false, key_ = false, fu_ = false, aus_ = false;
};
