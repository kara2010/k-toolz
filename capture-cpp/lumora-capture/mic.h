// Mikrofon fuer StreamToFriend: eigene Aufnahme neben dem Spielton, gemischt direkt vor dem Opus-Encoder.
// Grundsaetze:
//  - Ohne eingeschaltetes Mikrofon laeuft der Tonweg unveraendert (mischen() fasst den Frame nicht an) und es wird
//    kein Aufnahmegeraet geoeffnet - Windows zeigt dann auch kein Mikrofon-Symbol.
//  - Ein Mikrofonproblem haelt den Stream nie auf. Ein fest gewaehltes Geraet wird NIE durch ein anderes ersetzt.
//  - Laeuft unabhaengig von AudioCapture, das bei jedem Quellwechsel neu entsteht.
// Steuerung: %TEMP%\k-toolz-mic.txt = "<an> <stumm> <lautstaerke %> <filter> <geraete-id oder leer>".
// Rueckmeldung (stdout, liest die Shell): "MIC: zustand=an|aus|weg|gesperrt" "MIC: still"/"MIC: ton" (offen, aber nie Ton) und "MICP <0..100>" (Pegel, nur bei Aenderung).
#pragma once
#include <functiondiscoverykeys_devpkey.h>

struct MicEinst { bool an = false, stumm = false, filter = true; int laut = 100; std::wstring geraet; };
static bool micLies(const std::string& c, MicEinst& e) {
    int an = 0, st = 0, la = 100, fi = 1, pos = 0;
    if (sscanf_s(c.c_str(), "%d %d %d %d%n", &an, &st, &la, &fi, &pos) != 4) return false;
    std::string id = c.substr(pos);
    while (!id.empty() && (unsigned char)id.front() <= ' ') id.erase(id.begin());
    while (!id.empty() && (unsigned char)id.back() <= ' ') id.pop_back();
    e.an = an != 0; e.stumm = st != 0; e.filter = fi != 0; e.laut = la < 0 ? 0 : la > 200 ? 200 : la;
    e.geraet.clear();
    if (!id.empty()) { int n = MultiByteToWideChar(CP_UTF8, 0, id.data(), (int)id.size(), nullptr, 0); e.geraet.resize(n); MultiByteToWideChar(CP_UTF8, 0, id.data(), (int)id.size(), &e.geraet[0], n); }
    return true;
}

// Mischt Mono-Mikrofon in einen s16-Stereo-Frame. Rampe gegen Knacken beim Stummschalten, Begrenzer gegen Uebersteuern:
// sofort leiser, in ~150 ms zurueck. Ohne Mikrofonanteil und ohne Begrenzung bleibt jedes Sample bitgleich.
struct MicMischer {
    float g = 0, lim = 1;
    bool ruht() const { return g == 0 && lim >= 1; }
    void mische(int16_t* st, const float* mic, int n, float ziel) {
        const float schritt = 1.0f / 480, voll = 32767.0f / 32768;   // 10 ms je 100 %
        for (int i = 0; i < n; ++i) {
            if (g < ziel) { g += schritt; if (g > ziel) g = ziel; } else if (g > ziel) { g -= schritt; if (g < ziel) g = ziel; }
            const float m = mic[i] * g, l = st[i * 2] / 32768.0f + m, r = st[i * 2 + 1] / 32768.0f + m;
            const float p = fabsf(l) > fabsf(r) ? fabsf(l) : fabsf(r), z = p > voll ? voll / p : 1.0f;
            lim += (1.0f - lim) / 7200; if (lim > 0.999f) lim = 1.0f;   // naeher an 1 verschluckt float den Zuwachs, der Begrenzer kaeme nie zur Ruhe
            if (lim > z) lim = z;
            long a = lrintf(l * lim * 32768), b = lrintf(r * lim * 32768);
            st[i * 2] = (int16_t)(a > 32767 ? 32767 : a < -32768 ? -32768 : a); st[i * 2 + 1] = (int16_t)(b > 32767 ? 32767 : b < -32768 ? -32768 : b);
        }
    }
};

