#include "whep_server.h"
#include "relay_core.h"

bool WhepServer::start(uint16_t port, RelayCore* core) {
    core_ = core;
    return http_.start(port, [this](const HttpReq& q, HttpResp& r) { handle(q, r); });
}

void WhepServer::handle(const HttpReq& req, HttpResp& resp) {
    // Pfad normalisieren: /live/whep[...] und /whep[...] gleichwertig
    std::string p = req.path;
    if (p.rfind("/live/whep", 0) != 0 && p.rfind("/whep", 0) != 0) { resp.status = 404; return; }
    std::string rest = p.substr(p.find("whep") + 4);   // "" oder "/<id>"

    if (req.method == "POST" && (rest.empty() || rest == "/")) {
        // WHEP verlangt das Offer als application/sdp (draft-ietf-wish-whep). Ein anderer bzw. fehlender Content-Type
        // waere im Browser eine "simple request" OHNE Preflight - genau der Weg, ueber den
        // eine fremde Seite den Stream abgreifen konnte (Pruefbericht). Alle echten Aufrufer
        // senden application/sdp: player.html (fetch ... 'Content-Type': 'application/sdp',
        // ueber den Shell-Proxy, der den Content-Type des Zuschauers durchreicht),
        // gruppe.php relay(..., 'application/sdp'), selftest/whep-probe.html, test_whep.html.
        if (!httpMediaTypeIs(req, "application/sdp")) {
            resp.status = 415; resp.contentType = "text/plain"; resp.body = "content-type application/sdp erforderlich"; return;
        }
        std::string ua;
        auto it = req.headers.find("user-agent");
        if (it != req.headers.end()) ua = it->second.substr(0, 512);
        std::string sid, err;
        std::string answer = core_->createSession(req.body, ua, req.query.substr(0, 512), sid, err);
        if (answer.empty()) {
            resp.contentType = "text/plain";
            if (err == "limit") { resp.status = 503; resp.body = "zu viele Zuschauer"; resp.headers["Retry-After"] = "5"; }
            else if (err == "no-video") { resp.status = 400; resp.body = "offer ohne nutzbaren Video-Codec"; }
            else { resp.status = 400; resp.body = "invalid offer"; }
            return;
        }
        resp.status = 201;
        resp.contentType = "application/sdp";
        resp.headers["Location"] = "/live/whep/" + sid;
        resp.body = answer;
        return;
    }
    if (req.method == "DELETE" && rest.size() > 1) {
        resp.contentType = "text/plain";
        if (core_->deleteSession(rest.substr(1))) { resp.status = 200; resp.body = "ok"; }
        else resp.status = 404;
        return;
    }
    if (req.method == "PATCH") { resp.status = 405; return; }   // kein Trickle-ICE noetig
    // OPTIONS (CORS-Preflight) beantwortet http_mini.h generisch
    resp.status = 405;
}
