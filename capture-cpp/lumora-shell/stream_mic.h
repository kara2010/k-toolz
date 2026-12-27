// Mikrofon fuer StreamToFriend, App-Seite: Steuerdatei fuer den Aufnahmehelfer (mic.h dort), Stummschalten per Knopf
// und Taste, Pegel/Zustand an die Oberflaeche, Testlauf und der kurze Hinweis ueber dem Spiel.
// Eingebunden in main.cpp direkt vor spawnChild. Ein Mikrofonproblem haelt den Stream nie auf.
#pragma once
#define WM_SHELL_HINWEIS (WM_APP + 12)   // lParam = Hinweis* (Empfaenger gibt frei)
static bool spawnChild(ChildProc& cp, const std::wstring& cmdLine, const char* logPrefix);

// ---- Kurzer Hinweis ueber dem Spiel (3 s, klickdurchlaessig, nimmt nie den Fokus) ----
enum HinweisArt { HW_LIVE, HW_MIKRO, HW_STUMM, HW_WARNUNG };
struct Hinweis { HinweisArt art; std::wstring a, b; HinweisArt artB; };
static HWND g_hinweisHwnd = nullptr;   // nur UI-Thread
static void hinweisZeichen(Gdiplus::Graphics& g, HinweisArt art, float x, float y, float s) {   // Symbol im Quadrat s
    using namespace Gdiplus;
    const Color rot(255, 240, 90, 90), gruen(255, 46, 204, 113), gelb(255, 245, 185, 66);
    if (art == HW_LIVE) { SolidBrush b(rot); g.FillEllipse(&b, x + s * .22f, y + s * .22f, s * .56f, s * .56f); return; }
    if (art == HW_WARNUNG) {
        SolidBrush b(gelb), d(Color(255, 20, 20, 24)); PointF p[3] = { { x + s * .5f, y + s * .06f }, { x + s * .98f, y + s * .92f }, { x + s * .02f, y + s * .92f } };
        g.FillPolygon(&b, p, 3); g.FillRectangle(&d, x + s * .45f, y + s * .36f, s * .1f, s * .28f); g.FillEllipse(&d, x + s * .44f, y + s * .7f, s * .12f, s * .12f); return;
    }
    const Color c = art == HW_STUMM ? rot : gruen; SolidBrush b(c); Pen p(c, s * .08f); p.SetStartCap(LineCapRound); p.SetEndCap(LineCapRound);
    GraphicsPath k; const float w = s * .3f, l = x + s * .35f; k.AddArc(l, y + s * .05f, w, w, 180, 180); k.AddArc(l, y + s * .28f, w, w, 0, 180); k.CloseFigure(); g.FillPath(&b, &k);
    g.DrawArc(&p, x + s * .22f, y + s * .18f, s * .56f, s * .54f, 0, 180); g.DrawLine(&p, x + s * .5f, y + s * .74f, x + s * .5f, y + s * .92f); g.DrawLine(&p, x + s * .34f, y + s * .92f, x + s * .66f, y + s * .92f);
    if (art == HW_STUMM) { Pen r(Color(255, 20, 20, 24), s * .2f), q(c, s * .09f); q.SetStartCap(LineCapRound); q.SetEndCap(LineCapRound); g.DrawLine(&r, x + s * .1f, y + s * .1f, x + s * .9f, y + s * .9f); g.DrawLine(&q, x + s * .1f, y + s * .1f, x + s * .9f, y + s * .9f); }
}
static std::unique_ptr<Gdiplus::Bitmap> hinweisBild(const Hinweis& h, float f) {   // f = Skalierung (1 = 96 dpi)
    using namespace Gdiplus;
    FontFamily fam(L"Segoe UI"); Font fa(&fam, 17 * f, FontStyleBold, UnitPixel), fb(&fam, 14 * f, FontStyleRegular, UnitPixel);
    Bitmap probe(1, 1, PixelFormat32bppPARGB); Graphics pg(&probe); RectF ra, rb; const StringFormat* sf = StringFormat::GenericTypographic();
    pg.MeasureString(h.a.c_str(), -1, &fa, PointF(0, 0), sf, &ra); if (!h.b.empty()) pg.MeasureString(h.b.c_str(), -1, &fb, PointF(0, 0), sf, &rb);
    const float rand = 16 * f, ico = 20 * f, icoB = 15 * f, luft = 10 * f, za = 24 * f, zb = h.b.empty() ? 0 : 21 * f;
    const float br = (std::max)(ico + luft + ra.Width, h.b.empty() ? 0.0f : ico + luft + rb.Width) + 2 * rand, ho = za + zb + 22 * f;
    auto bmp = std::make_unique<Bitmap>((INT)ceilf(br + 2), (INT)ceilf(ho + 2), PixelFormat32bppPARGB); Graphics g(bmp.get());
    g.SetSmoothingMode(SmoothingModeAntiAlias); g.SetTextRenderingHint(TextRenderingHintAntiAlias); g.Clear(Color(0, 0, 0, 0));
    GraphicsPath p; const float d = 24 * f; p.AddArc(1.0f, 1.0f, d, d, 180, 90); p.AddArc(br - d, 1.0f, d, d, 270, 90); p.AddArc(br - d, ho - d, d, d, 0, 90); p.AddArc(1.0f, ho - d, d, d, 90, 90); p.CloseFigure();
    SolidBrush bg(Color(238, 20, 20, 24)), weiss(Color(255, 245, 245, 248)), grau(Color(255, 200, 201, 212)); Pen rahmen(Color(255, 62, 64, 78), f); g.FillPath(&bg, &p); g.DrawPath(&rahmen, &p);
    const float y = 11 * f, tx = rand + ico + luft;
    hinweisZeichen(g, h.art, rand, y + (za - ico) / 2, ico); g.DrawString(h.a.c_str(), -1, &fa, PointF(tx, y + (za - ra.Height) / 2), sf, &weiss);
    if (!h.b.empty()) { if (h.artB != h.art) hinweisZeichen(g, h.artB, rand + (ico - icoB) / 2, y + za + (zb - icoB) / 2, icoB); g.DrawString(h.b.c_str(), -1, &fb, PointF(tx, y + za + (zb - rb.Height) / 2), sf, &grau); }
    return bmp;
}
static LRESULT CALLBACK hinweisProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == WM_TIMER) { KillTimer(h, 1); ShowWindow(h, SW_HIDE); return 0; }
    if (m == WM_NCHITTEST) return HTTRANSPARENT;
    if (m == WM_MOUSEACTIVATE) return MA_NOACTIVATE;
    return DefWindowProcW(h, m, w, l);
}
static void hinweisZeigen(const Hinweis& h) {   // nur UI-Thread
    if (!g_hinweisHwnd) {
        WNDCLASSW wc{}; wc.lpfnWndProc = hinweisProc; wc.hInstance = GetModuleHandleW(nullptr); wc.lpszClassName = L"KToolzHinweis"; RegisterClassW(&wc);
        g_hinweisHwnd = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT | WS_EX_LAYERED, L"KToolzHinweis", L"", WS_POPUP, 0, 0, 1, 1, nullptr, nullptr, wc.hInstance, nullptr);
        if (!g_hinweisHwnd) return;
    }
    HWND fg = GetForegroundWindow(); HMONITOR mon = fg ? MonitorFromWindow(fg, MONITOR_DEFAULTTOPRIMARY) : MonitorFromPoint({ 0, 0 }, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{ sizeof(mi) }; if (!GetMonitorInfoW(mon, &mi)) return;
    // erst auf den Zielbildschirm setzen, dann dessen Skalierung ablesen
    SetWindowPos(g_hinweisHwnd, HWND_TOPMOST, (mi.rcMonitor.left + mi.rcMonitor.right) / 2, mi.rcMonitor.top + 40, 0, 0, SWP_NOSIZE | SWP_NOACTIVATE);
    UINT dpi = GetDpiForWindow(g_hinweisHwnd); if (!dpi) dpi = 96;
    auto bmp = hinweisBild(h, dpi / 96.0f); HBITMAP hb = nullptr; if (!bmp || bmp->GetHBITMAP(Gdiplus::Color(0, 0, 0, 0), &hb) != Gdiplus::Ok) return;
    SIZE sz{ (LONG)bmp->GetWidth(), (LONG)bmp->GetHeight() }; POINT pos{ (mi.rcMonitor.left + mi.rcMonitor.right - sz.cx) / 2, mi.rcMonitor.top + MulDiv(40, dpi, 96) }, src{ 0, 0 };
    HDC s = GetDC(nullptr), dc = CreateCompatibleDC(s); HGDIOBJ alt = SelectObject(dc, hb); BLENDFUNCTION bf{ AC_SRC_OVER, 0, 255, AC_SRC_ALPHA };
    UpdateLayeredWindow(g_hinweisHwnd, s, &pos, &sz, dc, &src, 0, &bf, ULW_ALPHA); SelectObject(dc, alt); DeleteDC(dc); ReleaseDC(nullptr, s); DeleteObject(hb);
    SetWindowPos(g_hinweisHwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
    SetTimer(g_hinweisHwnd, 1, 3000, nullptr);
}
static void hinweis(HinweisArt art, const wchar_t* aDe, const wchar_t* aEn, const wchar_t* bDe = L"", const wchar_t* bEn = L"", int artB = -1) {   // jeder Thread
    if (!g_hwnd) return;
    const bool en = uiLang() == L"en"; auto* h = new Hinweis{ art, en ? aEn : aDe, en ? bEn : bDe, artB < 0 ? art : (HinweisArt)artB };
    if (!PostMessageW(g_hwnd, WM_SHELL_HINWEIS, 0, (LPARAM)h)) delete h;
}

// ---- Zustand und Steuerung ----
static std::mutex g_micMx;                       // Steuerdatei schreiben + g_micZustand/g_micStill
static std::string g_micZustand;                 // "" (unbekannt) | an | aus | weg | gesperrt - Meldung des Helfers
static bool g_micStill = false;                  // Geraet offen, aber noch nie Ton gehoert
static std::atomic<bool> g_micStumm{ false }, g_micStartHinweis{ false }, g_micTestAn{ false };
static ChildProc g_micTest;                      // Testlauf, unter g_childMx
static bool micAn() { return jv(loadSettings(), "streamMic", false); }
// Zeile der Steuerdatei: "<an> <stumm> <lautstaerke> <filter> <geraete-id>" (Gegenstueck: micLies in mic.h)
static std::string micZeileFuer(const json& s, bool stumm) {
    std::string id = jv(s, "streamMicDevice", std::string()); for (char& c : id) if ((unsigned char)c < 0x20) c = ' ';
    if (id.size() > 400) id.clear();
    const int laut = (std::max)(0, (std::min)(200, jv(s, "streamMicVolume", 100)));
    return std::string(jv(s, "streamMic", false) ? "1 " : "0 ") + (stumm ? "1 " : "0 ") + std::to_string(laut) + (jv(s, "streamMicFilter", true) ? " 1 " : " 0 ") + id;
}
static bool micSchreibe() {
    std::lock_guard<std::mutex> lk(g_micMx);
    const std::string z = micZeileFuer(loadSettings(), g_micStumm);
    for (int i = 0; i < 5; ++i) { if (writeFile(tempPath(L"k-toolz-mic.txt"), z)) return true; Sleep(20); }
    return false;
}
static json micStatus() {
    const bool an = micAn(), live = bcActive(); std::lock_guard<std::mutex> lk(g_micMx);
    return { {"an", an}, {"stumm", g_micStumm.load()}, {"live", live}, {"test", g_micTestAn.load()}, {"zustand", g_micZustand}, {"still", g_micStill}, {"obs", g_bcObs.load()} };
}
static void micMelden() { sendToUi("stream-mic-status", micStatus()); }
static void micZuruecksetzen() { { std::lock_guard<std::mutex> lk(g_micMx); g_micZustand.clear(); g_micStill = false; } g_micStumm = false; g_micStartHinweis = false; }
// Ausgabezeile des Helfers. true = verbraucht (Pegel, zehnmal je Sekunde - gehoert nicht ins Protokoll).
static bool micZeile(const std::string& line, bool test) {
    if (line.rfind("MICP ", 0) == 0) { if (g_hwnd && IsWindowVisible(g_hwnd) && !IsIconic(g_hwnd)) sendToUi("stream-mic-level", atoi(line.c_str() + 5)); return true; }
    if (line == "MIC: still" || line == "MIC: ton") { { std::lock_guard<std::mutex> lk(g_micMx); g_micStill = line == "MIC: still"; } micMelden(); return false; }
    if (line.rfind("MIC: zustand=", 0) != 0) return false;
    std::string z = line.substr(13), alt; z = z.substr(0, z.find(' '));
    { std::lock_guard<std::mutex> lk(g_micMx); alt = g_micZustand; g_micZustand = z; g_micStill = false; }
    micMelden();
    if (test || !bcActive()) return false;
    const bool fehlt = z == "weg" || z == "gesperrt";
    if (g_micStartHinweis.exchange(false)) {
        if (z == "gesperrt") hinweis(HW_LIVE, L"Stream läuft", L"Stream is live", L"Windows sperrt das Mikrofon", L"Windows blocks the microphone", HW_WARNUNG);
        else if (fehlt) hinweis(HW_LIVE, L"Stream läuft", L"Stream is live", L"Mikrofon nicht verbunden", L"Microphone not connected", HW_WARNUNG);
        else hinweis(HW_LIVE, L"Stream läuft", L"Stream is live", L"Mikrofon an", L"Microphone on", HW_MIKRO);
    } else if (fehlt && alt == "an") hinweis(HW_WARNUNG, L"Mikrofon nicht verbunden", L"Microphone not connected", L"Der Stream läuft weiter", L"The stream keeps running");
    else if (z == "an" && (alt == "weg" || alt == "gesperrt")) {
        if (g_micStumm) hinweis(HW_STUMM, L"Mikrofon stumm", L"Microphone muted"); else hinweis(HW_MIKRO, L"Mikrofon wieder verbunden", L"Microphone connected again");
    }
    return false;
}
// Stummschalten (Knopf und Taste). Gilt nur, wenn die Steuerdatei wirklich geschrieben ist - sonst glaubte man sich stumm.
static void micStummUm(bool perTaste) {
    if (!bcActive()) return;
    if (g_bcObs) { if (perTaste) hinweis(HW_WARNUNG, L"Mikrofon kommt aus OBS", L"Microphone comes from OBS", L"Dort stumm schalten", L"Mute it there"); return; }
    if (!micAn()) { if (perTaste) hinweis(HW_STUMM, L"Mikrofon aus", L"Microphone off", L"Zuschauer hören nur den Spielton", L"Viewers only hear the game"); return; }
    const bool stumm = !g_micStumm; g_micStumm = stumm;
    if (!micSchreibe()) {
        g_micStumm = !stumm; bcLogStream("mic: Steuerdatei nicht schreibbar, Stummschalten unveraendert"); micMelden();
        hinweis(HW_WARNUNG, stumm ? L"Stummschalten fehlgeschlagen" : L"Mikrofon bleibt stumm", stumm ? L"Muting failed" : L"Microphone stays muted", L"Bitte noch einmal versuchen", L"Please try again"); return;
    }
    bcLogStream(stumm ? "mic: stumm" : "mic: offen"); micMelden();
    if (!perTaste) return;
    std::string z; { std::lock_guard<std::mutex> lk(g_micMx); z = g_micZustand; }
    if (!stumm && (z == "weg" || z == "gesperrt")) hinweis(HW_WARNUNG, L"Mikrofon nicht verbunden", L"Microphone not connected", L"Der Stream läuft weiter", L"The stream keeps running");
    else if (stumm) hinweis(HW_STUMM, L"Mikrofon stumm", L"Microphone muted"); else hinweis(HW_MIKRO, L"Mikrofon an", L"Microphone on");
    sendToUi("stream-mic-sound", { {"on", !stumm} });
}
static void micTestStopp() { { std::lock_guard<std::mutex> lk(g_childMx); killChild(g_micTest); } if (g_micTestAn.exchange(false)) { { std::lock_guard<std::mutex> lk(g_micMx); g_micZustand.clear(); g_micStill = false; } micMelden(); } }
static bool micTestStart() {   // nur Pegel, es wird nichts gesendet; der Helfer endet nach 2 Minuten von selbst
    if (bcActive()) return false;
    micTestStopp(); micSchreibe();
    ChildProc cp; g_micTestAn = true;
    if (!spawnChild(cp, L"\"" + binDir() + L"\\k-toolz-capture.exe\" --mic-test", "mic: ")) { g_micTestAn = false; micMelden(); return false; }
    { std::lock_guard<std::mutex> lk(g_childMx); g_micTest = cp; }
    // Schon wieder beendet, bevor g_micTest gesetzt war: dann lief micTestEnde ins Leere
    if (WaitForSingleObject(cp.proc, 0) == WAIT_OBJECT_0) { micTestStopp(); return false; }
    micMelden(); return true;
}
static void micTestEnde(unsigned serial) {   // Ausgabe des Testlaufs zu Ende (Zeitablauf oder Absturz)
    { std::lock_guard<std::mutex> lk(g_childMx); if (g_micTest.serial != serial) return; }
    micTestStopp();
}
static json micListe() {
    json out = { {"gesperrt", false}, {"standard", ""}, {"geraete", json::array()} };
    std::istringstream ls(runCaptureOutput(L"\"" + binDir() + L"\\k-toolz-capture.exe\" --mic-list", 8000)); std::string z;
    while (std::getline(ls, z)) {
        while (!z.empty() && z.back() == '\r') z.pop_back();
        if (z == "G") out["gesperrt"] = true; else if (z.rfind("S\t", 0) == 0) out["standard"] = z.substr(2);
        else if (z.rfind("D\t", 0) == 0) { size_t t = z.find('\t', 2); if (t != std::string::npos) out["geraete"].push_back({ {"id", z.substr(2, t - 2)}, {"name", z.substr(t + 1)} }); }
    }
    return out;
}