// Vorrat zwischen Mikrofonuhr und Ausgabetakt. Beginnt erst mit 50 ms Vorlauf (sonst Aussetzer bei jedem Zucken des
// Zeitplaners), staucht ab 100 ms um 2 % bis 50 ms und schneidet nur im Notfall (ueber 1 s, z. B. Systemhaenger).
struct MicVorrat {
    static const size_t VOR = 2400, HOCH = 4800, NOT = 48000;
    std::vector<float> v; bool laeuft = false, stauchen = false; unsigned aussetzer = 0;
    void leeren() { v.clear(); laeuft = false; stauchen = false; }
    void rein(const float* p, size_t n) { v.insert(v.end(), p, p + n); if (v.size() > NOT) v.erase(v.begin(), v.end() - VOR); }
    void raus(float* o, int n) {
        std::fill(o, o + n, 0.0f);
        if (!laeuft) { if (v.size() < VOR) return; laeuft = true; }
        if (v.size() > HOCH) stauchen = true; else if (v.size() < VOR) stauchen = false;
        const size_t viel = (size_t)n + n / 50;
        if (stauchen && v.size() >= viel) {
            for (int i = 0; i < n; ++i) { double pos = (double)i * (viel - 1) / (n - 1); size_t a = (size_t)pos, b = a + 1 < viel ? a + 1 : a; float f = (float)(pos - a); o[i] = v[a] * (1 - f) + v[b] * f; }
            v.erase(v.begin(), v.begin() + viel); return;
        }
        const size_t k = v.size() < (size_t)n ? v.size() : (size_t)n;
        std::copy(v.begin(), v.begin() + k, o); v.erase(v.begin(), v.begin() + k);
        if (k < (size_t)n) { laeuft = false; ++aussetzer; for (size_t i = 0; i < k && i < 96; ++i) o[k - 1 - i] *= i / 96.0f; }   // leer: weich ausblenden, neuen Vorlauf sammeln
    }
};

// Hat der Nutzer Windows den Mikrofonzugriff fuer Desktop-Apps verboten? Windows liefert dann je nach Stand einen
// Fehler oder nur Stille - deshalb zusaetzlich der gespeicherte Schalterstand (Einstellungen > Datenschutz > Mikrofon).
static bool micGesperrt() {
    auto deny = [](HKEY h, const wchar_t* sub) {
        wchar_t b[32] = {}; DWORD cb = sizeof(b);
        return RegGetValueW(h, (std::wstring(L"Software\\Microsoft\\Windows\\CurrentVersion\\CapabilityAccessManager\\ConsentStore\\microphone") + sub).c_str(), L"Value", RRF_RT_REG_SZ, nullptr, b, &cb) == ERROR_SUCCESS && _wcsicmp(b, L"Deny") == 0;
    };
    return deny(HKEY_LOCAL_MACHINE, L"") || deny(HKEY_CURRENT_USER, L"") || deny(HKEY_CURRENT_USER, L"\\NonPackaged");
}

struct MicCapture {
    enum Zustand { AUS, AN, WEG, GESPERRT };
    std::thread th; std::atomic<bool> stop{ false }; bool testlauf = false, pruefton = false; double phase = 0;   // testlauf: an und hoerbar, egal was die Datei sagt
    std::mutex mx; MicVorrat vorrat; float ziel = 0; bool offen = false;      // unter mx (Aufnahme- und Mischfaden)
    MicMischer mischer;                                                       // nur Mischfaden
    std::atomic<int> zustand{ AUS };
    MicEinst e;
    winrt::com_ptr<IMMDeviceEnumerator> en; winrt::com_ptr<IAudioClient> ac; winrt::com_ptr<IAudioCaptureClient> cap; std::wstring offenId;

