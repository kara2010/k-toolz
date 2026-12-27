// Control-API (Standard-Port 9997, nur 127.0.0.1), bewusst mediamtx-API-kompatibel,
// damit die Shell (bcMtxReaders/Kick/Selftest) unveraendert weiterlaeuft:
//   GET  /v3/webrtcsessions/list        -> {items:[{id,path,state,remoteCandidate,userAgent,query,bytesSent}]}
//   POST /v3/webrtcsessions/kick/<id>   -> 200/404
//   GET  /v3/paths/get/live             -> {name,ready,tracks,bytesReceived} (E2E-Selftest, Abschluss-Statistik)
// Neu (ersetzt mediamtx-YAML-Hot-Reload):
//   POST /v3/config/ice  {additionalHosts:[..], iceServers:[{url,user,pass}]} - wirkt auf NEUE Sessions
//   POST /v3/config/whip-bitrate {kbit, encoder} - OBS-Bild auf diese Bitrate senken (0 = unveraendert)
//   POST /v3/config/whip {token:".."} - Schluessel des OBS-Eingangs (leer = Eingang zu); nur mit --whip-port
//   GET  /v3/whip                     - Zustand des OBS-Eingangs (WhipStatus)
#pragma once
#include "http_mini.h"
class RelayCore;
class WhipServer;

class CtrlServer {
public:
    bool start(uint16_t port, RelayCore* core, WhipServer* whip = nullptr);
    void stop() { http_.stop(); }
private:
    void handle(const HttpReq& req, HttpResp& resp);
    HttpMini http_;
    RelayCore* core_ = nullptr;
    WhipServer* whip_ = nullptr;
};
