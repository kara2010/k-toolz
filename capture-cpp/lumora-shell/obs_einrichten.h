// StreamToFriend: OBS mit einem Klick einrichten. Nur von stream_obs.h eingebunden.
// K-Toolz legt in OBS ein eigenes Profil "K-Toolz" an (Kopie des benutzten Profils mit unseren Stream- und
// Ausgabewerten) und oeffnet OBS damit. Vorhandene Profile und Szenen werden nur gelesen, nie veraendert. OBS haelt seine
// Einstellungen im Speicher und schreibt sie beim Beenden zurueck - geschrieben wird deshalb nur, wenn OBS zu ist.
#pragma once
static const wchar_t* OBS_PROFIL = L"K-Toolz";
struct ObsOrt { std::wstring exe; int version = 0; std::wstring konfig, profile; };   // konfig = ...\obs-studio, profile = ...\basic\profiles
static std::vector<DWORD> obsPids(std::wstring* exe = nullptr) {
    std::vector<DWORD> out; DWORD eigene = 0; ProcessIdToSessionId(GetCurrentProcessId(), &eigene);
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0); if (snap == INVALID_HANDLE_VALUE) return out;
    PROCESSENTRY32W pe{ sizeof(pe) };
    for (BOOL ok = Process32FirstW(snap, &pe); ok; ok = Process32NextW(snap, &pe)) {
        DWORD sitzung = 0; if (_wcsicmp(pe.szExeFile, L"obs64.exe") || !ProcessIdToSessionId(pe.th32ProcessID, &sitzung) || sitzung != eigene) continue;
        out.push_back(pe.th32ProcessID);
        if (exe && exe->empty()) if (HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pe.th32ProcessID)) {
            wchar_t b[1024]; DWORD n = 1024; if (QueryFullProcessImageNameW(p, 0, b, &n)) *exe = b; CloseHandle(p);
        }
    }
    CloseHandle(snap); return out;
}
static bool obsDa(const std::wstring& p) { return !p.empty() && GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES; }
static std::wstring obsExeSuchen() {   // laufendes OBS, sonst Installer-Eintrag, sonst Steam
    std::wstring e; obsPids(&e); if (obsDa(e)) return e;
    for (DWORD sicht : { RRF_SUBKEY_WOW6464KEY, RRF_SUBKEY_WOW6432KEY }) {
        wchar_t b[1024] = {}; DWORD n = sizeof(b);
        if (RegGetValueW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\OBS Studio", nullptr, RRF_RT_REG_SZ | sicht, nullptr, b, &n) == ERROR_SUCCESS && b[0]) { e = std::wstring(b) + L"\\bin\\64bit\\obs64.exe"; if (obsDa(e)) return e; }
    }
    for (auto& l : lulaunch::steamLibs()) { e = (l / L"common" / L"OBS Studio" / L"bin" / L"64bit" / L"obs64.exe").wstring(); if (obsDa(e)) return e; }
    return L"";
}
static int obsHauptversion(const std::wstring& exe) {
    DWORD h = 0, n = GetFileVersionInfoSizeW(exe.c_str(), &h); if (!n) return 0;
    std::vector<BYTE> b(n); VS_FIXEDFILEINFO* v = nullptr; UINT l = 0;
    return GetFileVersionInfoW(exe.c_str(), 0, n, b.data()) && VerQueryValueW(b.data(), L"\\", (void**)&v, &l) && v ? HIWORD(v->dwFileVersionMS) : 0;
}
// ---- INI wie in OBS: "Schluessel=Wert" je Abschnitt, Rueckstriche verdoppelt, UTF-8 mit Kennung ----
struct ObsIni {
    std::vector<std::string> z; bool bom = true;
    explicit ObsIni(std::string t) {
        bom = t.empty() || t.rfind("\xEF\xBB\xBF", 0) == 0; if (!t.empty() && bom) t.erase(0, 3);
        std::istringstream is(t); std::string l; while (std::getline(is, l)) { if (!l.empty() && l.back() == '\r') l.pop_back(); z.push_back(l); }
    }
    static std::string schl(const std::string& l) { const size_t g = l.find('='); return g == std::string::npos ? "" : l.substr(0, g); }
    int kopf(const std::string& a) const { for (size_t i = 0; i < z.size(); ++i) if (z[i] == "[" + a + "]") return (int)i; return -1; }
    int finde(const std::string& a, const std::string& k) const { const int s = kopf(a); if (s < 0) return -1; for (size_t i = s + 1; i < z.size() && (z[i].empty() || z[i][0] != '['); ++i) if (schl(z[i]) == k) return (int)i; return -1; }
    std::string roh(const std::string& a, const std::string& k) const { const int i = finde(a, k); return i < 0 ? "" : z[i].substr(k.size() + 1); }
    std::string wert(const std::string& a, const std::string& k) const { std::string r = roh(a, k), o; for (size_t i = 0; i < r.size(); ++i) { if (r[i] == '\\' && i + 1 < r.size() && r[i + 1] == '\\') ++i; o += r[i]; } return o; }
    void setzeRoh(const std::string& a, const std::string& k, const std::string& v) {
        const int i = finde(a, k); if (i >= 0) { z[i] = k + "=" + v; return; }
        int s = kopf(a); if (s < 0) { if (!z.empty() && !z.back().empty()) z.push_back(""); z.push_back("[" + a + "]"); s = (int)z.size() - 1; }
        z.insert(z.begin() + s + 1, k + "=" + v);
    }
    void weg(const std::string& a) { const int s = kopf(a); if (s < 0) return; size_t e = s + 1; while (e < z.size() && (z[e].empty() || z[e][0] != '[')) ++e; z.erase(z.begin() + s, z.begin() + e); }
    std::string text() const { std::string t = bom ? "\xEF\xBB\xBF" : ""; for (auto& l : z) t += l + "\r\n"; return t; }
};
static ObsOrt obsOrt() {
    ObsOrt o; o.exe = obsExeSuchen(); if (o.exe.empty()) return o;
    o.version = obsHauptversion(o.exe);
    std::wstring wurzel = o.exe; for (int i = 0; i < 3; ++i) { const size_t p = wurzel.find_last_of(L"\\/"); if (p != std::wstring::npos) wurzel.erase(p); }
    bool tragbar = false; for (const wchar_t* f : { L"portable_mode", L"obs_portable_mode", L"portable_mode.txt", L"obs_portable_mode.txt" }) tragbar = tragbar || obsDa(wurzel + L"\\" + f);
    const std::wstring ab = tragbar ? wurzel + L"\\config" : knownFolder(L"APPDATA", FOLDERID_RoamingAppData);
    std::wstring k = ab, p = ab;
    if (o.version >= 31) {   // seit 31 lassen sich die Ordner verlegen
        const ObsIni g(readFile(ab + L"\\obs-studio\\global.ini")); const std::wstring gk = widen(g.wert("Locations", "Configuration")), gp = widen(g.wert("Locations", "Profiles"));
        if (obsDa(gk)) k = gk; if (obsDa(gp)) p = gp;
    }
    o.konfig = k + L"\\obs-studio"; o.profile = p + L"\\obs-studio\\basic\\profiles"; return o;
}
static std::wstring obsNutzerIni(const ObsOrt& o) {   // user.ini gibt es seit 31; nach einem Update von aelteren Fassungen entsteht sie erst beim naechsten Start
    const std::wstring u = o.konfig + L"\\user.ini", g = o.konfig + L"\\global.ini";
    return o.version >= 31 && (obsDa(u) || !obsDa(g)) ? u : g;
}
// Ordner unseres Profils. OBS erkennt Profile am Namen in der basic.ini und laesst im Ordnernamen den Bindestrich weg.
static std::wstring obsProfilOrdner(const ObsOrt& o) {
    std::error_code ec;
    for (std::filesystem::directory_iterator it(o.profile, ec), ende; !ec && it != ende; it.increment(ec))
        if (it->is_directory(ec) && ObsIni(readFile(it->path().wstring() + L"\\basic.ini")).wert("General", "Name") == narrow(OBS_PROFIL)) return it->path().wstring();
    std::wstring p = o.profile + L"\\KToolz"; for (int n = 2; obsDa(p + L"\\basic.ini"); ++n) p = o.profile + L"\\KToolz" + std::to_wstring(n);
    return p;
}
static std::string obsUrl() { return "http://127.0.0.1:" + std::to_string(OBS_PORT) + "/whip"; }
static bool obsProfilPasst(const std::wstring& ordner) {   // sendet dieses Profil an uns, mit dem gueltigen Schluessel?
    const json j = json::parse(readFile(ordner + L"\\service.json"), nullptr, false);
    if (!j.is_object() || jv(j, "type", std::string()) != "whip_custom" || !j.contains("settings") || !j["settings"].is_object()) return false;
    return jv(j["settings"], "server", std::string()).find(":" + std::to_string(OBS_PORT) + "/whip") != std::string::npos && jv(j["settings"], "bearer_token", std::string()) == obsToken();
}
static json obsProgramm() {   // Zustand fuer die Oberflaeche
    const ObsOrt o = obsOrt(); if (o.exe.empty()) return { {"da", false} };
    const std::wstring akt = widen(ObsIni(readFile(obsNutzerIni(o))).wert("Basic", "ProfileDir"));
    const bool aktiv = !akt.empty() && obsProfilPasst(o.profile + L"\\" + akt);
    return { {"da", true}, {"alt", o.version > 0 && o.version < 30}, {"laeuft", !obsPids().empty()}, {"aktiv", aktiv}, {"fertig", aktiv || obsProfilPasst(obsProfilOrdner(o))} };
}
// Profilinhalt aus dem bisherigen Profil (leer = noch keins) und den Werten von K-Toolz. Reine Rechnung, ohne Dateien.
static std::string obsProfilIni(const std::string& alt, const std::string& encoder, int hoehe, int fps, int schirmB, int schirmH) {
    ObsIni i(alt);
    // Konten (Twitch, YouTube ...) und deren Fenster bleiben im bisherigen Profil
    for (const char* a : { "Auth", "Twitch", "Restream", "YouTube", "Panels" }) i.weg(a);
    i.setzeRoh("General", "Name", narrow(OBS_PROFIL));
    if (i.roh("Output", "Mode") != "Advanced")   // Aufnahme-Einstellungen des einfachen Modus mitnehmen
        for (auto& [von, nach] : std::vector<std::pair<const char*, const char*>>{ {"FilePath", "RecFilePath"}, {"RecFormat2", "RecFormat2"}, {"RecRB", "RecRB"}, {"RecRBTime", "RecRBTime"}, {"RecRBSize", "RecRBSize"} })
            if (!i.roh("SimpleOutput", von).empty()) i.setzeRoh("AdvOut", nach, i.roh("SimpleOutput", von));
    i.setzeRoh("Output", "Mode", "Advanced"); i.setzeRoh("Output", "DelayEnable", "false");
    for (auto& [k, v] : std::vector<std::pair<const char*, std::string>>{ {"Encoder", encoder}, {"AudioEncoder", "ffmpeg_opus"}, {"TrackIndex", "1"}, {"ApplyServiceSettings", "true"}, {"UseRescale", "false"}, {"RescaleFilter", "0"} }) i.setzeRoh("AdvOut", k, v);
    for (auto& [k, v] : std::vector<std::pair<const char*, const char*>>{ {"IgnoreRecommended", "false"}, {"EnableMultitrackVideo", "false"}, {"WHIPSimulcastTotalLayers", "1"} }) i.setzeRoh("Stream1", k, v);
    // H.264 im Browser: 8 Bit 4:2:0 ohne HDR; Opus im Livestream: Stereo mit 48 kHz
    for (auto& [k, v] : std::vector<std::pair<const char*, const char*>>{ {"ColorFormat", "NV12"}, {"ColorSpace", "709"}, {"ColorRange", "Partial"} }) i.setzeRoh("Video", k, v);
    i.setzeRoh("Audio", "SampleRate", "48000"); i.setzeRoh("Audio", "ChannelSetup", "Stereo");
    // Leinwand bleibt (darauf sind die Szenen gebaut), nur die Ausgabe richtet sich nach K-Toolz. OBS selbst gibt 720p mit 30 fps vor.
    int b = atoi(i.roh("Video", "BaseCX").c_str()), h = atoi(i.roh("Video", "BaseCY").c_str());
    if (b < 32 || h < 32) { b = schirmB; h = schirmH; i.setzeRoh("Video", "BaseCX", std::to_string(b)); i.setzeRoh("Video", "BaseCY", std::to_string(h)); }
    int ab = b, ah = h; if (hoehe > 0 && hoehe < h) { ah = hoehe; ab = (int)((long long)b * hoehe / h); }
    i.setzeRoh("Video", "OutputCX", std::to_string(ab & ~3)); i.setzeRoh("Video", "OutputCY", std::to_string(ah & ~1));
    const bool ueblich = fps == 30 || fps == 60;
    i.setzeRoh("Video", "FPSType", ueblich ? "0" : "1"); i.setzeRoh("Video", ueblich ? "FPSCommon" : "FPSInt", std::to_string(fps));
    return i.text();
}
static std::string obsEncoderName(const std::string& unser, int version) {
    if (unser == "x264") return "obs_x264";
    if (unser.find("amf") != std::string::npos) return "h264_texture_amf";
    if (unser.find("qsv") != std::string::npos) return "obs_qsv11_v2";
    return version >= 31 ? "obs_nvenc_h264_tex" : "jim_nvenc";
}
static bool obsProfilSchreiben(const ObsOrt& o, bool neu) {
    const std::wstring ziel = obsProfilOrdner(o); const json s = loadSettings();
    std::error_code ec; std::filesystem::create_directories(ziel, ec); if (ec) return false;
    if (neu || !obsDa(ziel + L"\\basic.ini") || !obsDa(ziel + L"\\streamEncoder.json")) {
        const std::wstring nutzer = obsNutzerIni(o); const std::string nutzerText = readFile(nutzer);
        const std::wstring akt = widen(ObsIni(nutzerText).wert("Basic", "ProfileDir"));
        std::string alt = akt.empty() ? "" : readFile(o.profile + L"\\" + akt + L"\\basic.ini");
        const std::string q = jv(s, "streamQuality", std::string("1080")); const int hoehe = q == "720" || q == "1080" || q == "1440" ? atoi(q.c_str()) : 0;
        DEVMODEW dm{}; dm.dmSize = sizeof(dm); int sb = 1920, sh = 1080; if (EnumDisplaySettingsW(nullptr, ENUM_CURRENT_SETTINGS, &dm) && dm.dmPelsWidth && dm.dmPelsHeight) { sb = (int)dm.dmPelsWidth; sh = (int)dm.dmPelsHeight; }
        const std::string enc = obsEncoderName(bcShellEncoder("x264"), o.version);
        if (!writeFile(ziel + L"\\basic.ini", obsProfilIni(alt, enc, hoehe, jv(s, "streamFps", 60), sb, sh))) return false;
        if (!writeFile(ziel + L"\\streamEncoder.json", json({ {"rate_control", "CBR"}, {"bitrate", (std::max)(1000, jv(s, "streamUploadKbit", 8000))}, {"keyint_sec", 1}, {"bf", 0} }).dump())) return false;
        // OBS noch nie geoeffnet: sein Einrichtungsassistent wuerde dieses Profil ueberschreiben
        if (!obsDa(nutzer)) writeFile(nutzer, "\xEF\xBB\xBF[General]\r\nFirstRun=true\r\n");
        bcLogStream("obs: Profil angelegt (" + enc + ", OBS " + std::to_string(o.version) + ")");
    }
    return writeFile(ziel + L"\\service.json", json({ {"type", "whip_custom"}, {"settings", { {"service", "WHIP"}, {"server", obsUrl()}, {"bearer_token", obsToken()} }} }).dump());
}
// OBS regulaer schliessen (wie das X im Fenster), nie hart beenden. Ist dort noch ein Fenster offen, wartet K-Toolz, bis es zu ist.
static bool obsSchliessen() {
    struct F { std::vector<DWORD> pids; std::vector<HWND> haupt; int offen; bool sichtbar; };
    auto lage = []() { F f{ obsPids(), {}, 0, false }; EnumWindows([](HWND h, LPARAM l) -> BOOL { auto* f = (F*)l; DWORD p = 0; GetWindowThreadProcessId(h, &p);
        if (std::find(f->pids.begin(), f->pids.end(), p) == f->pids.end()) return TRUE;
        wchar_t t[64] = {}; GetWindowTextW(h, t, 64); if (IsWindowVisible(h)) ++f->offen; if (!wcsncmp(t, L"OBS ", 4) && !GetWindow(h, GW_OWNER)) { f->haupt.push_back(h); if (IsWindowVisible(h)) f->sichtbar = true; } return TRUE; }, (LPARAM)&f); return f; };
    F f = lage(); auto zu = [](const F& x) { bool ging = false; for (HWND h : x.haupt) ging = PostMessageW(h, WM_CLOSE, 0, 0) || ging; return ging; };
    if (!zu(f)) return obsPids().empty();   // kein Fenster oder OBS laeuft mit Adminrechten: das kann nur der Nutzer schliessen
    int offen = f.offen; bool nochmal = true; const ULONGLONG t0 = GetTickCount64(); bool gemeldet = false;
    while (GetTickCount64() - t0 < 120000) {
        Sleep(250); f = lage(); if (f.pids.empty()) return true;
        if (!gemeldet && GetTickCount64() - t0 > 5000) { gemeldet = true; sendToUi("obs-einrichten", { {"stand", "fenster"} }); }
        if (f.offen < offen && f.sichtbar && GetTickCount64() - t0 > 1500) {   // Rueckfrage oder Dialog in OBS wurde geschlossen: einmal erneut schliessen
            if (!nochmal) { for (int i = 0; i < 20 && !obsPids().empty(); ++i) Sleep(250); return obsPids().empty(); }
            nochmal = false; Sleep(300); zu(lage());
        }
        offen = f.offen;
    }
    return false;
}
// Ergebnis: ok | fehlt | alt | live | laeuft (erst nachfragen) | offen (OBS wurde nicht geschlossen) | schreiben | start
static std::string obsEinrichten(bool darfSchliessen, bool neu) {
    static std::mutex mx; std::unique_lock<std::mutex> lk(mx, std::try_to_lock); if (!lk.owns_lock()) return "beschaeftigt";
    ObsOrt o = obsOrt(); if (o.exe.empty()) return "fehlt"; if (o.version && o.version < 30) return "alt";
    if (!obsPids().empty()) {
        if (!darfSchliessen) return "laeuft";
        { std::lock_guard<std::mutex> l(g_obsMx); if (!g_obsId.empty()) return "live"; }
        sendToUi("obs-einrichten", { {"stand", "schliessen"} });
        if (!obsSchliessen()) { bcLogStream("obs: Einrichten abgebrochen, OBS blieb offen"); return "offen"; }
        Sleep(500);
    }
    const json p = obsProgramm(); const bool eigenes = obsProfilPasst(obsProfilOrdner(o));
    if ((neu || !jv(p, "fertig", false)) && !obsProfilSchreiben(o, neu)) { bcLogStream("obs: Profil nicht schreibbar"); return "schreiben"; }
    std::wstring cmd = L"\"" + o.exe + L"\"" + (eigenes || neu || !jv(p, "fertig", false) ? std::wstring(L" --profile \"") + OBS_PROFIL + L"\"" : L"");
    std::vector<wchar_t> c(cmd.begin(), cmd.end()); c.push_back(0); STARTUPINFOW si{ sizeof(si) }; PROCESS_INFORMATION pi{};
    if (!CreateProcessW(o.exe.c_str(), c.data(), nullptr, nullptr, FALSE, 0, nullptr, o.exe.substr(0, o.exe.find_last_of(L"\\/")).c_str(), &si, &pi)) { bcLogStream("obs: OBS startet nicht (" + std::to_string(GetLastError()) + ")"); return "start"; }
    AllowSetForegroundWindow(pi.dwProcessId); CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
    bcLogStream("obs: OBS eingerichtet und geoeffnet"); return "ok";
}
