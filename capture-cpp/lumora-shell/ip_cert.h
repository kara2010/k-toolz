// StreamToFriend – Zertifikate fuer die verschluesselte Verbindung (HTTPS auf Port 8787):
// Let's Encrypt, IP-Zertifikat (Profil "shortlived", ~6 Tage), Pruefung http-01 ueber Port 80.
// Uebernommen aus der eigenen Referenzumsetzung (src/cert.h, httpc.h und der
// ChallengeServer aus server.h) - Ablauf unveraendert, angepasst wurden Namen, Ablageort und
// der Rueckfall: ohne Let's-Encrypt-Zertifikat laeuft der Stream UNVERSCHLUESSELT (kein
// selbstsigniertes Zertifikat; Entscheidung des Nutzers vom 15.12.2026).
//
// Ablage: <Datenordner>\Zertifikate\
//   LE_<IP>_<Ablauf>.ktcert  – Zertifikat + Kette + privater Schluessel als JSON, per DPAPI an das
//                              Windows-Benutzerkonto gebunden verschluesselt
//   acme-konto.ktkey         – Let's-Encrypt-Kontoschluessel (ebenfalls DPAPI)
// SChannel braucht den Schluessel im Windows-Schluesselspeicher. Er wird nur fuer die Dauer eines
// Streams unter "K-Toolz-TLS-…" geladen und mit release() wieder entfernt; Reste nach einem Absturz
// raeumt cleanupKeystore() beim naechsten Start weg.
#pragma once
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <winhttp.h>
#include <wincrypt.h>
#include <ncrypt.h>
#include <bcrypt.h>
#include <string>
#include <vector>
#include <map>
#include <thread>
#include <atomic>
#include <functional>
#include <ctime>
#include "json.hpp"
#pragma comment(lib, "ncrypt.lib")
#pragma comment(lib, "crypt32.lib")
#pragma comment(lib, "bcrypt.lib")
#pragma comment(lib, "winhttp.lib")

