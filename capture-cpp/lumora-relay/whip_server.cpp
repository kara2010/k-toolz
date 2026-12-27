#include "whip_server.h"
#include "relay_core.h"
#include "rtp_empfang.h"
#include "rtc/rtc.hpp"
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <random>

static int64_t whipMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

// Eine Sendung. Die Empfangskette laeuft nur in den Rueckrufen von libdatachannel; mx schuetzt
// sie gegen status() und gegen gleichzeitige Rueckrufe von Bild- und Tonspur.
struct WhipServer::Sender {
    std::string id;
    std::shared_ptr<rtc::PeerConnection> pc;
    std::shared_ptr<rtc::Track> video, audio;
    std::mutex mx;
    RtpReihe vReihe, aReihe;
    H264Bilder bilder;
    RtpUhr vUhr, aUhr;
    uint32_t vSsrc = 0;
    int vPt = -1, aPt = -1;
    bool beendet = false, verbunden = false;
    WhipStatus st;
    int64_t fensterAb = 0, letztesKey = 0, letztesBild = 0; int fensterBilder = 0; uint64_t fensterBytes = 0;
};

WhipServer::~WhipServer() {
    http_.stop();
    std::shared_ptr<Sender> s; { std::lock_guard<std::mutex> lk(mx_); s.swap(sender_); }
    if (s) trennen(s);
}
bool WhipServer::start(uint16_t port, RelayCore* core) {
    core_ = core;
    umrechner.bild = [core](const uint8_t* d, size_t n, uint64_t pts) { core->pushVideoAU(d, n, pts); };
    umrechner.luecke = [core] { core->videoLoss(false); };
    return http_.start(port, [this](const HttpReq& q, HttpResp& r) { handle(q, r); });
}
void WhipServer::setToken(const std::string& t) {
    std::shared_ptr<Sender> alt;
    {
        std::lock_guard<std::mutex> lk(mx_);
        if (t == token_) return;
        token_ = t; fehler_.clear(); alt.swap(sender_);   // neuer Schluessel: alte Sendung gilt nicht mehr
    }
    if (alt) trennen(alt);
}
void WhipServer::trennen(const std::shared_ptr<Sender>& s) {
    { std::lock_guard<std::mutex> lk(s->mx); s->beendet = true; }   // ab hier kommt nichts mehr im Relay an (Zaehler stehen still)
    try { s->pc->close(); } catch (...) {}
    printf("whip: Sendung beendet (%llu Bilder, %llu Tonpakete, %llu verloren, %llu nachgeliefert)\n",
           (unsigned long long)s->st.bilder, (unsigned long long)s->st.tonPakete,
           (unsigned long long)(s->vReihe.verloren + s->aReihe.verloren), (unsigned long long)(s->vReihe.nachgeliefert + s->aReihe.nachgeliefert));
}
WhipStatus WhipServer::status() {
    std::shared_ptr<Sender> s; WhipStatus r;
    { std::lock_guard<std::mutex> lk(mx_); s = sender_; r.an = !token_.empty(); r.fehler = fehler_; }
    if (!s) return r;
    std::lock_guard<std::mutex> lk(s->mx);
    const bool an = r.an; const std::string f = r.fehler;
    r = s->st; r.an = an; r.fehler = f; r.verbunden = s->verbunden;
    r.bildDa = s->letztesBild && whipMs() - s->letztesBild < 3000;
    if (!r.bildDa) { r.fps = 0; r.kbit = 0; }
    r.verloren = s->vReihe.verloren + s->aReihe.verloren; r.nachgeliefert = s->vReihe.nachgeliefert + s->aReihe.nachgeliefert;
    return r;
}

// Laufzeit unabhaengig davon, wie viele Zeichen stimmen
static bool gleich(const std::string& a, const std::string& b) {
    unsigned d = (unsigned)(a.size() ^ b.size());
    for (size_t i = 0; i < a.size(); ++i) d |= (unsigned char)a[i] ^ (unsigned char)(b.empty() ? 0 : b[i % b.size()]);
    return d == 0;
}