    void start() { th = std::thread([this] { SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST); CoInitializeEx(nullptr, COINIT_MULTITHREADED); lauf(); schliessen(); en = nullptr; CoUninitialize(); }); }
    void join() { stop = true; if (th.joinable()) th.join(); }

    // Im Tonfaden, je Opus-Frame. Kein Mikrofon: Frame bleibt unberuehrt.
    void mischen(int16_t* st, int n) {
        float mic[1920], z; if (n > 1920) return;
        { std::lock_guard<std::mutex> l(mx); if (!offen && mischer.ruht()) return; vorrat.raus(mic, n); z = offen ? ziel : 0.0f; }
        if (z == 0 && mischer.ruht()) return;
        mischer.mische(st, mic, n, z);
    }

    static std::wstring idVon(IMMDevice* d) { LPWSTR s = nullptr; std::wstring r; if (d && SUCCEEDED(d->GetId(&s)) && s) { r = s; CoTaskMemFree(s); } return r; }
    static std::wstring nameVon(IMMDevice* d) {
        winrt::com_ptr<IPropertyStore> ps; std::wstring r; if (!d || FAILED(d->OpenPropertyStore(STGM_READ, ps.put()))) return r;
        PROPVARIANT pv; PropVariantInit(&pv); if (SUCCEEDED(ps->GetValue(PKEY_Device_FriendlyName, &pv)) && pv.vt == VT_LPWSTR && pv.pwszVal) r = pv.pwszVal; PropVariantClear(&pv);
        for (auto& c : r) if (c < 0x20 || c == 0x7F) c = L' ';
        return r;
    }
    void schliessen() {
        if (ac) ac->Stop(); cap = nullptr; ac = nullptr; offenId.clear();
        std::lock_guard<std::mutex> l(mx); offen = false; vorrat.leeren();
    }
    HRESULT oeffnen() {
        schliessen();
        if (micGesperrt()) return E_ACCESSDENIED;
        HRESULT hr = S_OK;
        if (!en && FAILED(hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, __uuidof(IMMDeviceEnumerator), en.put_void()))) return hr;
        winrt::com_ptr<IMMDevice> d;
        hr = e.geraet.empty() ? en->GetDefaultAudioEndpoint(eCapture, eConsole, d.put()) : en->GetDevice(e.geraet.c_str(), d.put());
        if (FAILED(hr)) return hr;
        DWORD st = 0; if (FAILED(hr = d->GetState(&st))) return hr; if (st != DEVICE_STATE_ACTIVE) return AUDCLNT_E_DEVICE_INVALIDATED;
        if (FAILED(hr = d->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, ac.put_void()))) { ac = nullptr; return hr; }
        // Filter von Windows/Treiber (Echo, Rauschen) haengen an der Kategorie "Kommunikation"
        if (auto a2 = ac.try_as<IAudioClient2>()) { AudioClientProperties p{}; p.cbSize = sizeof(p); p.eCategory = e.filter ? AudioCategory_Communications : AudioCategory_Other; a2->SetClientProperties(&p); }
        WAVEFORMATEX w{}; w.wFormatTag = WAVE_FORMAT_IEEE_FLOAT; w.nChannels = 1; w.nSamplesPerSec = 48000; w.wBitsPerSample = 32; w.nBlockAlign = 4; w.nAvgBytesPerSec = 192000;
        if (FAILED(hr = ac->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY, 2000000, 0, &w, nullptr))) { ac = nullptr; return hr; }
        // Windows regelt bei "Kommunikation" sonst andere Programme leiser - das Spiel darf davon nichts merken (ab Windows 11 22H2, sonst ohne Wirkung)
        { winrt::com_ptr<IAudioClientDuckingControl> dc; if (SUCCEEDED(ac->GetService(__uuidof(IAudioClientDuckingControl), dc.put_void()))) dc->SetDuckingOptionsForCurrentStream(AUDIO_DUCKING_OPTIONS_DO_NOT_DUCK_OTHER_STREAMS); }
        if (FAILED(hr = ac->GetService(__uuidof(IAudioCaptureClient), cap.put_void())) || FAILED(hr = ac->Start())) { cap = nullptr; ac = nullptr; return hr; }
        offenId = idVon(d.get());
        std::lock_guard<std::mutex> l(mx); offen = true; vorrat.leeren();
        return S_OK;
    }

    void setzeZustand(int z, HRESULT hr) {
        if (zustand.exchange(z) == z) return;
        static const char* n[] = { "aus", "an", "weg", "gesperrt" };
        if (z == WEG || z == GESPERRT) printf("MIC: zustand=%s hr=0x%08lX\n", n[z], (unsigned long)hr); else printf("MIC: zustand=%s\n", n[z]);
    }
    void lauf() {
        using uhr = std::chrono::steady_clock; using std::chrono::milliseconds;
        const std::wstring datei = tempPathW(L"k-toolz-mic.txt"); uint64_t mt = 0; std::string c;
        auto naechsteDatei = uhr::now(), naechsterVersuch = uhr::now(), naechstePruefung = uhr::now(), naechsterPegel = uhr::now();
        auto offenSeit = uhr::now(); bool tonDa = false, stillGemeldet = false;   // Geraet offen, aber nie Ton: Hinweis in der App
        float spitze = 0; int letzterPegel = -1;
        while (!stop) {
            auto jetzt = uhr::now();
            if (jetzt >= naechsteDatei) {
                naechsteDatei = jetzt + milliseconds(50);
                MicEinst n = e; bool da = pollCtlFile(datei, mt, c) && micLies(c, n);
                if (testlauf) { n.an = true; n.stumm = false; }
                if (da || testlauf) {
                    const bool neu = n.an != e.an || n.geraet != e.geraet || n.filter != e.filter;
                    e = n; { std::lock_guard<std::mutex> l(mx); ziel = e.stumm ? 0.0f : e.laut / 100.0f; }
                    if (neu) { schliessen(); naechsterVersuch = jetzt; if (!e.an) setzeZustand(AUS, S_OK); }
                }
            }
            if (e.an && !ac && jetzt >= naechsterVersuch) {
                HRESULT hr = oeffnen(); naechsterVersuch = jetzt + milliseconds(2000); naechstePruefung = jetzt + milliseconds(1000);
                offenSeit = jetzt; tonDa = stillGemeldet = false;
                setzeZustand(SUCCEEDED(hr) ? AN : hr == E_ACCESSDENIED ? GESPERRT : WEG, hr);
            }
            if (ac && jetzt >= naechstePruefung) {   // 1x/s: Freigabe entzogen, Windows-Standard gewechselt
                naechstePruefung = jetzt + milliseconds(1000);
                if (micGesperrt()) { schliessen(); setzeZustand(GESPERRT, E_ACCESSDENIED); }
                else if (e.geraet.empty()) {
                    winrt::com_ptr<IMMDevice> d; std::wstring id;
                    if (SUCCEEDED(en->GetDefaultAudioEndpoint(eCapture, eConsole, d.put()))) id = idVon(d.get());
                    if (!id.empty() && id != offenId) { printf("MIC: Windows-Standardmikrofon gewechselt\n"); schliessen(); naechsterVersuch = jetzt; }
                }
            }
            if (ac) {
                UINT32 pkt = 0; HRESULT hr;
                while (SUCCEEDED(hr = cap->GetNextPacketSize(&pkt)) && pkt > 0) {
                    BYTE* d = nullptr; UINT32 n = 0; DWORD fl = 0; if (FAILED(hr = cap->GetBuffer(&d, &n, &fl, nullptr, nullptr))) break;
                    puffer.assign(n, 0.0f);
                    if (!(fl & AUDCLNT_BUFFERFLAGS_SILENT)) { memcpy(puffer.data(), d, n * sizeof(float)); for (float& f : puffer) { if (!(f == f)) f = 0; float a = fabsf(f); if (a > spitze) spitze = a; } }
                    if (pruefton) for (float& f : puffer) { f = 0.25f * (float)sin(phase); phase += 2 * 3.14159265358979 * 440 / 48000; if (fabsf(f) > spitze) spitze = fabsf(f); }
                    cap->ReleaseBuffer(n); empfangen += n;
                    std::lock_guard<std::mutex> l(mx); vorrat.rein(puffer.data(), n);
                }
                if (FAILED(hr)) { schliessen(); setzeZustand(WEG, hr); naechsterVersuch = jetzt + milliseconds(2000); }
            }
            if (jetzt >= naechsterPegel) {
                naechsterPegel = jetzt + milliseconds(100);
                if (ac && spitze > 0.001f && !tonDa) { tonDa = true; if (stillGemeldet) printf("MIC: ton\n"); }
                if (ac && !tonDa && !stillGemeldet && jetzt - offenSeit > milliseconds(testlauf ? 5000 : 30000)) { stillGemeldet = true; printf("MIC: still\n"); }
                const float p = ac && !e.stumm ? spitze * e.laut / 100.0f : 0.0f; spitze = 0;
                const int v = pegel(p); if (v != letzterPegel) { letzterPegel = v; printf("MICP %d\n", v); }
            }
            std::this_thread::sleep_for(milliseconds(ac ? 5 : 50));
        }
    }
    static int pegel(float p) { if (p <= 0.001f) return 0; float v = (20 * log10f(p) + 60) / 60 * 100; return v > 100 ? 100 : (int)v; }   // -60..0 dB -> 0..100
    std::vector<float> puffer; std::atomic<unsigned long long> empfangen{ 0 };

    // "--mic-list": "G" = gesperrt, "S\t<name>" = Windows-Standard, "D\t<id>\t<name>" je aktivem Geraet
    static int liste() {
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        std::string out; if (micGesperrt()) out += "G\n";
        {
            winrt::com_ptr<IMMDeviceEnumerator> en; winrt::com_ptr<IMMDevice> d; winrt::com_ptr<IMMDeviceCollection> col; UINT n = 0;
            if (SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, __uuidof(IMMDeviceEnumerator), en.put_void()))) {
                if (SUCCEEDED(en->GetDefaultAudioEndpoint(eCapture, eConsole, d.put()))) out += "S\t" + wideToUtf8(nameVon(d.get())) + "\n";
                if (SUCCEEDED(en->EnumAudioEndpoints(eCapture, DEVICE_STATE_ACTIVE, col.put()))) col->GetCount(&n);
                for (UINT i = 0; i < n; ++i) { winrt::com_ptr<IMMDevice> x; if (SUCCEEDED(col->Item(i, x.put()))) out += "D\t" + wideToUtf8(idVon(x.get())) + "\t" + wideToUtf8(nameVon(x.get())) + "\n"; }
            }
        }
        fwrite(out.data(), 1, out.size(), stdout); CoUninitialize(); return 0;
    }
    // "--mic-test": nur Pegel und Zustand melden, nichts senden. Endet spaetestens nach 2 Minuten von selbst.
    static int test() {
        MicCapture m; m.testlauf = true; m.start();
        for (int i = 0; i < 1200; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(100));
        m.join(); return 0;
    }
};

