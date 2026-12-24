// StreamToFriend – TLS-Server ueber SChannel (Windows-eigen, keine Fremdbibliothek).
// Uebernommen aus der eigenen Referenzumsetzung (src/tls.h), unveraendert bis auf
// Namensraum und Includes. Wird nur benutzt, wenn "Verbindung verschluesseln" an ist.
#pragma once
#include <winsock2.h>
#include <windows.h>
#include <string>
#include <vector>
#include <algorithm>
#include <cstdio>
#define SECURITY_WIN32
#define SCHANNEL_USE_BLACKLISTS   // schaltet SCH_CREDENTIALS/TLS_PARAMETERS (TLS 1.3) im SDK frei
#include <subauth.h>
#include <security.h>
#include <schannel.h>
#include <sspi.h>
#include <wincrypt.h>
#pragma comment(lib, "secur32.lib")
#pragma comment(lib, "crypt32.lib")

namespace lutls {

class TlsCred {
public:
    ~TlsCred() { reset(); }
    // TLS 1.3 + 1.2 über SCH_CREDENTIALS (Windows 11 / Server 2022+); ältere Systeme: SCHANNEL_CRED mit nur TLS 1.2
    bool init(PCCERT_CONTEXT cert, std::string* err) {
        reset();
        TimeStamp ts;
        TLS_PARAMETERS tp{};
        tp.grbitDisabledProtocols = (DWORD)~(SP_PROT_TLS1_2_SERVER | SP_PROT_TLS1_3_SERVER);   // alles unter TLS 1.2 gesperrt
        SCH_CREDENTIALS sc{};
        sc.dwVersion = SCH_CREDENTIALS_VERSION;
        sc.cCreds = 1; sc.paCred = &cert;
        sc.dwFlags = SCH_USE_STRONG_CRYPTO;
        sc.cTlsParameters = 1; sc.pTlsParameters = &tp;
        SECURITY_STATUS ss = AcquireCredentialsHandleW(nullptr, (LPWSTR)UNISP_NAME_W, SECPKG_CRED_INBOUND, nullptr, &sc, nullptr, nullptr, &h_, &ts);
        if (ss == SEC_E_OK) { ok_ = true; tls13_ = true; return true; }
        SCHANNEL_CRED old{};
        old.dwVersion = SCHANNEL_CRED_VERSION;
        old.cCreds = 1; old.paCred = &cert;
        old.grbitEnabledProtocols = SP_PROT_TLS1_2_SERVER;
        old.dwFlags = SCH_USE_STRONG_CRYPTO;
        ss = AcquireCredentialsHandleW(nullptr, (LPWSTR)UNISP_NAME_W, SECPKG_CRED_INBOUND, nullptr, &old, nullptr, nullptr, &h_, &ts);
        if (ss != SEC_E_OK) { if (err) { char b[32]; snprintf(b, sizeof(b), "0x%08lX", (unsigned long)ss); *err = std::string("AcquireCredentialsHandle ") + b; } return false; }
        ok_ = true; tls13_ = false; return true;
    }
    bool tls13() const { return tls13_; }
    void reset() { if (ok_) { FreeCredentialsHandle(&h_); ok_ = false; } }
    bool ok() const { return ok_; }
    CredHandle* handle() { return &h_; }
private:
    CredHandle h_{}; bool ok_ = false, tls13_ = false;
};

// Eine TLS-Verbindung auf einem bereits angenommenen Socket
class TlsConn {
public:
    explicit TlsConn(SOCKET s) : s_(s) {}
    ~TlsConn() { if (haveCtx_) DeleteSecurityContext(&ctx_); }

    // Gesamtfrist (GetTickCount64) fuers Lesen, 0 = keine. Das Socket-Zeitlimit gilt nur je recv - wer alle
    // paar Sekunden ein Byte schickt, hielte den Thread sonst beliebig lange fest.
    void frist(ULONGLONG bis) { frist_ = bis; }

