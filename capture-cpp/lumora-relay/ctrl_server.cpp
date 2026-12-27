#include "ctrl_server.h"
#include "relay_core.h"
#include "whip_server.h"
#include "json.hpp"
#include "rtc/rtc.hpp"

using json = nlohmann::json;

bool CtrlServer::start(uint16_t port, RelayCore* core, WhipServer* whip) {
    core_ = core; whip_ = whip;
    return http_.start(port, [this](const HttpReq& q, HttpResp& r) { handle(q, r); });
}

// ---- Eingabepruefung fuer /v3/config/ice ----------------------------------------------
// Die Hosts landen als a=candidate-Zeilen woertlich in JEDER Answer (relay_core.cpp). Ohne
// Pruefung haette "1.2.3.4\r\na=..." beliebige SDP-Zeilen eingeschleust (Pruefbericht).
// Erlaubt: IPv4-/IPv6-Literal (inet_pton) oder ein DNS-Name aus [A-Za-z0-9.-] (RFC 1123).
static bool validHostLiteral(const std::string& h) {
    if (h.empty() || h.size() > 253) return false;
    in_addr a4; in6_addr a6;
    if (inet_pton(AF_INET, h.c_str(), &a4) == 1) return true;
    if (inet_pton(AF_INET6, h.c_str(), &a6) == 1) return true;
    // DNS-Name: Labels 1..63 Zeichen, Buchstaben/Ziffern/Bindestrich, nicht am Rand
    size_t start = 0;
    for (;;) {
        size_t dot = h.find('.', start);
        std::string label = h.substr(start, dot == std::string::npos ? std::string::npos : dot - start);
        if (label.empty() || label.size() > 63 || label.front() == '-' || label.back() == '-') return false;
        for (char ch : label)
            if (!((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') || ch == '-')) return false;
        if (dot == std::string::npos) break;
        start = dot + 1;
    }
    return true;
}
static bool noControlChars(const std::string& s) {
    for (unsigned char ch : s) if (ch < 0x20 || ch == 0x7F) return false;
    return true;
}
// ICE-Server-URL (RFC 7064/7065): stun:/turn:/turns: host [":" port] ["?transport=udp|tcp|tls"].
// Vorpruefung VOR rtc::IceServer: dessen Parser liest bei leerem Host hostname.front() (UB)
// und wirft bei IPv6 ohne Klammern - frueher erst in createSession, ausserhalb jedes try ->
// JEDE neue Zuschauer-Session endete mit HTTP 500 (Pruefbericht).
static bool validIceUrl(const std::string& url, std::string& why) {
    if (url.size() > 512 || !noControlChars(url) || url.find(' ') != std::string::npos) { why = "Steuer-/Leerzeichen oder zu lang"; return false; }
    std::string low = url; for (auto& ch : low) ch = (char)tolower((unsigned char)ch);
    size_t p;
    if (low.rfind("stun:", 0) == 0) p = 5;
    else if (low.rfind("turn:", 0) == 0) p = 5;
    else if (low.rfind("turns:", 0) == 0) p = 6;
    else { why = "Schema nicht stun:/turn:/turns:"; return false; }
    std::string rest = url.substr(p), query;
    size_t q = rest.find('?');
    if (q != std::string::npos) { query = low.substr(p + q + 1); rest.resize(q); }
    if (!query.empty() && query != "transport=udp" && query != "transport=tcp" && query != "transport=tls") { why = "unbekannter Query-Teil"; return false; }
    if (rest.rfind("//", 0) == 0) rest = rest.substr(2);                      // "turn://host" tolerieren
    if (size_t at = rest.rfind('@'); at != std::string::npos) rest = rest.substr(at + 1);   // user:pass@ - wie libdatachannel
    if (rest.find('/') != std::string::npos) { why = "Pfad gehoert nicht in die URL"; return false; }
    std::string host, port;
    if (!rest.empty() && rest[0] == '[') {
        size_t e = rest.find(']');
        if (e == std::string::npos) { why = "IPv6-Klammer nicht geschlossen"; return false; }
        host = rest.substr(1, e - 1);
        in6_addr a6;
        if (inet_pton(AF_INET6, host.c_str(), &a6) != 1) { why = "ungueltige IPv6-Adresse"; return false; }
        if (e + 1 < rest.size()) { if (rest[e + 1] != ':') { why = "Zeichen nach ']'"; return false; } port = rest.substr(e + 2); if (port.empty()) { why = "leerer Port"; return false; } }
    } else {
        size_t c = rest.find(':');
        host = rest.substr(0, c);
        if (c != std::string::npos) { port = rest.substr(c + 1); if (port.empty()) { why = "leerer Port"; return false; } }
        if (!validHostLiteral(host)) { why = "ungueltiger Host (IPv6 braucht [ ])"; return false; }
        in6_addr a6; if (inet_pton(AF_INET6, host.c_str(), &a6) == 1) { why = "IPv6 ohne [ ]"; return false; }
    }
    if (!port.empty()) {
        if (port.size() > 5) { why = "ungueltiger Port"; return false; }
        for (char ch : port) if (ch < '0' || ch > '9') { why = "ungueltiger Port"; return false; }
        int pn = atoi(port.c_str()); if (pn < 1 || pn > 65535) { why = "ungueltiger Port"; return false; }
    }
    try { rtc::IceServer probe(url); (void)probe; }
    catch (const std::exception& e) { why = std::string("libdatachannel: ") + e.what(); return false; }
    catch (...) { why = "libdatachannel lehnt ab"; return false; }
    return true;
}

static bool validSessionId(const std::string& id) {
    if (id.empty() || id.size() > 64) return false;
    for (char ch : id) if (!((ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f'))) return false;
    return true;
}

void CtrlServer::handle(const HttpReq& req, HttpResp& resp) {
    if (req.method == "GET" && req.path == "/v3/webrtcsessions/list") {
        json items = json::array();
        for (const auto& s : core_->listSessions()) {
            items.push_back({
                {"id", s.id}, {"path", "live"}, {"state", "read"},
                {"remoteCandidate", s.remoteCandidate}, {"userAgent", s.userAgent},
                {"query", s.query}, {"bytesSent", (long long)s.bytesSent},
            });
            if (s.rrDa) { items.back()["rrHoechste"] = s.rrHoechste; items.back()["rrVerloren"] = s.rrVerloren; }
        }
        // error_handler::replace: User-Agent/Query sind Fremdtext - ungueltiges UTF-8 darf
        // dump() nicht werfen lassen (sonst 500 statt Liste)
        resp.body = json{ {"itemCount", items.size()}, {"pageCount", 1}, {"items", items} }.dump(-1, ' ', false, json::error_handler_t::replace);
        return;
    }
    if (req.method == "POST" && req.path.rfind("/v3/webrtcsessions/kick/", 0) == 0) {
        // Content-Type application/json erzwingt im Browser einen Preflight. Ausnahme NUR ohne
        // Origin-Header (kein Browser-Skript): die Shell schickt den Kick per
        // lusrv::proxyLocal(MTX_API_PORT, "POST", ".../kick/<id>", "", "", "") ganz ohne
        // Content-Type (lumora-shell/main.cpp, Kanal kick-viewer). Fremde Urspruenge sind
        // schon in http_mini.h mit 403 abgewiesen.
        if (httpHasOrigin(req) && !httpMediaTypeIs(req, "application/json")) {
            resp.status = 415; resp.body = "{\"error\":\"content-type application/json erforderlich\"}"; return;
        }
        std::string id = req.path.substr(strlen("/v3/webrtcsessions/kick/"));
        if (validSessionId(id) && core_->deleteSession(id)) { resp.body = "{}"; }
        else { resp.status = 404; resp.body = "{\"error\":\"not found\"}"; }
        return;
    }
    if (req.method == "GET" && req.path == "/v3/paths/get/live") {
        // "ready" = Ingest liefert gerade Daten (mediamtx-Semantik: Publisher verbunden)
        // "bytesReceived" = Ingest-Bytes gesamt (mediamtx-Feldname, dort nativ vorhanden)
        // "needH264"/"needAV1" = Codec-Bedarf der aktuellen Zuschauer (bedarfsgesteuertes Encoding)
        bool needH264 = false, needAv1 = false; core_->codecDemand(needH264, needAv1);
        resp.body = json{
            {"name", "live"}, {"ready", core_->ingestAlive()},
            {"tracks", core_->av1Active() ? json::array({"AV1", "H264", "Opus"}) : json::array({"H264", "Opus"})},
            {"bytesReceived", (long long)core_->bytesIn()},
            {"needH264", needH264}, {"needAV1", needAv1},
        }.dump();
        return;
    }
    if (req.method == "POST" && req.path == "/v3/config/codec") {
        // Shell: luart::httpPost(...) setzt immer "Content-Type: application/json" (artwork.h)
        if (!httpMediaTypeIs(req, "application/json")) { resp.status = 415; resp.body = "{\"error\":\"content-type application/json erforderlich\"}"; return; }
        json j = json::parse(req.body, nullptr, false);
        if (!j.is_object()) { resp.status = 400; resp.body = "{}"; return; }
        auto m = j.find("mode");
        core_->setCodecMode(m != j.end() && m->is_string() ? m->get<std::string>() : "auto");   // value() wuerde bei falschem Typ werfen
        resp.body = "{}";
        return;
    }
    if (whip_ && req.method == "GET" && req.path == "/v3/whip") {
        const WhipStatus w = whip_->status(); const UmrechnerStatus u = whip_->umrechner.status();
        resp.body = json{ {"an", w.an}, {"verbunden", w.verbunden}, {"bildDa", w.bildDa}, {"fehler", w.fehler}, {"fps", w.fps},
            {"kbit", w.kbit}, {"vollbildMs", w.vollbildMs}, {"bilder", w.bilder}, {"tonPakete", w.tonPakete},
            {"verloren", w.verloren}, {"nachgeliefert", w.nachgeliefert},
            {"umrechnung", u.zustand}, {"zielKbit", u.zielKbit}, {"sendeKbit", u.istKbit}, {"verzugMs", u.verzugMs} }.dump();
        return;
    }
    if (whip_ && req.method == "POST" && req.path == "/v3/config/whip-bitrate") {
        if (!httpMediaTypeIs(req, "application/json")) { resp.status = 415; resp.body = "{\"error\":\"content-type application/json erforderlich\"}"; return; }
        json j = json::parse(req.body, nullptr, false); auto k = j.is_object() ? j.find("kbit") : j.end();
        if (!j.is_object() || k == j.end() || !k->is_number_integer() || *k < 0 || *k > 200000) { resp.status = 400; resp.body = "{}"; return; }
        auto e = j.find("encoder"); whip_->umrechner.ziel(k->get<int>(), e != j.end() && e->is_string() ? e->get<std::string>() : "");
        resp.body = "{}"; return;
    }
    if (whip_ && req.method == "POST" && req.path == "/v3/config/whip") {
        if (!httpMediaTypeIs(req, "application/json")) { resp.status = 415; resp.body = "{\"error\":\"content-type application/json erforderlich\"}"; return; }
        json j = json::parse(req.body, nullptr, false);
        auto t = j.is_object() ? j.find("token") : j.end();
        if (!j.is_object() || t == j.end() || !t->is_string() || t->get_ref<const std::string&>().size() > 256) { resp.status = 400; resp.body = "{}"; return; }
        whip_->setToken(t->get<std::string>());
        resp.body = "{}";
        return;
    }
    if (req.method == "POST" && req.path == "/v3/config/ice") {
        if (!httpMediaTypeIs(req, "application/json")) { resp.status = 415; resp.body = "{\"error\":\"content-type application/json erforderlich\"}"; return; }
        json j = json::parse(req.body, nullptr, false);
        if (!j.is_object()) { resp.status = 400; resp.body = "{}"; return; }
        // Ungueltige Eintraege verwerfen, gueltige uebernehmen; Verworfenes mit Status 400
        // melden (die Shell protokolliert "ice-push ... (http <status>)").
        json rejected = json::array();
        std::vector<std::string> hosts;
        auto ah = j.find("additionalHosts");
        if (ah != j.end() && ah->is_array()) {
            for (auto& h : *ah) {
                if (!h.is_string()) { rejected.push_back({ {"additionalHost", h.dump(-1, ' ', false, json::error_handler_t::replace)}, {"grund", "kein String"} }); continue; }
                std::string s = h.get<std::string>();
                if (hosts.size() >= 16) { rejected.push_back({ {"additionalHost", s}, {"grund", "mehr als 16 Hosts"} }); continue; }
                if (!validHostLiteral(s)) { rejected.push_back({ {"additionalHost", s}, {"grund", "kein IP-Literal/Hostname"} }); continue; }
                hosts.push_back(std::move(s));
            }
        }
        std::vector<RelayIceServer> servers;
        auto is_ = j.find("iceServers");
        if (is_ != j.end() && is_->is_array()) {
            for (auto& s : *is_) {
                if (!s.is_object()) continue;
                auto str = [&](const char* k) { auto it = s.find(k); return (it != s.end() && it->is_string()) ? it->get<std::string>() : std::string(); };
                RelayIceServer is;
                is.url = str("url"); is.user = str("user"); is.pass = str("pass");
                if (is.url.empty()) continue;
                std::string why;
                if (servers.size() >= 4) why = "mehr als 4 ICE-Server";
                else if (is.user.size() > 256 || is.pass.size() > 256 || !noControlChars(is.user) || !noControlChars(is.pass)) why = "Zugangsdaten ungueltig";
                else validIceUrl(is.url, why);
                if (!why.empty()) {
                    std::string shown = is.url;   // Zugangsdaten in der URL nie zurueckmelden/protokollieren
                    if (size_t at = shown.rfind('@'); at != std::string::npos) { size_t c = shown.find(':'); shown = shown.substr(0, c + 1) + "***" + shown.substr(at); }
                    rejected.push_back({ {"iceServer", shown}, {"grund", why} }); continue;
                }
                servers.push_back(std::move(is));
            }
        }
        core_->setIceConfig(std::move(hosts), std::move(servers));
        if (!rejected.empty()) {
            resp.status = 400;
            resp.body = json{ {"error", "ungueltige Eintraege verworfen"}, {"rejected", rejected} }.dump(-1, ' ', false, json::error_handler_t::replace);
            printf("relay: config/ice - %zu Eintrag/Eintraege verworfen: %s\n", rejected.size(), resp.body.c_str());
        } else resp.body = "{}";
        return;
    }
    resp.status = 404; resp.body = "{}";
}