// "--mic-selbsttest": Steuerzeile, Mischer und Vorrat ohne Geraet pruefen
static int micSelbsttest() {
    int fehl = 0; auto pruef = [&](const char* n, bool ok) { printf("%s %s\n", ok ? "OK  " : "FEHL", n); if (!ok) ++fehl; };
    MicEinst e; pruef("Steuerzeile mit Geraet", micLies("1 0 150 0 {0.0.1.00000000}.{ab c}\r\n", e) && e.an && !e.stumm && e.laut == 150 && !e.filter && e.geraet == L"{0.0.1.00000000}.{ab c}");
    pruef("Steuerzeile ohne Geraet, Grenzen", micLies("1 1 900 1", e) && e.stumm && e.laut == 200 && e.geraet.empty()); pruef("kaputte Steuerzeile wird abgelehnt", !micLies("quatsch", e) && !micLies("", e));
    const int N = 960; std::vector<int16_t> spiel(N * 2), f; for (int i = 0; i < N * 2; ++i) spiel[i] = (int16_t)(i * 6841 % 65536 - 32768);
    std::vector<float> still(N, 0.0f), laut(N, 0.9f), sinus(N); for (int i = 0; i < N; ++i) sinus[i] = 0.25f * (float)sin(2 * 3.14159265358979 * 440 * i / 48000);
    { MicCapture m; f = spiel; m.mischen(f.data(), N); pruef("Mikrofon aus: Spielton bitgleich", f == spiel); }
    { MicMischer m; f = spiel; m.mische(f.data(), still.data(), N, 1.0f); bool ok = true; for (int i = 0; i < N * 2; ++i) if (abs(f[i] - spiel[i]) > 1) ok = false; pruef("stilles Mikrofon veraendert den Spielton nicht", ok); }
    { MicMischer m; int mx = 0; std::vector<int16_t> v(N * 2, 30000); for (int k = 0; k < 20; ++k) { f = v; m.mische(f.data(), laut.data(), N, 2.0f); for (auto x : f) mx = (std::max)(mx, abs((int)x)); } bool vorz = true; for (auto x : f) if (x <= 0) vorz = false; pruef("beides sehr laut: kein Ueberlauf", mx <= 32767 && vorz);
      bool frei = false; for (int k = 0; k < 200; ++k) { f.assign(N * 2, 1000); m.mische(f.data(), still.data(), N, 0.0f); frei = m.ruht(); } pruef("Begrenzer und Rampe kehren in Ruhe zurueck", frei && f[0] == 1000); }
    { MicMischer m; f.assign(N * 2, 0); m.mische(f.data(), laut.data(), N, 1.0f); int sprung = 0; for (int i = 1; i < N; ++i) sprung = (std::max)(sprung, abs(f[i * 2] - f[i * 2 - 2])); pruef("Einschalten ohne Knacken (Rampe)", sprung < 200 && f[N * 2 - 1] > 29000);
      f.assign(N * 2, 0); m.mische(f.data(), laut.data(), N, 0.0f); sprung = 0; for (int i = 1; i < N; ++i) sprung = (std::max)(sprung, abs(f[i * 2] - f[i * 2 - 2])); pruef("Stummschalten ohne Knacken, danach null", sprung < 200 && f[N * 2 - 1] == 0); }
    { MicVorrat v; std::vector<float> o(N); v.rein(sinus.data(), N); v.raus(o.data(), N); pruef("Vorlauf: erst 50 ms sammeln", o[100] == 0 && v.v.size() == (size_t)N);
      // Mikrofonuhr 0,5 % schneller, 10 Minuten: Verzoegerung bleibt begrenzt, keine Aussetzer
      MicVorrat w; size_t mx = 0; double soll = 0, ist = 0; for (int k = 0; k < 30000; ++k) { soll += 964.8; int n = (int)(soll - ist); ist += n; std::vector<float> p(n, 0.1f); w.rein(p.data(), n); w.raus(o.data(), N); if (k > 10) mx = (std::max)(mx, w.v.size()); } pruef("schnellere Mikrofonuhr: Verzoegerung unter 130 ms, kein Aussetzer", mx < 6240 && w.aussetzer == 0);
      MicVorrat x; soll = ist = 0; for (int k = 0; k < 3000; ++k) { soll += 955.2; int n = (int)(soll - ist); ist += n; std::vector<float> p(n, 0.1f); x.rein(p.data(), n); x.raus(o.data(), N); } printf("     langsamere Mikrofonuhr (0,5 %%): %u Aussetzer in 60 s\n", x.aussetzer); pruef("langsamere Mikrofonuhr: hoechstens alle 5 s ein Aussetzer", x.aussetzer <= 12); }
    pruef("Pegelskala", MicCapture::pegel(0) == 0 && MicCapture::pegel(1) == 100 && MicCapture::pegel(0.1f) == 66 && MicCapture::pegel(5) == 100);
    printf(fehl ? "%d FEHLER\n" : "ALLES OK\n", fehl); return fehl ? 1 : 0;
}
