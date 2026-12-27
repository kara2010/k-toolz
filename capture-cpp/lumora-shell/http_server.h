// Streaming-HTTP-Server (Architektur-Entscheidung "A", 2026-07-20): 1:1-Ersatz des
// Node-http-Servers aus main.js auf Port 8787. Eigener schlanker Winsock-HTTP/1.1-
// Server (http.sys braeuchte Admin-URL-Reservierungen; Node lauscht ebenfalls roh).
// Ein Thread je Verbindung (Zuschauerzahlen klein), Connection: close je Request.
// SSE-Verbindungen (switch-events) uebernimmt der SseHub dauerhaft (8s-Heartbeat
// gegen NAT-Idle-Abriss - Log-belegte 5-min-Falle aus dem Electron-Betrieb).
// Der WHEP-Proxy laeuft ueber WinHTTP (Location-Header-Rewrite wie das Original).
// Grenzen (Pruefbericht 05.12.2026): hoechstens MAX_CONN gleichzeitige Verbindungs-Threads,
// Gesamtfrist je Request (nicht nur je recv - sonst haelt ein Slowloris-Client mit einem Byte
// alle 14 s den Thread unbegrenzt), hoechstens MAX_SSE dauerhafte SSE-Sockets, Pause bei
// dauerhaftem accept-Fehler. KEIN "Access-Control-Allow-Origin: *" mehr: der Player wird
// same-origin von hier ausgeliefert, die Vermittlung (gruppe.php) spricht Server-zu-Server -
// es gibt keinen legitimen Aufrufer aus einem fremden Browser-Ursprung (Herkunftspruefung
// selbst macht der Handler in main.cpp, er kennt Host/Origin/Quelle).
// Verschluesselung (15.12.2026, Schalter "Verbindung verschluesseln"): Liegt fuer die Adressfamilie
// der Verbindung (IPv4/IPv6) ein Zertifikat vor (setTls), spricht derselbe Port zusaetzlich TLS -
// erkannt am ersten Byte (0x16 = TLS-Handshake). Klartext von aussen wird dann per 301 auf https
// umgeleitet; Klartext aus dem eigenen Netz (Loopback/privat/link-lokal) bleibt erlaubt (App-Vorschau,
// LAN-Link). Ohne Zertifikat verhaelt sich der Server exakt wie vorher.
#pragma once
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <winhttp.h>
#include <string>
#include <map>
#include <set>
#include <vector>
#include <mutex>
#include <thread>
#include <atomic>
#include <functional>
#include <memory>
#include <algorithm>
#include "tls_server.h"
#pragma comment(lib, "ws2_32.lib")

