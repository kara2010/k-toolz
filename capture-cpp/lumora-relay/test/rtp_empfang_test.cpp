// Prueft rtp_empfang.h ohne Netz: H.264-Bilder werden mit dem Packetizer von libdatachannel
// zerlegt (den auch OBS benutzt), dann verlustfrei, vertauscht, doppelt und mit Luecken zugestellt.
#include "../rtp_empfang.h"
#include "rtc/rtc.hpp"
#include <algorithm>
#include <cstdio>
#include <deque>
#include <random>
using Bytes = std::vector<uint8_t>;
static int fehler = 0;
static void pruef(const char* was, bool ok) { printf("%s %s\n", ok ? "OK  " : "FEHL", was); if (!ok) ++fehler; }
static Bytes nal(uint8_t kopf, size_t n, std::mt19937& r) { Bytes b = { 0, 0, 0, 1, kopf }; for (size_t i = 0; i < n; ++i) b.push_back((uint8_t)(1 + r() % 255)); return b; }   // keine Nullen = keine Startcodes

struct Kette {
    RtpReihe reihe; H264Bilder bilder; std::vector<Bytes> aus; std::vector<bool> key; int verluste = 0, defekte = 0; std::vector<uint16_t> gefragt;
    Kette() {
        reihe.paket = [this](const RtpPaket& p) { bilder.rein(p); };
        reihe.verlust = [this] { ++verluste; bilder.verlust(); };
        reihe.nachfordern = [this](const std::vector<uint16_t>& f) { gefragt.insert(gefragt.end(), f.begin(), f.end()); };
        bilder.bild = [this](const Bytes& b, uint32_t, bool k) { aus.push_back(b); key.push_back(k); };
        bilder.defekt = [this] { ++defekte; };
    }
};

