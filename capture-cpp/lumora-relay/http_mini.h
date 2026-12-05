// Minimaler blockierender HTTP/1.1-Server (WinSock, nur 127.0.0.1) fuer WHEP- und
// Control-Endpunkte. Ein Accept-Thread + ein Thread pro Verbindung (Verbindungen sind
// kurzlebig: WHEP-POST/DELETE, API-Polls). Kein TLS - alles hinter der Shell (8787).
//
// Zugriffsschutz (Pruefbericht StreamToFriend, "Jede Webseite im Browser des Streamers kann
// den Stream abgreifen und das Relay steuern"): Loopback allein schuetzt NICHT, denn jede
// Webseite im Browser des Streamers kann per fetch() an 127.0.0.1 senden. Deshalb:
//   - Host-Header nur 127.0.0.1 / localhost / [::1] (Port, falls angegeben, = eigener Port)
//     -> DNS-Rebinding-Seiten (Host: boese.example:8889) werden abgewiesen.
//   - Origin-Header: fehlt er, ist der Aufrufer kein Browser-Skript (Shell per WinHTTP,
//     Shell-Proxy 8787 -> 8889 reicht keinen Origin weiter) -> erlaubt. Ist er gesetzt, nur
//     http://127.0.0.1[:port] bzw. http://localhost[:port] (Selbsttest-Sonde
//     selftest/whep-probe.html laeuft unter http://127.0.0.1:<port>). Jeder andere Ursprung
//     -> 403. Browser setzen Origin bei jedem Cross-Origin-fetch und bei JEDEM POST/DELETE
//     (Fetch-Standard, "append a request Origin header"); Seitenskripte koennen ihn nicht
//     faelschen.
//   - CORS-Antwortkopf nur fuer erlaubte Urspruenge (gespiegelt + Vary: Origin), nie "*".
// Ressourcengrenzen (Pruefbericht "HTTP-Server: ein Thread je Verbindung ohne Obergrenze,
// Slowloris"): hoechstens kMaxConns gleichzeitige Verbindungen je Server, Gesamtfrist fuer
// das Einlesen einer Anfrage (nicht nur je recv), accept-Fehler mit kurzer Pause.
#pragma once
#include <winsock2.h>
#include <ws2tcpip.h>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <string>
#include <thread>
#include <vector>

struct HttpReq {
    std::string method, path, query, body;
    std::map<std::string, std::string> headers;   // Namen lowercase
};
struct HttpResp {
    int status = 200;
    std::string contentType = "application/json";
    std::map<std::string, std::string> headers;
    std::string body;
};

// Medientyp des Requests pruefen: Gross-/Kleinschreibung egal, Parameter (";charset=utf-8")
// und Leerraum werden ignoriert (RFC 9110 §8.3.1: type/subtype sind case-insensitiv).
inline bool httpMediaTypeIs(const HttpReq& req, const char* want) {
    auto it = req.headers.find("content-type");
    if (it == req.headers.end()) return false;
    std::string v = it->second;
    size_t semi = v.find(';'); if (semi != std::string::npos) v.resize(semi);
    size_t a = v.find_first_not_of(" \t"), b = v.find_last_not_of(" \t");
    if (a == std::string::npos) return false;
    v = v.substr(a, b - a + 1);
    for (auto& ch : v) ch = (char)tolower((unsigned char)ch);
    return v == want;
}
inline bool httpHasOrigin(const HttpReq& req) { return req.headers.count("origin") != 0; }

class HttpMini {
public:
    using Handler = std::function<void(const HttpReq&, HttpResp&)>;
    static constexpr int kMaxConns = 32;            // gleichzeitige Verbindungen (= Threads) je Server
    static constexpr int kReadDeadlineMs = 5000;    // Gesamtfrist Kopf+Body (Slowloris)
    static constexpr int kSendTimeoutMs = 5000;
    static constexpr size_t kMaxHeader = 64 * 1024;
    static constexpr size_t kMaxBody = 1u << 20;    // SDP-Offer ~5-15 KB, ICE-Konfig < 2 KB

