#include "umrechner.h"
#include <windows.h>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <thread>

static int64_t jetztMs() { return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
struct UmKopf { uint32_t laenge, marke; uint64_t pts; };   // Gegenstueck: lumora-capture/umrechnen.h
static_assert(sizeof(UmKopf) == 16, "Kopf muss 16 Byte haben");
static constexpr int kAnlaufMs = 8000;     // Prozess, Decoder und Encoder muessen bis dahin liefern (gezaehlt ab dem ersten Vollbild)
static constexpr int kStilleMs = 1500;     // so lange darf der laufende Helfer schweigen, waehrend OBS sendet
static constexpr int kHaltenMs = 400;      // so lange wartet das direkte Bild beim Zurueckschalten hoechstens
static constexpr size_t kStau = 240;       // Bilder vor dem Helfer: mehr = er kommt nicht nach

// Ein Helferprozess mit Schreib- und Lesefaden. Die Faeden halten den Lauf selbst am Leben und enden,
// sobald der Prozess weg ist; Rueckrufe eines abgeloesten Laufs prueft der Umrechner (lauf_ != l).
struct Umrechner::Lauf {
    HANDLE proc = nullptr, zu = nullptr, von = nullptr;
    std::mutex m; std::condition_variable cv; std::deque<std::vector<uint8_t>> q; bool ende = false;
    ~Lauf() { if (zu) CloseHandle(zu); if (von) CloseHandle(von); if (proc) CloseHandle(proc); }
    void schluss() { { std::lock_guard<std::mutex> lk(m); ende = true; q.clear(); } cv.notify_all(); if (proc) TerminateProcess(proc, 0); }
    size_t rein(const UmKopf& k, const uint8_t* a, size_t na, const uint8_t* b, size_t nb) {
        std::vector<uint8_t> v(sizeof(k) + na + nb); memcpy(v.data(), &k, sizeof(k)); if (na) memcpy(v.data() + sizeof(k), a, na); if (nb) memcpy(v.data() + sizeof(k) + na, b, nb);
        size_t n; { std::lock_guard<std::mutex> lk(m); q.push_back(std::move(v)); n = q.size(); } cv.notify_one(); return n;
    }
};
static bool lesen(HANDLE h, void* z, size_t n) { uint8_t* p = (uint8_t*)z; while (n) { DWORD g = 0; if (!ReadFile(h, p, (DWORD)n, &g, nullptr) || !g) return false; p += g; n -= g; } return true; }

Umrechner::~Umrechner() { std::lock_guard<std::recursive_mutex> lk(mx_); beenden(); z_ = Aus; }

void Umrechner::starten() {
    beenden(); warm_ = ersterDa_ = false; brauchtKey_ = true; seit_ = 0; istKbit_ = verzug_ = 0; fensterAb_ = 0; fensterBytes_ = 0; drin_.clear();
    int fps = 60;
    if (takt_.size() > 10 && takt_.back() > takt_.front()) fps = (int)(90000.0 * (double)(takt_.size() - 1) / (double)(takt_.back() - takt_.front()) + 0.5);
    if (fps < 5 || fps > 240) fps = 60;
    wchar_t exe[MAX_PATH]; DWORD n = GetModuleFileNameW(nullptr, exe, MAX_PATH); std::wstring pfad(exe, n); pfad = pfad.substr(0, pfad.find_last_of(L'\\') + 1) + L"k-toolz-capture.exe";
    std::string e; for (char c : enc_) if (isalnum((unsigned char)c)) e += c;
    std::wstring cmd = L"\"" + pfad + L"\" --umrechnen --fps " + std::to_wstring(fps) + L" --kbit " + std::to_wstring(kbit_) + L" --encoder " + std::wstring(e.begin(), e.end());
    auto l = std::make_shared<Lauf>(); HANDLE einR = nullptr, ausW = nullptr, err = nullptr;
    SECURITY_ATTRIBUTES sa{ sizeof(sa), nullptr, FALSE };
    bool ok = CreatePipe(&einR, &l->zu, &sa, 4 << 20) && CreatePipe(&l->von, &ausW, &sa, 4 << 20)
        && SetHandleInformation(einR, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT) && SetHandleInformation(ausW, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);
    HANDLE so = GetStdHandle(STD_OUTPUT_HANDLE);
    if (!so || so == INVALID_HANDLE_VALUE || !DuplicateHandle(GetCurrentProcess(), so, GetCurrentProcess(), &err, 0, TRUE, DUPLICATE_SAME_ACCESS)) {
        SECURITY_ATTRIBUTES s2{ sizeof(s2), nullptr, TRUE }; err = CreateFileW(L"NUL", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &s2, OPEN_EXISTING, 0, nullptr);
    }
    if (ok) {   // nur diese drei Handles vererben (nicht die Sockets des Relays)
        HANDLE erbe[3] = { einR, ausW, err }; SIZE_T sz = 0; InitializeProcThreadAttributeList(nullptr, 1, 0, &sz); std::vector<uint8_t> al(sz);
        STARTUPINFOEXW si{}; si.StartupInfo.cb = sizeof(si); si.StartupInfo.dwFlags = STARTF_USESTDHANDLES; si.StartupInfo.hStdInput = einR; si.StartupInfo.hStdOutput = ausW; si.StartupInfo.hStdError = err;
        si.lpAttributeList = (LPPROC_THREAD_ATTRIBUTE_LIST)al.data(); PROCESS_INFORMATION pi{};
        ok = InitializeProcThreadAttributeList(si.lpAttributeList, 1, 0, &sz) != 0;
        if (ok) {
            ok = UpdateProcThreadAttribute(si.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, erbe, sizeof(erbe), nullptr, nullptr)
                && CreateProcessW(pfad.c_str(), cmd.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT, nullptr, nullptr, &si.StartupInfo, &pi);
            DeleteProcThreadAttributeList(si.lpAttributeList);
        }
        if (ok) { CloseHandle(pi.hThread); l->proc = pi.hProcess; }
    }
    if (einR) CloseHandle(einR); if (ausW) CloseHandle(ausW); if (err && err != INVALID_HANDLE_VALUE) CloseHandle(err);
    if (!ok) { printf("umrechner: Helfer startet nicht (%lu)\n", GetLastError()); z_ = Fehler; return; }
    lauf_ = l; z_ = Anlauf; printf("umrechner: Helfer gestartet, Ziel %d kbit, %d fps\n", kbit_, fps);
    std::thread([l] {
        for (;;) {
            std::vector<uint8_t> v;
            { std::unique_lock<std::mutex> lk(l->m); l->cv.wait(lk, [&] { return l->ende || !l->q.empty(); }); if (l->ende) return; v = std::move(l->q.front()); l->q.pop_front(); }
            size_t i = 0; while (i < v.size()) { DWORD g = 0; if (!WriteFile(l->zu, v.data() + i, (DWORD)(v.size() - i), &g, nullptr) || !g) return; i += g; }
        }
    }).detach();
    std::thread([this, l] {   // Umrechner lebt bis zum Prozessende (Teil des WhipServers in main)
        char m[8]; std::vector<uint8_t> d; UmKopf k;
        if (!lesen(l->von, m, 8) || memcmp(m, "KTUMRE01", 8)) { tot(l.get(), "Helfer kennt diese Betriebsart nicht oder startet nicht"); return; }   // z. B. alte Fassung: sofort beenden
        while (lesen(l->von, &k, sizeof(k))) {
            if (!k.laenge || k.laenge > 32u * 1024 * 1024) { tot(l.get(), "Ausgang unlesbar"); return; }
            d.resize(k.laenge); if (!lesen(l->von, d.data(), d.size())) break;
            fertig(l.get(), d.data(), d.size(), k.pts, (k.marke & 1) != 0);
        }
        tot(l.get(), "Helfer beendet");
    }).detach();
}
void Umrechner::beenden() { if (lauf_) { lauf_->schluss(); lauf_.reset(); } halten_.clear(); }
void Umrechner::abbruch(const char* grund) {
    const Z vorher = z_; printf("umrechner: ABBRUCH - %s\n", grund); beenden(); z_ = Fehler;
    if (vorher == Aktiv || vorher == Zurueck) luecke();   // Zuschauer sahen den Helfer-Ausgang: direkte Bilder erst ab dem naechsten Vollbild
}
void Umrechner::tot(Lauf* l, const char* grund) {
    std::lock_guard<std::recursive_mutex> lk(mx_); if (lauf_.get() != l) { l->schluss(); return; }
    abbruch(grund);
}
void Umrechner::ziel(int kbit, const std::string& encoder) {
    std::lock_guard<std::recursive_mutex> lk(mx_);
    if (!encoder.empty()) enc_ = encoder;
    if (kbit == kbit_ && !(kbit && z_ == Aus)) return;
    kbit_ = kbit;
    if (!kbit) {
        if (z_ == Aktiv) { z_ = Zurueck; schnitt_ = 0; printf("umrechner: zurueck auf unveraendert\n"); }
        else if (z_ != Zurueck) { beenden(); z_ = Aus; }
        return;
    }
    if (z_ == Zurueck && !schnitt_) z_ = Aktiv;            // noch nicht umgeschaltet: einfach weiterlaufen
    if (z_ == Aktiv || z_ == Anlauf) { UmKopf k{ 0, 2, (uint64_t)kbit }; lauf_->rein(k, nullptr, 0, nullptr, 0); printf("umrechner: Ziel %d kbit\n", kbit); return; }
    if (takt_.size() > 30) starten();   // sonst startet rein(), sobald die Bildrate der Quelle bekannt ist
}
void Umrechner::neueQuelle() {
    std::lock_guard<std::recursive_mutex> lk(mx_); takt_.clear(); kopf_.clear(); beenden(); z_ = Aus;   // rein() startet bei gesetztem Ziel neu
}
void Umrechner::verlust() {
    std::lock_guard<std::recursive_mutex> lk(mx_); brauchtKey_ = true;
    if (z_ != Aktiv && !(z_ == Zurueck && !schnitt_)) luecke();   // der Ausgang des Helfers selbst hat keine Luecke
}
void Umrechner::fuettern(const std::vector<uint8_t>& au, uint64_t pts, bool key, uint32_t marke) {
    if (brauchtKey_) { if (!key) return; brauchtKey_ = false; if (!seit_) seit_ = jetztMs(); }
    bool sps = false;
    if (key) {   // SPS/PPS merken bzw. voranstellen, falls OBS sie nicht jedem Vollbild beilegt
        std::vector<uint8_t> k; const uint8_t* d = au.data(); const size_t n = au.size(); size_t i = 0;
        auto start = [&](size_t j) { return j + 3 < n && !d[j] && !d[j + 1] && d[j + 2] == 1; };
        while (i + 3 < n) {
            if (!start(i)) { ++i; continue; }
            const int typ = d[i + 3] & 0x1F; if (typ == 5 || typ == 1) break;
            size_t j = i + 3; while (j + 3 < n && !start(j)) ++j; size_t e = j; while (e > i + 3 && !d[e - 1]) --e;
            if (typ == 7 || typ == 8) { static const uint8_t s4[3] = { 0, 0, 0 }; k.push_back(0); k.insert(k.end(), s4, s4 + 2); k.insert(k.end(), d + i + 2, d + e); if (typ == 7) sps = true; }
            i = j;
        }
        if (sps) kopf_ = k;
    }
    drin_.push_back({ pts, jetztMs() }); if (drin_.size() > 600) drin_.pop_front();
    const bool davor = key && !sps && !kopf_.empty(); UmKopf k{ (uint32_t)(au.size() + (davor ? kopf_.size() : 0)), marke, pts };
    if (lauf_->rein(k, davor ? kopf_.data() : nullptr, davor ? kopf_.size() : 0, au.data(), au.size()) > kStau) abbruch("Helfer kommt nicht nach");
}
void Umrechner::rein(const std::vector<uint8_t>& au, uint64_t pts, bool key) {
    std::lock_guard<std::recursive_mutex> lk(mx_); const int64_t t = jetztMs();
    if (!takt_.empty() && pts <= takt_.back()) takt_.clear();
    takt_.push_back(pts); if (takt_.size() > 121) takt_.pop_front();
    if (kbit_ && z_ == Aus && takt_.size() > 30) starten();
    if (z_ == Anlauf) {
        if (warm_ && !brauchtKey_) {                        // ab diesem Bild zaehlt der Ausgang des Helfers
            schnitt_ = pts; ersterDa_ = false; z_ = Aktiv; letztes_ = t; fuettern(au, pts, key, 1);
            if (z_ == Aktiv) return;
        } else { fuettern(au, pts, key, 0); if (z_ == Anlauf && seit_ && t - seit_ > kAnlaufMs) abbruch("liefert nichts"); }
        bild(au.data(), au.size(), pts); return;
    }
    if (z_ == Aktiv || (z_ == Zurueck && !schnitt_)) {
        if (z_ == Zurueck && key) { schnitt_ = pts; seit_ = t; halten_.clear(); }   // Umschaltpunkt: dieses Vollbild kommt wieder direkt
        else { fuettern(au, pts, key, 0); if (lauf_ && t - letztes_ > kStilleMs) abbruch("Ausgang steht still"); return; }
    }
    if (z_ == Zurueck) {   // Helfer liefert noch die Bilder vor dem Umschaltpunkt; er bekommt weiter Bilder, damit nichts in ihm stecken bleibt
        halten_.push_back({ au, pts }); fuettern(au, pts, key, 0);
        if (z_ == Zurueck && t - seit_ > kHaltenMs) { for (auto& b : halten_) bild(b.d.data(), b.d.size(), b.pts); beenden(); z_ = Aus; printf("umrechner: aus (ohne die letzten Bilder)\n"); }
        return;
    }
    bild(au.data(), au.size(), pts);
}
void Umrechner::fertig(Lauf* l, const uint8_t* d, size_t n, uint64_t pts, bool key) {
    std::lock_guard<std::recursive_mutex> lk(mx_); if (lauf_.get() != l) return;
    const int64_t t = jetztMs(); letztes_ = t; warm_ = true;
    while (!drin_.empty() && drin_.front().first < pts) drin_.pop_front();
    if (!drin_.empty() && drin_.front().first == pts) { const int v = (int)(t - drin_.front().second); verzug_ = verzug_ ? (verzug_ * 15 + v + 8) / 16 : v; }
    if (z_ == Anlauf) return;
    if (z_ == Zurueck && schnitt_ && pts >= schnitt_) {     // aufgeholt: ab hier wieder unveraendert
        for (auto& b : halten_) bild(b.d.data(), b.d.size(), b.pts);
        beenden(); z_ = Aus; printf("umrechner: aus, Bild geht wieder unveraendert durch\n"); return;
    }
    if (z_ == Aktiv && !ersterDa_) {
        if (pts < schnitt_) return;
        if (!key) { abbruch("kein Vollbild am Umschaltpunkt"); return; }
        ersterDa_ = true; printf("umrechner: aktiv, Verzug %d ms\n", verzug_);
    }
    if (!fensterAb_) fensterAb_ = t; fensterBytes_ += n;
    if (t - fensterAb_ >= 1000) { istKbit_ = (int)(fensterBytes_ * 8 / (uint64_t)(t - fensterAb_)); fensterAb_ = t; fensterBytes_ = 0; }
    bild(d, n, pts);
}
UmrechnerStatus Umrechner::status() {
    std::lock_guard<std::recursive_mutex> lk(mx_); UmrechnerStatus s; static const char* n[] = { "aus", "anlauf", "aktiv", "zurueck", "fehler" };
    s.zustand = n[z_]; s.encoder = enc_; s.zielKbit = kbit_; s.istKbit = z_ == Aktiv ? istKbit_ : 0; s.verzugMs = z_ == Aktiv ? verzug_ : 0; return s;
}