    // pre: bereits gelesene Rohbytes (z.B. zur Protokollerkennung)
    bool handshake(TlsCred& cred, const std::string& pre = "") {
        cred_ = &cred;
        enc_ = pre;
        bool first = true;
        for (int rounds = 0; rounds < 64; ++rounds) {
            if (enc_.empty() || needMore_) {
                if (abgelaufen()) return false;
                char b[16384]; int n = recv(s_, b, sizeof(b), 0);
                if (n <= 0) return false;
                enc_.append(b, n); needMore_ = false;
            }
            SecBuffer inB[2]; inB[0] = { (ULONG)enc_.size(), SECBUFFER_TOKEN, &enc_[0] }; inB[1] = { 0, SECBUFFER_EMPTY, nullptr };
            SecBufferDesc inD{ SECBUFFER_VERSION, 2, inB };
            SecBuffer outB[2]; outB[0] = { 0, SECBUFFER_TOKEN, nullptr }; outB[1] = { 0, SECBUFFER_ALERT, nullptr };
            SecBufferDesc outD{ SECBUFFER_VERSION, 2, outB };
            ULONG flags = ASC_REQ_SEQUENCE_DETECT | ASC_REQ_REPLAY_DETECT | ASC_REQ_CONFIDENTIALITY | ASC_REQ_EXTENDED_ERROR | ASC_REQ_ALLOCATE_MEMORY | ASC_REQ_STREAM;
            ULONG outFlags = 0; TimeStamp ts;
            SECURITY_STATUS ss = AcceptSecurityContext(cred.handle(), first ? nullptr : &ctx_, &inD, flags, 0, &ctx_, &outD, &outFlags, &ts);
            if (ss == SEC_E_INCOMPLETE_MESSAGE) { needMore_ = true; continue; }
            if (ss == SEC_E_OK || ss == SEC_I_CONTINUE_NEEDED) haveCtx_ = true;
            first = false;
            if (outB[0].cbBuffer && outB[0].pvBuffer) {
                bool sent = sendRaw((const char*)outB[0].pvBuffer, outB[0].cbBuffer);
                FreeContextBuffer(outB[0].pvBuffer);
                if (!sent) return false;
            }
            if (outB[1].pvBuffer) FreeContextBuffer(outB[1].pvBuffer);
            if (ss == SEC_E_OK || ss == SEC_I_CONTINUE_NEEDED) {
                if (inB[1].BufferType == SECBUFFER_EXTRA && inB[1].cbBuffer) enc_ = enc_.substr(enc_.size() - inB[1].cbBuffer);
                else enc_.clear();
                if (ss == SEC_E_OK) {
                    if (QueryContextAttributesW(&ctx_, SECPKG_ATTR_STREAM_SIZES, &sizes_) != SEC_E_OK) return false;
                    return true;
                }
                if (enc_.empty()) needMore_ = true;
                continue;
            }
            return false;   // Handshake gescheitert (z.B. Klartext-HTTP an den TLS-Port)
        }
        return false;
    }

