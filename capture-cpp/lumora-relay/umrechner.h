// Bitrate des OBS-Bildes senken. Im Normalfall geht das Bild unveraendert durch; nur wenn die Shell eine
// Zielbitrate setzt (schwacher Empfang), laeuft k-toolz-capture --umrechnen mit und kodiert es kleiner neu.
// Umgeschaltet wird immer an einem Vollbild mit fortlaufenden Zeitstempeln:
//   hin:     Helfer laeuft mit; sobald er liefert, verlangt das naechste Bild ein Vollbild - ab dem zaehlt sein Ausgang
//   zurueck: am naechsten Vollbild aus OBS; bis der Helfer aufgeholt hat, wartet das direkte Bild kurz
// Faellt der Helfer aus, geht es am naechsten Vollbild aus OBS unveraendert weiter (Zustand "fehler").
#pragma once
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

struct UmrechnerStatus { std::string zustand = "aus", encoder; int zielKbit = 0, istKbit = 0, verzugMs = 0; };   // zustand: aus|anlauf|aktiv|zurueck|fehler

class Umrechner {
public:
    std::function<void(const uint8_t*, size_t, uint64_t)> bild;   // naechstes Bild fuer die Zuschauer
    std::function<void()> luecke;                                 // direkte Bilder fehlen: erst ab dem naechsten Vollbild weiter
    ~Umrechner();
    void ziel(int kbit, const std::string& encoder);              // 0 = unveraendert weiterreichen
    void rein(const std::vector<uint8_t>& au, uint64_t pts, bool key);
    void verlust();                                               // Bild aus OBS verloren oder defekt
    void neueQuelle();                                            // neue Sendung oder Ende
    UmrechnerStatus status();
private:
    struct Lauf;
    enum Z { Aus, Anlauf, Aktiv, Zurueck, Fehler };
    void starten(); void beenden(); void abbruch(const char* grund);   // alle mit mx_
    void fuettern(const std::vector<uint8_t>& au, uint64_t pts, bool key, uint32_t marke);
    void fertig(Lauf* l, const uint8_t* d, size_t n, uint64_t pts, bool key);
    void tot(Lauf* l, const char* grund);
    std::recursive_mutex mx_; Z z_ = Aus; int kbit_ = 0; std::string enc_ = "auto";
    std::shared_ptr<Lauf> lauf_; bool warm_ = false, ersterDa_ = false, brauchtKey_ = true;
    uint64_t schnitt_ = 0; int64_t seit_ = 0, letztes_ = 0;
    struct Bild { std::vector<uint8_t> d; uint64_t pts; }; std::vector<Bild> halten_;
    std::vector<uint8_t> kopf_;                                   // letzte SPS+PPS aus OBS
    std::deque<uint64_t> takt_;                                   // Zeitstempel fuer die Bildrate
    std::deque<std::pair<uint64_t, int64_t>> drin_; int verzug_ = 0;
    int64_t fensterAb_ = 0; uint64_t fensterBytes_ = 0; int istKbit_ = 0;
};