namespace lucert {
using json = nlohmann::json;

// ---------- Rahmen: Ablageort und Protokoll setzt die App (init) ----------
inline std::wstring& baseDir() { static std::wstring d; return d; }
inline std::function<void(const std::string&)>& logFn() { static std::function<void(const std::string&)> f; return f; }
inline void logw_(const std::string& s) { if (logFn()) logFn()(s); }
inline void init(const std::wstring& dataDir, std::function<void(const std::string&)> log) { baseDir() = dataDir; logFn() = std::move(log); }

// ---------- Hilfen (wie in der Referenzumsetzung) ----------
inline std::wstring widen(const std::string& s) {
    if (s.empty()) return std::wstring();
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    std::wstring w(n > 0 ? n : 0, L'\0'); if (n > 0) MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), &w[0], n); return w;
}
inline std::string narrow(const std::wstring& w) {
    if (w.empty()) return std::string();
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n > 0 ? n : 0, '\0'); if (n > 0) WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), &s[0], n, nullptr, nullptr); return s;
}
inline std::string lower(std::string s) { for (auto& ch : s) ch = (char)tolower((unsigned char)ch); return s; }
inline std::string trim(const std::string& s) {
    size_t a = s.find_first_not_of(" \t\r\n"), b = s.find_last_not_of(" \t\r\n");
    return a == std::string::npos ? "" : s.substr(a, b - a + 1);
}
inline int64_t unixNow() { return (int64_t)time(nullptr); }
inline std::string readFile(const std::wstring& p) {
    HANDLE f = CreateFileW(p.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return std::string();
    std::string s; LARGE_INTEGER sz{};
    if (GetFileSizeEx(f, &sz) && sz.QuadPart > 0 && sz.QuadPart < (16LL << 20)) {
        s.resize((size_t)sz.QuadPart); DWORD got = 0;
        if (!ReadFile(f, &s[0], (DWORD)s.size(), &got, nullptr)) got = 0;
        s.resize(got);
    }
    CloseHandle(f); return s;
}
inline bool writeFile(const std::wstring& p, const std::string& d) {
    HANDLE f = CreateFileW(p.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    DWORD w = 0; BOOL ok = WriteFile(f, d.data(), (DWORD)d.size(), &w, nullptr);
    CloseHandle(f); return ok && w == d.size();
}
inline std::string b64(const unsigned char* d, size_t n, bool url) {
    static const char* t = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string o;
    for (size_t i = 0; i < n; i += 3) {
        uint32_t v = (uint32_t)d[i] << 16 | (i + 1 < n ? (uint32_t)d[i + 1] << 8 : 0) | (i + 2 < n ? d[i + 2] : 0);
        o += t[(v >> 18) & 63]; o += t[(v >> 12) & 63];
        o += i + 1 < n ? t[(v >> 6) & 63] : '=';
        o += i + 2 < n ? t[v & 63] : '=';
    }
    if (url) { for (auto& ch : o) { if (ch == '+') ch = '-'; else if (ch == '/') ch = '_'; } while (!o.empty() && o.back() == '=') o.pop_back(); }
    return o;
}
inline std::string b64(const std::string& s, bool url) { return b64((const unsigned char*)s.data(), s.size(), url); }
inline std::string b64(const std::vector<unsigned char>& v, bool url) { return b64(v.data(), v.size(), url); }
inline std::vector<unsigned char> unb64(std::string s) {
    for (auto& ch : s) { if (ch == '-') ch = '+'; else if (ch == '_') ch = '/'; }
    std::vector<unsigned char> o; uint32_t v = 0; int bits = 0;
    for (char ch : s) {
        int x;
        if (ch >= 'A' && ch <= 'Z') x = ch - 'A'; else if (ch >= 'a' && ch <= 'z') x = ch - 'a' + 26;
        else if (ch >= '0' && ch <= '9') x = ch - '0' + 52; else if (ch == '+') x = 62; else if (ch == '/') x = 63; else continue;
        v = (v << 6) | (uint32_t)x; bits += 6;
        if (bits >= 8) { bits -= 8; o.push_back((unsigned char)((v >> bits) & 0xFF)); }
    }
    return o;
}
inline std::vector<unsigned char> randomBytes(size_t n) {
    std::vector<unsigned char> v(n);
    BCryptGenRandom(nullptr, v.data(), (ULONG)n, BCRYPT_USE_SYSTEM_PREFERRED_RNG);
    return v;
}
inline std::string randomToken(size_t bytes) { return b64(randomBytes(bytes), true); }
inline std::vector<unsigned char> sha256(const void* data, size_t n) {
    static BCRYPT_ALG_HANDLE alg = [] { BCRYPT_ALG_HANDLE x = nullptr; BCryptOpenAlgorithmProvider(&x, BCRYPT_SHA256_ALGORITHM, nullptr, 0); return x; }();
    std::vector<unsigned char> out(32);
    BCRYPT_HASH_HANDLE hh = nullptr;
    if (alg && BCryptCreateHash(alg, &hh, nullptr, 0, nullptr, 0, 0) == 0) {
        BCryptHashData(hh, (PUCHAR)data, (ULONG)n, 0); BCryptFinishHash(hh, out.data(), 32, 0); BCryptDestroyHash(hh);
    }
    return out;
}
inline std::vector<unsigned char> sha256(const std::string& s) { return sha256(s.data(), s.size()); }
inline std::string hexStr(const std::vector<unsigned char>& v, char sep = 0) {
    static const char* hx = "0123456789ABCDEF"; std::string o;
    for (size_t i = 0; i < v.size(); ++i) { if (sep && i) o += sep; o += hx[v[i] >> 4]; o += hx[v[i] & 15]; }
    return o;
}

// ---------- HTTP(S)-Client (wie in der Referenzumsetzung) ----------
struct HttpResp {
    int status = 0;
    std::string body;
    std::map<std::string, std::string> headers;   // Schlüssel lowercase
    std::string error;
    std::string header(const std::string& k) const { auto it = headers.find(lower(k)); return it == headers.end() ? "" : it->second; }
};

// proxy=false: direkt (LAN/Router, WINHTTP_ACCESS_TYPE_NO_PROXY); true: System-Proxy
inline HttpResp httpRequest(const std::string& method, const std::string& url, const std::string& body = "",
                            const std::vector<std::pair<std::string, std::string>>& hdrs = {}, int timeoutMs = 6000, bool proxy = true) {
    HttpResp r;
    std::wstring wurl = widen(url);
    URL_COMPONENTS uc{}; uc.dwStructSize = sizeof(uc);
    wchar_t host[256] = {}, path[4096] = {};
    uc.lpszHostName = host; uc.dwHostNameLength = 255; uc.lpszUrlPath = path; uc.dwUrlPathLength = 4095;
    wchar_t extra[2048] = {}; uc.lpszExtraInfo = extra; uc.dwExtraInfoLength = 2047;
    if (!WinHttpCrackUrl(wurl.c_str(), 0, 0, &uc)) { r.error = zs("URL ungültig", "invalid URL"); return r; }
    std::wstring fullPath = std::wstring(path) + extra;
    if (fullPath.empty()) fullPath = L"/";
    DWORD access = proxy ? 4 /*WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY*/ : WINHTTP_ACCESS_TYPE_NO_PROXY;
    HINTERNET ses = WinHttpOpen(L"K-Toolz/1.0", access, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!ses && proxy) ses = WinHttpOpen(L"K-Toolz/1.0", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!ses) { r.error = zs("WinHttpOpen fehlgeschlagen", "WinHttpOpen failed"); return r; }
    WinHttpSetTimeouts(ses, timeoutMs, timeoutMs, timeoutMs, timeoutMs);
    HINTERNET con = WinHttpConnect(ses, host, uc.nPort, 0);
    HINTERNET req = con ? WinHttpOpenRequest(con, widen(method).c_str(), fullPath.c_str(), nullptr, WINHTTP_NO_REFERER,
        WINHTTP_DEFAULT_ACCEPT_TYPES, uc.nScheme == INTERNET_SCHEME_HTTPS ? WINHTTP_FLAG_SECURE : 0) : nullptr;
    if (req) {
        std::wstring h;
        for (auto& kv : hdrs) h += widen(kv.first) + L": " + widen(kv.second) + L"\r\n";
        BOOL ok = WinHttpSendRequest(req, h.empty() ? WINHTTP_NO_ADDITIONAL_HEADERS : h.c_str(), h.empty() ? 0 : (DWORD)-1,
            body.empty() ? WINHTTP_NO_REQUEST_DATA : (LPVOID)body.data(), (DWORD)body.size(), (DWORD)body.size(), 0);
        if (ok && WinHttpReceiveResponse(req, nullptr)) {
            DWORD st = 0, sz = sizeof(st);
            WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &st, &sz, WINHTTP_NO_HEADER_INDEX);
            r.status = (int)st;
            DWORD hl = 0;
            WinHttpQueryHeaders(req, WINHTTP_QUERY_RAW_HEADERS_CRLF, WINHTTP_HEADER_NAME_BY_INDEX, nullptr, &hl, WINHTTP_NO_HEADER_INDEX);
            if (hl) {
                std::wstring raw(hl / sizeof(wchar_t), 0);
                if (WinHttpQueryHeaders(req, WINHTTP_QUERY_RAW_HEADERS_CRLF, WINHTTP_HEADER_NAME_BY_INDEX, &raw[0], &hl, WINHTTP_NO_HEADER_INDEX)) {
                    std::string s = narrow(raw); size_t pos = 0;
                    while (pos < s.size()) {
                        size_t e = s.find("\r\n", pos); if (e == std::string::npos) e = s.size();
                        std::string line = s.substr(pos, e - pos); pos = e + 2;
                        size_t c = line.find(':');
                        if (c != std::string::npos) r.headers[lower(trim(line.substr(0, c)))] = trim(line.substr(c + 1));
                    }
                }
            }
            for (;;) {
                DWORD avail = 0; if (!WinHttpQueryDataAvailable(req, &avail) || !avail) break;
                size_t off = r.body.size(); r.body.resize(off + avail); DWORD got = 0;
                if (!WinHttpReadData(req, &r.body[off], avail, &got)) { r.body.resize(off); break; }
                r.body.resize(off + got); if (!got) break;
                if (r.body.size() > (16u << 20)) break;
            }
        } else {
            r.error = zs("Keine Antwort (Fehler ", "No reply (error ") + std::to_string(GetLastError()) + ")";
        }
    } else r.error = zs("Verbindung nicht möglich", "Connection not possible");
    if (req) WinHttpCloseHandle(req);
    if (con) WinHttpCloseHandle(con);
    WinHttpCloseHandle(ses);
    return r;
}

struct Info {
    PCCERT_CONTEXT ctx = nullptr;
    std::string kind;          // "letsencrypt" | "selfsigned"
    std::string ip;
    int64_t notAfter = 0;      // Unixzeit
    std::string fingerprint;   // SHA-256, hex mit ':'
};

inline int64_t fileTimeToUnix(const FILETIME& ft) {
    ULARGE_INTEGER u; u.LowPart = ft.dwLowDateTime; u.HighPart = ft.dwHighDateTime;
    return (int64_t)(u.QuadPart / 10000000ULL) - 11644473600LL;
}
inline std::string fingerprintOf(PCCERT_CONTEXT c) { return hexStr(sha256(c->pbCertEncoded, c->cbCertEncoded), ':'); }

inline std::vector<BYTE> ipBytes(const std::string& ip) {
    in6_addr a6{}; in_addr a4{};
    if (inet_pton(AF_INET6, ip.c_str(), &a6) == 1) return std::vector<BYTE>((BYTE*)&a6, (BYTE*)&a6 + 16);
    if (inet_pton(AF_INET, ip.c_str(), &a4) == 1) return std::vector<BYTE>((BYTE*)&a4, (BYTE*)&a4 + 4);
    return {};
}

inline bool encode(LPCSTR type, const void* info, std::vector<BYTE>& out) {
    DWORD n = 0;
    if (!CryptEncodeObjectEx(X509_ASN_ENCODING, type, info, 0, nullptr, nullptr, &n)) return false;
    out.resize(n);
    if (!CryptEncodeObjectEx(X509_ASN_ENCODING, type, info, 0, nullptr, out.data(), &n)) return false;
    out.resize(n); return true;
}

inline bool sanExtension(const std::string& ip, std::vector<BYTE>& san) {
    std::vector<BYTE> ipb = ipBytes(ip); if (ipb.empty()) return false;
    CERT_ALT_NAME_ENTRY e{}; e.dwAltNameChoice = CERT_ALT_NAME_IP_ADDRESS; e.IPAddress.cbData = (DWORD)ipb.size(); e.IPAddress.pbData = ipb.data();
    CERT_ALT_NAME_INFO ai{ 1, &e };
    return encode(X509_ALTERNATE_NAME, &ai, san);
}

// ---------- Schlüssel ----------
inline std::string hexErr(SECURITY_STATUS ss) { char b[32]; snprintf(b, sizeof(b), "0x%08lX", (unsigned long)ss); return b; }
inline void allowExport(NCRYPT_KEY_HANDLE key, bool persisted) {   // nötig, um den Schlüssel in die .ktcert-Datei zu schreiben
    DWORD pol = NCRYPT_ALLOW_EXPORT_FLAG | NCRYPT_ALLOW_PLAINTEXT_EXPORT_FLAG;
    NCryptSetProperty(key, NCRYPT_EXPORT_POLICY_PROPERTY, (PBYTE)&pol, sizeof(pol), persisted ? NCRYPT_PERSIST_FLAG : 0);
}
// name leer = flüchtiger Schlüssel (nur im Arbeitsspeicher)
inline NCRYPT_KEY_HANDLE createKey(const std::wstring& name, LPCWSTR alg, std::string* err) {
    NCRYPT_PROV_HANDLE prov = 0; NCRYPT_KEY_HANDLE key = 0;
    if (NCryptOpenStorageProvider(&prov, MS_KEY_STORAGE_PROVIDER, 0) != 0) { if (err) *err = zs("Schlüsselspeicher nicht verfügbar", "Key storage not available"); return 0; }
    SECURITY_STATUS ss = NCryptCreatePersistedKey(prov, &key, alg, name.empty() ? nullptr : name.c_str(), 0, NCRYPT_OVERWRITE_KEY_FLAG);
    if (ss == 0 && wcscmp(alg, NCRYPT_RSA_ALGORITHM) == 0) { DWORD len = 2048; NCryptSetProperty(key, NCRYPT_LENGTH_PROPERTY, (PBYTE)&len, sizeof(len), 0); }
    if (ss == 0) allowExport(key, !name.empty());
    if (ss == 0) ss = NCryptFinalizeKey(key, 0);
    NCryptFreeObject(prov);
    if (ss != 0) { if (key) NCryptFreeObject(key); if (err) *err = zs("Schlüssel erzeugen fehlgeschlagen ", "Creating the key failed ") + hexErr(ss); return 0; }
    return key;
}
inline NCRYPT_KEY_HANDLE openKey(const std::wstring& name) {
    NCRYPT_PROV_HANDLE prov = 0; NCRYPT_KEY_HANDLE key = 0;
    if (NCryptOpenStorageProvider(&prov, MS_KEY_STORAGE_PROVIDER, 0) != 0) return 0;
    if (NCryptOpenKey(prov, &key, name.c_str(), 0, NCRYPT_SILENT_FLAG) != 0) key = 0;
    NCryptFreeObject(prov);
    return key;
}
inline void deleteKey(const std::wstring& name) { NCRYPT_KEY_HANDLE k = openKey(name); if (k) NCryptDeleteKey(k, 0); }
inline std::string exportKey(NCRYPT_KEY_HANDLE key, LPCWSTR type) {
    DWORD n = 0; if (NCryptExportKey(key, 0, type, nullptr, nullptr, 0, &n, 0) != 0 || !n) return "";
    std::string b(n, 0); if (NCryptExportKey(key, 0, type, nullptr, (PBYTE)&b[0], n, &n, 0) != 0) return "";
    b.resize(n); return b;
}
// name leer = flüchtig; sonst unter diesem Namen im Schlüsselspeicher (für SChannel)
inline NCRYPT_KEY_HANDLE importKey(const std::wstring& name, LPCWSTR type, const std::string& blob, std::string* err) {
    NCRYPT_PROV_HANDLE prov = 0; NCRYPT_KEY_HANDLE key = 0;
    if (NCryptOpenStorageProvider(&prov, MS_KEY_STORAGE_PROVIDER, 0) != 0) { if (err) *err = zs("Schlüsselspeicher nicht verfügbar", "Key storage not available"); return 0; }
    NCryptBuffer nb{ (ULONG)((name.size() + 1) * sizeof(wchar_t)), NCRYPTBUFFER_PKCS_KEY_NAME, (PVOID)name.c_str() };
    NCryptBufferDesc desc{ NCRYPTBUFFER_VERSION, 1, &nb };
    SECURITY_STATUS ss = NCryptImportKey(prov, 0, type, name.empty() ? nullptr : &desc, &key, (PBYTE)blob.data(), (DWORD)blob.size(),
                                         NCRYPT_OVERWRITE_KEY_FLAG | NCRYPT_DO_NOT_FINALIZE_FLAG);
    if (ss == 0) { allowExport(key, !name.empty()); ss = NCryptFinalizeKey(key, 0); }
    NCryptFreeObject(prov);
    if (ss != 0) { if (key) NCryptFreeObject(key); if (err) *err = zs("Schlüssel laden fehlgeschlagen ", "Loading the key failed ") + hexErr(ss); return 0; }
    return key;
}

// ---------- DPAPI (an das Windows-Benutzerkonto gebunden) ----------
inline bool protect(const std::string& in, std::string& out) {
    DATA_BLOB i{ (DWORD)in.size(), (BYTE*)in.data() }, o{};
    if (!CryptProtectData(&i, L"K-Toolz", nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &o)) return false;
    out.assign((char*)o.pbData, o.cbData); LocalFree(o.pbData); return true;
}
inline bool unprotect(const std::string& in, std::string& out) {
    DATA_BLOB i{ (DWORD)in.size(), (BYTE*)in.data() }, o{};
    if (!CryptUnprotectData(&i, nullptr, nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &o)) return false;
    out.assign((char*)o.pbData, o.cbData); SecureZeroMemory(o.pbData, o.cbData); LocalFree(o.pbData); return true;
}

// ---------- Ablage ----------
inline std::wstring certDir() { std::wstring d = baseDir() + L"\\Zertifikate"; CreateDirectoryW(d.c_str(), nullptr); return d; }
inline std::string kindTag(const std::string& kind) { return kind == "letsencrypt" ? "LE" : "SS"; }
inline std::string ipTag(const std::string& ip) { std::string s = ip; for (auto& c : s) if (c == ':' || c == '%') c = '-'; return s; }

inline std::wstring keyNameOf(PCCERT_CONTEXT c) {
    DWORD n = 0; if (!CertGetCertificateContextProperty(c, CERT_KEY_PROV_INFO_PROP_ID, nullptr, &n) || !n) return L"";
    std::vector<BYTE> b(n); CertGetCertificateContextProperty(c, CERT_KEY_PROV_INFO_PROP_ID, b.data(), &n);
    auto* kpi = (CRYPT_KEY_PROV_INFO*)b.data();
    return kpi->pwszContainerName ? kpi->pwszContainerName : L"";
}
inline bool hasPrivateKey(PCCERT_CONTEXT c) {
    HCRYPTPROV_OR_NCRYPT_KEY_HANDLE h = 0; DWORD spec = 0; BOOL free = FALSE;
    if (!CryptAcquireCertificatePrivateKey(c, CRYPT_ACQUIRE_ONLY_NCRYPT_KEY_FLAG | CRYPT_ACQUIRE_SILENT_FLAG, nullptr, &h, &spec, &free)) return false;
    if (free && h) NCryptFreeObject(h);
    return true;
}
inline void addIntermediates(const std::vector<std::string>& ders) {   // öffentliche CA-Zertifikate → SChannel sendet die Kette mit
    if (ders.empty()) return;
    HCERTSTORE ca = CertOpenStore(CERT_STORE_PROV_SYSTEM_W, 0, 0, CERT_SYSTEM_STORE_CURRENT_USER, L"CA");
    if (!ca) return;
    for (auto& d : ders) CertAddEncodedCertificateToStore(ca, X509_ASN_ENCODING, (const BYTE*)d.data(), (DWORD)d.size(), CERT_STORE_ADD_USE_EXISTING, nullptr);
    CertCloseStore(ca, 0);
}

// Schlüssel nach der Freigabe wieder aus dem Windows-Schlüsselspeicher entfernen
inline void release(Info& i) {
    if (!i.ctx) return;
    std::wstring kn = keyNameOf(i.ctx);
    CertFreeCertificateContext(i.ctx);
    if (kn.rfind(L"K-Toolz-TLS-", 0) == 0) deleteKey(kn);
    i = Info();
}

// Zertifikat + Kette + privaten Schlüssel als .ktcert-Datei sichern (ältere Datei derselben IP/Art wird ersetzt)
inline bool save(const std::string& kind, const std::string& ip, NCRYPT_KEY_HANDLE key, PCCERT_CONTEXT c, const std::vector<std::string>& chain, std::string* err) {
    std::string kb = exportKey(key, BCRYPT_RSAFULLPRIVATE_BLOB);
    if (kb.empty()) { if (err) *err = zs("Schlüssel nicht exportierbar", "Key cannot be exported"); return false; }
    json ch = json::array(); for (auto& d : chain) ch.push_back(b64(d, false));
    int64_t na = fileTimeToUnix(c->pCertInfo->NotAfter);
    json j = { {"v", 1}, {"kind", kind}, {"ip", ip}, {"notAfter", na}, {"key", b64(kb, false)},
               {"cert", b64(c->pbCertEncoded, c->cbCertEncoded, false)}, {"chain", ch} };
    std::string plain = j.dump(), enc;
    SecureZeroMemory(&kb[0], kb.size());
    bool ok = protect(plain, enc);
    SecureZeroMemory(&plain[0], plain.size());
    if (!ok) { if (err) *err = zs("Verschlüsseln (DPAPI) fehlgeschlagen", "Encrypting (DPAPI) failed"); return false; }
    std::wstring dir = certDir(), pre = widen(kindTag(kind) + "_" + ipTag(ip) + "_");
    WIN32_FIND_DATAW fd; HANDLE h = FindFirstFileW((dir + L"\\" + pre + L"*.ktcert").c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) { do DeleteFileW((dir + L"\\" + fd.cFileName).c_str()); while (FindNextFileW(h, &fd)); FindClose(h); }
    if (!writeFile(dir + L"\\" + pre + std::to_wstring(na) + L".ktcert", enc)) { if (err) *err = zs("Zertifikatsdatei nicht schreibbar", "Certificate file cannot be written"); return false; }
    return true;
}

// .ktcert laden: Schlüssel für SChannel unter neuem Namen in den Schlüsselspeicher, Zertifikat daran binden
inline Info load(const std::wstring& file, std::string* err) {
    Info r; std::string plain;
    if (!unprotect(readFile(file), plain)) { if (err) *err = zs("Entschlüsseln fehlgeschlagen (anderes Windows-Konto?)", "Decrypting failed (different Windows account?)"); return r; }
    json j = json::parse(plain, nullptr, false); SecureZeroMemory(&plain[0], plain.size());
    if (!j.is_object() || !j.contains("key") || !j.contains("cert")) { if (err) *err = zs("Zertifikatsdatei beschädigt", "Certificate file is damaged"); return r; }
    std::vector<unsigned char> kbv = unb64(j.value("key", "")), cv = unb64(j.value("cert", ""));
    std::string kb(kbv.begin(), kbv.end()); SecureZeroMemory(kbv.data(), kbv.size());
    std::wstring keyName = L"K-Toolz-TLS-" + widen(randomToken(9));
    NCRYPT_KEY_HANDLE key = importKey(keyName, BCRYPT_RSAFULLPRIVATE_BLOB, kb, err);
    SecureZeroMemory(&kb[0], kb.size());
    if (!key) return r;
    NCryptFreeObject(key);
    PCCERT_CONTEXT c = CertCreateCertificateContext(X509_ASN_ENCODING, cv.data(), (DWORD)cv.size());
    if (!c) { deleteKey(keyName); if (err) *err = zs("Zertifikat unlesbar", "Certificate cannot be read"); return r; }
    CRYPT_KEY_PROV_INFO kpi{}; kpi.pwszContainerName = (LPWSTR)keyName.c_str(); kpi.pwszProvName = (LPWSTR)MS_KEY_STORAGE_PROVIDER;
    CertSetCertificateContextProperty(c, CERT_KEY_PROV_INFO_PROP_ID, 0, &kpi);
    if (!hasPrivateKey(c)) { CertFreeCertificateContext(c); deleteKey(keyName); if (err) *err = zs("Schlüssel passt nicht", "Key does not match"); return r; }
    std::vector<std::string> chain; for (auto& d : j.value("chain", json::array())) if (d.is_string()) { auto v = unb64(d.get<std::string>()); chain.emplace_back(v.begin(), v.end()); }
    addIntermediates(chain);
    r.ctx = c; r.kind = j.value("kind", ""); r.ip = j.value("ip", "");
    r.notAfter = fileTimeToUnix(c->pCertInfo->NotAfter); r.fingerprint = fingerprintOf(c);
    return r;
}

// Sucht ein noch ausreichend lange gültiges Zertifikat für diese IP; löscht abgelaufene Dateien
inline Info findCached(const std::string& ip, const std::string& kind, int64_t minRemainSec) {
    std::wstring dir = certDir(), want = widen(kindTag(kind) + "_" + ipTag(ip) + "_"), best; int64_t bestNa = 0;
    WIN32_FIND_DATAW fd; HANDLE h = FindFirstFileW((dir + L"\\*.ktcert").c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            std::wstring n = fd.cFileName; size_t us = n.find_last_of(L'_'), dot = n.rfind(L".ktcert");
            if (us == std::wstring::npos || dot == std::wstring::npos || dot <= us) continue;
            int64_t na = _wtoi64(n.substr(us + 1, dot - us - 1).c_str());
            if (na < unixNow()) { DeleteFileW((dir + L"\\" + n).c_str()); continue; }   // abgelaufen
            if (n.rfind(want, 0) == 0 && na - unixNow() >= minRemainSec && na > bestNa) { best = n; bestNa = na; }
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    if (best.empty()) return Info();
    std::string e; Info r = load(dir + L"\\" + best, &e);
    if (!r.ctx) logw_("Zertifikat " + narrow(best) + " nicht nutzbar: " + e);
    return r;
}

// Noch gueltige Let's-Encrypt-Zertifikate der Ablage (ohne den Schluessel in den Windows-Speicher zu laden)
struct Akte { std::wstring datei; std::string ip, der; };
inline std::vector<Akte> leAkten() {
    std::vector<Akte> out; const std::wstring dir = certDir();
    WIN32_FIND_DATAW fd; HANDLE h = FindFirstFileW((dir + L"\\LE_*.ktcert").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return out;
    do {
        Akte a; a.datei = dir + L"\\" + fd.cFileName;
        std::string plain; if (!unprotect(readFile(a.datei), plain)) continue;
        json j = json::parse(plain, nullptr, false); SecureZeroMemory(&plain[0], plain.size());
        if (!j.is_object() || !j.contains("ip") || !j["ip"].is_string() || !j.contains("cert") || !j["cert"].is_string()) continue;
        if (!j.contains("notAfter") || !j["notAfter"].is_number() || j["notAfter"].get<int64_t>() <= unixNow()) continue;
        a.ip = j["ip"].get<std::string>(); auto v = unb64(j["cert"].get<std::string>()); a.der.assign(v.begin(), v.end());
        out.push_back(a);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return out;
}

// Beim Start: Schluesselreste aus dem Windows-Schluesselspeicher entfernen (Absturz waehrend eines
// verschluesselten Streams). Gibt die Anzahl zurueck.
inline int cleanupKeystore() {
    int n = 0;
    NCRYPT_PROV_HANDLE prov = 0;
    if (NCryptOpenStorageProvider(&prov, MS_KEY_STORAGE_PROVIDER, 0) == 0) {
        std::vector<std::wstring> names; NCryptKeyName* kn = nullptr; PVOID state = nullptr;
        while (NCryptEnumKeys(prov, nullptr, &kn, &state, NCRYPT_SILENT_FLAG) == 0) {
            if (kn->pszName && wcsncmp(kn->pszName, L"K-Toolz-TLS-", 12) == 0) names.push_back(kn->pszName);
            NCryptFreeBuffer(kn);
        }
        if (state) NCryptFreeBuffer(state);
        NCryptFreeObject(prov);
        for (auto& nm : names) { deleteKey(nm); n++; }
    }
    return n;
}

// ------------------------------------------------------------------------------------------
// ACME (RFC 8555) für Let's Encrypt
// ------------------------------------------------------------------------------------------
class Acme {
public:
    // Hooks: http-01-Antwort bereitstellen (Listener auf Port 80 + Router-Pinhole) und wieder abbauen
    std::function<bool(const std::string& token, const std::string& keyAuth, std::string* err)> prepareHttp01;
    std::function<void()> cleanupHttp01;
    std::function<void(const std::string&)> progress;

    explicit Acme(std::string dir = "https://acme-v02.api.letsencrypt.org/directory") : dirUrl_(std::move(dir)) {}
    ~Acme() { if (key_) NCryptFreeObject(key_); }

    Info issue(const std::string& ip, std::string* err) {
        Info out;
        auto fail = [&](const std::string& m) { if (err) *err = m; return out; };
        step("Let's Encrypt: Verzeichnis laden");
        HttpResp d = httpRequest("GET", dirUrl_, "", {}, 15000, true);
        json dir = json::parse(d.body, nullptr, false);
        if (d.status != 200 || !dir.is_object()) return fail(zs("ACME-Verzeichnis nicht erreichbar (", "ACME directory not reachable (") + (d.error.empty() ? "HTTP " + std::to_string(d.status) : d.error) + ")");
        newNonce_ = dir.value("newNonce", ""); std::string newAccount = dir.value("newAccount", ""), newOrder = dir.value("newOrder", "");
        if (!loadAccountKey(err)) return out;

        step("Let's Encrypt: Konto");
        HttpResp acc = post(newAccount, json{ {"termsOfServiceAgreed", true} }.dump(), true);
        if (acc.status != 200 && acc.status != 201) return fail(zs("ACME-Konto: ", "ACME account: ") + problem(acc));
        kid_ = acc.header("location");

        step("Let's Encrypt: Auftrag für " + ip);
        json orderReq = { {"identifiers", json::array({ { {"type", "ip"}, {"value", ip} } })}, {"profile", "shortlived"} };
        HttpResp ord = post(newOrder, orderReq.dump());
        if (ord.status != 201) return fail(zs("ACME-Auftrag: ", "ACME order: ") + problem(ord));
        std::string orderUrl = ord.header("location");
        json order = json::parse(ord.body, nullptr, false);
        if (!order.is_object() || !order.contains("authorizations")) return fail(zs("ACME-Auftrag: unerwartete Antwort", "ACME order: unexpected response"));
        std::string finalizeUrl = order.value("finalize", "");

        for (auto& az : order["authorizations"]) {
            std::string azUrl = az.get<std::string>();
            HttpResp a = post(azUrl, "");
            json auth = json::parse(a.body, nullptr, false);
            if (!auth.is_object()) return fail(zs("ACME-Autorisierung: ", "ACME authorization: ") + problem(a));
            if (auth.value("status", "") == "valid") continue;
            std::string chUrl, token;
            for (auto& ch : auth["challenges"]) if (ch.value("type", "") == "http-01") { chUrl = ch.value("url", ""); token = ch.value("token", ""); }
            if (chUrl.empty()) return fail(zs("ACME: keine http-01-Prüfung angeboten", "ACME: no http-01 check offered"));
            std::string keyAuth = token + "." + thumbprint();
            std::string perr;
            step("Let's Encrypt: Prüfung über Port 80 vorbereiten");
            if (!prepareHttp01 || !prepareHttp01(token, keyAuth, &perr)) { if (cleanupHttp01) cleanupHttp01(); return fail(zs("Port 80 für die Prüfung nicht verfügbar: ", "Port 80 is not available for the check: ") + perr); }
            HttpResp c = post(chUrl, "{}");
            if (c.status != 200) { if (cleanupHttp01) cleanupHttp01(); return fail(zs("ACME-Prüfung starten: ", "Starting the ACME check: ") + problem(c)); }
            step("Let's Encrypt prüft die Erreichbarkeit …");
            std::string st = "pending", detail;
            for (int i = 0; i < 40 && (st == "pending" || st == "processing"); ++i) {
                Sleep(1500);
                HttpResp p = post(azUrl, "");
                json pj = json::parse(p.body, nullptr, false);
                if (!pj.is_object()) continue;
                st = pj.value("status", "pending");
                for (auto& ch : pj["challenges"]) if (ch.value("type", "") == "http-01" && ch.contains("error")) detail = ch["error"].value("detail", "");
            }
            if (cleanupHttp01) cleanupHttp01();
            if (st != "valid") return fail(zs("Let's Encrypt konnte Port 80 nicht erreichen (", "Let's Encrypt could not reach port 80 (") + st + (detail.empty() ? "" : ": " + detail) + ")");
        }

        step("Let's Encrypt: Zertifikat anfordern");
        std::wstring keyName = L"K-Toolz-TLS-" + widen(randomToken(9));
        NCRYPT_KEY_HANDLE tlsKey = createKey(keyName, NCRYPT_RSA_ALGORITHM, err);
        if (!tlsKey) return out;
        std::vector<BYTE> csr;
        bool csrOk = makeCsr(tlsKey, ip, csr);
        NCryptFreeObject(tlsKey);
        if (!csrOk) { deleteKey(keyName); return fail(zs("CSR erzeugen fehlgeschlagen (", "Creating the CSR failed (") + std::to_string(GetLastError()) + ")"); }
        HttpResp fin = post(finalizeUrl, json{ {"csr", b64(csr, true)} }.dump());
        if (fin.status != 200) { deleteKey(keyName); return fail(zs("ACME-Abschluss: ", "ACME finalization: ") + problem(fin)); }
        json fo = json::parse(fin.body, nullptr, false);
        for (int i = 0; i < 30 && fo.is_object() && fo.value("status", "") != "valid" && fo.value("status", "") != "invalid"; ++i) {
            Sleep(1500); fo = json::parse(post(orderUrl, "").body, nullptr, false);
        }
        if (!fo.is_object() || fo.value("status", "") != "valid") { deleteKey(keyName); return fail(zs("ACME: Auftrag nicht gültig geworden", "ACME: the order did not become valid")); }
        std::string certUrl = fo.value("certificate", "");
        HttpResp cr = zertifikatHolen([&]() { return post(certUrl, "", false, "application/pem-certificate-chain"); },
                                      [](int ms) { Sleep(ms); });
        if (cr.status != 200) { deleteKey(keyName); return fail(zs("Zertifikat herunterladen: ", "Downloading the certificate: ") + problem(cr)); }
        if (!install(cr.body, keyName, ip, out)) { deleteKey(keyName); return fail(zs("Zertifikat übernehmen fehlgeschlagen", "Installing the certificate failed")); }
        step("Let's Encrypt: Zertifikat gespeichert");
        return out;
    }

    // Zertifikat widerrufen, weil die Adresse nicht mehr zu diesem PC gehoert (Nutzungsvertrag 3.2/3.7).
    // Grund 5 = cessationOfOperation, so gibt es Let's Encrypt fuer aufgegebene Namen/Adressen vor.
    // false + endgueltig: abgelehnt, ein neuer Versuch aendert nichts; false ohne: spaeter erneut versuchen.
    bool revoke(const std::string& der, std::string* err, bool* endgueltig) {
        auto fail = [&](const HttpResp& r, const char* was) {
            if (err) *err = std::string(was) + ": " + problem(r);
            if (endgueltig) *endgueltig = r.status >= 400 && r.status < 500 && r.status != 408 && r.status != 429 && r.body.find("badNonce") == std::string::npos;
            return false;
        };
        if (endgueltig) *endgueltig = false;
        HttpResp d = httpRequest("GET", dirUrl_, "", {}, 15000, true);
        json dir = json::parse(d.body, nullptr, false);
        if (d.status != 200 || !dir.is_object()) { if (err) *err = "ACME-Verzeichnis nicht erreichbar"; return false; }
        newNonce_ = dir.value("newNonce", "");
        if (!loadAccountKey(err)) return false;
        HttpResp acc = post(dir.value("newAccount", ""), json{ {"onlyReturnExisting", true} }.dump(), true);   // legt nie ein Konto an
        if (acc.status != 200) return fail(acc, "ACME-Konto");
        kid_ = acc.header("location");
        HttpResp r = post(dir.value("revokeCert", ""), json{ {"certificate", b64(der, true)}, {"reason", 5} }.dump());
        if (r.status == 200 || r.body.find("alreadyRevoked") != std::string::npos) return true;
        return fail(r, "Widerruf");
    }

    // Der Auftrag kann schon "valid" sein, waehrend der Zertifikatsabruf noch 404 "Certificate not found"
    // liefert (beobachtet eine Sekunde nach dem Abschluss). Deshalb bei 404, Serverfehler und Netzfehler
    // mit wachsender Pause wiederholen (zusammen hoechstens 30 s Wartezeit); andere Antworten sind endgueltig.
    template <class Abruf, class Warten> static HttpResp zertifikatHolen(Abruf abruf, Warten warten) {
        static const int pausen[] = { 1000, 2000, 3000, 4000, 5000, 7000, 8000 };
        HttpResp r = abruf();
        int versuche = 1;
        for (int p : pausen) {
            if (!(r.status == 404 || r.status >= 500 || r.status <= 0)) break;
            warten(p); r = abruf(); ++versuche;
        }
        if (versuche > 1) logw_("Zertifikatsabruf: " + std::to_string(versuche) + " Versuche, zuletzt HTTP " + std::to_string(r.status));
        return r;
    }

private:
    void step(const std::string& s) { if (progress) progress(s); }

    // Kontoschlüssel: acme-konto.ddkey (DPAPI) – wird nur im Arbeitsspeicher geladen, nie im Windows-Schlüsselspeicher
    bool loadAccountKey(std::string* err) {
        std::wstring file = certDir() + L"\\acme-konto.ktkey";
        std::string enc = readFile(file), blob;
        if (!enc.empty() && unprotect(enc, blob)) key_ = importKey(L"", BCRYPT_ECCPRIVATE_BLOB, blob, err);
        if (!blob.empty()) SecureZeroMemory(&blob[0], blob.size());
        if (!key_) {
            key_ = createKey(L"", NCRYPT_ECDSA_P256_ALGORITHM, err);
            if (!key_) return false;
            std::string pk = exportKey(key_, BCRYPT_ECCPRIVATE_BLOB), out;
            if (pk.empty() || !protect(pk, out) || !writeFile(file, out)) logw_("ACME-Kontoschlüssel konnte nicht gesichert werden – beim nächsten Mal entsteht ein neues Konto");
            if (!pk.empty()) SecureZeroMemory(&pk[0], pk.size());
        }
        BYTE buf[256]; DWORD len = 0;
        if (NCryptExportKey(key_, 0, BCRYPT_ECCPUBLIC_BLOB, nullptr, buf, sizeof(buf), &len, 0) != 0) { if (err) *err = zs("ACME-Schlüssel nicht lesbar", "ACME key cannot be read"); return false; }
        auto* h = (BCRYPT_ECCKEY_BLOB*)buf;
        x_ = b64(buf + sizeof(BCRYPT_ECCKEY_BLOB), h->cbKey, true);
        y_ = b64(buf + sizeof(BCRYPT_ECCKEY_BLOB) + h->cbKey, h->cbKey, true);
        return true;
    }
    std::string jwk() const { return "{\"crv\":\"P-256\",\"kty\":\"EC\",\"x\":\"" + x_ + "\",\"y\":\"" + y_ + "\"}"; }   // Reihenfolge für Thumbprint (RFC 7638)
    std::string thumbprint() const { return b64(sha256(jwk()), true); }

    std::string nonce() {
        if (!nextNonce_.empty()) { std::string n = nextNonce_; nextNonce_.clear(); return n; }
        HttpResp r = httpRequest("HEAD", newNonce_, "", {}, 15000, true);
        return r.header("replay-nonce");
    }

    // payload "" = POST-as-GET
    HttpResp post(const std::string& url, const std::string& payload, bool useJwk = false, const std::string& accept = "") {
        HttpResp r;
        for (int attempt = 0; attempt < 3; ++attempt) {
            std::string prot = "{\"alg\":\"ES256\"," + (useJwk ? "\"jwk\":" + jwk() : "\"kid\":\"" + kid_ + "\"") +
                               ",\"nonce\":\"" + nonce() + "\",\"url\":\"" + url + "\"}";
            std::string p64 = b64(prot, true), pl64 = payload.empty() ? "" : b64(payload, true);
            std::string input = p64 + "." + pl64;
            std::vector<unsigned char> h = sha256(input);
            BYTE sig[64]; DWORD sl = 0;
            if (NCryptSignHash(key_, nullptr, h.data(), 32, sig, sizeof(sig), &sl, 0) != 0) { r.error = zs("Signieren fehlgeschlagen", "Signing failed"); return r; }
            std::string jws = "{\"protected\":\"" + p64 + "\",\"payload\":\"" + pl64 + "\",\"signature\":\"" + b64(sig, sl, true) + "\"}";
            std::vector<std::pair<std::string, std::string>> hd = { {"Content-Type", "application/jose+json"} };
            if (!accept.empty()) hd.push_back({ "Accept", accept });
            r = httpRequest("POST", url, jws, hd, 20000, true);
            nextNonce_ = r.header("replay-nonce");
            if (r.status == 400 && r.body.find("badNonce") != std::string::npos) continue;   // neue Nonce, nochmal
            break;
        }
        return r;
    }
    static std::string problem(const HttpResp& r) {
        json j = json::parse(r.body, nullptr, false);
        if (j.is_object() && j.contains("detail")) return j.value("detail", "") + " (" + j.value("type", "") + ")";
        return r.error.empty() ? "HTTP " + std::to_string(r.status) : r.error;
    }

    static bool makeCsr(NCRYPT_KEY_HANDLE key, const std::string& ip, std::vector<BYTE>& out) {
        CERT_NAME_INFO ni{ 0, nullptr }; std::vector<BYTE> subj;
        if (!encode(X509_NAME, &ni, subj)) return false;   // leerer Subject-Name; die IP steht nur im SAN
        DWORD cb = 0;
        if (!CryptExportPublicKeyInfo((HCRYPTPROV_OR_NCRYPT_KEY_HANDLE)key, CERT_NCRYPT_KEY_SPEC, X509_ASN_ENCODING, nullptr, &cb)) return false;
        std::vector<BYTE> pkiBuf(cb);
        auto* pki = (CERT_PUBLIC_KEY_INFO*)pkiBuf.data();
        if (!CryptExportPublicKeyInfo((HCRYPTPROV_OR_NCRYPT_KEY_HANDLE)key, CERT_NCRYPT_KEY_SPEC, X509_ASN_ENCODING, pki, &cb)) return false;
        std::vector<BYTE> san, exts;
        if (!sanExtension(ip, san)) return false;
        CERT_EXTENSION ext{ (LPSTR)szOID_SUBJECT_ALT_NAME2, TRUE /*leerer Subject → SAN kritisch (RFC 5280)*/, { (DWORD)san.size(), san.data() } };
        CERT_EXTENSIONS ce{ 1, &ext };
        if (!encode(X509_EXTENSIONS, &ce, exts)) return false;
        CRYPT_ATTR_BLOB ab{ (DWORD)exts.size(), exts.data() };
        CRYPT_ATTRIBUTE attr{ (LPSTR)szOID_RSA_certExtensions, 1, &ab };
        CERT_REQUEST_INFO ri{}; ri.dwVersion = CERT_REQUEST_V1;
        ri.Subject = { (DWORD)subj.size(), subj.data() }; ri.SubjectPublicKeyInfo = *pki;
        ri.cAttribute = 1; ri.rgAttribute = &attr;
        CRYPT_ALGORITHM_IDENTIFIER alg{ (LPSTR)szOID_RSA_SHA256RSA, { 0, nullptr } };
        DWORD n = 0;
        if (!CryptSignAndEncodeCertificate((HCRYPTPROV_OR_NCRYPT_KEY_HANDLE)key, CERT_NCRYPT_KEY_SPEC, X509_ASN_ENCODING, X509_CERT_REQUEST_TO_BE_SIGNED, &ri, &alg, nullptr, nullptr, &n)) return false;
        out.resize(n);
        if (!CryptSignAndEncodeCertificate((HCRYPTPROV_OR_NCRYPT_KEY_HANDLE)key, CERT_NCRYPT_KEY_SPEC, X509_ASN_ENCODING, X509_CERT_REQUEST_TO_BE_SIGNED, &ri, &alg, nullptr, out.data(), &n)) return false;
        out.resize(n);
        return true;
    }

    // PEM-Kette übernehmen: Zertifikat an den Schlüssel binden, als .ktcert sichern, Zwischenzertifikate bereitstellen
    static bool install(const std::string& pem, const std::wstring& keyName, const std::string& ip, Info& out) {
        std::vector<std::string> ders;
        size_t pos = 0;
        while ((pos = pem.find("-----BEGIN CERTIFICATE-----", pos)) != std::string::npos) {
            size_t s = pos + 27, e = pem.find("-----END CERTIFICATE-----", s);
            if (e == std::string::npos) break;
            auto v = unb64(pem.substr(s, e - s)); ders.emplace_back(v.begin(), v.end()); pos = e + 25;
        }
        if (ders.empty()) return false;
        PCCERT_CONTEXT leaf = CertCreateCertificateContext(X509_ASN_ENCODING, (const BYTE*)ders[0].data(), (DWORD)ders[0].size());
        if (!leaf) return false;
        CRYPT_KEY_PROV_INFO kpi{}; kpi.pwszContainerName = (LPWSTR)keyName.c_str(); kpi.pwszProvName = (LPWSTR)MS_KEY_STORAGE_PROVIDER;
        CertSetCertificateContextProperty(leaf, CERT_KEY_PROV_INFO_PROP_ID, 0, &kpi);
        std::vector<std::string> chain(ders.begin() + 1, ders.end());
        NCRYPT_KEY_HANDLE key = openKey(keyName);
        std::string se;
        if (!key || !save("letsencrypt", ip, key, leaf, chain, &se)) logw_("Let's-Encrypt-Zertifikat nicht gesichert: " + (key ? se : std::string("Schlüssel nicht gefunden")) + " – gilt nur für diese Freigabe");
        if (key) NCryptFreeObject(key);
        addIntermediates(chain);
        out.ctx = leaf; out.kind = "letsencrypt"; out.ip = ip;
        out.notAfter = fileTimeToUnix(leaf->pCertInfo->NotAfter); out.fingerprint = fingerprintOf(leaf);
        return true;
    }

    std::string dirUrl_, newNonce_, nextNonce_, kid_, x_, y_;
    NCRYPT_KEY_HANDLE key_ = 0;
};

// ---------- Kleiner Server für die Let's-Encrypt-Prüfung (http-01, Port 80) ----------
class ChallengeServer {
public:
    ~ChallengeServer() { stop(); }
    bool start(const std::string& token, const std::string& keyAuth, std::string* err) {
        stop(); token_ = token; keyAuth_ = keyAuth;
        ls_ = socket(AF_INET6, SOCK_STREAM, IPPROTO_TCP);
        DWORD off = 0; setsockopt(ls_, IPPROTO_IPV6, IPV6_V6ONLY, (const char*)&off, sizeof(off));
        sockaddr_in6 a{}; a.sin6_family = AF_INET6; a.sin6_port = htons(80); a.sin6_addr = in6addr_any;
        if (bind(ls_, (sockaddr*)&a, sizeof(a)) != 0 || listen(ls_, 16) != 0) {
            int e = WSAGetLastError();
            if (err) *err = e == WSAEADDRINUSE ? zs("Port 80 wird bereits verwendet (z.B. IIS/Webserver)", "Port 80 is already in use (e.g. IIS/web server)") : e == WSAEACCES ? zs("Port 80 gesperrt (Zugriff verweigert)", "Port 80 is blocked (access denied)") : zs("bind Port 80 fehlgeschlagen (", "binding port 80 failed (") + std::to_string(e) + ")";
            closesocket(ls_); ls_ = INVALID_SOCKET; return false;
        }
        run_ = true;
        th_ = std::thread([this] {
            while (run_) {
                SOCKET c = accept(ls_, nullptr, nullptr);
                if (c == INVALID_SOCKET) break;
                DWORD to = 5000; setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, (const char*)&to, sizeof(to));
                char b[2048]; int n = recv(c, b, sizeof(b) - 1, 0);
                if (n > 0) {
                    b[n] = 0; std::string s(b), want = "GET /.well-known/acme-challenge/" + token_ + " ";
                    if (s.rfind(want, 0) == 0) {
                        std::string resp = "HTTP/1.1 200 OK\r\nContent-Type: application/octet-stream\r\nContent-Length: " + std::to_string(keyAuth_.size()) + "\r\nConnection: close\r\n\r\n" + keyAuth_;
                        send(c, resp.data(), (int)resp.size(), 0);
                        hits_++;
                    }
                }
                closesocket(c);
            }
        });
        return true;
    }
    void stop() { run_ = false; if (ls_ != INVALID_SOCKET) { closesocket(ls_); ls_ = INVALID_SOCKET; } if (th_.joinable()) th_.join(); }
    int hits() const { return hits_; }
private:
    std::string token_, keyAuth_;
    SOCKET ls_ = INVALID_SOCKET; std::thread th_; std::atomic<bool> run_{ false }; std::atomic<int> hits_{ 0 };
};

} // namespace lucert