    // Liest entschlüsselte Daten; 0 = Verbindung zu, <0 = Fehler
    int read(char* out, int max) {
        for (;;) {
            // Erst alle schon empfangenen, vollständigen Records entschlüsseln (bis 'max' gefüllt ist), dann ausliefern –
            // vorher kam je Aufruf nur ein 16-KB-Record zurück (Upload: ein WriteFile je 16 KB).
            if (!plain_.empty() && (plain_.size() >= (size_t)max || enc_.empty() || needMore_)) {
                int n = (int)(std::min)((size_t)max, plain_.size());
                memcpy(out, plain_.data(), n); plain_.erase(0, n); return n;
            }
            if (hasEnd_ && plain_.empty()) return endRc_;
            if (!enc_.empty() && !needMore_) {
                SecBuffer b[4]; b[0] = { (ULONG)enc_.size(), SECBUFFER_DATA, &enc_[0] };
                b[1] = { 0, SECBUFFER_EMPTY, nullptr }; b[2] = { 0, SECBUFFER_EMPTY, nullptr }; b[3] = { 0, SECBUFFER_EMPTY, nullptr };
                SecBufferDesc d{ SECBUFFER_VERSION, 4, b };
                SECURITY_STATUS ss = DecryptMessage(&ctx_, &d, 0, nullptr);
                if (ss == SEC_E_INCOMPLETE_MESSAGE) { needMore_ = true; continue; }
                // Ende/Fehler: bereits entschlüsselte Daten zuerst ausliefern, das Ende beim nächsten Aufruf melden
                if (ss == SEC_I_CONTEXT_EXPIRED || (ss != SEC_E_OK && ss != SEC_I_RENEGOTIATE)) {
                    int rc = ss == SEC_I_CONTEXT_EXPIRED ? 0 : -1;
                    if (plain_.empty()) return rc;
                    enc_.clear(); needMore_ = true; endRc_ = rc; hasEnd_ = true; continue;
                }
                std::string extra;
                for (int i = 0; i < 4; ++i) {
                    if (b[i].BufferType == SECBUFFER_DATA && b[i].cbBuffer) plain_.append((const char*)b[i].pvBuffer, b[i].cbBuffer);
                    if (b[i].BufferType == SECBUFFER_EXTRA && b[i].cbBuffer) extra.assign((const char*)b[i].pvBuffer, b[i].cbBuffer);
                }
                enc_ = extra;
                // TLS 1.3: Nachricht nach dem Handshake (z. B. KeyUpdate) – an AcceptSecurityContext übergeben.
                // Bei TLS 1.2 wäre es eine Neuverhandlung, die serverseitig nicht unterstützt wird.
                if (ss == SEC_I_RENEGOTIATE && !postHandshake()) return -1;
                continue;
            }
            if (abgelaufen()) return -1;
            char buf[32768]; int n = recv(s_, buf, sizeof(buf), 0);
            if (n <= 0) return n;
            enc_.append(buf, n); needMore_ = false;
        }
    }

    // Ein Record (max. cbMaximumMessage, i. d. R. 16 KB) je send(). Gemessen 05.12.2026: 256 KB Records je send()
    // gebündelt war deutlich LANGSAMER (Verschlüsseln und Senden laufen dann nicht mehr überlappend) – nicht bündeln.
    bool write(const char* p, size_t n) {
        while (n) {
            size_t chunk = (std::min<size_t>)(n, sizes_.cbMaximumMessage);
            size_t need = sizes_.cbHeader + chunk + sizes_.cbTrailer;
            if (wbuf_.size() < need) wbuf_.resize(need);   // Puffer wiederverwenden statt je Record neu anzufordern
            char* b = wbuf_.data();
            memcpy(b + sizes_.cbHeader, p, chunk);
            SecBuffer sb[4];
            sb[0] = { sizes_.cbHeader, SECBUFFER_STREAM_HEADER, b };
            sb[1] = { (ULONG)chunk, SECBUFFER_DATA, b + sizes_.cbHeader };
            sb[2] = { sizes_.cbTrailer, SECBUFFER_STREAM_TRAILER, b + sizes_.cbHeader + chunk };
            sb[3] = { 0, SECBUFFER_EMPTY, nullptr };
            SecBufferDesc d{ SECBUFFER_VERSION, 4, sb };
            if (EncryptMessage(&ctx_, 0, &d, 0) != SEC_E_OK) return false;
            if (!sendRaw(b, sb[0].cbBuffer + sb[1].cbBuffer + sb[2].cbBuffer)) return false;
            p += chunk; n -= chunk;
        }
        return true;
    }