void WhipServer::handle(const HttpReq& req, HttpResp& resp) {
    resp.contentType = "text/plain";
    if (req.path != "/whip" && req.path.rfind("/whip/", 0) != 0) { resp.status = 404; return; }
    std::string token; { std::lock_guard<std::mutex> lk(mx_); token = token_; }
    auto au = req.headers.find("authorization");
    const std::string pre = "Bearer ";
    if (token.empty() || au == req.headers.end() || au->second.rfind(pre, 0) != 0 || !gleich(au->second.substr(pre.size()), token)) {
        if (req.method == "POST") { std::lock_guard<std::mutex> lk(mx_); fehler_ = "schluessel"; printf("whip: abgelehnt - falscher oder fehlender Schluessel\n"); }
        resp.status = 401; resp.body = "Schluessel falsch"; return;
    }
    if (req.method == "POST" && req.path == "/whip") {
        if (!httpMediaTypeIs(req, "application/sdp")) { resp.status = 415; return; }
        std::string id, fehler, answer = annehmen(req.body, id, fehler);
        { std::lock_guard<std::mutex> lk(mx_); fehler_ = answer.empty() ? fehler : ""; }
        if (answer.empty()) { printf("whip: abgelehnt - %s\n", fehler.c_str()); resp.status = fehler == "codec" ? 415 : 400; resp.body = fehler; return; }
        resp.status = 201; resp.contentType = "application/sdp"; resp.body = answer;
        resp.headers["Location"] = "/whip/" + id;
        return;
    }
    if (req.method == "DELETE") {
        std::shared_ptr<Sender> s;
        { std::lock_guard<std::mutex> lk(mx_); if (sender_ && req.path == "/whip/" + sender_->id) s.swap(sender_); }
        if (!s) { resp.status = 404; return; }
        trennen(s); umrechner.neueQuelle(); resp.body = "ok"; return;
    }
    resp.status = 405;
}