    // localOnly: an 127.0.0.1 binden (Standard - Shell proxied von aussen)
    bool start(uint16_t port, Handler handler, bool localOnly = true) {
        handler_ = std::move(handler);
        port_ = port;
        WSADATA wsa; WSAStartup(MAKEWORD(2, 2), &wsa);
        sock_ = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (sock_ == INVALID_SOCKET) return false;
        // SO_EXCLUSIVEADDRUSE statt SO_REUSEADDR: unter Windows erlaubt SO_REUSEADDR einem
        // anderen Prozess, sich auf denselben Port zu binden und Verbindungen abzugreifen;
        // SO_EXCLUSIVEADDRUSE verhindert genau das (Microsoft-Doku "Using SO_REUSEADDR and
        // SO_EXCLUSIVEADDRUSE"). Ein belegter Port laesst start() wie bisher scheitern.
        BOOL yes = TRUE; setsockopt(sock_, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, (const char*)&yes, sizeof(yes));
        sockaddr_in a{}; a.sin_family = AF_INET; a.sin_port = htons(port);
        a.sin_addr.s_addr = localOnly ? htonl(INADDR_LOOPBACK) : INADDR_ANY;
        if (bind(sock_, (sockaddr*)&a, sizeof(a)) != 0) { closesocket(sock_); sock_ = INVALID_SOCKET; return false; }
        if (listen(sock_, 16) != 0) { closesocket(sock_); sock_ = INVALID_SOCKET; return false; }
        run_ = true;
        acceptThread_ = std::thread([this] { acceptLoop(); });
        return true;
    }
    void stop() {
        run_ = false;
        if (sock_ != INVALID_SOCKET) { closesocket(sock_); sock_ = INVALID_SOCKET; }
        if (acceptThread_.joinable()) acceptThread_.join();
        // Laufende Verbindungs-Threads greifen auf this zu: begrenzt auf sie warten
        for (int i = 0; i < 200 && active_.load() > 0; ++i) Sleep(25);
    }
    ~HttpMini() { stop(); }

    // Ursprung einer Browser-Anfrage erlaubt? Nur http://127.0.0.1[:port] und
    // http://localhost[:port] (Selbsttest-Sonde). Alles andere - auch "null" - nein.
    static bool originAllowed(const std::string& o) {
        auto withPort = [&](const char* base) {
            size_t n = strlen(base);
            if (o.compare(0, n, base) != 0) return false;
            if (o.size() == n) return true;
            if (o[n] != ':' || o.size() == n + 1 || o.size() > n + 6) return false;
            for (size_t i = n + 1; i < o.size(); ++i) if (o[i] < '0' || o[i] > '9') return false;
            return true;
        };
        return withPort("http://127.0.0.1") || withPort("http://localhost");
    }

private:
    // Host-Header gegen DNS-Rebinding: nur Loopback-Namen, Port (falls da) = eigener Port.
    // Die Shell ruft per WinHTTP "http://127.0.0.1:<port>/..." bzw. WinHttpConnect(L"127.0.0.1")
    // auf -> Host: 127.0.0.1:<port>. Der Shell-Proxy reicht den Host des Zuschauers NICHT durch.
    bool hostAllowed(const HttpReq& req) const {
        auto it = req.headers.find("host");
        if (it == req.headers.end()) return false;   // HTTP/1.1 verlangt Host (RFC 9112 §3.2)
        std::string h = it->second;
        while (!h.empty() && (h.back() == ' ' || h.back() == '\t')) h.pop_back();
        for (auto& ch : h) ch = (char)tolower((unsigned char)ch);
        std::string name, port;
        if (!h.empty() && h[0] == '[') {
            size_t e = h.find(']');
            if (e == std::string::npos) return false;
            name = h.substr(0, e + 1);
            if (e + 1 < h.size()) { if (h[e + 1] != ':') return false; port = h.substr(e + 2); }
        } else {
            size_t c = h.find(':');
            name = h.substr(0, c);
            if (c != std::string::npos) port = h.substr(c + 1);
        }
        if (name != "127.0.0.1" && name != "localhost" && name != "[::1]") return false;
        if (!port.empty() || h.find(':', name.size()) != std::string::npos) {
            if (port.empty() || port.size() > 5) return false;
            for (char ch : port) if (ch < '0' || ch > '9') return false;
            if (atoi(port.c_str()) != port_) return false;
        }
        return true;
    }