    void shutdown() {   // close_notify senden (höflich, nicht zwingend)
        DWORD type = SCHANNEL_SHUTDOWN;
        SecBuffer b{ sizeof(type), SECBUFFER_TOKEN, &type }; SecBufferDesc d{ SECBUFFER_VERSION, 1, &b };
        if (ApplyControlToken(&ctx_, &d) != SEC_E_OK) return;
        SecBuffer o{ 0, SECBUFFER_TOKEN, nullptr }; SecBufferDesc od{ SECBUFFER_VERSION, 1, &o };
        ULONG f = 0; TimeStamp ts;
        AcceptSecurityContext(nullptr, &ctx_, nullptr, ASC_REQ_SEQUENCE_DETECT | ASC_REQ_REPLAY_DETECT | ASC_REQ_CONFIDENTIALITY | ASC_REQ_EXTENDED_ERROR | ASC_REQ_ALLOCATE_MEMORY | ASC_REQ_STREAM, 0, &ctx_, &od, &f, &ts);
        if (o.pvBuffer) { sendRaw((const char*)o.pvBuffer, o.cbBuffer); FreeContextBuffer(o.pvBuffer); }
    }

private:
    bool abgelaufen() const { return frist_ && GetTickCount64() > frist_; }
    // Post-Handshake-Nachricht verarbeiten (TLS 1.3); die Daten stehen in enc_ (SECBUFFER_EXTRA aus DecryptMessage)
    bool postHandshake() {
        if (!cred_) return false;
        for (int rounds = 0; rounds < 16; ++rounds) {
            SecBuffer inB[2]; inB[0] = { (ULONG)enc_.size(), SECBUFFER_TOKEN, enc_.empty() ? nullptr : &enc_[0] }; inB[1] = { 0, SECBUFFER_EMPTY, nullptr };
            SecBufferDesc inD{ SECBUFFER_VERSION, 2, inB };
            SecBuffer outB[2]; outB[0] = { 0, SECBUFFER_TOKEN, nullptr }; outB[1] = { 0, SECBUFFER_ALERT, nullptr };
            SecBufferDesc outD{ SECBUFFER_VERSION, 2, outB };
            ULONG flags = ASC_REQ_SEQUENCE_DETECT | ASC_REQ_REPLAY_DETECT | ASC_REQ_CONFIDENTIALITY | ASC_REQ_EXTENDED_ERROR | ASC_REQ_ALLOCATE_MEMORY | ASC_REQ_STREAM;
            ULONG outFlags = 0; TimeStamp ts;
            SECURITY_STATUS ss = AcceptSecurityContext(cred_->handle(), &ctx_, &inD, flags, 0, &ctx_, &outD, &outFlags, &ts);
            if (outB[0].cbBuffer && outB[0].pvBuffer) { bool sent = sendRaw((const char*)outB[0].pvBuffer, outB[0].cbBuffer); FreeContextBuffer(outB[0].pvBuffer); if (!sent) return false; }
            if (outB[1].pvBuffer) FreeContextBuffer(outB[1].pvBuffer);
            if (ss == SEC_E_INCOMPLETE_MESSAGE) {   // Rest der Nachricht nachlesen
                char b[16384]; int n = recv(s_, b, sizeof(b), 0); if (n <= 0) return false; enc_.append(b, n); continue;
            }
            if (ss != SEC_E_OK && ss != SEC_I_CONTINUE_NEEDED) return false;
            if (inB[1].BufferType == SECBUFFER_EXTRA && inB[1].cbBuffer) enc_ = enc_.substr(enc_.size() - inB[1].cbBuffer); else enc_.clear();
            if (ss == SEC_E_OK) { needMore_ = enc_.empty(); return QueryContextAttributesW(&ctx_, SECPKG_ATTR_STREAM_SIZES, &sizes_) == SEC_E_OK; }
            if (enc_.empty()) { char b[16384]; int n = recv(s_, b, sizeof(b), 0); if (n <= 0) return false; enc_.append(b, n); }
        }
        return false;
    }
    bool sendRaw(const char* p, size_t n) {
        while (n) { int k = send(s_, p, (int)(std::min<size_t>)(n, 1 << 20), 0); if (k <= 0) return false; p += k; n -= k; }
        return true;
    }
    SOCKET s_;
    ULONGLONG frist_ = 0;
    TlsCred* cred_ = nullptr;
    CtxtHandle ctx_{}; bool haveCtx_ = false;
    SecPkgContext_StreamSizes sizes_{};
    std::string enc_, plain_;
    std::vector<char> wbuf_;   // Sendepuffer für mehrere Records
    bool needMore_ = false;
    bool hasEnd_ = false; int endRc_ = 0;   // Verbindungsende erkannt, wird nach den Restdaten gemeldet
};

} // namespace lutls