int main() {
    std::mt19937 r(7);
    // 120 Bilder; Bild 0 und 60 sind Vollbilder mit SPS/PPS davor. Start-Sequenznummer kurz vor dem Ueberlauf.
    auto cfg = std::make_shared<rtc::RtpPacketizationConfig>(1234, "t", (uint8_t)96, 90000);
    cfg->sequenceNumber = 65400; cfg->timestamp = 0xFFFFF000u; cfg->mid = "1"; cfg->midId = 1;
    rtc::H264RtpPacketizer pk(rtc::NalUnit::Separator::StartSequence, cfg, 1200);
    std::vector<Bytes> soll; std::vector<std::vector<Bytes>> pakete;
    for (int i = 0; i < 120; ++i) {
        Bytes au; const bool k = i % 60 == 0;
        auto dazu = [&](const Bytes& b) { au.insert(au.end(), b.begin(), b.end()); };
        if (k) { dazu(nal(0x67, 20, r)); dazu(nal(0x68, 5, r)); dazu(nal(0x65, 60000, r)); }
        else { dazu(nal(0x41, 200 + r() % 9000, r)); if (i % 7 == 0) dazu(nal(0x41, 1199, r)); }   // auch mehrere Slices
        soll.push_back(au);
        rtc::message_vector mv; mv.push_back(rtc::make_message(reinterpret_cast<const std::byte*>(au.data()), reinterpret_cast<const std::byte*>(au.data()) + au.size()));
        cfg->timestamp += 1500;
        pk.outgoing(mv, [](rtc::message_ptr) {});
        std::vector<Bytes> ps; for (auto& m : mv) ps.emplace_back((const uint8_t*)m->data(), (const uint8_t*)m->data() + m->size());
        pakete.push_back(ps);
    }
    std::vector<Bytes> alle; for (auto& p : pakete) for (auto& q : p) alle.push_back(q);

    { Kette k; int64_t t = 0; for (auto& p : alle) k.reihe.rein(p.data(), p.size(), ++t / 8);
      pruef("verlustfrei: alle 120 Bilder bytegleich (Nummern- und Zeitstempel-Ueberlauf)", k.aus == soll);
      pruef("Vollbilder erkannt", k.key.size() == 120 && k.key[0] && k.key[60] && std::count(k.key.begin(), k.key.end(), true) == 2);
      pruef("nichts nachgefordert", k.gefragt.empty() && !k.verluste); }

    { Kette k; auto v = alle; for (size_t i = 5; i + 4 < v.size(); i += 9) std::swap(v[i], v[i + 3]);
      int64_t t = 0; for (size_t i = 0; i < v.size(); ++i) { k.reihe.rein(v[i].data(), v[i].size(), ++t / 8); if (i % 11 == 0) k.reihe.rein(v[i].data(), v[i].size(), t / 8); }
      pruef("vertauscht und doppelt: trotzdem bytegleich", k.aus == soll && !k.verluste); }

    { Kette k; std::deque<std::pair<int64_t, Bytes>> spaeter; int64_t t = 0; size_t weg = 0;   // 3 % fehlen, kommen auf Nachfrage nach 5 ms
      auto finde = [&](uint16_t s) -> const Bytes& { for (auto& p : alle) if ((uint16_t)(p[2] << 8 | p[3]) == s) return p; return alle[0]; };
      for (size_t i = 0; i < alle.size(); ++i) {
          ++t; while (!spaeter.empty() && spaeter.front().first <= t) { auto p = spaeter.front().second; spaeter.pop_front(); k.reihe.rein(p.data(), p.size(), t); }
          if (i > 3 && i + 60 < alle.size() && r() % 100 < 3) { ++weg; continue; }
          k.reihe.rein(alle[i].data(), alle[i].size(), t);
          for (uint16_t s : k.gefragt) spaeter.push_back({ t + 5, finde(s) }); k.gefragt.clear();
      }
      printf("     fehlend %zu, nachgeliefert %llu\n", weg, (unsigned long long)k.reihe.nachgeliefert);
      pruef("3 % Verlust mit Nachlieferung: alle Bilder bytegleich", weg > 5 && k.aus == soll && !k.verluste); }

    { Kette k; int64_t t = 0; size_t nr = 0;                                                      // Bild 10 verliert ein Paket fuer immer
      for (size_t b = 0; b < pakete.size(); ++b) { t = (int64_t)b * 16; for (size_t i = 0; i < pakete[b].size(); ++i, ++nr) if (!(b == 10 && i == 0)) k.reihe.rein(pakete[b][i].data(), pakete[b][i].size(), t); }
      bool echt = true; for (auto& a : k.aus) if (std::find(soll.begin(), soll.end(), a) == soll.end()) echt = false;
      printf("     ausgeliefert %zu von 120, Verlustmeldungen %d\n", k.aus.size(), k.verluste);
      pruef("endgueltiger Verlust: gemeldet, kein beschaedigtes Bild ausgeliefert", k.verluste == 1 && echt && k.aus.size() >= 118); }

    { auto b = rtcpNack(1, 0x01020304, { 10, 11, 26, 27, 65535, 0 });
      Bytes s = { 0x81, 205, 0, 5, 0, 0, 0, 1, 1, 2, 3, 4, 0, 10, 0x80, 1, 0, 27, 0, 0, 0xFF, 0xFF, 0, 1 };
      pruef("Nachforderung im Format von RFC 4585", b == s); }

    { Kette k; std::uniform_int_distribution<int> z(0, 255);                                      // Muell darf nie abstuerzen
      for (int i = 0; i < 200000; ++i) { Bytes b(r() % 60); for (auto& x : b) x = (uint8_t)z(r); if (b.size() > 1 && i % 2) { b[0] = 0x80; b[1] = 96; } k.reihe.rein(b.data(), b.size(), i / 4); }
      pruef("200000 zufaellige Pakete ohne Absturz", true); }
    printf(fehler ? "rtp-empfang: %d FEHLER\n" : "rtp-empfang: ok\n", fehler);
    return fehler ? 1 : 0;
}