    void acceptLoop() {
        while (run_) {
            SOCKET c = accept(sock_, nullptr, nullptr);
            if (c == INVALID_SOCKET) {
                if (!run_) break;
                Sleep(50);   // dauerhafter accept-Fehler (z. B. WSAENOBUFS) darf nicht 100 % CPU drehen
                continue;
            }
            if (active_.load() >= kMaxConns) { closesocket(c); continue; }   // Obergrenze: sofort trennen
            ++active_;
            std::thread([this, c] { handleConn(c); --active_; }).detach();
        }
    }

    // recv mit Gesamtfrist: das Zeitlimit je Aufruf ist die verbleibende Restzeit.
    static int recvUntil(SOCKET c, char* buf, int len, std::chrono::steady_clock::time_point deadline) {
        auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()).count();
        if (left <= 0) return -1;
        DWORD to = (DWORD)left; setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, (const char*)&to, sizeof(to));
        return recv(c, buf, len, 0);
    }

    void sendSimple(SOCKET c, int status, const char* text) {
        std::string out = "HTTP/1.1 " + std::to_string(status) + " " + text +
                          "\r\nContent-Type: text/plain\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
        send(c, out.data(), (int)out.size(), 0);
        shutdown(c, SD_SEND); closesocket(c);
    }

    void handleConn(SOCKET c) {
        DWORD sto = kSendTimeoutMs;
        setsockopt(c, SOL_SOCKET, SO_SNDTIMEO, (const char*)&sto, sizeof(sto));   // send() darf nie unbegrenzt haengen
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(kReadDeadlineMs);
        std::string buf;
        // Header lesen
        for (;;) {
            char tmp[4096];
            int n = recvUntil(c, tmp, sizeof(tmp), deadline);
            if (n <= 0) { closesocket(c); return; }
            buf.append(tmp, n);
            if (buf.find("\r\n\r\n") != std::string::npos) break;
            if (buf.size() > kMaxHeader) { sendSimple(c, 431, "Request Header Fields Too Large"); return; }
        }
        size_t hdrEnd = buf.find("\r\n\r\n");
        if (hdrEnd > kMaxHeader) { sendSimple(c, 431, "Request Header Fields Too Large"); return; }
        HttpReq req;
        {   // Request-Line + Header parsen
            size_t lineEnd = buf.find("\r\n");
            std::string line = buf.substr(0, lineEnd);
            size_t sp1 = line.find(' '), sp2 = sp1 == std::string::npos ? sp1 : line.find(' ', sp1 + 1);
            if (sp1 == std::string::npos || sp2 == std::string::npos) { sendSimple(c, 400, "Bad Request"); return; }
            req.method = line.substr(0, sp1);
            std::string target = line.substr(sp1 + 1, sp2 - sp1 - 1);
            size_t q = target.find('?');
            req.path = q == std::string::npos ? target : target.substr(0, q);
            req.query = q == std::string::npos ? "" : target.substr(q + 1);
            size_t pos = lineEnd + 2;
            while (pos < hdrEnd) {
                size_t e = buf.find("\r\n", pos);
                std::string h = buf.substr(pos, e - pos);
                size_t col = h.find(':');
                if (col != std::string::npos) {
                    std::string k = h.substr(0, col);
                    for (auto& ch : k) ch = (char)tolower((unsigned char)ch);
                    size_t v = col + 1; while (v < h.size() && (h[v] == ' ' || h[v] == '\t')) ++v;
                    if ((k == "content-length" || k == "host") && req.headers.count(k)) { sendSimple(c, 400, "Bad Request"); return; }   // doppelt = mehrdeutig
                    req.headers[k] = h.substr(v);
                }
                pos = e + 2;
            }
        }
        if (!hostAllowed(req)) { sendSimple(c, 403, "Forbidden"); return; }
        std::string origin;
        if (auto o = req.headers.find("origin"); o != req.headers.end()) {
            origin = o->second;
            if (!originAllowed(origin)) { sendSimple(c, 403, "Forbidden"); return; }
        }
        if (req.headers.count("transfer-encoding")) { sendSimple(c, 501, "Not Implemented"); return; }   // kein chunked - nie gebraucht

        size_t clen = 0;
        if (auto it = req.headers.find("content-length"); it != req.headers.end()) {
            const std::string& v = it->second;
            if (v.empty() || v.size() > 9) { sendSimple(c, v.empty() ? 400 : 413, v.empty() ? "Bad Request" : "Payload Too Large"); return; }
            for (char ch : v) if (ch < '0' || ch > '9') { sendSimple(c, 400, "Bad Request"); return; }
            clen = (size_t)atoll(v.c_str());
        }
        if (clen > kMaxBody) { sendSimple(c, 413, "Payload Too Large"); return; }
        req.body = buf.substr(hdrEnd + 4);
        while (req.body.size() < clen) {
            char tmp[4096];
            int n = recvUntil(c, tmp, sizeof(tmp), deadline);
            if (n <= 0) break;
            req.body.append(tmp, n);
        }
        if (req.body.size() < clen) { sendSimple(c, 400, "Bad Request"); return; }   // Body kuerzer als angekuendigt
        if (req.body.size() > clen) req.body.resize(clen);                           // kein Pipelining

        HttpResp resp;
        if (req.method == "OPTIONS") {
            // CORS-Preflight generisch (nur erlaubte Urspruenge kommen bis hier)
            resp.status = 204; resp.contentType = "text/plain";
        } else {
            try { handler_(req, resp); } catch (...) { resp = HttpResp{}; resp.status = 500; resp.body = "{}"; }
        }

        const char* st = resp.status == 200 ? "OK" : resp.status == 201 ? "Created" :
                         resp.status == 204 ? "No Content" : resp.status == 404 ? "Not Found" :
                         resp.status == 400 ? "Bad Request" : resp.status == 403 ? "Forbidden" :
                         resp.status == 405 ? "Method Not Allowed" : resp.status == 415 ? "Unsupported Media Type" :
                         resp.status == 503 ? "Service Unavailable" : "Error";
        std::string out = "HTTP/1.1 " + std::to_string(resp.status) + " " + st + "\r\n";
        if (!origin.empty()) {
            // Nur fuer den geprueften Loopback-Ursprung (Selbsttest), gespiegelt statt "*"
            out += "Access-Control-Allow-Origin: " + origin + "\r\n";
            out += "Vary: Origin\r\n";
            out += "Access-Control-Allow-Methods: GET, POST, PATCH, DELETE, OPTIONS\r\n";
            out += "Access-Control-Allow-Headers: Content-Type, If-Match\r\n";
            out += "Access-Control-Expose-Headers: Location, Link\r\n";
            out += "Access-Control-Max-Age: 600\r\n";
        }
        out += "Content-Type: " + resp.contentType + "\r\n";
        out += "Content-Length: " + std::to_string(resp.body.size()) + "\r\n";
        out += "Connection: close\r\n";
        for (auto& [k, v] : resp.headers) out += k + ": " + v + "\r\n";
        out += "\r\n" + resp.body;
        send(c, out.data(), (int)out.size(), 0);
        shutdown(c, SD_SEND); closesocket(c);
    }
    SOCKET sock_ = INVALID_SOCKET;
    std::thread acceptThread_;
    std::atomic<bool> run_{ false };
    std::atomic<int> active_{ 0 };
    int port_ = 0;
    Handler handler_;
};