std::string WhipServer::annehmen(const std::string& offer, std::string& id, std::string& fehler) {
    std::lock_guard<std::mutex> aufbau(aufbauMx_);
    fehler = "ungueltig";
    rtc::Configuration rc;
    rc.bindAddress = "127.0.0.1";          // OBS laeuft auf demselben PC: Medienport von aussen nicht erreichbar
    auto s = std::make_shared<Sender>();
    { static const char* hex = "0123456789abcdef"; std::random_device rd; for (int i = 0; i < 32; ++i) s->id += hex[rd() % 16]; }
    std::weak_ptr<Sender> w = s; RelayCore* core = core_;

    // Bildweg: Reihenfolge -> Bilder -> Relay (rohe Zeiger: die Teile gehoeren dem Sender selbst)
    Sender* p = s.get(); Umrechner* um = &umrechner;
    s->bilder.bild = [p, um](const std::vector<uint8_t>& b, uint32_t ts, bool key) {
        const int64_t t = whipMs(); auto& st = p->st;
        ++st.bilder; p->letztesBild = t; ++p->fensterBilder; p->fensterBytes += b.size();
        if (st.bilder == 1) { p->fensterAb = t; printf("whip: erstes Bild (%s)\n", key ? "Vollbild" : "Folgebild"); }
        if (t - p->fensterAb >= 1000) {
            st.fps = p->fensterBilder * 1000.0 / (double)(t - p->fensterAb); st.kbit = (int)(p->fensterBytes * 8 / (uint64_t)(t - p->fensterAb));
            p->fensterAb = t; p->fensterBilder = 0; p->fensterBytes = 0;
        }
        if (key) { if (p->letztesKey) st.vollbildMs = (int)(t - p->letztesKey); p->letztesKey = t; }
        um->rein(b, p->vUhr.weiter(ts), key);
    };
    s->bilder.defekt = [um] { um->verlust(); };
    s->vReihe.paket = [p](const RtpPaket& r) { if (r.pt == p->vPt) { p->vSsrc = r.ssrc; p->bilder.rein(r); } };
    s->vReihe.verlust = [p, um] { p->bilder.verlust(); um->verlust(); };
    s->vReihe.nachfordern = [p](const std::vector<uint16_t>& f) {
        auto b = rtcpNack(1, p->vSsrc, f);
        try { p->video->send(reinterpret_cast<const std::byte*>(b.data()), b.size()); } catch (...) {}
    };
    s->aReihe.paket = [p, core](const RtpPaket& r) {
        if (r.pt != p->aPt || !r.len) return;
        ++p->st.tonPakete;
        core->pushAudioFrame(r.daten, r.len, p->aUhr.weiter(r.ts) * 15 / 8);   // 48 kHz -> 90 kHz
    };
    s->aReihe.verlust = [] {};                                                 // Opus: Pakete sind unabhaengig
    s->aReihe.nachfordern = [](const std::vector<uint16_t>&) {};

    bool codecFremd = false;
    try {
        s->pc = std::make_shared<rtc::PeerConnection>(rc);
        s->pc->onStateChange([w](rtc::PeerConnection::State st) {
            auto q = w.lock(); if (!q) return;
            using S = rtc::PeerConnection::State;
            std::lock_guard<std::mutex> lk(q->mx);
            if (st == S::Connected) { q->verbunden = true; printf("whip: verbunden\n"); }
            else if (st == S::Disconnected || st == S::Failed || st == S::Closed) q->verbunden = false;
        });
        s->pc->onTrack([p, w, &codecFremd](std::shared_ptr<rtc::Track> t) {    // laeuft synchron in setRemoteDescription
            auto d = t->description(); const bool bild = d.type() == "video";
            const char* will = bild ? "H264" : "opus"; int pt = -1;
            for (int x : d.payloadTypes()) { const auto* m = d.rtpMap(x); if (m && m->format == will) { pt = x; break; } }
            if (pt < 0) { if (bild) codecFremd = true; return; }
            (bild ? p->video : p->audio) = t; (bild ? p->vPt : p->aPt) = pt;
            t->onMessage([w, bild](rtc::binary b) {
                auto q = w.lock(); if (!q) return;
                std::lock_guard<std::mutex> lk(q->mx);
                if (q->beendet) return;
                (bild ? q->vReihe : q->aReihe).rein(reinterpret_cast<const uint8_t*>(b.data()), b.size(), whipMs());
            }, nullptr);
        });
        struct Sammeln { std::mutex m; std::condition_variable cv; bool fertig = false; };
        auto g = std::make_shared<Sammeln>();
        s->pc->onGatheringStateChange([g](rtc::PeerConnection::GatheringState st) {
            if (st == rtc::PeerConnection::GatheringState::Complete) { std::lock_guard<std::mutex> lk(g->m); g->fertig = true; g->cv.notify_all(); }
        });
        s->pc->setRemoteDescription(rtc::Description(offer, "offer"));
        s->pc->onTrack(nullptr);           // haelt sonst einen Verweis auf lokale Variablen
        if (!s->video) { fehler = codecFremd ? "codec" : "kein-bild"; s->pc->close(); return ""; }
        { std::unique_lock<std::mutex> lk(g->m); g->cv.wait_for(lk, std::chrono::seconds(3), [&] { return g->fertig; }); }
        s->pc->onGatheringStateChange(nullptr);
        auto l = s->pc->localDescription();
        if (!l) { s->pc->close(); return ""; }
        id = s->id;
        // Neue Sendung ersetzt die alte: nach einem OBS-Absturz haengt die alte sonst noch, bis ICE aufgibt
        std::shared_ptr<Sender> alt = s;
        { std::lock_guard<std::mutex> lk(mx_); alt.swap(sender_); }
        if (alt) trennen(alt);
        umrechner.neueQuelle();
        core->videoLoss(false);            // erst ab dem ersten Vollbild der neuen Quelle weiterreichen
        printf("whip: Sendung angenommen (H.264%s)\n", s->audio ? " + Opus" : ", ohne Ton");
        return std::string(*l);
    } catch (const std::exception& e) { printf("whip: Aufbau fehlgeschlagen: %s\n", e.what()); }
    if (s->pc) try { s->pc->close(); } catch (...) {}
    return "";
}