namespace lusrv {

struct Request {
    std::string method, path, query;           // /whep?name=x -> path=/whep query=name=x
    std::map<std::string, std::string> headers;   // Schluessel lowercase
    std::string body, clientIp;
    bool tls = false;                             // kam verschluesselt an (fuer den Vergleich mit dem Origin-Schema)
};
struct Response {
    int status = 404;
    std::map<std::string, std::string> headers;   // zusaetzlich zu den Standard-Headern
    std::string body;
    bool takeoverSse = false;                  // Route uebernimmt den Socket als SSE-Client
};
using Handler = std::function<Response(const Request&)>;

// ---- Eine angenommene Verbindung: Klartext oder TLS ----
// Der Destruktor schliesst den Socket (vorher closesocket an jeder Ausstiegsstelle). cred haelt die
// SChannel-Anmeldeinformation am Leben, solange die Verbindung lebt (Zertifikatstausch im Betrieb).
struct Conn {
    SOCKET s = INVALID_SOCKET;
    std::shared_ptr<lutls::TlsCred> cred;
    std::unique_ptr<lutls::TlsConn> tls;   // nach cred deklariert -> wird vor cred abgebaut
    explicit Conn(SOCKET so) : s(so) {}
    ~Conn() { if (tls) tls->shutdown(); if (s != INVALID_SOCKET) closesocket(s); }
    Conn(const Conn&) = delete; Conn& operator=(const Conn&) = delete;
    int recvSome(char* b, int n) { return tls ? tls->read(b, n) : recv(s, b, n, 0); }
    bool sendAll(const std::string& d) {
        if (tls) return tls->write(d.data(), d.size());
        const char* p = d.data(); size_t n = d.size();
        while (n) { int k = send(s, p, (int)(std::min<size_t>)(n, (size_t)1 << 20), 0); if (k <= 0) return false; p += k; n -= (size_t)k; }
        return true;
    }
};

// Loopback, private und link-lokale Adressen: dort darf auch bei aktiver Verschluesselung Klartext laufen
// (die App-Vorschau spricht 127.0.0.1, der LAN-Link die private IPv4 - beides verlaesst das eigene Netz nicht).
inline bool istLokaleAdresse(const std::string& ip) {
    if (ip == "::1") return true;
    in_addr a4{};
    if (inet_pton(AF_INET, ip.c_str(), &a4) == 1) {
        uint32_t v = ntohl(a4.s_addr);
        return (v >> 24) == 127 || (v >> 24) == 10 || (v >> 20) == 0xAC1 || (v >> 16) == 0xC0A8 || (v >> 16) == 0xA9FE;
    }
    in6_addr a6{};
    if (inet_pton(AF_INET6, ip.c_str(), &a6) == 1)
        return (a6.s6_addr[0] & 0xfe) == 0xfc || (a6.s6_addr[0] == 0xfe && (a6.s6_addr[1] & 0xc0) == 0x80);
    return false;
}

// ---- SSE-Hub: langlebige Zuschauer-Verbindungen + Broadcast + Heartbeat ----
class SseHub {
public:
    static const size_t MAX_SSE = 64;          // mehr Zuschauer gleichzeitig ist im Privatbetrieb nicht vorgesehen
    // false = nicht uebernommen (Hub gestoppt oder voll) -> der Aufrufer gibt die Verbindung frei.
    bool add(const std::shared_ptr<Conn>& c) {
        // Sende-Timeout PFLICHT: send() blockiert sonst unbegrenzt, sobald das TCP-Fenster
        // eines haengengebliebenen Zuschauers voll ist (Netzabriss ohne RST). sendAll haelt
        // dabei mx_ - EIN toter Zuschauer haette damit Heartbeat und Broadcast fuer ALLE
        // eingefroren. Mit Timeout liefert send SOCKET_ERROR und der Client fliegt raus.
        DWORD to = 5000; setsockopt(c->s, SOL_SOCKET, SO_SNDTIMEO, (const char*)&to, sizeof(to));
        std::lock_guard<std::mutex> lk(mx_);
        // Nach stop() keine Verbindungen mehr annehmen: ein noch laufender Verbindungs-Thread haette
        // sie sonst in einen Hub gelegt, den niemand mehr leert (Socket-Leck).
        if (!run_ || clients_.size() >= MAX_SSE) return false;
        clients_.insert(c);
        return true;
    }
    void broadcast(const std::string& line) { sendAll(line); }
    void start() {
        if (hb_.joinable()) return;
        { std::lock_guard<std::mutex> lk(mx_); run_ = true; }
        hb_ = std::thread([this]() { while (run_) { for (int i = 0; i < 80 && run_; ++i) Sleep(100); if (run_) sendAll(": hb\n\n"); } });
    }
    void stop() {
        { std::lock_guard<std::mutex> lk(mx_); run_ = false; }
        if (hb_.joinable()) hb_.join();
        std::lock_guard<std::mutex> lk(mx_);
        clients_.clear();   // Conn-Destruktor schliesst die Sockets
    }
private:
    void sendAll(const std::string& line) {
        std::lock_guard<std::mutex> lk(mx_);
        for (auto it = clients_.begin(); it != clients_.end();) {
            if (!(*it)->sendAll(line)) it = clients_.erase(it);
            else ++it;
        }
    }
    std::set<std::shared_ptr<Conn>> clients_; std::mutex mx_; std::thread hb_; std::atomic<bool> run_{ false };
};

// Header-Wert (UTF-16 von WinHTTP) nach UTF-8 - vorher per Element-Kopie (wchar_t -> char,
// Compiler-Warnung C4244 und bei Nicht-ASCII verstuemmelt).
inline std::string wideToUtf8(const std::wstring& w) {
    if (w.empty()) return std::string();
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n > 0 ? n : 0, '\0');
    if (n > 0) WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), &s[0], n, nullptr, nullptr);
    return s;
}

