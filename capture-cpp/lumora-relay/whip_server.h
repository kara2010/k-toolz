// WHIP-Eingang: OBS (ab Version 30, Dienst "WHIP") sendet Bild und Ton hierher; ab da laeuft
// alles ueber denselben Weg wie die eigene Aufnahme (RelayCore::pushVideoAU/pushAudioFrame).
//   POST   /whip         Offer (application/sdp) + "Authorization: Bearer <Schluessel>" -> 201
//   DELETE /whip/<id>    Sendung beenden (gleicher Schluessel)
// Standardmaessig AUS (--whip-port fehlt = kein Port offen). Nur 127.0.0.1, auch der Medienweg;
// EIGENER Port statt WHEP-Port, weil die Shell 8787 -> WHEP-Port fuer Zuschauer durchreicht.
// Nur H.264 + Opus: H.264 kann jeder Zuschauer; bei AV1/HEVC aus OBS gaebe es keinen Rueckfall.
#pragma once
#include "http_mini.h"
#include "umrechner.h"
#include <memory>
#include <mutex>
class RelayCore;

struct WhipStatus {
    bool an = false, verbunden = false, bildDa = false;
    std::string fehler;             // letzter abgelehnter Versuch: "schluessel" | "codec" | "kein-bild" | "ungueltig"
    double fps = 0; int kbit = 0;   // Mittel der letzten vollen Sekunde
    int vollbildMs = 0;             // gemessener Abstand der Vollbilder, 0 = noch keine zwei gesehen
    uint64_t bilder = 0, tonPakete = 0, verloren = 0, nachgeliefert = 0;
};

class WhipServer {
public:
    ~WhipServer();
    bool start(uint16_t port, RelayCore* core);
    void setToken(const std::string& t);   // leer = alles ablehnen
    WhipStatus status();
    Umrechner umrechner;                   // Bitrate senken (Shell -> /v3/config/whip-bitrate)
private:
    struct Sender;
    void handle(const HttpReq& req, HttpResp& resp);
    std::string annehmen(const std::string& offer, std::string& id, std::string& fehler);
    void trennen(const std::shared_ptr<Sender>& s);
    HttpMini http_;
    RelayCore* core_ = nullptr;
    std::mutex mx_;                        // token_, sender_, fehler_
    std::mutex aufbauMx_;                  // ein Aufbau zur Zeit
    std::string token_, fehler_;
    std::shared_ptr<Sender> sender_;
};