// ---- WHEP-Proxy-Transport: beliebige Methode + Body an 127.0.0.1:<port>, liefert
// Status/Body/wichtige Antwort-Header (Location/Content-Type/ETag) zurueck. ----
struct ProxyResult { int status = 0; std::string body; std::map<std::string, std::string> headers; };
inline ProxyResult proxyLocal(int port, const std::string& method, const std::string& pathQuery,
                              const std::string& contentType, const std::string& userAgent, const std::string& body,
                              int timeoutMs = 10000, const std::string& kopf = "") {   // kopf: eine weitere Kopfzeile ohne Zeilenende
    ProxyResult r;
    HINTERNET ses = WinHttpOpen(L"K-Toolz/1.0", WINHTTP_ACCESS_TYPE_NO_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!ses) return r;
    // Kurze Timeouts statt der WinHTTP-Defaults (bis 60s): haengt mediamtx, soll der
    // Zuschauer-Thread nicht eine Minute festhaengen - localhost antwortet sonst sofort.
    WinHttpSetTimeouts(ses, 3000, 3000, timeoutMs, timeoutMs);
    HINTERNET con = WinHttpConnect(ses, L"127.0.0.1", (INTERNET_PORT)port, 0);
    std::wstring wpath(pathQuery.begin(), pathQuery.end());
    std::wstring wmethod(method.begin(), method.end());
    HINTERNET req = con ? WinHttpOpenRequest(con, wmethod.c_str(), wpath.c_str(), nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, 0) : nullptr;
    if (req) {
        std::wstring hdrs;
        if (!contentType.empty()) hdrs += L"Content-Type: " + std::wstring(contentType.begin(), contentType.end()) + L"\r\n";
        if (!userAgent.empty()) hdrs += L"User-Agent: " + std::wstring(userAgent.begin(), userAgent.end()) + L"\r\n";
        if (!kopf.empty()) hdrs += std::wstring(kopf.begin(), kopf.end()) + L"\r\n";
        if (WinHttpSendRequest(req, hdrs.empty() ? WINHTTP_NO_ADDITIONAL_HEADERS : hdrs.c_str(), hdrs.empty() ? 0 : (DWORD)-1,
                (LPVOID)(body.empty() ? nullptr : body.data()), (DWORD)body.size(), (DWORD)body.size(), 0) &&
            WinHttpReceiveResponse(req, nullptr)) {
            DWORD st = 0, sz = sizeof(st);
            WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &st, &sz, WINHTTP_NO_HEADER_INDEX);
            r.status = (int)st;
            auto qh = [&](const wchar_t* name, const char* out) {
                wchar_t buf[2048] = {}; DWORD bsz = sizeof(buf);
                if (WinHttpQueryHeaders(req, WINHTTP_QUERY_CUSTOM, name, buf, &bsz, WINHTTP_NO_HEADER_INDEX))
                    r.headers[out] = wideToUtf8(buf);
            };
            qh(L"Location", "Location"); qh(L"Content-Type", "Content-Type"); qh(L"ETag", "ETag"); qh(L"Link", "Link");
            qh(L"Retry-After", "Retry-After");   // Relay: 503 bei voller Session-Grenze -> an den Player durchreichen
            for (;;) { DWORD avail = 0; if (!WinHttpQueryDataAvailable(req, &avail) || !avail) break;
                size_t off = r.body.size(); r.body.resize(off + avail); DWORD got = 0;
                if (!WinHttpReadData(req, &r.body[off], avail, &got)) { r.body.resize(off); break; }
                r.body.resize(off + got); if (!got) break; }
        }
    }
    if (req) WinHttpCloseHandle(req); if (con) WinHttpCloseHandle(con); if (ses) WinHttpCloseHandle(ses);
    return r;
}

// ---- Der Server selbst ----
class HttpServer {
public:
    static const int MAX_CONN = 48;            // gleichzeitige Verbindungs-Threads (ohne SSE)
    static const DWORD REQ_DEADLINE_MS = 20000; // Gesamtfrist fuer Header + Body eines Requests
    SseHub sse;
    // nurLoopback: nur 127.0.0.1 (Selbsttest - kein Lauschen nach aussen, keine Firewall-Abfrage)
    bool start(int port, Handler handler, bool nurLoopback = false) {
        handler_ = handler;
        WSADATA wsa; WSAStartup(MAKEWORD(2, 2), &wsa);
        lsock_ = socket(AF_INET6, SOCK_STREAM, IPPROTO_TCP);   // Dual-Stack (IPv6 + IPv4 wie Node)
        if (lsock_ == INVALID_SOCKET) return false;
        DWORD off = 0; setsockopt(lsock_, IPPROTO_IPV6, IPV6_V6ONLY, (const char*)&off, sizeof(off));
        sockaddr_in6 a{}; a.sin6_family = AF_INET6; a.sin6_addr = in6addr_any; a.sin6_port = htons((u_short)port);
        if (nurLoopback) inet_pton(AF_INET6, "::ffff:127.0.0.1", &a.sin6_addr);
        if (bind(lsock_, (sockaddr*)&a, sizeof(a)) == SOCKET_ERROR || listen(lsock_, 32) == SOCKET_ERROR) { closesocket(lsock_); lsock_ = INVALID_SOCKET; return false; }
        run_ = true;
        sse.start();
        accept_ = std::thread([this]() {
            while (run_) {
                sockaddr_in6 ca{}; int cl = sizeof(ca);
                SOCKET c = accept(lsock_, (sockaddr*)&ca, &cl);
                if (c == INVALID_SOCKET) {
                    if (!run_) break;
                    Sleep(50);   // dauerhafter Fehler (z.B. WSAENOBUFS) drehte sonst ohne Pause eine CPU-Last-Schleife
                    continue;
                }
                if (active_.load() >= MAX_CONN) { closesocket(c); continue; }   // Obergrenze: neue Verbindung sofort abweisen
                char ipb[64] = {}; InetNtopA(AF_INET6, &ca.sin6_addr, ipb, sizeof(ipb));
                std::string ip = ipb;
                if (ip.rfind("::ffff:", 0) == 0) ip = ip.substr(7);   // IPv4-mapped normalisieren
                ++active_;
                std::thread([this, c, ip]() { serve(c, ip); --active_; }).detach();
            }
        });
        return true;
    }
    void stop() {
        run_ = false;
        if (lsock_ != INVALID_SOCKET) { closesocket(lsock_); lsock_ = INVALID_SOCKET; }
        if (accept_.joinable()) accept_.join();
        sse.stop();
    }
    // Zertifikate je Adressfamilie setzen (nullptr = diese Familie unverschluesselt). Laufende
    // Verbindungen behalten ihre Anmeldeinformation, neue nehmen ab sofort die neue.
    void setTls(std::shared_ptr<lutls::TlsCred> v4, std::shared_ptr<lutls::TlsCred> v6) {
        std::lock_guard<std::mutex> lk(tlsMx_); tls4_ = std::move(v4); tls6_ = std::move(v6);
    }
    void testAlleExtern(bool b) { testExtern_ = b; }   // nur Selbsttest: jede Quelle gilt als "von aussen"
private:
    void serve(SOCKET c, std::string ip) {
        const ULONGLONG t0 = GetTickCount64();
        auto conn = std::make_shared<Conn>(c);   // schliesst den Socket beim Verlassen (ausser der SseHub uebernimmt)
        DWORD to = 10000; setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, (const char*)&to, sizeof(to));
        DWORD sto = 15000; setsockopt(c, SOL_SOCKET, SO_SNDTIMEO, (const char*)&sto, sizeof(sto));   // sonst haengt der Thread an einem Client, der nie liest (player.html ~100KB)
        auto overdue = [&]() { return GetTickCount64() - t0 > REQ_DEADLINE_MS; };
        // Zertifikat der Adressfamilie, ueber die der Zuschauer kam (lokale Adresse der Verbindung)
        std::shared_ptr<lutls::TlsCred> cred;
        {
            sockaddr_in6 la{}; int ll = sizeof(la);
            bool v4 = getsockname(c, (sockaddr*)&la, &ll) == 0 && la.sin6_family == AF_INET6 && IN6_IS_ADDR_V4MAPPED(&la.sin6_addr);
            std::lock_guard<std::mutex> lk(tlsMx_); cred = v4 ? tls4_ : tls6_;
        }
        std::string buf; char tmp[8192];
        {   // erstes Paket: TLS-Handshake (0x16) oder Klartext-HTTP
            int n = recv(c, tmp, sizeof(tmp), 0);
            if (n <= 0) return;
            if ((unsigned char)tmp[0] == 0x16) {
                if (!cred) return;   // TLS, aber fuer diese Familie kein Zertifikat
                conn->cred = cred;
                conn->tls.reset(new lutls::TlsConn(c));
                conn->tls->frist(t0 + REQ_DEADLINE_MS);   // Gesamtfrist auch fuer Handshake und Teil-Records
                if (!conn->tls->handshake(*cred, std::string(tmp, n))) { conn->tls.reset(); return; }
            } else buf.append(tmp, n);
        }
        const bool klartextUmleiten = !conn->tls && cred && (testExtern_ || !istLokaleAdresse(ip));
        size_t hdrEnd;
        for (;;) {   // bis Header-Ende lesen
            hdrEnd = buf.find("\r\n\r\n");
            if (hdrEnd != std::string::npos) break;
            int n = conn->recvSome(tmp, sizeof(tmp));
            if (n <= 0 || buf.size() > 64 * 1024 || overdue()) return;
            buf.append(tmp, n);
        }
        Request rq; rq.clientIp = ip; rq.tls = (bool)conn->tls;
        {   // Request-Zeile + Header parsen
            size_t lineEnd = buf.find("\r\n");
            std::string line = buf.substr(0, lineEnd);
            size_t s1 = line.find(' '), s2 = line.rfind(' ');
            if (s1 == std::string::npos || s2 <= s1) return;
            rq.method = line.substr(0, s1);
            std::string url = line.substr(s1 + 1, s2 - s1 - 1);
            size_t q = url.find('?');
            rq.path = q == std::string::npos ? url : url.substr(0, q);
            rq.query = q == std::string::npos ? "" : url.substr(q + 1);
            size_t p = lineEnd + 2;
            while (p < hdrEnd) {
                size_t e = buf.find("\r\n", p); if (e == std::string::npos || e > hdrEnd) break;
                std::string h = buf.substr(p, e - p); p = e + 2;
                size_t col = h.find(':'); if (col == std::string::npos) continue;
                std::string k = h.substr(0, col); for (auto& ch : k) ch = (char)tolower((unsigned char)ch);
                size_t vs = h.find_first_not_of(' ', col + 1);
                rq.headers[k] = vs == std::string::npos ? "" : h.substr(vs);
            }
        }
        // Verschluesselung aktiv, Anfrage kam im Klartext von aussen: auf https umleiten statt zu bedienen
        // (sonst liefe ein alter http-Link unverschluesselt weiter). Host nur aus Adresszeichen uebernehmen.
        if (klartextUmleiten) {
            auto hi = rq.headers.find("host");
            std::string host = hi == rq.headers.end() ? "" : hi->second;
            bool hostOk = !host.empty() && host.size() <= 64;
            for (char ch : host) if (!(isxdigit((unsigned char)ch) || ch == ':' || ch == '.' || ch == '[' || ch == ']')) hostOk = false;
            if (!hostOk) return;
            std::string ziel = "https://" + host + rq.path + (rq.query.empty() ? "" : "?" + rq.query);
            bool zielOk = true; for (char ch : ziel) if ((unsigned char)ch < 0x21 || (unsigned char)ch > 0x7e) zielOk = false;
            if (!zielOk) return;
            conn->sendAll("HTTP/1.1 301 X\r\nLocation: " + ziel + "\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
            return;
        }
        // Body (Content-Length, Limit 300 KB wie das Original)
        size_t clen = 0; auto it = rq.headers.find("content-length");
        if (it != rq.headers.end()) clen = (size_t)atoll(it->second.c_str());
        if (clen > 300000) return;
        rq.body = buf.substr(hdrEnd + 4);
        while (rq.body.size() < clen) {
            int n = conn->recvSome(tmp, sizeof(tmp));
            if (n <= 0 || overdue()) return;
            rq.body.append(tmp, n);
        }
        if (rq.body.size() > clen) rq.body.resize(clen);
        if (conn->tls) conn->tls->frist(0);   // Anfrage vollstaendig: Antwort und Dauerverbindung ohne Frist
        // OPTIONS (CORS-Preflight) ohne Allow-Header beantworten: ein fremder Ursprung bekommt
        // damit keine Erlaubnis, same-origin braucht keinen Preflight.
        Response rs;
        if (rq.method == "OPTIONS") rs.status = 204;
        else { try { rs = handler_(rq); } catch (...) { rs.status = 500; rs.body = "error"; } }
        std::string out = "HTTP/1.1 " + std::to_string(rs.status) + " X\r\n";
        if (rs.takeoverSse) {
            out += "Content-Type: text/event-stream\r\nCache-Control: no-store\r\nConnection: keep-alive\r\n\r\n:ok\n\n";
            if (conn->sendAll(out)) sse.add(conn);         // Hub uebernimmt (Heartbeat/Broadcast/Close) - sonst schliesst conn beim Verlassen
            return;
        }
        for (auto& [k, v] : rs.headers) out += k + ": " + v + "\r\n";
        out += "Content-Length: " + std::to_string(rs.body.size()) + "\r\nConnection: close\r\n\r\n";
        out += rs.body;
        conn->sendAll(out);
    }
    Handler handler_; SOCKET lsock_ = INVALID_SOCKET; std::thread accept_; std::atomic<bool> run_{ false };
    std::mutex tlsMx_; std::shared_ptr<lutls::TlsCred> tls4_, tls6_;
    std::atomic<bool> testExtern_{ false };
    std::atomic<int> active_{ 0 };
};

} // namespace lusrv
