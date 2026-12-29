// lumora-shell (Phase-0-PoC des Electron-Ausstiegs): kleine native C++/Win32-Shell,
// die das ECHTE Lumora-UI (index.html/styles.css, unveraendert) im System-WebView2
// rendert - ohne gebuendeltes Chromium, ohne Node. Ein injizierter Shim faengt
// require('electron') ab und leitet ipcRenderer ueber window.chrome.webview an die
// Shell; als Roundtrip-Beweis beantwortet sie 'get-app-settings' mit den ECHTEN
// App-Einstellungen (%APPDATA%\lumora\app-settings.json) und 'shell-open-external'
// per ShellExecute. Alle anderen Kanaele antworten mit null (Promises haengen
// nicht); die Modul-Implementierungen folgen in Phase 2.
// Aufruf: lumora-shell [--appdir <Ordner mit index.html>]   (Default: aktuelles Verzeichnis)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <windowsx.h>
#include <dwmapi.h>   // runde Fensterecken (Tuersteher-Fenster)
#include <shellapi.h>
#include <shobjidl.h>
#include <objidl.h>
#include <gdiplus.h>
#include <dxgi1_4.h>
#include <dxgi1_5.h>
#include <d3d11.h>
#pragma comment(lib, "d3d11.lib")
#include <dcomp.h>
#pragma comment(lib, "dcomp.lib")
#include <bcrypt.h>
#include <pdh.h>
#pragma comment(lib, "pdh.lib")
#include <Xinput.h>
#include <timeapi.h>
#pragma comment(lib, "xinput9_1_0.lib")
#pragma comment(lib, "winmm.lib")
#include <ctime>
#include <cmath>
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "bcrypt.lib")
#include <wrl.h>
#include <string>
#include <vector>
#include <fstream>
#include <sstream>
#include "WebView2.h"
#include "json.hpp"
#include "json_safe.h"
#include "sprache.h"
#include "scan_games.h"
#include "artwork.h"
#include "launch_game.h"
#include "http_server.h"
#include "../lumora-relay/http_mini.h"   // kleiner Server nur fuer 127.0.0.1 (OBS-Eingang, s. stream_obs.h)
#include "ip_cert.h"
#include "upnp.h"
#include "osd_broker.h"
#include "update_components.h"
#include "osd_rtss.h"
#include "osd_adl.h"
#include "group_lan.h"
#include "router_hints.h"
#include "input_bridge.h"
#include <thread>
#include <mutex>
#include <map>
#include <unordered_map>
#include <set>
#include <atomic>
#include <random>
#pragma comment(lib, "gdiplus.lib")

// Antworten aus Worker-Threads muessen vom UI-Thread gepostet werden (WebView2-Regel):
// Worker verpackt das fertige Antwort-JSON und stellt es per PostMessage zu.
#define WM_SHELL_REPLY (WM_APP + 1)

using Microsoft::WRL::Callback;
using Microsoft::WRL::ComPtr;
using nlohmann::json;

static ComPtr<ICoreWebView2Controller> g_controller;
static void placeWebView(HWND h);   // (weiter unten definiert; von showMainWindow gebraucht)
static ComPtr<ICoreWebView2> g_webview;
static std::wstring g_appDir;
static HWND g_hwnd = nullptr;

// require('electron')-Shim: ipcRenderer.invoke/send/on ueber window.chrome.webview.
// invoke korreliert Antworten ueber eine laufende id; on-Listener werden von der Shell
// per {"channel":...,"payload":...} bedient (Push-Richtung, ab Phase 2 genutzt).
static const wchar_t* SHIM_JS = LR"JS(
(() => {
  const pending = new Map(); let seq = 0; const listeners = {};
  window.chrome.webview.addEventListener('message', (e) => {
    const d = e.data;
    if (d && d.id && pending.has(d.id)) { const p = pending.get(d.id); pending.delete(d.id); p.resolve(d.result); }
    else if (d && d.channel) { const as = Array.isArray(d.payloads) ? d.payloads : [d.payload]; (listeners[d.channel] || []).forEach((f) => { try { f({}, ...as) } catch {} }); }
  });
  const syncGet = (u) => { try { const x = new XMLHttpRequest(); x.open('GET', u + '?t=' + Date.now(), false); x.send(); return x.status === 200 ? x.responseText : null; } catch (e) { return null; } };
  const ipcRenderer = {
    invoke: (channel, ...args) => new Promise((resolve) => { const id = ++seq; pending.set(id, { resolve }); window.chrome.webview.postMessage({ id, channel, args }); }),
    send: (channel, ...args) => window.chrome.webview.postMessage({ id: 0, channel, args }),
    // sendSync-Emulation: Datendateien synchron ueber das data.lumora-Mapping (lokal).
    sendSync: (channel) => {
      if (channel === 'load-games-sync') return syncGet('https://data.k-toolz/games.json');
      if (channel === 'load-prefs-sync') return syncGet('https://data.k-toolz/prefs.json');
      if (channel === 'get-app-identity-sync') return syncGet('https://data.k-toolz/identity.json');   // Module + Anzeigename synchron: Reiter stehen vor dem ersten Bild
      if (channel === 'get-version-sync') return '%SHELL_VERSION%';
      return null;
    },
    on: (channel, fn) => { (listeners[channel] = listeners[channel] || []).push(fn); },
    removeAllListeners: (channel) => { delete listeners[channel]; },
  };
  window.require = (m) => (m === 'electron')
    ? { ipcRenderer, shell: { openExternal: (u) => ipcRenderer.invoke('shell-open-external', u) } }
    : {};
})();
)JS";

static std::string readFile(const std::wstring& p) {
    std::ifstream f(p, std::ios::binary); if (!f) return "";
    std::ostringstream ss; ss << f.rdbuf(); return ss.str();
}
// Wie readFile, unterscheidet aber "Datei gibt es nicht" (Erststart) von "Datei da, aber gerade
// nicht oeffenbar" (Virenscanner/Indexer haelt sie). readFile liefert in beiden Faellen "" - wer
// daraus "Erststart" schloss, ueberschrieb die echte Datei mit Werkswerten.
// zustand: 0 = Inhalt gelesen, 1 = Datei fehlt, 2 = vorhanden, aber nicht oeffenbar, 3 = vorhanden, 0 Byte.
// Nicht oeffenbar: bis zu 5x mit 40 ms Abstand erneut versuchen.
static std::string readFileZustand(const std::wstring& p, int& zustand) {
    for (int i = 0; ; ++i) {
        std::ifstream f(p, std::ios::binary);
        if (f) {
            std::ostringstream ss; ss << f.rdbuf(); std::string raw = ss.str();
            zustand = raw.empty() ? 3 : 0; return raw;
        }
        DWORD a = GetFileAttributesW(p.c_str());
        if (a == INVALID_FILE_ATTRIBUTES) {
            DWORD e = GetLastError();
            if (e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND) { zustand = 1; return ""; }
        }
        if (i >= 5) { zustand = 2; return ""; }
        Sleep(40);
    }
}
static void bcLogStream(const std::string& msg);       // Definition beim Streaming-Modul
// Thread mit Fangnetz: eine C++-Ausnahme, die aus einem std::thread entweicht, beendet den
// ganzen Prozess (std::terminate). Alle Hintergrund-Threads der Shell starten deshalb hierueber;
// die Ausnahme wird protokolliert, der Thread endet, die App laeuft weiter.
// Rueckgabe IMMER .detach()en oder aufheben: ein fallengelassener std::thread ruft std::terminate - so brach
// der Testbuild vom 15.12. bei jedem Start ab. [[nodiscard]] + /we4834 machen das zum Baufehler.
template <class F> [[nodiscard]] static std::thread fadenStart(F f) {
    return std::thread([f = std::move(f)]() mutable {
        try { f(); }
        catch (const std::exception& ex) { bcLogStream(std::string("thread: Ausnahme abgefangen: ") + ex.what()); }
        catch (...) { bcLogStream("thread: unbekannte Ausnahme abgefangen"); }
    });
}
static std::string narrow(const std::wstring& w);      // Definition weiter unten
// Zielordner sicherstellen. GRUNDFEHLER seit dem nativen Umbau: dataDir() liefert nur
// einen Pfad - ANGELEGT hat %APPDATA%\lumora niemand. Die Electron-Version tat das
// automatisch, die native Version verliess sich stillschweigend darauf, dass er schon
// da ist. Auf jedem Rechner OHNE Electron-Vorgeschichte (oder nachdem der Ordner
// entfernt wurde) schlug damit JEDER Schrieb mit ERROR_PATH_NOT_FOUND fehl:
// Einstellungen wurden nicht gespeichert, games.json blieb leer -> Spielsuche bei
// jedem Start. Genau die Symptome des gemeldeten Anwender-Falls.
// Hier zentral statt an ~30 Aufrufstellen: writeFile ist der einzige Schreibweg.
static void ensureParentDir(const std::wstring& p) {
    size_t sl = p.find_last_of(L'\\');
    if (sl == std::wstring::npos) return;
    std::wstring dir = p.substr(0, sl);
    DWORD a = GetFileAttributesW(dir.c_str());
    if (a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY)) return;   // schon da (Normalfall, ein Syscall)
    SHCreateDirectoryExW(nullptr, dir.c_str(), nullptr);   // legt auch Zwischenebenen an
}
// Datei vorhanden, beim ERSTEN Lesen aber nicht lesbar/defekt (kein guter Stand im Speicher):
// dann liefert loadSettings {} - wer das zurueckschriebe, loeschte alle Einstellungen. writeFile
// verweigert app-settings.json, bis ein Lesen gelingt (gesetzt/geloescht in loadSettings).
static std::atomic<bool> g_settingsUnlesbar{ false };
static std::wstring settingsPath();
static bool writeFile(const std::wstring& p, const std::string& data) {
    if (g_settingsUnlesbar && p == settingsPath()) { bcLogStream("writeFile ABGELEHNT: app-settings.json war beim Lesen gesperrt/defekt (Schutz vor Ueberschreiben mit Leerstand)"); return false; }
    // Leerer oder wurzelrelativer Zielpfad (dataDir gab "" zurueck, weil weder %APPDATA%
    // noch SHGetKnownFolderPath griff): NICHT schreiben - sonst landet die Datei im
    // Laufwerks-Root. Lieber ein sauberer Fehlschlag mit Logzeile.
    if (p.size() < 4 || p[1] != L':') { bcLogStream("writeFile ABGELEHNT (kein absoluter Pfad): " + narrow(p)); return false; }
    ensureParentDir(p);
    // ATOMAR: erst nach <ziel>.neu schreiben, dann per MoveFileEx ueber das Original
    // schieben. Vorher ging trunc+write DIREKT ins Ziel - die Datei wurde also zuerst
    // GELEERT und dann gefuellt: ein Absturz oder ein vom Virenscanner blockierter
    // Schreibzugriff mittendrin hinterliess eine leere/halbe app-settings.json bzw.
    // games.json (Anwenderfall: Einstellungen "verschwinden", Spielsuche bei jedem
    // Start). Jetzt bleibt das Original bei JEDEM Fehlschlag unangetastet.
    // Fehlschlaege landen mit Windows-Fehlercode im Log - der Rueckgabewert wird von
    // praktisch allen Aufrufern ignoriert, ohne Logzeile war ein kaputter Datenordner
    // unsichtbar (binaer = UTF-8 OHNE BOM; BOM = JSON-Datenverlust-Falle!).
    // Serialisiert: writeFile wird aus UI- und Worker-Threads gerufen; zwei gleichzeitige Schreiber
    // auf dasselbe Ziel teilten sich sonst die Zwischendatei <ziel>.neu (verschraenkter Inhalt bzw.
    // ein Mover verschiebt die halbe Datei des anderen).
    static std::mutex s_writeMx;
    std::lock_guard<std::mutex> lk(s_writeMx);
    std::wstring tmp = p + L".neu";
    {
        std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
        if (!f) { bcLogStream("writeFile FEHLGESCHLAGEN (open) err=" + std::to_string(GetLastError()) + " pfad=" + narrow(p)); return false; }
        f.write(data.data(), (std::streamsize)data.size());
        f.flush();
        if (!f) { bcLogStream("writeFile FEHLGESCHLAGEN (write) err=" + std::to_string(GetLastError()) + " pfad=" + narrow(p)); f.close(); DeleteFileW(tmp.c_str()); return false; }
    }
    // Ziel gerade von einem Leser oder Virenscanner gehalten: kurz warten und wiederholen
    bool da = false;
    for (int v = 0; v < 6 && !da; ++v) {
        if (v) Sleep(25);
        da = MoveFileExW(tmp.c_str(), p.c_str(), MOVEFILE_REPLACE_EXISTING) != 0;
        if (!da && GetLastError() != ERROR_ACCESS_DENIED && GetLastError() != ERROR_SHARING_VIOLATION) break;
    }
    if (!da) {
        bcLogStream("writeFile FEHLGESCHLAGEN (move) err=" + std::to_string(GetLastError()) + " pfad=" + narrow(p));
        DeleteFileW(tmp.c_str());
        return false;
    }
    return true;
}
static std::wstring widen(const std::string& s) {
    if (s.empty()) return L"";
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0);
    std::wstring w(n, 0); MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), &w[0], n); return w;
}
static std::string narrow(const std::wstring& w) {
    if (w.empty()) return "";
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n, 0); WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), &s[0], n, nullptr, nullptr); return s;
}

// --- Modul: Einstellungen/Daten (gleiche Dateien wie die Electron-App -> Parallelbetrieb) ---
// Bekannten Windows-Ordner robust holen: erst die Umgebungsvariable (schnell, im
// Normalfall gesetzt), sonst SHGetKnownFolderPath (verlaesslich, unabhaengig von der
// Umgebung). GRUND: war %APPDATA% leer (Dienst-/Task-Kontext, kaputtes Profil), lieferte
// die reine env-Variante "\lumora" - den WURZELORDNER des aktuellen Laufwerks. Dorthin
// wurden dann Einstellungen geschrieben (auf C:\ ohne Adminrecht = stiller Fehlschlag).
static std::wstring knownFolder(const wchar_t* envName, REFKNOWNFOLDERID fid) {
    wchar_t buf[MAX_PATH] = {};
    if (GetEnvironmentVariableW(envName, buf, MAX_PATH) > 0 && buf[0]) return buf;
    PWSTR p = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(fid, 0, nullptr, &p)) && p) {
        std::wstring r = p; CoTaskMemFree(p); return r;
    }
    return L"";   // beide Wege gescheitert (praktisch unmoeglich) - Aufrufer schreibt nichts nach ""
}
// Datenordner: %APPDATA%\K-Toolz. Bis der einmalige Umzug aus dem alten Ordner %APPDATA%\lumora
// gelungen ist (migrateDataDir beim Start), bleibt der alte in Gebrauch - nie zwei halbe Staende.
static std::wstring dataDir() {
    std::wstring appdata = knownFolder(L"APPDATA", FOLDERID_RoamingAppData);
    if (appdata.empty()) return L"";   // "" -> ensureParentDir/writeFile brechen sauber ab statt ins Laufwerks-Root zu schreiben
    std::wstring neu = appdata + L"\\K-Toolz", alt = appdata + L"\\lumora";
    if (GetFileAttributesW(neu.c_str()) == INVALID_FILE_ATTRIBUTES && GetFileAttributesW(alt.c_str()) != INVALID_FILE_ATTRIBUTES) return alt;
    return neu;
}
// WebView2-Profil aller Fenster der App (vorher %LOCALAPPDATA%\lumora-shell; der Installer raeumt den alten Ordner).
// Inhalt ist nur Browser-Cache + Sprach-Zwischenspeicher - die Sprache selbst steht in app-settings.json.
static std::wstring webviewDataDir() {
    std::wstring p = knownFolder(L"LOCALAPPDATA", FOLDERID_LocalAppData) + L"\\K-Toolz\\WebView2";
    SHCreateDirectoryExW(nullptr, p.c_str(), nullptr);
    return p;
}
static std::wstring settingsPath() { return dataDir() + L"\\app-settings.json"; }
// Letzter fehlerfrei gelesener Stand. Ohne ihn wurde ein LESE-Aussetzer (Virenscanner
// haelt die Datei kurz, Datei defekt) zu DAUERHAFTEM Datenverlust: loadSettings lieferte
// still {}, der naechste set-app-settings mergte seinen einen Schluessel hinein und
// schrieb das fast leere Objekt zurueck - alle uebrigen Einstellungen weg.
static std::mutex g_settingsCacheMx;
static json g_settingsCache = nullptr;
static ULONGLONG g_settingsFailLogAt = 0;   // Log-Drossel (loadSettings laeuft sehr oft)
static json loadSettings() {
    int zustand = 0;
    std::string raw = readFileZustand(settingsPath(), zustand);
    json j = json::parse(raw, nullptr, false);
    std::lock_guard<std::mutex> lk(g_settingsCacheMx);
    if (j.is_object()) { g_settingsCache = j; g_settingsUnlesbar = false; return j; }
    if (g_settingsCache.is_object()) {
        ULONGLONG now = GetTickCount64();
        if (now - g_settingsFailLogAt > 60000) {
            g_settingsFailLogAt = now;
            bcLogStream(std::string("loadSettings: Datei ") + (raw.empty() ? "nicht lesbar/leer" : "DEFEKT") + " -> letzter guter Stand (" + std::to_string(g_settingsCache.size()) + " Schluessel)");
        }
        return g_settingsCache;
    }
    if (zustand == 2) {   // vorhanden, aber gesperrt, und noch kein guter Stand im Speicher -> nicht ueberschreiben
        ULONGLONG now = GetTickCount64();
        if (now - g_settingsFailLogAt > 60000) { g_settingsFailLogAt = now; bcLogStream("loadSettings: Datei gesperrt, kein Stand im Speicher -> Schreiben gesperrt, bis Lesen gelingt"); }
        g_settingsUnlesbar = true;
    } else if (zustand == 0 || zustand == 3) {   // defekt oder 0 Byte: beiseitelegen, dann wie Erststart
        MoveFileExW(settingsPath().c_str(), (settingsPath() + L".defekt").c_str(), MOVEFILE_REPLACE_EXISTING);
        bcLogStream(std::string("loadSettings: Datei ") + (zustand == 3 ? "leer" : "DEFEKT") + " -> als app-settings.json.defekt beiseitegelegt");
        g_settingsUnlesbar = false;
    }
    return json::object();   // Erststart: Datei existiert wirklich noch nicht
}
// json -> Text OHNE Ausnahme bei ungueltigem UTF-8 (ersetzt durch U+FFFD). nlohmann 3.12 wirft in
// dump() standardmaessig (error_handler strict) - in einem Worker-Thread ohne try war das ein
// std::terminate der ganzen App (Pruefbericht 05.12.2026: abgeschnittene Namen, Zuschauer-Texte).
static std::string jdump(const json& j, int indent = -1) {
    return j.dump(indent, ' ', false, json::error_handler_t::replace);
}
// Lesen-Aendern-Schreiben von app-settings.json serialisieren. Die Schreibstellen liegen in UI- UND
// Worker-Threads (Streaming, Einrichtung, Komponenten-Update); ohne Sperre konnte ein Thread den
// Stand des anderen mit seiner aelteren Kopie ueberschreiben (verlorene Aenderung).
static std::recursive_mutex g_settingsRmwMx;
template<class F> static json settingsAendern(F&& f) {
    std::lock_guard<std::recursive_mutex> lk(g_settingsRmwMx);
    json s = loadSettings(); f(s); writeFile(settingsPath(), jdump(s, 2)); return s;
}
static bool g_ohneEinstellungenGestartet = false;   // Erstinstallation (app-settings.json fehlte beim Start)
// Produkt-Version aus der eigenen VersionInfo (fuer get-version-sync im Shim).
static std::string shellVersion() {
    wchar_t exe[MAX_PATH] = {}; GetModuleFileNameW(nullptr, exe, MAX_PATH);
    DWORD h = 0, sz = GetFileVersionInfoSizeW(exe, &h); if (!sz) return "0.0.0";
    std::string buf(sz, 0);
    if (!GetFileVersionInfoW(exe, 0, sz, &buf[0])) return "0.0.0";
    VS_FIXEDFILEINFO* ffi = nullptr; UINT len = 0;
    if (!VerQueryValueW(buf.data(), L"\\", (void**)&ffi, &len) || !ffi) return "0.0.0";
    return std::to_string(HIWORD(ffi->dwProductVersionMS)) + "." + std::to_string(LOWORD(ffi->dwProductVersionMS)) + "." + std::to_string(HIWORD(ffi->dwProductVersionLS));
}
// ---- K-Toolz-Identitaet ----------------------------------------------------------
// Fuenf Module, ein Binary. 'activeModules' (app-settings.json) bestimmt Reiter und
// Hintergrundarbeit (Schritt 2 des Umbaus) sowie den ANZEIGENAMEN: genau ein aktives
// Modul -> Produktname + Produkt-Icon (Fenster, Tray, Titel, Ballons); sonst "K-Toolz".
// Interne Bezeichner (Fensterklassen Lumora*, app.lumora,
// lumora://, Datenordner %APPDATA%\lumora) bleiben bewusst: nie sichtbar, und eine
// Umbenennung hiesse Datenpfad-Migration ohne Nutzen (Design-Doc \5).
struct ModuleDef { const char* key; const wchar_t* name; const wchar_t* iconRes; const char* iconPng; };
static const ModuleDef kModules[] = {
    { "osd",      L"PlainOSD",         L"IDI_MOD_OSD",     "plainosd" },
    { "stream",   L"StreamToFriend",   L"IDI_MOD_STREAM",  "streamtofriend" },
    { "stutter",  L"StutterHunter",    L"IDI_MOD_STUTTER", "stutterhunter" },
    { "wheel",    L"WheelToPad",       L"IDI_MOD_WHEEL",   "wheeltopad" },
    { "launcher", L"K-Toolz Launcher", L"IDI_ICON1",       "k-toolz" },
};
static const wchar_t* const kSuiteName = L"K-Toolz";
static const ModuleDef* moduleDef(const std::string& key) {
    for (auto& d : kModules) if (key == d.key) return &d;
    return nullptr;
}
// Aktive Module aus den Settings (Reihenfolge wie kModules). Unbekannte Schluessel
// fallen weg; fehlt der Eintrag (Bestandsnutzer aus Lumora-Zeiten) oder bleibt nichts
// uebrig, gelten ALLE Module - ein leeres Werkzeug gibt es nicht.
static std::vector<std::string> activeModules(const json& s) {
    std::vector<std::string> out;
    json a = s.contains("activeModules") ? s["activeModules"] : json();
    if (a.is_array()) for (auto& d : kModules)
        for (auto& m : a) if (m.is_string() && m.get<std::string>() == d.key) { out.push_back(d.key); break; }
    if (out.empty()) for (auto& d : kModules) out.push_back(d.key);
    return out;
}
static bool moduleActive(const json& s, const char* key) { for (auto& k : activeModules(s)) if (k == key) return true; return false; }
// Eingeschaltete Werkzeuge fuer die Update-Zaehlung ("osd-stream"), Reihenfolge wie kModules.
static std::string updateTools(const json& s) { std::string t; for (auto& k : activeModules(s)) t += (t.empty() ? "" : "-") + k; return t; }
// Das einzige aktive Modul - oder nullptr, wenn die Suite gemeint ist.
static const ModuleDef* soleModule(const json& s) { auto a = activeModules(s); return a.size() == 1 ? moduleDef(a[0]) : nullptr; }
static std::wstring appDisplayName(const json& s) { const ModuleDef* d = soleModule(s); return d ? d->name : kSuiteName; }
static std::wstring appDisplayName() { return appDisplayName(loadSettings()); }
// Icon zur Anzeigename-Regel. LR_SHARED: Ressourcen-Icons cacht Windows selbst, das
// Handle wird nie freigegeben (und darf es nicht).
static HICON appIcon(const json& s, int cx) {
    const ModuleDef* d = soleModule(s);
    return (HICON)LoadImageW(GetModuleHandleW(nullptr), d ? d->iconRes : L"IDI_ICON1", IMAGE_ICON, cx, cx, LR_DEFAULTCOLOR | LR_SHARED);
}
// Oberflaechensprache fuer Seiten ohne eigene Settings-Anbindung (Analyse-OSD): Setting
// 'language' (de/en/auto); bei auto die Windows-Anzeigesprache - wie lumoraLangEffective()
// in index.html, nur ohne localStorage.
static std::wstring uiLang() {
    std::string l = jv(loadSettings(), "language", "auto");
    if (l == "de" || l == "en") return widen(l);
    return PRIMARYLANGID(GetUserDefaultUILanguage()) == LANG_GERMAN ? L"de" : L"en";
}
static bool spracheEn() { return uiLang() == L"en"; }
// Startmodus (--mode=<modul>, Startmenue-Verknuepfung je Werkzeug): die UI oeffnet beim
// Laden direkt den passenden Reiter. Nur gueltige Modul-Schluessel, sonst leer.
static std::string g_startMode;
static bool g_forceWelcome = false;   // --welcome: Umstiegsseite erzwingen (Test)
static json appIdentityJson() {
    json s = loadSettings(); const ModuleDef* d = soleModule(s);
    return { {"name", narrow(appDisplayName(s))}, {"suite", narrow(kSuiteName)}, {"modules", activeModules(s)},
             {"sole", d ? d->key : ""}, {"icon", d ? d->iconPng : "k-toolz"}, {"version", shellVersion()},
             {"startMode", g_startMode},
             {"welcome", jv(s, "ktoolzWelcomePending", false) && !jv(s, "ktoolzWelcomeShown", false)} };
}
// Installer -> Shell: Modulwahl aus HKCU\Software\K-Toolz uebernehmen. "InstallModules"
// (Erstinstallation; greift nur, solange activeModules noch fehlt) und "AddModules"
// (zweiter Installer auf bestehender Installation: Werkzeug hinzufuegen). Beide Werte
// werden nach der Uebernahme geloescht - einmalige Uebergabe, keine Dauerkopplung.
static void adoptInstallModules() {
    auto readDel = [](const wchar_t* name) -> std::string {
        wchar_t buf[256] = {}; DWORD sz = sizeof(buf);
        if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\K-Toolz", name, RRF_RT_REG_SZ, nullptr, buf, &sz) != ERROR_SUCCESS) return "";
        RegDeleteKeyValueW(HKEY_CURRENT_USER, L"Software\\K-Toolz", name);
        return narrow(buf);
    };
    auto split = [](const std::string& s) {
        std::vector<std::string> out; size_t p = 0;
        while (p <= s.size()) { size_t q = s.find(',', p); if (q == std::string::npos) q = s.size(); std::string k = s.substr(p, q - p); if (moduleDef(k)) out.push_back(k); p = q + 1; }
        return out;
    };
    std::string inst = readDel(L"InstallModules"), add = readDel(L"AddModules");
    std::lock_guard<std::recursive_mutex> srmw(g_settingsRmwMx);   // Lesen-Aendern-Schreiben serialisieren
    json s = loadSettings(); bool changed = false;
    // Umstiegsseite "Lumora heisst jetzt K-Toolz": genau einmal, und nur fuer Bestandsnutzer.
    // Bestand = es gibt schon Einstellungen, aber keinen Installer-Erstlauf (InstallModules).
    // Frische Installation oder leere Einstellungen -> als gezeigt markieren, nie zeigen.
    if (g_forceWelcome) { s.erase("ktoolzWelcomeShown"); s["ktoolzWelcomePending"] = true; changed = true; }
    else if (!s.contains("ktoolzWelcomeShown")) {
        if (!inst.empty() || s.empty()) s["ktoolzWelcomeShown"] = true;
        else s["ktoolzWelcomePending"] = true;
        changed = true;
    }
    if (!inst.empty() && !s.contains("activeModules")) {
        s["activeModules"] = split(inst); changed = true;
        // Einzelprodukt: nichts zu konfigurieren - PlainOSD schaltet das OSD ein (Einrichtung des
        // FPS-Dienstes folgt beim ersten OSD-Start), StutterHunter richtet den Mess-Dienst nach dem
        // ersten Bild ein (TIMER_FIRSTSETUP), damit die erste Messung ohne UAC-Unterbrechung laeuft.
        if (inst == "osd") s["osdEnabled"] = true;
        if (inst == "stutter") s["analyzeSetupPending"] = true;
    }
    if (!add.empty()) {
        std::vector<std::string> cur = activeModules(s);
        for (auto& k : split(add)) { bool have = false; for (auto& c : cur) if (c == k) have = true; if (!have) cur.push_back(k); }
        s["activeModules"] = cur; changed = true;
    }
    if (changed) { writeFile(settingsPath(), s.dump(2)); if (!inst.empty() || !add.empty()) bcLogStream("module: Installer-Vorgabe uebernommen install=" + inst + " add=" + add); }
}
// Startmenue-Eintraege je aktivem Werkzeug (Name + eigenes Icon + --mode=), dazu "K-Toolz"
// ab zwei Werkzeugen. Laeuft nur aus einer INSTALLATION (Pfad unter ...\Programs\), nie
// aus dem Entwicklungsbaum. Icons liegen als icons\<name>.ico neben der exe (Staging).
static void syncStartMenuShortcuts() {
    wchar_t exe[MAX_PATH] = {}; GetModuleFileNameW(nullptr, exe, MAX_PATH);
    std::wstring exeS = exe, low = exeS; for (auto& c : low) c = towlower(c);
    if (low.find(L"\\programs\\") == std::wstring::npos) return;
    std::wstring dir = exeS.substr(0, exeS.find_last_of(L'\\'));
    PWSTR pf = nullptr; if (FAILED(SHGetKnownFolderPath(FOLDERID_Programs, 0, nullptr, &pf)) || !pf) return;
    std::wstring sm = pf; CoTaskMemFree(pf);
    auto put = [&](const std::wstring& name, const std::wstring& args, const std::wstring& icon, bool want) {
        std::wstring lnk = sm + L"\\" + name + L".lnk";
        if (!want) { DeleteFileW(lnk.c_str()); return; }
        ComPtr<IShellLinkW> sl; if (FAILED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&sl)))) return;
        sl->SetPath(exeS.c_str()); sl->SetArguments(args.c_str()); sl->SetWorkingDirectory(dir.c_str());
        if (GetFileAttributesW(icon.c_str()) != INVALID_FILE_ATTRIBUTES) sl->SetIconLocation(icon.c_str(), 0);
        ComPtr<IPersistFile> pf2; if (SUCCEEDED(sl.As(&pf2))) pf2->Save(lnk.c_str(), TRUE);
    };
    json s = loadSettings(); std::vector<std::string> act = activeModules(s);
    for (auto& d : kModules) {
        bool on = false; for (auto& k : act) if (k == d.key) on = true;
        put(d.name, std::wstring(L"--mode=") + widen(d.key), dir + L"\\icons\\" + widen(d.iconPng) + L".ico", on);
    }
    put(kSuiteName, L"", dir + L"\\icons\\k-toolz.ico", act.size() >= 2);
}
// Text per PostMessage an ein Fenster (Empfaenger loescht den std::wstring). Schlaegt das Posten fehl
// (Fenster inzwischen zerstoert, z. B. Live-Editor per Alt+F4 oder direkt nach dem Schliessen),
// wird der Text hier freigegeben - sonst Speicherleck je Nachricht.
static void postWStr(HWND h, UINT msg, const std::string& utf8) {
    if (!h) return;
    auto* s = new std::wstring(widen(utf8));
    if (!PostMessageW(h, msg, 0, (LPARAM)s)) delete s;
}
// Noch wartende WM_SHELL_*-Texte eines Fensters vor dem Zerstoeren abholen und freigeben.
static void drainWStrMsgs(HWND h, UINT msg) {
    MSG q; while (PeekMessageW(&q, h, msg, msg, PM_REMOVE)) delete (std::wstring*)q.lParam;
}
// Push an das UI (der Shim verteilt {channel,payload} an ipcRenderer.on-Listener).
// THREADSICHER: immer ueber PostMessage in den UI-Thread (WebView2 verlangt das) -
// damit koennen auch Worker-Threads (launch-Monitor, Netz) direkt pushen.
static void sendToUi(const std::string& channel, const json& payload) {
    json m = { {"channel", channel}, {"payload", payload} };
    postWStr(g_hwnd, WM_SHELL_REPLY, jdump(m));
}
// Push mit MEHREREN Argumenten: Shim ruft dann f(event, a, b, ...). Fuer
// Electron-kompatible Renderer-Handler wie osd-setup-status (e, msg, done).
static void sendToUiMulti(const std::string& channel, const json& payloadsArr) {
    json m = { {"channel", channel}, {"payloads", payloadsArr} };
    postWStr(g_hwnd, WM_SHELL_REPLY, jdump(m));
}

// --- Modul: Datei-/Ordner-Dialoge (IFileOpenDialog, modal wie in Electron) ---
static json pickPathDialog(const wchar_t* title, bool folder, const wchar_t* filterName, const wchar_t* filterSpec) {
    ComPtr<IFileOpenDialog> dlg;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dlg)))) return nullptr;
    dlg->SetTitle(title);
    DWORD opts = 0; dlg->GetOptions(&opts);
    if (folder) dlg->SetOptions(opts | FOS_PICKFOLDERS);
    else if (filterSpec) { COMDLG_FILTERSPEC fs[2] = { { filterName, filterSpec }, { zs(L"Alle Dateien", L"All files"), L"*.*" } }; dlg->SetFileTypes(2, fs); }
    if (FAILED(dlg->Show(g_hwnd))) return nullptr;             // abgebrochen
    ComPtr<IShellItem> item; if (FAILED(dlg->GetResult(&item))) return nullptr;
    LPWSTR p = nullptr; if (FAILED(item->GetDisplayName(SIGDN_FILESYSPATH, &p)) || !p) return nullptr;
    std::string out = narrow(p); CoTaskMemFree(p);
    return out;
}

// Speichern-unter-Dialog (Gegenstueck zu pickPathDialog): liefert den gewaehlten
// Pfad oder "" bei Abbruch. Eigene Funktion statt Parameter an pickPathDialog,
// weil IFileSaveDialog ein anderes Interface ist (Vorschlagsname, Endung anhaengen).
static std::wstring saveFileDialog(const wchar_t* title, const wchar_t* filterName,
                                   const wchar_t* filterSpec, const std::wstring& vorschlag) {
    ComPtr<IFileSaveDialog> dlg;
    if (FAILED(CoCreateInstance(CLSID_FileSaveDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dlg)))) return L"";
    dlg->SetTitle(title);
    COMDLG_FILTERSPEC fs[2] = { { filterName, filterSpec }, { zs(L"Alle Dateien", L"All files"), L"*.*" } };
    dlg->SetFileTypes(2, fs);
    // Vorschlagsname ohne Pfadtrenner (der Profilname kommt aus einer Datei, die
    // jemand anders geschrieben haben kann - er darf kein Verzeichnis erzwingen)
    std::wstring v = vorschlag;
    for (auto& c : v) if (c == L'\\' || c == L'/' || c == L':' || c == L'*' || c == L'?' ||
                          c == L'"' || c == L'<' || c == L'>' || c == L'|') c = L'_';
    if (!v.empty()) dlg->SetFileName(v.c_str());
    if (filterSpec && wcslen(filterSpec) > 1) dlg->SetDefaultExtension(filterSpec + 2);   // "*.x" -> "x"
    if (FAILED(dlg->Show(g_hwnd))) return L"";
    ComPtr<IShellItem> item; if (FAILED(dlg->GetResult(&item))) return L"";
    LPWSTR p = nullptr; if (FAILED(item->GetDisplayName(SIGDN_FILESYSPATH, &p)) || !p) return L"";
    std::wstring out = p; CoTaskMemFree(p);
    return out;
}

// --- Modul: Datei-Icon als data-URL (SHGetFileInfo -> GDI+ -> PNG-Base64) ---
static std::string b64encode(const uint8_t* d, size_t n) {
    static const char* t = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string o; o.reserve((n + 2) / 3 * 4);
    for (size_t i = 0; i < n; i += 3) {
        uint32_t x = (uint32_t)d[i] << 16; if (i + 1 < n) x |= (uint32_t)d[i + 1] << 8; if (i + 2 < n) x |= d[i + 2];
        o.push_back(t[(x >> 18) & 63]); o.push_back(t[(x >> 12) & 63]);
        o.push_back(i + 1 < n ? t[(x >> 6) & 63] : '='); o.push_back(i + 2 < n ? t[x & 63] : '=');
    }
    return o;
}
static int pngClsid(CLSID* clsid) {
    UINT num = 0, size = 0; Gdiplus::GetImageEncodersSize(&num, &size); if (!size) return -1;
    std::vector<uint8_t> buf(size); auto* c = (Gdiplus::ImageCodecInfo*)buf.data();
    Gdiplus::GetImageEncoders(num, size, c);
    for (UINT i = 0; i < num; ++i) if (wcscmp(c[i].MimeType, L"image/png") == 0) { *clsid = c[i].Clsid; return 0; }
    return -1;
}
static json fileIconDataUrl(const std::wstring& path) {
    SHFILEINFOW sfi{};
    if (!SHGetFileInfoW(path.c_str(), 0, &sfi, sizeof(sfi), SHGFI_ICON | SHGFI_LARGEICON) || !sfi.hIcon) return nullptr;
    json out = nullptr;
    Gdiplus::Bitmap* bmp = Gdiplus::Bitmap::FromHICON(sfi.hIcon);
    if (bmp) {
        CLSID clsid; IStream* stm = nullptr;
        if (pngClsid(&clsid) == 0 && SUCCEEDED(CreateStreamOnHGlobal(nullptr, TRUE, &stm))) {
            if (bmp->Save(stm, &clsid, nullptr) == Gdiplus::Ok) {
                HGLOBAL hg = nullptr; GetHGlobalFromStream(stm, &hg);
                if (hg) { SIZE_T sz = GlobalSize(hg); void* p = GlobalLock(hg);
                    if (p) out = "data:image/png;base64," + b64encode((uint8_t*)p, sz); GlobalUnlock(hg); }
            }
            stm->Release();
        }
        delete bmp;
    }
    DestroyIcon(sfi.hIcon);
    return out;
}

// --- Modul: Spielstart (Vollversion, Logik 1:1 aus main.js - s. launch_game.h) ---
#define TIMER_LAUNCH 100
#define TIMER_EXTWATCH 101
static std::mutex g_launchMx;
static std::vector<lulaunch::LaunchSession> g_launches;
static std::atomic<bool> g_hdrByLauncher{ false };                       // wer HDR gerade verwaltet (Eigen- ODER Fremdstart)
static std::vector<std::string> g_activeLaunchExes;        // exe(lower) der Eigenstart-Monitore
struct ExtSession { std::string gamePath, name; ULONGLONG startTs; int absent; bool hdrOn;
                    HANDLE hProc = nullptr, hWait = nullptr; };   // Exit-Wait wie bei Eigenstarts (sofortige Ende-Erkennung)
static std::map<std::string, ExtSession> g_extSessions;    // exe(lower) -> Fremdstart-Session
static std::map<std::wstring, std::string> g_lnkExeCache;  // .lnk-Pfad -> Ziel-exe(lower)

// Alle laufenden Exe-Namen (lowercase) in einem Toolhelp-Schnappschuss (<1 ms).
static std::set<std::string> listRunningExes() {
    std::set<std::string> out;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return out;
    PROCESSENTRY32W pe{ sizeof(pe) };
    if (Process32FirstW(snap, &pe)) do {
        std::wstring n = pe.szExeFile; for (auto& c : n) c = towlower(c);
        out.insert(narrow(n));
    } while (Process32NextW(snap, &pe));
    CloseHandle(snap);
    return out;
}
// Medien-ID (newId der UI: Base36) - wird Teil eines Dateinamens bzw. Suchmusters.
static bool mediaIdOk(const std::string& id) {
    if (id.empty() || id.size() > 64) return false;
    for (unsigned char c : id) if (!isalnum(c) && c != '-' && c != '_') return false;
    return true;
}
// Bibliothek speichern (save-games) mit zwei Sicherungen; Zielordner als Parameter, damit der
// Selbsttest (--test-launcher) in einem Temp-Ordner statt im echten Datenordner pruefen kann.
// alt = letzter lesbarer Stand (readLibraryGames).
static bool saveLibraryFile(const std::wstring& dir, const std::string& neu, const json& alt) {
    json nj = json::parse(neu, nullptr, false);
    if (!nj.is_array()) { bcLogStream("save-games: kein JSON-Array - nicht gespeichert"); return false; }
    // Vorhandene, aber unlesbare Datei (beschaedigt) NIE ueberschreiben, ohne sie zu sichern:
    // readLibraryGames() liefert dafuer ein leeres Array, die Schrumpf-Sicherung griff dann nicht.
    std::string roh = readFile(dir + L"\\games.json");
    bool leer = roh.find_first_not_of(" \t\r\n") == std::string::npos;
    if (!leer && !json::parse(roh, nullptr, false).is_array()) {
        std::wstring name = L"games.json.defekt-" + std::to_wstring((unsigned long long)time(nullptr));
        writeFile(dir + L"\\" + name, roh);
        bcLogStream("save-games: games.json war nicht lesbar - Kopie als " + narrow(name) + " gesichert");
    }
    // Schrumpft die Bibliothek stark (z.B. UI startete wegen eines Leseaussetzers mit leerer
    // Liste und speichert dann), vorher den alten Stand sichern - Loeschen bleibt erlaubt, aber
    // der letzte volle Stand ist wiederherstellbar. Auch kleine Bibliotheken (vorher erst ab 3).
    if (alt.is_array() && !alt.empty() && (nj.empty() || nj.size() * 2 < alt.size())) {
        writeFile(dir + L"\\games.json.vorher", alt.dump());
        bcLogStream("save-games: Bibliothek schrumpft " + std::to_string(alt.size()) + " -> " + std::to_string(nj.size()) + " - alter Stand in games.json.vorher gesichert");
    }
    return writeFile(dir + L"\\games.json", neu);
}
static json readLibraryGames() {
    // Gleicher Letzter-guter-Stand-Schutz wie loadSettings (dort begruendet).
    static std::mutex mx; static json cache = nullptr;
    json j = json::parse(readFile(dataDir() + L"\\games.json"), nullptr, false);
    std::lock_guard<std::mutex> lk(mx);
    if (j.is_array()) { cache = j; return j; }
    if (cache.is_array()) { bcLogStream("readLibraryGames: games.json nicht lesbar -> letzter guter Stand (" + std::to_string(cache.size()) + " Spiele)"); return cache; }
    return json::array();
}
static void sendExternalRunning() {   // Start-Knopf zeigt "laeuft" fuer Fremd-Sessions
    json arr = json::array();
    for (auto& [k, s] : g_extSessions) arr.push_back(s.gamePath);
    sendToUi("external-running", arr);
}
// --- PlainOSD-Profile (osd-profiles.json) ----------------------------------------------
// Ein Profil ist eine benannte Kopie der OSD-Darstellungsschluessel. Die osd*-Schluessel in
// app-settings.json bleiben die ARBEITSKOPIE: Overlay, Reiter-Vorschau, Live-Editor und
// Website-Demo lesen sie unveraendert. Ein Wechsel kopiert die Werte des Profils hinein, jede
// Aenderung an der Arbeitskopie wird ins aktive Profil zurueckgespiegelt (opSync). Eigene
// Datei wie input-profiles.json, damit die merge-Semantik von set-app-settings sauber bleibt.
// Reine Logik in osdprof:: (Selbsttest --test-osdprofile), Datei/IPC/Automatik drumherum.
namespace osdprof {
static const char* const KEYS[] = { "osdTheme", "osdFont", "osdLayout", "osdPalette", "osdColors", "osdAccent",
                                    "osdCorner", "osdScale", "osdOpacity", "osdFields", "osdOrder", "osdLimits" };
static bool istProfilSchluessel(const std::string& k) { for (auto x : KEYS) if (k == x) return true; return false; }
static json werteAus(const json& s) {
    json w = json::object();
    if (s.is_object()) for (auto k : KEYS) if (s.contains(k) && !s[k].is_null()) w[k] = s[k];
    return w;
}
// Fehlt ein Schluessel im Profil, gilt die Werkseinstellung - er wird deshalb aus der
// Arbeitskopie ENTFERNT. Sonst bliebe der Wert des vorherigen Profils einfach stehen.
static void werteAnwenden(json& s, const json& w) {
    for (auto k : KEYS) { if (w.is_object() && w.contains(k) && !w[k].is_null()) s[k] = w[k]; else s.erase(k); }
}
static std::string str(const json& j, const char* k) { return j.is_object() && j.contains(k) && j[k].is_string() ? j[k].get<std::string>() : std::string(); }
static bool hat(const json& p, const std::string& id) {
    return !id.empty() && p.is_object() && p.contains("profile") && p["profile"].is_object() && p["profile"].contains(id);
}
// Struktur pruefen und reparieren. Beim allerersten Mal wird der heutige Satz zum Profil
// "Standard" und Grundprofil - niemand verliert etwas, und ohne zweites Profil bleibt alles wie vorher.
static bool normalisiere(json& p, const json& s) {
    bool ch = false;
    if (!p.is_object()) { p = json::object(); ch = true; }
    if (!p.contains("profile") || !p["profile"].is_object() || p["profile"].empty()) {
        p["profile"] = json::object(); p["profile"]["standard"] = { {"name", "Standard"}, {"werte", werteAus(s)} }; ch = true;
    }
    for (auto& [id, pr] : p["profile"].items()) {
        if (!pr.is_object()) { pr = json::object(); ch = true; }
        if (!pr.contains("name") || !pr["name"].is_string() || pr["name"].get<std::string>().empty()) { pr["name"] = id; ch = true; }
        if (!pr.contains("werte") || !pr["werte"].is_object()) { pr["werte"] = json::object(); ch = true; }
    }
    json reihe = json::array(); std::set<std::string> drin;   // Reihenfolge: jede vorhandene id genau einmal
    if (p.contains("reihe") && p["reihe"].is_array())
        for (auto& x : p["reihe"]) if (x.is_string() && hat(p, x.get<std::string>()) && !drin.count(x.get<std::string>())) { reihe.push_back(x); drin.insert(x.get<std::string>()); }
    for (auto& [id, pr] : p["profile"].items()) if (!drin.count(id)) { reihe.push_back(id); drin.insert(id); }
    if (!p.contains("reihe") || p["reihe"] != reihe) { p["reihe"] = reihe; ch = true; }
    if (!hat(p, str(p, "grund"))) { p["grund"] = hat(p, "standard") ? std::string("standard") : reihe[0].get<std::string>(); ch = true; }
    if (!hat(p, str(p, "aktiv"))) { p["aktiv"] = p["grund"]; ch = true; }
    if (!p.contains("programme") || !p["programme"].is_object()) { p["programme"] = json::object(); ch = true; }
    for (auto it = p["programme"].begin(); it != p["programme"].end();) {   // Verknuepfung auf geloeschtes Profil: weg
        if (!it.value().is_string() || !hat(p, it.value().get<std::string>())) { it = p["programme"].erase(it); ch = true; } else ++it;
    }
    return ch;
}
// Manuelle Wahl (Klick, Hotkey, Live-Editor). Waehrend einer Automatik-Sitzung gilt sie nur
// bis Spielende; ausserhalb wird sie zugleich das Grundprofil, zu dem das OSD nach jedem Spiel zurueckkehrt.
static bool manuell(json& p, const std::string& id, bool autoSitzung) {
    if (!hat(p, id)) return false;
    p["aktiv"] = id; if (!autoSitzung) p["grund"] = id;
    return true;
}
static std::string schritt(const json& p, const std::string& von, int dir) {
    if (!p.contains("reihe") || !p["reihe"].is_array() || p["reihe"].empty()) return von;
    const json& r = p["reihe"]; int n = (int)r.size(), i = 0;
    for (int k = 0; k < n; ++k) if (r[k] == von) { i = k; break; }
    return r[((i + dir) % n + n) % n].get<std::string>();
}
static std::string neueId(const json& p, unsigned long long saat) {
    for (;; ++saat) { char b[24]; sprintf_s(b, "p%llx", saat); if (!hat(p, b)) return b; }
}
static bool loeschen(json& p, const std::string& id, const json& s) {
    if (!hat(p, id) || p["profile"].size() <= 1) return false;   // das letzte Profil bleibt immer
    p["profile"].erase(id);
    normalisiere(p, s);   // repariert Grund-/Aktivprofil, Reihenfolge und Programm-Verknuepfungen
    return true;
}
// Programmname vereinheitlichen: Pfad weg, Kleinschreibung, ".exe" ergaenzen
static std::string exeNorm(std::string e) {
    const char* rand = " \t\"'";
    size_t a = e.find_first_not_of(rand), b = e.find_last_not_of(rand);
    if (a == std::string::npos) return "";
    e = e.substr(a, b - a + 1);
    size_t sl = e.find_last_of("\\/"); if (sl != std::string::npos) e = e.substr(sl + 1);
    for (auto& c : e) c = (char)tolower((unsigned char)c);
    if (e.empty()) return "";
    if (e.size() < 4 || e.compare(e.size() - 4, 4, ".exe") != 0) e += ".exe";
    return e;
}
static std::string programmProfil(const json& p, const std::string& exe) {
    if (exe.empty() || !p.contains("programme") || !p["programme"].is_object() || !p["programme"].contains(exe)) return "";
    std::string id = p["programme"][exe].is_string() ? p["programme"][exe].get<std::string>() : "";
    return hat(p, id) ? id : "";
}
// Automatik-Entscheid je Takt. running = alle laufenden exe-Namen (lower), vorher = Stand des letzten
// Takts, aktivExe = Programm, das die laufende Automatik ausgeloest hat ("" = keine).
// Rueckgabe: null = nichts tun; {exe, id} = dieses Profil wegen dieses Programms; {exe:"", id:""} = Grundprofil.
// Regeln: ein NEU erschienenes verknuepftes Programm gewinnt immer (zuletzt gestartet); endet das
// ausloesende Programm, uebernimmt ein anderes noch laufendes verknuepftes, sonst das Grundprofil.
static json automatik(const json& p, const std::set<std::string>& running, const std::set<std::string>& vorher, const std::string& aktivExe) {
    std::string neu, neuId, laufend, laufendId;
    for (auto& e : running) {
        std::string id = programmProfil(p, e); if (id.empty()) continue;
        if (!vorher.count(e) && neu.empty()) { neu = e; neuId = id; }
        if (laufend.empty() && e != aktivExe) { laufend = e; laufendId = id; }
    }
    if (!neu.empty() && neu != aktivExe) return json{ {"exe", neu}, {"id", neuId} };
    if (aktivExe.empty()) return nullptr;
    if (running.count(aktivExe) && !programmProfil(p, aktivExe).empty()) return nullptr;   // laeuft weiter, Verknuepfung besteht
    if (!laufend.empty()) return json{ {"exe", laufend}, {"id", laufendId} };
    return json{ {"exe", ""}, {"id", ""} };
}
}   // namespace osdprof

static void applyOsdConfig();
static void sendToOsd(const std::string& channel, const json& payload);
static std::string foregroundExeNameLow(HWND fg);
static void opOverlayKurzZeigen();
static std::wstring osdProfilesPath() { return dataDir() + L"\\osd-profiles.json"; }
static json g_opCache = nullptr;           // letzter guter Stand (Schutz wie loadSettings)
static std::string g_opAuto;               // Automatik: "" | "exe:<name>" (Programm, das das Profil ausgeloest hat)
static bool g_opGesperrt = false;          // Datei vorhanden, aber nicht lesbar und kein Stand im Speicher
static json opLaden() {
    int zustand = 0;
    std::string raw = readFileZustand(osdProfilesPath(), zustand);
    json p = json::parse(raw, nullptr, false);
    g_opGesperrt = false;
    if (!p.is_object()) {
        // Frueher: raw leer -> "Erststart" -> nur "Standard" neu gebaut und die Datei ueberschrieben.
        // readFile liefert aber auch bei GESPERRTER Datei "" - alle Profile waren dann weg.
        if (zustand == 1) p = json::object();                      // Erststart: Datei gibt es wirklich nicht
        else if (g_opCache.is_object()) return g_opCache;          // gesperrt/Teil-Lesung: letzter guter Stand
        else if (zustand == 2) {   // gesperrt und nichts im Speicher: mit Werkswerten arbeiten, aber NICHT schreiben
            bcLogStream("osdprof: osd-profiles.json gesperrt - Profile vorerst nur im Speicher, Datei bleibt unangetastet");
            p = json::object(); osdprof::normalisiere(p, loadSettings());
            g_opGesperrt = true;
            return p;
        } else {   // defekt/leer und nichts im Speicher: beiseitelegen statt still mit "Standard" zu ueberschreiben
            MoveFileExW(osdProfilesPath().c_str(), (osdProfilesPath() + L".defekt").c_str(), MOVEFILE_REPLACE_EXISTING);
            p = json::object();
        }
    }
    if (osdprof::normalisiere(p, loadSettings())) writeFile(osdProfilesPath(), p.dump(2));
    g_opCache = p;
    return p;
}
static void opSpeichern(const json& p) {
    if (g_opGesperrt) { bcLogStream("osdprof: Speichern ausgelassen (Datei war beim Laden gesperrt)"); return; }
    writeFile(osdProfilesPath(), p.dump(2)); g_opCache = p;
}
static json opFuerUi(const json& p) {
    json u = p; u["auto"] = !g_opAuto.empty();
    u["autoQuelle"] = g_opAuto.rfind("exe:", 0) == 0 ? g_opAuto.substr(4) : g_opAuto;
    return u;
}
static void opMelden(const json& p) { sendToUi("osd-profiles", opFuerUi(p)); }
static std::string opAktivName() {
    json p = g_opCache.is_object() ? g_opCache : opLaden(); std::string a = osdprof::str(p, "aktiv");
    return osdprof::hat(p, a) ? jv(p["profile"][a], "name", a) : std::string();
}
// Arbeitskopie -> aktives Profil. Nach JEDER Aenderung an den osd*-Darstellungsschluesseln.
static void opSync() {
    json p = opLaden(); std::string a = osdprof::str(p, "aktiv");
    json w = osdprof::werteAus(loadSettings());
    if (p["profile"][a]["werte"] == w) return;
    p["profile"][a]["werte"] = w; opSpeichern(p); opMelden(p);
}
// Profil in die Arbeitskopie holen, Overlay und Reiter nachziehen.
// sichern=false nur nach dem Loeschen des aktiven Profils: dann gehoert die Arbeitskopie zu
// keinem Profil mehr und darf das neue nicht ueberschreiben.
static void opWechsel(const std::string& id, bool vonHand, bool sichern, bool hinweis) {
    json p = opLaden(); if (!osdprof::hat(p, id)) return;
    std::lock_guard<std::recursive_mutex> srmw(g_settingsRmwMx);   // Lesen-Aendern-Schreiben serialisieren
    json s = loadSettings();
    std::string alt = osdprof::str(p, "aktiv");
    if (sichern && osdprof::hat(p, alt)) p["profile"][alt]["werte"] = osdprof::werteAus(s);
    if (vonHand) osdprof::manuell(p, id, !g_opAuto.empty()); else p["aktiv"] = id;
    osdprof::werteAnwenden(s, p["profile"][id]["werte"]);
    writeFile(settingsPath(), s.dump(2));
    opSpeichern(p);
    applyOsdConfig();
    sendToUi("osd-settings-changed", nullptr);
    opMelden(p);
    if (hinweis) sendToOsd("osd-toast", jv(p["profile"][id], "name", id));
}
static void opNaechstes(int dir, bool perHotkey) {
    json p = opLaden(); std::string a = osdprof::str(p, "aktiv");
    std::string n = osdprof::schritt(p, a, dir);
    if (n != a) opWechsel(n, true, true, perHotkey);
    else if (perHotkey) sendToOsd("osd-toast", jv(p["profile"][a], "name", a));
    if (perHotkey) opOverlayKurzZeigen();   // Overlay aus? Dann kurz zeigen - sonst sieht man nach dem Hotkey nichts
}
// Automatik: haengt am 2-s-Fremdstart-Takt (extWatchTick), kein eigener Takt. Ein verknuepftes
// Programm LAEUFT (Prozess da) -> sein Profil; endet es -> Grundprofil bzw. ein anderes laufendes.
// Keine Bibliothek noetig: Bibliotheksspiele sind auch nur Prozesse. Laeuft unter g_launchMx -
// deshalb hier nichts, was diese Sperre nimmt.
static std::set<std::string> g_opVorher;
static void opAutomatikTick(const std::set<std::string>& running) {
    json p = g_opCache.is_object() ? g_opCache : opLaden();
    // Erster Takt nach dem App-Start: eine Automatik-Sitzung der vorigen Sitzung wieder aufnehmen.
    // Der Ausloeser stand frueher nur im Speicher - nach einem Neustart ohne das Spiel blieb dessen
    // Profil dauerhaft aktiv, ohne Ruecksprung aufs Grundprofil (Pruefbericht 09.12., P3).
    static bool ersterTakt = true;
    if (ersterTakt) {
        ersterTakt = false;
        std::string ae = osdprof::str(p, "autoExe");
        if (g_opAuto.empty() && !ae.empty()) g_opAuto = "exe:" + ae;
    }
    std::string aktivExe = g_opAuto.rfind("exe:", 0) == 0 ? g_opAuto.substr(4) : "";
    json e = osdprof::automatik(p, running, g_opVorher, aktivExe);
    g_opVorher = running;
    if (e.is_null() || !moduleActive(loadSettings(), "osd")) return;
    std::string exe = jv(e, "exe", ""), id = jv(e, "id", "");
    if (exe.empty()) { g_opAuto.clear(); opWechsel(osdprof::str(p, "grund"), false, true, false); }
    else { g_opAuto = "exe:" + exe; opWechsel(id, false, true, true); }
    // Ausloeser in der Profildatei festhalten (bzw. loeschen), damit er einen Neustart ueberlebt.
    { json p2 = opLaden();
      if (osdprof::str(p2, "autoExe") != exe) { if (exe.empty()) p2.erase("autoExe"); else p2["autoExe"] = exe; opSpeichern(p2); } }
}

// --- Eingabe-Bruecke: Profile (input-profiles.json) + Auto-Aktivierung ---------------
// Eigene Datei statt app-settings.json: Profile werden gross, und die merge-Semantik
// von set-app-settings soll sauber bleiben. Die UI liest/schreibt das Objekt komplett.
static std::wstring inputProfilesPath() { return dataDir() + L"\\input-profiles.json"; }
static json loadInputProfiles() {
    json j = json::parse(readFile(inputProfilesPath()), nullptr, false);
    return j.is_object() ? j : json{ {"profiles", json::object()}, {"gameLinks", json::object()}, {"defaultProfile", nullptr} };
}
static std::string g_bridgeAutoGame;   // Spielpfad, der die Bruecke AUTO-aktiviert hat ("" = manuell/aus)
// Zugriff nur ueber diese beiden: der Merker wird aus UI-Thread, IPC-Worker und Setup-Thread
// geschrieben/gelesen - als blanke Zeichenkette war das ein Datenrennen (Pruefbericht 09.12., W8).
static std::mutex g_bridgeAutoMx;
static void bridgeAutoSet(const std::string& p) { std::lock_guard<std::mutex> lk(g_bridgeAutoMx); g_bridgeAutoGame = p; }
static bool bridgeAutoIst(const std::string& p) { std::lock_guard<std::mutex> lk(g_bridgeAutoMx); return !g_bridgeAutoGame.empty() && g_bridgeAutoGame == p; }
// Liefert {id, profile} oder null. Typsicher (lubridge::jStr), weil die Datei von Hand
// bearbeitet sein kann - der Aufruf laeuft im Spielstart-Timer des UI-Threads.
static json inputProfileForGame(const std::string& gamePath) {
    json p = loadInputProfiles();
    auto gl = p.find("gameLinks"), pr = p.find("profiles");
    if (gl == p.end() || !gl->is_object() || pr == p.end() || !pr->is_object()) return nullptr;
    std::string id = lubridge::jStr(*gl, gamePath.c_str());
    if (id.empty()) return nullptr;
    auto it = pr->find(id);
    if (it == pr->end() || !it->is_object()) return nullptr;
    return { {"id", id}, {"profile", *it} };
}
// Aufruf NUR wenn das Spiel WIRKLICH laeuft (probeRunning/extWatch) - "Launch heisst
// nicht laeuft": ein Startaufruf ohne erkannten Prozess aktiviert hier nie etwas.
static void inputBridgeOnRunning(const std::string& gamePath) {
    // Laeuft aus WM_TIMER (launchTick/extWatchTick) ohne umgebendes try/catch: eine Ausnahme
    // (kaputte Profildatei, Speicher) darf hier nicht die App beenden.
    try {
        { json s = loadSettings(); if (!moduleActive(s, "wheel") || !jv(s, "inputBridgeAutoActivate", true)) return; }   // Modul WheelToPad aus = nie automatisch
        if (lubridge::g_feeding.load()) return;        // manuell/anderes Spiel aktiv -> nicht anfassen
        if (!lubridge::busInstalled()) return;         // Setup nie automatisch anstossen (kein UAC ohne Klick)
        json hit = inputProfileForGame(gamePath);
        if (hit.is_null()) return;
        // requireDevice: bei Spielstart nur aktivieren, wenn das gemappte Lenkrad/Joystick
        // wirklich angeschlossen ist - sonst entstuende grundlos ein zweites XInput-Geraet.
        if (lubridge::start(hit["profile"], "auto", true, hit["id"].get<std::string>())) bridgeAutoSet(gamePath);
    } catch (const std::exception& e) {
        bcLogStream(std::string("input-bridge: Auto-Aktivierung fehlgeschlagen: ") + e.what());
    } catch (...) {
        bcLogStream("input-bridge: Auto-Aktivierung fehlgeschlagen (unbekannte Ausnahme)");
    }
}
static void inputBridgeOnEnd(const std::string& gamePath) {
    if (bridgeAutoIst(gamePath)) {
        lubridge::stop("spiel-beendet");
        bridgeAutoSet("");
    }
}

// --- Spielzeit-Zwischenstand: laufende Sitzungen ueberleben Absturz, Tray-Beenden, Herunterfahren ---
// Vorher wurde die Spielzeit NUR am Sitzungsende gebucht; endete K-Toolz vorher, war die laufende
// Sitzung weg (und ein fuers Spiel eingeschaltetes HDR blieb an). Jetzt steht der Stand hoechstens
// 30 s alt in laufende-spiele.json; beim naechsten Start bucht die UI ihn nach (pending-play-sessions).
// Aufrufer halten g_launchMx. Geschrieben wird nur bei geaenderter Sitzungsmenge oder alle 30 s.
static ULONGLONG g_sessPersistLast = 0;
static std::string g_sessPersistSig = "-";
static std::mutex g_pendingCreditMx;
static json g_pendingCredit = json::array();
static std::wstring runningSessionsPath() { return dataDir() + L"\\laufende-spiele.json"; }
static void persistRunningSessions(bool force) {
    ULONGLONG now = GetTickCount64();
    json arr = json::array(); std::string sig;
    for (auto& s : g_launches) if (!s.done && s.started && s.startTs) {
        std::string exeLow = narrow(s.exeName); for (auto& c : exeLow) c = (char)tolower((unsigned char)c);
        arr.push_back({ {"gamePath", narrow(s.gamePath)}, {"exe", exeLow}, {"durationMs", (long long)(now - s.startTs)}, {"hdr", s.useHdr && g_hdrByLauncher} });
        sig += narrow(s.gamePath) + "|";
    }
    for (auto& [k, es] : g_extSessions) {
        arr.push_back({ {"gamePath", es.gamePath}, {"exe", k}, {"durationMs", (long long)(now - es.startTs)}, {"hdr", es.hdrOn} });
        sig += es.gamePath + "|";
    }
    if (!force && sig == g_sessPersistSig && (arr.empty() || now - g_sessPersistLast < 30000)) return;
    g_sessPersistSig = sig; g_sessPersistLast = now;
    if (arr.empty()) DeleteFileW(runningSessionsPath().c_str());
    else writeFile(runningSessionsPath(), arr.dump());
}
// Beim Start: Reste der letzten Sitzung uebernehmen (einmal), Datei loeschen. HDR zuruecksetzen,
// wenn K-Toolz es fuer ein Spiel eingeschaltet hatte und das Spiel nicht mehr laeuft (laeuft es
// noch, uebernimmt der Fremdstart-Watcher es wie gewohnt).
static std::set<std::string> g_hdrUebernehmen;   // exe (klein): HDR hatte K-Toolz eingeschaltet, Spiel laeuft noch (nur UI-Thread)
static void loadPendingSessions() {
    std::string roh = readFile(runningSessionsPath());
    if (roh.empty()) return;
    json arr = json::parse(roh, nullptr, false);
    DeleteFileW(runningSessionsPath().c_str());
    if (!arr.is_array()) return;
    bool hdrAus = false;
    std::lock_guard<std::mutex> lk(g_pendingCreditMx);
    for (auto& e : arr) {
        if (!e.is_object() || !e.contains("gamePath") || !e["gamePath"].is_string() || !e.contains("durationMs") || !e["durationMs"].is_number()) continue;
        long long ms = e["durationMs"].get<long long>();
        if (ms <= 0 || ms > 48LL * 3600 * 1000) continue;
        g_pendingCredit.push_back({ {"gamePath", e["gamePath"]}, {"durationMs", ms} });
        std::string exe = e.contains("exe") && e["exe"].is_string() ? e["exe"].get<std::string>() : "";
        if (e.contains("hdr") && e["hdr"].is_boolean() && e["hdr"].get<bool>() && !exe.empty()) {
            if (!lulaunch::processByName(widen(exe))) hdrAus = true;
            else { for (auto& c : exe) c = (char)tolower((unsigned char)c); g_hdrUebernehmen.insert(exe); }   // Waechter schaltet es am Spielende aus
        }
        lulaunch::playLog(dataDir(), "NACHGEBUCHT (letzte Sitzung endete ohne Abschluss): " + e["gamePath"].get<std::string>() + " " + std::to_string(ms / 1000) + "s");
    }
    if (hdrAus) { lulaunch::setHDR(false); lulaunch::playLog(dataDir(), "HDR aus (vom Spiel der letzten Sitzung eingeschaltet, Spiel laeuft nicht mehr)"); }
}
// Fremdstart-Watcher (2s-Takt wie Electron-Nachruestung: HDR geht an, BEVOR das Spiel
// seine Display-Faehigkeiten prueft; Ende nach 3 leeren Scans ~6s gegen DRM-Handoff).
static void CALLBACK launchWaitCb(PVOID, BOOLEAN);   // (unten definiert) Exit-Wait -> Wake-Message
static void extAttachHandle(ExtSession& s, const std::string& exeLow) {
    DWORD pid = lulaunch::pidByName(widen(exeLow)); if (!pid) return;
    HANDLE h = OpenProcess(SYNCHRONIZE, FALSE, pid); if (!h) return;
    HANDLE w = nullptr;
    if (!RegisterWaitForSingleObject(&w, h, launchWaitCb, nullptr, INFINITE, WT_EXECUTEONLYONCE)) { CloseHandle(h); return; }
    s.hProc = h; s.hWait = w;
}
static void extDetachHandle(ExtSession& s) {
    if (s.hWait) { UnregisterWaitEx(s.hWait, nullptr); s.hWait = nullptr; }
    if (s.hProc) { CloseHandle(s.hProc); s.hProc = nullptr; }
}
// Netzwerk-Statistik: beim Spielende die Sitzungssumme melden (Definition weiter
// unten bei den Broker-Helfern - braucht das FPS-SHM).
static void netSessionFinish(const std::string& gamePath);
static void extWatchTick() {
    std::lock_guard<std::mutex> lk(g_launchMx);
    auto running = listRunningExes();
    if (running.empty()) return;                      // Scan-Aussetzer -> nichts beenden
    // 1) Neue fremd gestartete Bibliotheksspiele erkennen
    for (auto& g : readLibraryGames()) {
        std::string p = jv(g, "path", ""); if (p.empty()) continue;
        std::string exe; std::string plow = p; for (auto& c : plow) c = (char)tolower((unsigned char)c);
        if (plow.size() > 4 && plow.rfind(".exe") == plow.size() - 4) { size_t sl = p.find_last_of("\\/"); exe = plow.substr(sl == std::string::npos ? 0 : sl + 1); }
        else if (plow.size() > 4 && plow.rfind(".lnk") == plow.size() - 4) {
            std::wstring wp = widen(p);
            auto it = g_lnkExeCache.find(wp);
            if (it == g_lnkExeCache.end()) {          // einmalig aufloesen (IShellLink, UI-Thread-STA)
                std::wstring n = lulaunch::resolveProcessName(wp); for (auto& c : n) c = towlower(c);
                g_lnkExeCache[wp] = narrow(n); continue;   // ab dem naechsten Tick beruecksichtigt
            }
            exe = it->second;
        }
        if (exe.empty() || exe.rfind(".exe") != exe.size() - 4) continue;
        bool activeLaunch = false; for (auto& a : g_activeLaunchExes) if (a == exe) { activeLaunch = true; break; }
        if (activeLaunch || g_extSessions.count(exe) || !running.count(exe)) continue;
        // Nur der Exe-NAME passt (z. B. game.exe/launcher.exe eines ganz anderen Programms)?
        // Bei direkten Exe-Eintraegen muss der laufende Prozess aus dem Spielordner stammen.
        // Nicht lesbare Prozesse (als Administrator gestartet) zaehlen weiter wie bisher.
        if (plow.size() > 4 && plow.rfind(".exe") == plow.size() - 4) {
            std::wstring wp = widen(p); size_t sl = wp.find_last_of(L"\\/");
            if (sl != std::wstring::npos && !lulaunch::processFromFolder(widen(exe), wp.substr(0, sl))) continue;
        }
        ExtSession s{ p, jv(g, "name", ""), GetTickCount64(), 0, false };
        lulaunch::playLog(dataDir(), "EXTERN erkannt: " + exe + " (" + s.name + ") hdr=" + (jv(g, "hdr", false) ? "true" : "false"));
        // HDR wie beim Eigenstart - nur wenn nicht schon eine andere Session HDR verwaltet
        const bool hdrVonUns = g_hdrUebernehmen.erase(exe) > 0;
        if (hdrVonUns && !g_hdrByLauncher && lulaunch::hdrState().enabled) {   // vor dem Neustart von K-Toolz eingeschaltet
            g_hdrByLauncher = true; s.hdrOn = true;
            sendToUi("hdr-status", true);
        } else if (jv(g, "hdr", false) && !g_hdrByLauncher && !lulaunch::hdrState().enabled) {   // schon an -> Nutzer-Zustand, nicht verwalten
            lulaunch::setHDR(true); g_hdrByLauncher = true; s.hdrOn = true;
            sendToUi("hdr-status", true);
        }
        extAttachHandle(s, exe);   // Exit-Wait: Prozess-Ende weckt sofort statt 2s-Raster
        g_extSessions[exe] = s;
        sendExternalRunning();
        inputBridgeOnRunning(p);   // Spiel laeuft nachweislich -> ggf. Eingabe-Bruecke (Profil-Link) an
    }
    // 2) Laufende Fremd-Sessions pruefen / beenden
    bool suspectEnd = false;   // tote/fehlende Handles -> Takt kurz auf 1s (schnelle Bestaetigung)
    for (auto it = g_extSessions.begin(); it != g_extSessions.end();) {
        if (running.count(it->first)) {
            ExtSession& es = it->second; es.absent = 0;
            // Handle tot, exe laeuft aber noch (DRM-Handoff/zweite Instanz) -> neu anhaengen
            if (es.hProc && WaitForSingleObject(es.hProc, 0) == WAIT_OBJECT_0) extDetachHandle(es);
            if (!es.hProc) { extAttachHandle(es, it->first); if (!es.hProc) suspectEnd = true; }
            ++it; continue;
        }
        if (++it->second.absent < 3) { suspectEnd = true; ++it; continue; }
        ExtSession s = it->second; extDetachHandle(it->second); it = g_extSessions.erase(it);
        sendExternalRunning();
        lulaunch::playLog(dataDir(), "EXTERN beendet: " + s.gamePath + " Dauer " + std::to_string((GetTickCount64() - s.startTs) / 1000) + "s");
        if (s.hdrOn) { lulaunch::setHDR(false); g_hdrByLauncher = false; sendToUi("hdr-status", false); }
        inputBridgeOnEnd(s.gamePath);
        sendToUi("play-session", { {"gamePath", s.gamePath}, {"durationMs", (long long)(GetTickCount64() - s.startTs)} });
        netSessionFinish(s.gamePath);
    }
    // Takt dynamisch (wie launchTick): Ende-Verdacht schnell mit 1s bestaetigen (3 leere
    // Scans -> Ende in ~3s statt ~6s, Start der Zaehlung kommt per Exit-Wake sofort).
    persistRunningSessions(false);   // Spielzeit-Zwischenstand (Absturz/Beenden)
    opAutomatikTick(running);   // PlainOSD-Profil per Programmname
    SetTimer(g_hwnd, TIMER_EXTWATCH, suspectEnd ? 1000 : 2000, nullptr);
}

// --- "Spielt gerade etwas?" fuer die UI ------------------------------------------------
// Die Stream-Vorschau soll waehrend des Spielens pausieren. document.hidden reicht dafuer
// nicht: beim Vollbild-Spiel ist das Lumora-Fenster nur VERDECKT, nicht versteckt - die
// Vorschau lief so eine komplette Sitzung als lokaler AV1-Zuschauer weiter (18,5 GB) und
// hielt nebenbei den zweiten Encoder am Leben. Quelle ist dieselbe Sitzungs-Erkennung,
// die auch HDR und Netzstatistik steuert (eigener Start ODER Fremdstart).
static bool istSpielAktiv() {
    {
        std::lock_guard<std::mutex> lk(g_launchMx);
        for (auto& s : g_launches) if (!s.done && s.started) return true;
        return !g_extSessions.empty();   // unter derselben Sperre lesen (L5)
    }
}
static int g_spielAktivGemeldet = -1;   // -1 = noch nie gemeldet -> erster Tick sendet immer
static void spielAktivPush() {
    const bool an = istSpielAktiv();
    if ((int)an == g_spielAktivGemeldet) return;
    g_spielAktivGemeldet = an;
    sendToUi("game-running", an);
}

// --- Event-getriebene Ende-Erkennung: Prozess-Exit weckt den UI-Thread sofort ---------
// Threadpool-Wait auf das SYNCHRONIZE-Handle des Spielprozesses. Beim Exit wird nur eine
// Message gepostet (threadsicher); die eigentliche Pruefung laeuft im UI-Thread ueber die
// bestehenden Ticks. Polling bleibt als Sicherheitsnetz (Steam-Registry ohne PID, Scan-
// Aussetzer, DRM-Prozesswechsel) - aber die LATENZ bestimmt jetzt der Exit, nicht der Takt.
#define WM_SHELL_LAUNCHWAKE (WM_APP + 8)
static void CALLBACK launchWaitCb(PVOID, BOOLEAN) { PostMessageW(g_hwnd, WM_SHELL_LAUNCHWAKE, 0, 0); }
static void launchDetachHandle(lulaunch::LaunchSession& s) {
    if (s.hWait) { UnregisterWaitEx(s.hWait, nullptr); s.hWait = nullptr; }   // non-blocking; nachlaufender Callback postet nur eine harmlose Wake-Message
    if (s.hProc) { CloseHandle(s.hProc); s.hProc = nullptr; }
    s.pid = 0;
}
// --- Vordergrund-Uebergabe an das gestartete Spiel ---
// Befund: Fokus auf einer Fremd-App (Firefox), Lumora per Hotkey nach vorne, Spiel per
// Gamepad gestartet -> das Spiel blieb hinter Lumora. Ursache ist die Windows-Foreground-
// Sperre: nur der Vordergrund-Prozess darf den Vordergrund vergeben. Beim Start UEBER einen
// Launcher (Steam, shell:appsFolder, .lnk) startet nicht Lumora das Spiel, sondern ein
// bereits laufender Fremdprozess - der hat das Recht nicht und sein SetForegroundWindow
// verpufft. AllowSetForegroundWindow(ASFW_ANY) vor dem Startaufruf gibt es weiter (siehe
// launchGame); dieses Recht gilt aber nur bis zum naechsten Vordergrundwechsel, und
// Spielfenster entstehen oft erst zehn Sekunden spaeter. Darum zusaetzlich hier: sobald das
// Spiel nachweislich laeuft, sein erstes echtes Fenster suchen und nach vorne holen.
// Bewusst zurueckhaltend - nur solange Lumora selbst noch vorne ist. Hat der Nutzer
// inzwischen etwas anderes nach vorne geholt, bleibt das unangetastet.
static void forceForeground(HWND hwnd);   // Definition weiter unten (bei showMainWindow)
struct GameWndSearch { DWORD pid; HWND hit; };
static BOOL CALLBACK gameWndProc(HWND h, LPARAM lp) {
    auto* q = (GameWndSearch*)lp;
    DWORD wpid = 0; GetWindowThreadProcessId(h, &wpid);
    if (wpid != q->pid || !IsWindowVisible(h) || GetWindow(h, GW_OWNER)) return TRUE;
    RECT r{}; GetWindowRect(h, &r);
    if (r.right - r.left < 320 || r.bottom - r.top < 240) return TRUE;   // Splash-/Hilfsfenster ueberspringen
    q->hit = h; return FALSE;
}
static void raiseGameWindow(lulaunch::LaunchSession& s) {
    if (s.raised || !s.pid || GetTickCount64() > s.raiseUntil) return;
    if (GetForegroundWindow() != g_hwnd) { s.raised = true; return; }   // Nutzer ist woanders - nicht dazwischenfunken
    GameWndSearch q{ s.pid, nullptr };
    EnumWindows(gameWndProc, (LPARAM)&q);
    if (!q.hit) return;   // Fenster noch nicht da -> naechster Tick
    forceForeground(q.hit);
    s.raised = true;
    lulaunch::playLog(dataDir(), "FOREGROUND an das Spielfenster uebergeben");
}
static void launchAttachHandle(lulaunch::LaunchSession& s) {
    DWORD pid = lulaunch::probePid(s); if (!pid) return;
    HANDLE h = OpenProcess(SYNCHRONIZE, FALSE, pid); if (!h) return;
    HANDLE w = nullptr;
    if (!RegisterWaitForSingleObject(&w, h, launchWaitCb, nullptr, INFINITE, WT_EXECUTEONLYONCE)) { CloseHandle(h); return; }
    s.pid = pid; s.hProc = h; s.hWait = w;
}
// Ende einer Session: HDR ggf. aus, Spielzeit verbuchen, Button freigeben (wie endSession in main.js).
static void launchEndSession(lulaunch::LaunchSession& s, bool credit) {
    launchDetachHandle(s);
    std::string exeLow = narrow(s.exeName); for (auto& c : exeLow) c = (char)tolower((unsigned char)c);
    g_activeLaunchExes.erase(std::remove(g_activeLaunchExes.begin(), g_activeLaunchExes.end(), exeLow), g_activeLaunchExes.end());   // Watcher darf wieder uebernehmen
    if (s.useHdr && g_hdrByLauncher) { lulaunch::setHDR(false);   /* nur wenn der Launcher HDR noch verwaltet (nach der 30-s-Freigabe gehoert es wieder dem Nutzer) */ g_hdrByLauncher = false; sendToUi("hdr-status", false); }
    inputBridgeOnEnd(narrow(s.gamePath));
    if (credit && s.startTs) {
        sendToUi("play-session", { {"gamePath", narrow(s.gamePath)}, {"durationMs", (long long)(GetTickCount64() - s.startTs)} });
        netSessionFinish(narrow(s.gamePath));
    }
    sendToUi("launch-status", "idle");
    s.done = true;
}
// 4s-Tick (UI-Timer): Start-Erkennung, 30s-Freigabe, 120s-Aufgabe, Ende nach 2 leeren Checks.
static void launchTick() {
    std::lock_guard<std::mutex> lk(g_launchMx);
    for (auto& s : g_launches) {
        if (s.done) continue;
        bool running = lulaunch::probeRunning(s);
        if (!s.started) {
            if (running) {
                s.started = true; s.startTs = GetTickCount64(); s.absent = 0;
                launchAttachHandle(s);   // Exit-Wait auf den erkannten Prozess (sofortige Ende-Erkennung)
                s.raiseUntil = GetTickCount64() + 60000;   // ab jetzt 60s lang das Spielfenster nach vorne holen
                raiseGameWindow(s);
                sendToUi("launch-status", "running");
                inputBridgeOnRunning(narrow(s.gamePath));   // erst JETZT (laeuft nachweislich), nie beim Startaufruf
                // HDR wurde bei der 30s-Freigabe geparkt? Spaetstarter doch noch da -> wieder an.
                if (s.useHdr && !g_hdrByLauncher) { lulaunch::setHDR(true); g_hdrByLauncher = true; sendToUi("hdr-status", true); }
                lulaunch::playLog(dataDir(), "STARTED nach +" + std::to_string((GetTickCount64() - s.launchTs) / 1000) + "s");
            } else {
                ULONGLONG waited = GetTickCount64() - s.launchTs;
                if (!s.reenabled && waited > 30000) {
                    s.reenabled = true; sendToUi("launch-status", "idle");
                    // Missglueckter Start (BF6-Fall): UI zeigt ab hier "idle" - dann darf HDR
                    // nicht bis zum 120s-Timeout anbleiben. Jetzt aus; kommt das Spiel doch
                    // noch (Spaetstart bis 120s), schaltet der STARTED-Zweig es wieder ein.
                    if (s.useHdr && g_hdrByLauncher) { lulaunch::setHDR(false); g_hdrByLauncher = false; sendToUi("hdr-status", false); lulaunch::playLog(dataDir(), "HDR aus nach 30s ohne Start-Erkennung"); }
                }
                if (waited > 120000) { lulaunch::playLog(dataDir(), "TIMEOUT - nie erkannt nach " + std::to_string(waited / 1000) + "s."); launchEndSession(s, false); }
            }
        } else if (running) {
            s.absent = 0;
            raiseGameWindow(s);   // Fenster entsteht oft erst Sekunden nach dem Prozess
            // Handle tot (Prozess-Exit) aber probeRunning noch true -> DRM-Handoff/anderer
            // Prozess hat uebernommen: Wait auf den NEUEN Prozess umhaengen. Ohne PID
            // (Steam-Registry-Pfad) bleibt s.hProc null -> Polling-Sicherheitsnetz.
            if (s.hProc && WaitForSingleObject(s.hProc, 0) == WAIT_OBJECT_0) launchDetachHandle(s);
            if (!s.hProc) launchAttachHandle(s);
        } else if (++s.absent >= 2) {
            lulaunch::playLog(dataDir(), "ENDED - Dauer " + std::to_string((GetTickCount64() - s.startTs) / 1000) + "s");
            launchEndSession(s, true);
        }
    }
    g_launches.erase(std::remove_if(g_launches.begin(), g_launches.end(), [](const lulaunch::LaunchSession& s) { return s.done; }), g_launches.end());
    persistRunningSessions(false);   // Ende/Start sofort festhalten (Doppelbuchung nach Absturz vermeiden)
    if (g_launches.empty()) { KillTimer(g_hwnd, TIMER_LAUNCH); return; }
    // Takt dynamisch: Ende-/Handoff-Verdacht (gestartete Session ohne lebendes Handle,
    // z.B. direkt nach dem Exit-Wake) schnell mit 1s bestaetigen (absent>=2 -> Ende in
    // ~2s statt ~8s); sonst gemuetliche 4s. SetTimer ersetzt den bestehenden Timer.
    UINT next = 4000;
    for (auto& s : g_launches) if (!s.done && s.started && (!s.hProc || WaitForSingleObject(s.hProc, 0) == WAIT_OBJECT_0)) { next = 1000; break; }
    // Waehrend auf das Spielfenster gewartet wird ebenfalls 1s: mit 4s stuende Lumora sonst
    // bis zu vier Sekunden vor dem fertig geoeffneten Spiel.
    for (auto& s : g_launches) if (!s.done && !s.raised && s.raiseUntil && GetTickCount64() < s.raiseUntil) { next = 1000; break; }
    SetTimer(g_hwnd, TIMER_LAUNCH, next, nullptr);
}

// launch-game-Handler (laeuft im Worker-Thread: HDR-Wartezeit + AUMID-Suche blockieren das UI nicht).
static json launchGame(const json& args) {
    std::wstring gamePath = widen(args[0].get<std::string>());
    {   // Nur Spiele aus der eigenen Bibliothek (games.json) starten: ohne diese Pruefung konnte
        // jedes in die WebView eingeschleuste Skript beliebige Programme ausfuehren lassen.
        // Die UI speichert ein neues Spiel (save-games) vor dem ersten Start - Reihenfolge der
        // Nachrichten bleibt erhalten, darum steht es hier bereits in der Datei.
        std::wstring want = gamePath; for (auto& c : want) c = towlower(c);
        bool inLib = false;
        for (auto& g : readLibraryGames()) {
            if (!g.is_object() || !g.contains("path") || !g["path"].is_string()) continue;
            std::wstring p = widen(g["path"].get<std::string>()); for (auto& c : p) c = towlower(c);
            if (p == want) { inLib = true; break; }
        }
        if (!inLib) {
            lulaunch::playLog(dataDir(), "LAUNCH abgelehnt - Pfad steht nicht in der Bibliothek");
            return { {"success", false}, {"error", "Dieses Spiel steht nicht in der Bibliothek."} };
        }
    }
    {   // Doppelstart-Sperre: solange ein Spiel laeuft oder gerade startet (Eigen- ODER
        // Fremdstart), wird kein zweites gestartet - auch nicht dasselbe (Doppel-Instanz).
        // Ausnahme: eine Eigenstart-Session, die nach 30s nie erkannt wurde (reenabled -
        // die UI zeigt dort wieder "idle" und ein Neuversuch muss erlaubt bleiben).
        std::lock_guard<std::mutex> lk(g_launchMx);
        std::string runningPath;
        for (auto& s : g_launches) if (!s.done && (s.started || !s.reenabled)) { runningPath = narrow(s.gamePath); break; }
        if (runningPath.empty()) for (auto& [k, es] : g_extSessions) { runningPath = es.gamePath; break; }
        if (!runningPath.empty()) {
            std::string nm; for (auto& g : readLibraryGames()) if (jv(g, "path", "") == runningPath) { nm = jv(g, "name", ""); break; }
            lulaunch::playLog(dataDir(), "LAUNCH abgelehnt - es laeuft bereits: " + runningPath);
            return { {"success", false}, {"error", "\"" + (nm.empty() ? runningPath : nm) + "\" laeuft bereits - bitte zuerst beenden."} };
        }
    }
    json opts = args.size() >= 2 && args[1].is_object() ? args[1] : json::object();
    // Typsicher: opts.value() warf bei falschem Typ (z. B. args als Zahl) VOR dem try ->
    // Antwort null -> der Startknopf blieb dauerhaft auf "Wird gestartet...".
    auto optBool = [&](const char* k) { auto it = opts.find(k); return it != opts.end() && it->is_boolean() && it->get<bool>(); };
    bool useHdr = optBool("useHdr");
    // HDR war schon vor dem Start an (vom Nutzer gewollt): nicht umschalten und nach dem Spiel
    // NICHT ausschalten - vorher wurde es am Ende immer aus- statt auf den alten Zustand gesetzt.
    if (useHdr && lulaunch::hdrState().enabled) useHdr = false;
    bool admin = optBool("admin");
    auto ait = opts.find("args");
    std::wstring rawArgs = widen(ait != opts.end() && ait->is_string() ? ait->get<std::string>() : std::string());
    std::vector<std::wstring> largs = lulaunch::tokenizeArgs(rawArgs);
    try {
        if (useHdr) {
            lulaunch::setHDR(true);
            sendToUi("hdr-status", true);
            sendToUi("launch-status", "hdr-wait");
            Sleep(3000);   // HDR-Umschaltzeit wie im Original
        }
        sendToUi("launch-status", "launching");
        // Vordergrund-Recht weitergeben, BEVOR gestartet wird: sonst darf weder das Spiel noch
        // der Launcher (Steam/Shell) sich vor Lumora schieben - Windows laesst das nur dem
        // aktuellen Vordergrund-Prozess zu, und das ist nach dem Hotkey Lumora. ASFW_ANY, weil
        // die Ziel-PID hier noch unbekannt ist (Steam startet das Spiel selbst).
        AllowSetForegroundWindow(ASFW_ANY);
        std::wstring low = gamePath; for (auto& c : low) c = towlower(c);
        bool isLnk = low.size() > 4 && low.rfind(L".lnk") == low.size() - 4;
        bool isXbox = std::regex_search(gamePath, std::wregex(LR"(\\XboxGames\\)", std::regex::icase));
        std::string appId = isXbox ? "" : lulaunch::steamAppIdForExe(gamePath);
        size_t dirSl = gamePath.find_last_of(L"\\/");
        std::wstring gameDir = dirSl == std::wstring::npos ? std::wstring() : gamePath.substr(0, dirSl);   // ohne Trenner: kein Arbeitsordner statt der Exe selbst
        // Argumente so weitergeben, wie der Nutzer sie geschrieben hat: das Zerlegen + Zusammenfuegen
        // mit Leerzeichen entfernte Anfuehrungszeichen (-config "C:\Mein Ordner\x.ini" kam zerteilt an).
        std::wstring argStr = rawArgs;
        while (!argStr.empty() && iswspace(argStr.back())) argStr.pop_back();
        while (!argStr.empty() && iswspace(argStr.front())) argStr.erase(argStr.begin());

        HINSTANCE rc = nullptr;
        if (isXbox) {
            // UWP: Exe ist gesperrt -> Start ueber die AUMID (shell:appsFolder)
            std::wstring aumid = lulaunch::xboxAumidForGame(gamePath);
            if (!aumid.empty()) rc = ShellExecuteW(nullptr, L"open", (L"shell:appsFolder\\" + aumid).c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            else rc = ShellExecuteW(nullptr, L"open", gamePath.c_str(), argStr.empty() ? nullptr : argStr.c_str(), gameDir.empty() ? nullptr : gameDir.c_str(), SW_SHOWNORMAL);
        } else if (!appId.empty() && !admin) {
            // Steam-Spiel UEBER Steam (DRM + Steam-Spielzeit); Argumente via steam://run
            std::wstring url = largs.empty() ? (L"steam://rungameid/" + luart::toW(appId))
                : (L"steam://run/" + luart::toW(appId) + L"//" + luart::toW(luart::urlEnc(narrow(argStr))));
            rc = ShellExecuteW(nullptr, L"open", url.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        } else if (isLnk) {
            // Verknuepfung: Startparameter und "Als Administrator" galten hier frueher nicht, obwohl der
            // Optionsdialog beides anbietet. Windows haengt die Parameter an die der Verknuepfung an
            // (gemessen 09.12.) und kennt fuer Verknuepfungen denselben Administrator-Start wie fuer Programme.
            rc = ShellExecuteW(nullptr, admin ? L"runas" : L"open", gamePath.c_str(), argStr.empty() ? nullptr : argStr.c_str(), nullptr, SW_SHOWNORMAL);
        } else if (admin) {
            rc = ShellExecuteW(nullptr, L"runas", gamePath.c_str(), argStr.empty() ? nullptr : argStr.c_str(), gameDir.empty() ? nullptr : gameDir.c_str(), SW_SHOWNORMAL);   // UAC
        } else {
            rc = ShellExecuteW(nullptr, L"open", gamePath.c_str(), argStr.empty() ? nullptr : argStr.c_str(), gameDir.empty() ? nullptr : gameDir.c_str(), SW_SHOWNORMAL);
        }

        // Start abgelehnt (Datei fehlt, keine Zuordnung z. B. Steam nicht installiert, UAC abgebrochen):
        // sofort melden, statt 30 s auf ein Spiel zu warten, das nie kommt. HDR zuruecknehmen.
        if ((INT_PTR)rc <= 32) {
            DWORD le = GetLastError();
            if (useHdr) { lulaunch::setHDR(false); sendToUi("hdr-status", false); }
            sendToUi("launch-status", "idle");
            lulaunch::playLog(dataDir(), "LAUNCH fehlgeschlagen - ShellExecute " + std::to_string((INT_PTR)rc) + " / " + std::to_string(le));
            bool abgebrochen = le == ERROR_CANCELLED;
            return { {"success", false}, {"error", abgebrochen ? std::string("Start abgebrochen.")
                : "Das Spiel konnte nicht gestartet werden (Windows-Fehler " + std::to_string((INT_PTR)rc) + ")."} };
        }

        lulaunch::LaunchSession s;
        s.gamePath = gamePath; s.gameDir = gameDir; s.isLnk = isLnk; s.useHdr = useHdr;
        s.appId = appId; s.launchTs = GetTickCount64();
        s.exeName = lulaunch::resolveProcessName(gamePath);
        if (useHdr) g_hdrByLauncher = true;
        lulaunch::playLog(dataDir(), "LAUNCH " + narrow(s.exeName) + " kind=" + (isXbox ? "xbox" : (!appId.empty() ? "steam" : (isLnk ? "lnk" : "direct"))) + " appid=" + (appId.empty() ? "-" : appId));
        {
            std::lock_guard<std::mutex> lk(g_launchMx);
            // Eine fruehere Eigenstart-Sitzung, die nach 30 s nicht erkannt und darum freigegeben
            // wurde, wird durch diesen Neustart abgeloest. Blieb sie aktiv, erkannten beide
            // Sitzungen das Spiel und die Spielzeit wurde doppelt gebucht. (HDR hat sie bei der
            // Freigabe schon abgegeben; ein Exit-Wait existiert erst ab der Erkennung.)
            for (auto& alt : g_launches) if (!alt.done && !alt.started && alt.reenabled) {
                std::string altLow = narrow(alt.exeName); for (auto& c : altLow) c = (char)tolower((unsigned char)c);
                g_activeLaunchExes.erase(std::remove(g_activeLaunchExes.begin(), g_activeLaunchExes.end(), altLow), g_activeLaunchExes.end());
                launchDetachHandle(alt);
                alt.done = true;
                lulaunch::playLog(dataDir(), "ABGELOEST durch Neustart: " + altLow);
            }
            std::string exeLow = narrow(s.exeName); for (auto& c : exeLow) c = (char)tolower((unsigned char)c);
            g_activeLaunchExes.push_back(exeLow);         // Fremdstart-Watcher: dieses Spiel gehoert jetzt dem Eigenstart-Monitor
            auto ext = g_extSessions.find(exeLow);        // lief es schon fremd? Dort sauber abschliessen (keine Doppelzaehlung)
            if (ext != g_extSessions.end()) {
                sendToUi("play-session", { {"gamePath", ext->second.gamePath}, {"durationMs", (long long)(GetTickCount64() - ext->second.startTs)} });
                extDetachHandle(ext->second);   // Exit-Wait + Prozess-Handle freigeben (vorher Leck)
                g_extSessions.erase(ext);
                sendExternalRunning();
            }
            g_launches.push_back(std::move(s));
        }
        SetTimer(g_hwnd, TIMER_LAUNCH, 4000, nullptr);   // Tick im UI-Thread
        return { {"success", true} };
    } catch (...) {
        if (useHdr) { lulaunch::setHDR(false); sendToUi("hdr-status", false); }
        sendToUi("launch-status", "idle");
        return { {"success", false}, {"error", "Startfehler"} };
    }
}

// --- Modul: Streaming-HTTP-Server (Port 8787, Routen 1:1 aus bcStartServer/main.js) ---
static const int BROADCAST_PORT = 8787;   // TCP: player.html + WHEP-Signalisierung (Proxy vor mediamtx)
static const int MTX_WHEP_PORT = 8889;    // localhost: mediamtx WHEP-HTTP (hinter dem Proxy)
static const char* MTX_PATH = "live";     // mediamtx-Pfadname
static const int MTX_RTSP_PORT = 8554, MTX_API_PORT = 9997, MTX_ICE_UDP = 8189;
static const int MTX_RTP_UDP = 8556, MTX_RTCP_UDP = 8557, MTX_TS_UDP = 8558;
static lusrv::HttpServer g_streamSrv;
static bool g_streamSrvUp = false;
// ---- Sperren des Stream-Moduls (Pruefbericht 05.12.2026, "kritisch": g_bcState wurde aus
// Router-Phase, IP-Waechter, Capture-Lese-Thread, HTTP-Threads und UI ungesperrt gelesen und
// neu zugewiesen -> undefiniertes Verhalten im JSON-Baum bis zum Absturz).
// g_bcMx schuetzt g_bcState und die Stream-Globalen (g_bcPinholeIds, g_bcSessionIds,
// g_bcCopyPending, g_bcV4Mapped, g_capAv1, g_accessKey, g_blockedIps/-Vids, g_playerHtmlCache,
// g_watchCode, Codec-Bedarf). Regeln:
//  - unter g_bcMx NUR Speicherzugriffe: kein Netz, kein Prozessstart, kein PostMessage/
//    SendMessage (auch kein sendToUi/bcPushState), keine Dateizugriffe, kein loadSettings/
//    settingsAendern (Sperre der Einstellungen wird nie unter g_bcMx genommen);
//  - g_bcMx und g_groupMx (Gruppen-Modul) werden NIE verschachtelt gehalten;
//  - Muster: Kopie ziehen -> freigeben -> arbeiten -> kurz sperren und zurueckschreiben.
// Start/Stopp serialisiert g_bcLifeRMx (ganzer Ablauf, ausserhalb von g_bcMx); g_bcGen zaehlt
// Stream-Sitzungen, damit Router-Phase, IP-Waechter und Watchdogs einer ALTEN Sitzung nach
// Stopp/Neustart nichts mehr anfassen.
static std::recursive_mutex g_bcMx;
static std::atomic<unsigned> g_bcGen{ 0 };
static json g_bcState = { {"active", false} };
#define BC_LOCK std::lock_guard<std::recursive_mutex> bcLk_(g_bcMx)
static json bcSnapshot() { BC_LOCK; return g_bcState; }
static bool bcBool(const char* k, bool def) { BC_LOCK; auto it = g_bcState.find(k); return (it != g_bcState.end() && it->is_boolean()) ? it->get<bool>() : def; }
static int bcInt(const char* k, int def) { BC_LOCK; auto it = g_bcState.find(k); return (it != g_bcState.end() && it->is_number()) ? it->get<int>() : def; }
static std::string bcStr(const char* k) { BC_LOCK; auto it = g_bcState.find(k); return (it != g_bcState.end() && it->is_string()) ? it->get<std::string>() : std::string(); }
static void bcSet(const char* k, const json& v) { BC_LOCK; g_bcState[k] = v; }
static bool bcActive() { return bcBool("active", false); }
// Schreibt nur, wenn die Sitzung noch dieselbe ist (Router-Phase/IP-Waechter nach Stopp+Start).
static bool bcSetIfGen(unsigned gen, const json& patch) {
    BC_LOCK;
    if (g_bcGen.load() != gen || !jv(g_bcState, "active", false)) return false;
    for (auto& [k, v] : patch.items()) g_bcState[k] = v;
    return true;
}
static std::vector<std::string> g_bcPinholeIds;   // IPv6-Pinholes der Sitzung (Teardown beim Stopp), unter g_bcMx
static bool g_bcV4Mapped = false;                 // IPv4-Portfreigaben stehen (Teardown/Erneuerung), unter g_bcMx
static ULONGLONG g_bcV4MappedAt = 0;              // Zeitpunkt der letzten (Neu-)Freigabe fuer die Lease-Erneuerung
static std::string g_playerHtmlCache;
static std::set<std::string> g_blockedIps;    // kick mit Sperre (bis App-Ende), unter g_bcMx
static std::set<std::string> g_blockedVids;   // dito ueber die Zuschauer-Kennung - wirkt auch ueber die Vermittlung
static std::set<std::string> g_grantedIps;    // Quelladressen, die den Tuersteher bestanden haben (fuer /cfg-TURN-Daten)
static std::mutex g_qosMx;
struct QosEntry { ULONGLONG t; bool bad; double lossRate; int badStreak; ULONGLONG first; long long pkts; std::string ip; int schwerStreak = 0; };
static std::map<std::string, QosEntry> g_qosMap;   // Zuschauer-QoS fuer die adaptive Bitrate
// Rechenkern der Verlustregelung, ohne Uhr und globalen Zustand (Selbsttest --test-regelung).
static const double QOS_SCHWER = 0.12;            // ab diesem Verlust Notabstieg
static const long long QOS_MIN_PKTS = 500;        // kleinere Fenster tragen keine Aussage (9 von 16 sind 56%, aber kein Signal)
static const ULONGLONG QOS_SCHONFRIST = 12000;    // ms ab der ersten Meldung eines Zuschauers
// Neues Messfenster eines Zuschauers. first = Zeitpunkt seiner ersten Meldung (bleibt erhalten).
static QosEntry qosFenster(const QosEntry* prev, ULONGLONG now, long long recv, long long lost, long long drop, long long frz, const std::string& ip) {
    QosEntry e{};
    e.t = now; e.ip = ip; e.pkts = lost + recv; e.first = prev ? prev->first : now;
    e.lossRate = e.pkts > 0 ? (double)lost / (double)e.pkts : 0.0;
    e.bad = e.lossRate > 0.02 || ((frz > 0 || drop > 15) && e.lossRate > 0.005);
    e.badStreak = e.bad ? (prev ? prev->badStreak : 0) + 1 : 0;
    e.schwerStreak = (e.lossRate >= QOS_SCHWER && e.pkts >= QOS_MIN_PKTS) ? (prev ? prev->schwerStreak : 0) + 1 : 0;
    return e;
}
// Gesamturteil ueber alle Zuschauer; veraltete Eintraege fallen heraus. bad = normale Stufe runter,
// worstLoss = hoechster BESTAETIGTER Verlust (>= QOS_SCHWER -> Notabstieg).
// Schonfrist: Verlust in den ersten 12 s zaehlt nicht, weil ein einzelnes schlechtes Startfenster
// (Decoder-Anlauf, Pufferaufbau) den Stream sonst minutenlang grundlos drosselt. Ausnahme: ZWEI
// schwere Fenster in Folge sind kein Anlauf-Effekt mehr, sondern eine ueberlastete Strecke.
static void qosBewerten(std::map<std::string, QosEntry>& m, ULONGLONG now, bool& bad, double& worstLoss) {
    bad = false; worstLoss = 0;
    for (auto it = m.begin(); it != m.end();) {
        const QosEntry& e = it->second;
        if (now - e.t > 15000) { it = m.erase(it); continue; }
        bool schonfrist = now - e.first < QOS_SCHONFRIST;
        if (!schonfrist && e.badStreak >= 2) bad = true;
        bool bestaetigt = schonfrist ? e.schwerStreak >= 2 : e.badStreak >= 2;
        if (now - e.t <= 8000 && bestaetigt && e.pkts >= QOS_MIN_PKTS && e.lossRate > worstLoss) worstLoss = e.lossRate;
        ++it;
    }
}

// Zweites Verlustsignal: die Empfangsberichte der Browser an das Relay (RTCP). Die /qos-Meldungen des Players laufen durch
// dieselbe Leitung wie das Bild und blieben bei einer verstopften Strecke stecken - ohne sie griff die Regelung nie ein und der
// Zuschauer sah nur Schwarz (Protokoll 27.12.2026). Hier zaehlt nur SCHWERER, anhaltender Verlust (Notabstieg):
// ab 60 % nach 2, ab 30 % nach 3, ab 12 % nach 5 Zuschauertakten (je 2 s) in Folge. Maessigen Verlust beurteilen weiter die Meldungen.
struct RrStand { uint32_t hoch = 0; long long verl = 0; int schwer = 0, sehr = 0, fast = 0; long long ges = 0, weg = 0; };
static std::map<std::string, RrStand> g_rrMap;   // je Relay-Sitzung, unter g_qosMx
static double rrTakt(RrStand& r, uint32_t hoch, long long verl, long long& pakete) {   // Verlustanteil, wenn bestaetigt, sonst 0
    const long long e = (long long)(int32_t)(hoch - r.hoch), v = (std::max)(0ll, verl - r.verl);
    r.hoch = hoch; r.verl = verl; pakete = 0;
    const double q = e >= QOS_MIN_PKTS / 2 ? (std::min)(1.0, (double)v / (double)e) : 0.0;
    if (q < QOS_SCHWER) { r.schwer = r.sehr = r.fast = 0; r.ges = r.weg = 0; return 0; }
    r.schwer++; r.sehr = q >= 0.30 ? r.sehr + 1 : 0; r.fast = q >= 0.60 ? r.fast + 1 : 0; r.ges += e; r.weg += (std::min)(v, e);
    if (r.fast < 2 && r.sehr < 3 && r.schwer < 5) return 0;
    pakete = r.ges; return (double)r.weg / (double)r.ges;
}
static int notStufen(double verlust) { return verlust >= 0.80 ? 5 : verlust >= 0.60 ? 4 : verlust >= 0.30 ? 3 : 2; }   // je mehr verloren geht, desto weiter herunter

// Kurzlebige Prozess-weite Log-Sperre: Rotation (Umbenennen) und Anhaengen duerfen sich nicht kreuzen.
static std::mutex g_logMx;
static void bcLogStream(const std::string& msgIn) {   // gleiches Log wie die Electron-App
    // Zeilenumbrueche aus (teils fremdbestimmten) Texten entfernen - sonst liessen sich ueber
    // /freeze-log oder Zuschauer-Angaben gefaelschte Logzeilen einschleusen.
    std::string msg = msgIn;
    for (auto& ch : msg) if (ch == '\r' || ch == '\n') ch = ' ';
    if (msg.size() > 2000) msg.resize(2000);
    wchar_t tmp[MAX_PATH] = {}; DWORD tl = GetEnvironmentVariableW(L"TEMP", tmp, MAX_PATH);
    if (!tl || tl >= MAX_PATH) { tmp[0] = 0; GetTempPathW(MAX_PATH, tmp); size_t l = wcslen(tmp); if (l && tmp[l - 1] == L'\\') tmp[l - 1] = 0; }
    std::wstring path = std::wstring(tmp) + L"\\k-toolz-stream.log";
    std::lock_guard<std::mutex> lk(g_logMx);
    // Rotation ab 5 MB: vorher wuchs das Log unbegrenzt (bis 300 KB je /freeze-log-Anfrage).
    WIN32_FILE_ATTRIBUTE_DATA fa{};
    if (GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fa) && (fa.nFileSizeHigh || fa.nFileSizeLow > 5u * 1024 * 1024))
        MoveFileExW(path.c_str(), (path + L".old").c_str(), MOVEFILE_REPLACE_EXISTING);
    FILE* f = nullptr; _wfopen_s(&f, path.c_str(), L"ab");
    if (!f) return;
    SYSTEMTIME st; GetLocalTime(&st);
    fprintf(f, "%02d:%02d:%02d  %s\n", st.wHour, st.wMinute, st.wSecond, msg.c_str());
    fclose(f);
}
// ---- Text-Helfer fuer fremde Eingaben (Query-Parameter von Zuschauern/Vermittlung) ----
static std::string utf8Kuerzen(const std::string& s, size_t maxChars) { return lulan::utf8Kuerzen(s, maxChars, true); }
// Prozent-Dekodierung wie PHP rawurldecode: NUR %XX, '+' bleibt '+' (rawurlencode kodiert das
// Leerzeichen als %20). Ungueltige %-Folgen bleiben woertlich stehen.
static std::string urlDecode(const std::string& s) {
    auto hv = [](char c) -> int { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1; };
    std::string o; o.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '%' && i + 2 < s.size() && hv(s[i + 1]) >= 0 && hv(s[i + 2]) >= 0) { o.push_back((char)(hv(s[i + 1]) * 16 + hv(s[i + 2]))); i += 2; }
        else o.push_back(s[i]);
    }
    return o;
}
// Rohwert eines Query-Parameters (exakter Schluessel am Anfang oder nach '&').
static std::string queryRaw(const std::string& query, const char* key) {
    std::string pat = std::string(key) + "=";
    size_t p = 0;
    while ((p = query.find(pat, p)) != std::string::npos) {
        if (p == 0 || query[p - 1] == '&') { std::string v = query.substr(p + pat.size()); size_t amp = v.find('&'); return amp == std::string::npos ? v : v.substr(0, amp); }
        p += pat.size();
    }
    return std::string();
}
// Zuschauer-Kennung: nur [a-zA-Z0-9], 1..32 (Schnittstelle zur Vermittlung, Signatur v2).
static bool vidGueltig(const std::string& v) {
    if (v.empty() || v.size() > 32) return false;
    for (unsigned char c : v) if (!isalnum(c)) return false;
    return true;
}
// Zuschauer transparent informieren (Freeze-Frame/Bitrate-Toast) - wie bcBroadcastSwitch.
static void bcBroadcastSwitch(const std::string& kind, int kbit) {
    json d = { {"kind", kind}, {"kbit", kbit} };
    g_streamSrv.sse.broadcast("data: " + jdump(d) + "\n\n");
}
// QoS-Bericht eines Players (Logik 1:1 inkl. der Render-Metrik-Lehren: frz/drop
// zaehlen nur bei echtem Paketverlust; badStreak gegen Einzel-Ruckler).
static void bcQosReport(const std::string& ip, const json& q) {
    if (!q.is_object()) return;
    if (ip == "::1" || ip.rfind("127.", 0) == 0) return;   // eigene Vorschau
    // Ungeschuetzte Route (Pruefbericht: erfundene Verlustmeldungen hielten den Stream dauerhaft auf
    // Mindestbitrate). Die Meldung traegt keine Sitzungskennung des Relays (player.html schickt eine
    // Zufalls-id), eine harte Bindung an eine Relay-Session geht daher nur mit Player-Aenderung.
    // Hier: nur bei tatsaechlich verbundenen Zuschauern, je Kennung hoechstens alle 3 s (Player
    // meldet alle 5 s), je Quelladresse hoechstens 16 Kennungen (Vermittlung buendelt alle Grid-
    // Zuschauer unter ihrer Adresse), insgesamt 64; gesperrte Adressen zaehlen nicht.
    if (bcInt("viewers", 0) <= 0) return;
    { BC_LOCK; if (g_blockedIps.count(ip)) return; }
    auto num = [&](const char* k) -> long long { auto it = q.find(k); return (it != q.end() && it->is_number()) ? (std::max)(0ll, it->get<long long>()) : 0ll; };
    long long recv = num("recv"), lost = num("lost"), drop = num("drop"), frz = num("frz");
    std::string key;
    if (q.contains("id") && q["id"].is_string()) for (unsigned char c : q["id"].get<std::string>()) { if (isalnum(c) && key.size() < 40) key.push_back((char)c); }
    key = ip + "#" + key;   // Kennung je Quelladresse (fremde Adresse kann keine fremde Kennung ueberschreiben)
    std::lock_guard<std::mutex> lk(g_qosMx);
    auto prev = g_qosMap.find(key);
    ULONGLONG nowT = GetTickCount64();
    if (prev != g_qosMap.end() && nowT - prev->second.t < 3000) return;   // zu schnell nacheinander
    if (prev == g_qosMap.end()) {
        int perIp = 0; for (auto& [k, e] : g_qosMap) if (e.ip == ip) perIp++;
        if (perIp >= 16 || g_qosMap.size() >= 64) return;
    }
    QosEntry neu = qosFenster(prev != g_qosMap.end() ? &prev->second : nullptr, nowT, recv, lost, drop, frz, ip);
    g_qosMap[key] = neu;
    if (neu.bad) bcLogStream("qos: " + key + " lost=" + std::to_string(lost) + "/" + std::to_string(lost + recv) + " !");
    // Diagnosezeile JEDER Meldung (alle 5 s je Zuschauer): vorher nur schlechte Fenster und nur der
    // Verlust - Bildrate, verworfene/eingefrorene Frames und Decoder des Zuschauers gingen verloren,
    // Schwankungen ohne Paketverlust waren im Log unsichtbar.
    auto numS = [&](const char* k) -> std::string {
        if (!q.contains(k) || q[k].is_null()) return "-";
        if (q[k].is_number_float()) { char b[32]; snprintf(b, sizeof(b), "%.1f", q[k].get<double>()); return b; }
        if (q[k].is_number()) return std::to_string(q[k].get<long long>());
        if (q[k].is_boolean()) return q[k].get<bool>() ? "ja" : "nein";
        return "-";
    };
    std::string dec = q.contains("dec") && q["dec"].is_string() ? utf8Kuerzen(q["dec"].get<std::string>(), 40) : "-";
    bcLogStream("qos-diag: " + key + " fps=" + numS("fps") + " recv=" + std::to_string(recv) + " lost=" + std::to_string(lost)
        + " drop=" + std::to_string(drop) + " frz=" + std::to_string(frz) + " jit=" + numS("jit") + "ms rtt=" + numS("rtt")
        + "ms dec=" + (dec.empty() ? "-" : dec) + " hw=" + numS("hw") + " res=" + numS("w") + "x" + numS("h")
        + " pause=" + numS("ps") + " wiedergabe=" + numS("ct") + "ms");
}
// --- Verbindungstest (STUN-NAT-Erkennung + UPnP-/IPv6-Proben, 1:1 aus main.js) ---
struct StunResult { std::string ip; int port = 0; };
static bool stunQuery(SOCKET s, const char* host, int port, StunResult& out) {
    addrinfo hints{}; hints.ai_family = AF_INET; hints.ai_socktype = SOCK_DGRAM;
    addrinfo* ai = nullptr;
    if (getaddrinfo(host, std::to_string(port).c_str(), &hints, &ai) != 0 || !ai) return false;
    unsigned char req[20] = {}; req[0] = 0x00; req[1] = 0x01;   // Binding Request
    req[4] = 0x21; req[5] = 0x12; req[6] = 0xa4; req[7] = 0x42; // Magic Cookie
    static std::random_device rd; for (int i = 8; i < 20; ++i) req[i] = (unsigned char)(rd() & 0xFF);
    sendto(s, (const char*)req, 20, 0, ai->ai_addr, (int)ai->ai_addrlen);
    freeaddrinfo(ai);
    DWORD to = 3000; setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char*)&to, sizeof(to));
    unsigned char buf[512];
    int n = recv(s, (char*)buf, sizeof(buf), 0);
    if (n < 24) return false;
    // Nur die Antwort auf DIESE Anfrage annehmen: Binding Success (0x0101), gleicher Magic Cookie,
    // gleiche Transaktionskennung - sonst koennte ein fremdes Paket eine falsche Adresse liefern (T7).
    if (buf[0] != 0x01 || buf[1] != 0x01 || memcmp(buf + 4, req + 4, 16) != 0) return false;
    int off = 20;
    while (off + 4 <= n) {   // XOR-MAPPED-ADDRESS (0x0020) bzw. MAPPED-ADDRESS (0x0001)
        int type = (buf[off] << 8) | buf[off + 1], len = (buf[off + 2] << 8) | buf[off + 3];
        const unsigned char* v = buf + off + 4;
        if (off + 4 + len > n) return false;   // Attribut ragt ueber das Paket hinaus: frueher bis zu 8 Byte dahinter gelesen (T7)
        if ((type == 0x0020 || type == 0x0001) && len >= 8 && v[1] == 0x01) {   // nur IPv4-Familie
            bool x = type == 0x0020;
            out.port = ((v[2] << 8) | v[3]) ^ (x ? 0x2112 : 0);
            unsigned char b[4] = { v[4], v[5], v[6], v[7] };
            if (x) { b[0] ^= 0x21; b[1] ^= 0x12; b[2] ^= 0xa4; b[3] ^= 0x42; }
            char ip[20]; sprintf_s(ip, "%d.%d.%d.%d", b[0], b[1], b[2], b[3]);
            out.ip = ip;
            return true;
        }
        off += 4 + len + ((4 - (len % 4)) % 4);
    }
    return false;
}
// Mehrere STUN-Server am SELBEN Socket: gleiche IP, verschiedene Ports = symmetrisches NAT.
static json detectNat() {
    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == INVALID_SOCKET) return { {"ok", false} };
    sockaddr_in b{}; b.sin_family = AF_INET; bind(s, (sockaddr*)&b, sizeof(b));
    std::vector<StunResult> res;
    for (auto& [h, p] : std::vector<std::pair<const char*, int>>{ {"stun.l.google.com", 19302}, {"stun1.l.google.com", 19302}, {"stun.cloudflare.com", 3478} }) {
        StunResult r; if (stunQuery(s, h, p, r)) res.push_back(r);
    }
    closesocket(s);
    if (res.empty()) return { {"ok", false} };
    std::string ip = res[0].ip;
    int o0 = atoi(ip.c_str()); int o1 = atoi(ip.c_str() + ip.find('.') + 1);
    bool cgn = o0 == 100 && o1 >= 64 && o1 <= 127;
    bool priv = o0 == 10 || (o0 == 172 && o1 >= 16 && o1 <= 31) || (o0 == 192 && o1 == 168);
    std::set<int> ports; for (auto& r : res) ports.insert(r.port);
    return { {"ok", true}, {"ip", ip}, {"cgn", cgn}, {"priv", priv}, {"symmetric", ports.size() > 1} };
}
// Oeffentliche IPv4, wie das INTERNET sie sieht (STUN) - nicht die WAN-Adresse des Routers (UPnP
// GetExternalIPAddress). Hinter Carrier-NAT (RFC 6598, 100.64.0.0/10) sind das zwei verschiedene
// Adressen, und nur die STUN-Adresse ist ueberhaupt adressierbar. Bis 4.0.0 ging die Router-Adresse
// als Zuschauer-Link und ICE-Kandidat hinaus (Befund 31.10.2026: 100.66.x in Raum und Relay-Config).
static std::string bcStunIPv4() {
    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == INVALID_SOCKET) return "";
    sockaddr_in b{}; b.sin_family = AF_INET; bind(s, (sockaddr*)&b, sizeof(b));
    StunResult r; std::string ip;
    for (auto& [h, p] : std::vector<std::pair<const char*, int>>{ {"stun.l.google.com", 19302}, {"stun.cloudflare.com", 3478} })
        if (stunQuery(s, h, p, r)) { ip = r.ip; break; }
    closesocket(s);
    return ip;
}
static bool bcIsCgnRange(const std::string& ip) {
    size_t d = ip.find('.'); if (ip.empty() || d == std::string::npos) return false;
    int o0 = atoi(ip.c_str()), o1 = atoi(ip.c_str() + d + 1);
    return o0 == 100 && o1 >= 64 && o1 <= 127;
}
// Adressfamilien im Zuschauer-Angebot (SDP). host-Kandidaten verstecken Browser hinter mDNS
// (".local"), aussagekraeftig sind srflx/relay. Ein Zuschauer ohne IPv6-Kandidat erreicht einen nur
// per IPv6 erreichbaren Streamer nie - genau das blieb am 30.10.2026 im Log unsichtbar.
static std::string bcSdpCandidateSummary(const std::string& sdp, bool& hasV4, bool& hasV6) {
    int v4 = 0, v6 = 0, mdns = 0, relay = 0; hasV4 = hasV6 = false;
    size_t p = 0;
    while ((p = sdp.find("a=candidate:", p)) != std::string::npos) {
        size_t e = sdp.find('\n', p);
        std::istringstream is(sdp.substr(p + 12, e == std::string::npos ? std::string::npos : e - p - 12));
        std::string fnd, comp, proto, prio, ip, port, t, typ; is >> fnd >> comp >> proto >> prio >> ip >> port >> t >> typ;
        p += 12;
        if (ip.empty()) continue;
        if (ip.find(".local") != std::string::npos) { mdns++; continue; }
        if (ip.rfind("fe80:", 0) == 0) continue;   // link-local IPv6: nur im eigenen LAN gueltig, sagt nichts ueber Internet-IPv6
        if (typ == "relay") relay++;
        if (ip.find(':') != std::string::npos) { v6++; hasV6 = true; } else { v4++; hasV4 = true; }
    }
    return "v4=" + std::to_string(v4) + " v6=" + std::to_string(v6) + " mdns=" + std::to_string(mdns) + " relay=" + std::to_string(relay);
}
static std::string bcUaShort(const std::string& ua);
static json bcReachInfo();   // gemessene Erreichbarkeit (Definition beim Broadcast-Zustand weiter unten)
static bool bcIsDead(const std::string& ip);   // tote Kandidaten (Definition bei den Pinhole-Globalen)
// Kompletter Verbindungstest (die UI zeigt die Texte unveraendert).
static json runConnectivityTest() {
    json steps = json::array();
    json nat = detectNat();
    if (!jv(nat, "ok", false)) {
        steps.push_back({ {"key","ip"},{"state","error"},{"label",zs("Öffentliche Adresse", "Public address")},{"detail",zs("Keine Antwort vom STUN-Server – ausgehendes UDP scheint blockiert (Firewall/Netzwerk). Streaming ist so nicht möglich.", "No reply from the STUN server – outgoing UDP seems to be blocked (firewall/network). Streaming is not possible this way.")} });
        return { {"verdict","error"}, {"steps", steps} };
    }
    std::string ip = jv(nat, "ip", "");
    // Carrier-NAT sieht man NICHT an der STUN-Adresse (die ist immer oeffentlich), sondern daran, dass
    // der Router eine andere WAN-Adresse meldet (meist 100.64.0.0/10) als das Internet sieht.
    std::string routerIp = luupnp::getExternalIp();
    bool cgn = jv(nat, "cgn", false) || jv(nat, "priv", false) || bcIsCgnRange(routerIp) || (!routerIp.empty() && routerIp != ip);
    std::string v6 = luupnp::publicIPv6();
    bool v6Ok = false;
    // Laeuft gerade ein Stream, belegt er dieselben Ports: eine Probe-Freigabe mit anschliessendem
    // Loeschen (DeletePortMapping kennt nur Port+Protokoll) entfernte bis 05.12.2026 die AKTIVEN
    // Freigaben des Streams. Dann gilt das Ergebnis des laufenden Streams statt einer Probe.
    bool streamLaeuft = false, streamV4 = false, streamV6 = false;
    { BC_LOCK;
      streamLaeuft = jv(g_bcState, "active", false); streamV4 = g_bcV4Mapped; streamV6 = !g_bcPinholeIds.empty(); }
    if (streamLaeuft) v6Ok = !v6.empty() && streamV6;
    else if (!v6.empty()) { std::string id = luupnp::addPinhole(v6, MTX_ICE_UDP, "UDP"); if (!id.empty()) { v6Ok = true; luupnp::deletePinhole(id); } }
    if (cgn) {
        if (v6Ok) steps.push_back({ {"key","ip"},{"state","warn"},{"label",zs("Öffentliche IPv4", "Public IPv4")},{"detail",zs("Kein eigenes öffentliches IPv4 (DS-Lite / Carrier-NAT: Router ", "No public IPv4 of your own (DS-Lite / carrier-grade NAT: router ") + (routerIp.empty() ? "?" : routerIp) + ", Internet " + ip + zs("). Das ist aber ok – über IPv6 (siehe unten) bist du trotzdem direkt erreichbar.", "). That is fine – you can still be reached directly over IPv6 (see below).")} });
        else steps.push_back({ {"key","ip"},{"state","error"},{"label",zs("Öffentliche IPv4", "Public IPv4")},{"detail",zs("Dein Anschluss hat keine eigene öffentliche IPv4 (DS-Lite / Carrier-NAT: Router ", "Your connection has no public IPv4 of its own (DS-Lite / carrier-grade NAT: router ") + (routerIp.empty() ? "?" : routerIp) + ", Internet " + ip + zs(") und auch kein nutzbares IPv6. Direktes Streaming ist so nicht möglich – ein Relay-Server wäre nötig, oder beim Provider echtes IPv4 anfragen (oft kostenlos).", ") and no usable IPv6 either. Direct streaming is not possible this way – you would need a relay server, or ask your provider for a real IPv4 address (often free).")} });
    } else steps.push_back({ {"key","ip"},{"state","ok"},{"label",zs("Öffentliche IPv4", "Public IPv4")},{"detail", ip} });
    if (jv(nat, "symmetric", false))
        steps.push_back({ {"key","nat"},{"state","warn"},{"label",zs("NAT-Typ", "NAT type")},{"detail",zs("Symmetrisches NAT – manche Zuschauer erreichen dich evtl. nur über eine feste Portfreigabe oder einen Relay.", "Symmetric NAT – some viewers may only reach you through a fixed port forwarding or a relay.")} });
    else steps.push_back({ {"key","nat"},{"state","ok"},{"label",zs("NAT-Typ", "NAT type")},{"detail",zs("Cone-NAT – direkte Verbindung möglich.", "Cone NAT – direct connection possible.")} });
    bool tcpOk = false, udpOk = false;
    if (streamLaeuft) tcpOk = udpOk = streamV4;   // Ergebnis des laufenden Streams (s.o.)
    else {
        tcpOk = luupnp::mapPort(BROADCAST_PORT, "TCP", "StreamToFriend Verbindungstest", 120); if (tcpOk) luupnp::unmapPort(BROADCAST_PORT, "TCP");
        udpOk = luupnp::mapPort(MTX_ICE_UDP, "UDP", "StreamToFriend Verbindungstest", 120); if (udpOk) luupnp::unmapPort(MTX_ICE_UDP, "UDP");
    }
    if (tcpOk && udpOk)
        steps.push_back({ {"key","upnp"},{"state","ok"},{"label",zs("Router-Portfreigabe (UPnP)", "Router port forwarding (UPnP)")},{"detail",zs("StreamToFriend kann die nötigen IPv4-Ports beim Streamstart automatisch öffnen.", "StreamToFriend can open the required IPv4 ports automatically when a stream starts.")} });
    else {
        std::string found = luupnp::routerName().empty() ? "" : (zs("Erkannter Router: ", "Detected router: ") + luupnp::routerName() + ". ");
        std::string alt = v6Ok ? zs(" (Zur Not läuft es aber über den IPv6-Direktweg – siehe unten.)", " (If need be, it still works over the direct IPv6 path – see below.)") : "";
        steps.push_back({ {"key","upnp"},{"state","warn"},{"label",zs("Router-Portfreigabe (UPnP)", "Router port forwarding (UPnP)")},{"detail",zs("Der Router öffnet die IPv4-Ports nicht selbst. ", "The router does not open the IPv4 ports by itself. ") + found + zs("Die genaue Schritt-für-Schritt-Anleitung für deinen Router bekommst du beim Streamstart im Stream-Tab.", "You will get step-by-step instructions for your router in the Stream tab when you start a stream.") + alt} });
    }
    if (!v6.empty() && v6Ok)
        steps.push_back({ {"key","ipv6"},{"state","ok"},{"label",zs("IPv6-Direktweg", "Direct IPv6 path")},{"detail",zs("Globales IPv6 vorhanden und die Firewall lässt sich automatisch öffnen. Zuschauer mit IPv6 (Mobilfunk, moderne Anschlüsse) erreichen dich direkt – auch ohne IPv4-Portfreigabe.", "Global IPv6 is available and the firewall can be opened automatically. Viewers with IPv6 (mobile networks, modern connections) reach you directly – even without IPv4 port forwarding.")} });
    else if (!v6.empty())
        steps.push_back({ {"key","ipv6"},{"state","warn"},{"label",zs("IPv6-Direktweg", "Direct IPv6 path")},{"detail",zs("Globales IPv6 ist da, aber die Firewall lässt sich nicht automatisch öffnen. ", "Global IPv6 is available, but the firewall cannot be opened automatically. ") + (luupnp::routerName().empty() ? "" : ("Router: " + luupnp::routerName() + ". ")) + zs("Erlaube im Router die selbstständigen (IPv6-)Freigaben für diesen PC.", "In your router, allow this PC to open (IPv6) ports by itself.")} });
    else steps.push_back({ {"key","ipv6"},{"state","warn"},{"label",zs("IPv6-Direktweg", "Direct IPv6 path")},{"detail",zs("Kein globales IPv6 an diesem Anschluss – dieser Weg steht nicht zur Verfügung.", "No global IPv6 on this connection – this path is not available.")} });
    bool hasError = false, hasWarn = false;
    for (auto& st : steps) { if (jv(st, "state", "") == "error") hasError = true; if (jv(st, "state", "") == "warn") hasWarn = true; }
    return { {"verdict", hasError ? "error" : hasWarn ? "warn" : "ok"}, {"publicIp", ip}, {"steps", steps} };
}

// --- Tuersteher (Knock->Approve->Token, Logik 1:1; Freigabe-UI: doorman-list-Push) ---
extern std::string doormanAccessKey();   // = g_accessKey (Gruppen-Modul weiter unten)
extern std::string groupViewKey();       // = g_groupKey, leer ohne aktive Gruppe
struct Knock { std::string name; ULONGLONG at = 0, deniedAt = 0; std::string status; ULONGLONG klickAt = 0; };
static std::mutex g_doorMx;
static std::map<std::string, Knock> g_knocks;              // vid -> Anfrage
static std::map<std::string, ULONGLONG> g_prevGrants;      // 15-Min-Karenz nach Stream-Neustart
// HMAC-SHA256 (BCrypt) als Hex - fuer den Vermittlungs-Nachweis ueber (SDP + '|' + ts).
static std::string hmacSha256Hex(const std::string& key, const std::string& data) {
    BCRYPT_ALG_HANDLE alg = nullptr; BCRYPT_HASH_HANDLE h = nullptr;
    std::string out;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, BCRYPT_ALG_HANDLE_HMAC_FLAG) == 0) {
        UCHAR digest[32];
        if (BCryptCreateHash(alg, &h, nullptr, 0, (PUCHAR)key.data(), (ULONG)key.size(), 0) == 0 &&
            BCryptHashData(h, (PUCHAR)data.data(), (ULONG)data.size(), 0) == 0 &&
            BCryptFinishHash(h, digest, 32, 0) == 0) {
            char hex[3];
            for (int i = 0; i < 32; ++i) { sprintf_s(hex, "%02x", digest[i]); out += hex; }
        }
        if (h) BCryptDestroyHash(h);
        BCryptCloseAlgorithmProvider(alg, 0);
    }
    return out;
}
// Uhrzeit der Vermittlung: Die Signatur traegt den Zeitstempel des SERVERS (PHP time()). Weicht die
// PC-Uhr mehr als 60 s ab, scheiterte bis 05.12.2026 jeder Zuschauer ueber die Vermittlung mit
// "nicht freigegeben". Der Versatz wird aus der Date-Antwortzeile jeder gruppe.php-Antwort gelernt
// (WinHTTP WINHTTP_QUERY_DATE | WINHTTP_QUERY_FLAG_SYSTEMTIME, s. groupHttp) und hier beruecksichtigt.
static std::atomic<long long> g_srvTimeOffset{ 0 };   // Serverzeit - PC-Zeit (Sekunden)
static std::atomic<bool> g_srvTimeKnown{ false };
// Signatur v2 (Schnittstelle zu gruppe.php): sig2 = HMAC_SHA256_hex(vk, sdp|ts|vid|name), vid und name
// in DEKODIERTER Form. v1 deckte nur sdp|ts ab - vid/name liessen sich zu einer gueltigen Signatur
// beliebig austauschen (XSS-Kette ueber die Stammgast-Liste). KEIN Rueckfall auf v1.
static bool bcVerifySigMit(const std::string& key, const std::string& body, const std::string& sig, const std::string& ts,
                           const std::string& vid, const std::string& name) {
    if (key.empty() || sig.empty() || ts.empty()) return false;
    long long t = atoll(ts.c_str());
    long long jetzt = (long long)time(nullptr) + (g_srvTimeKnown ? g_srvTimeOffset.load() : 0);
    if (!t || llabs(jetzt - t) > 60) return false;   // Replay-Schutz (gegen die Serveruhr)
    std::string expect = hmacSha256Hex(key, body + "|" + ts + "|" + vid + "|" + name);
    if (expect.size() != sig.size()) return false;
    unsigned char diff = 0;                                             // zeitkonstanter Vergleich
    for (size_t i = 0; i < expect.size(); ++i) diff |= (unsigned char)(expect[i] ^ sig[i]);
    return diff == 0;
}
static bool bcVerifyDoormanSig(const std::string& body, const std::string& sig, const std::string& ts,
                               const std::string& vid, const std::string& name) {
    return bcVerifySigMit(doormanAccessKey(), body, sig, ts, vid, name);
}
// --- Tuersteher-Freigabefenster (kleines Always-on-top mit doorman.html, wie Electron) ---
#define WM_SHELL_DOORMSG (WM_APP + 4)
#define WM_SHELL_DOORSYNC (WM_APP + 5)
static HWND g_doorHwnd = nullptr;
static ComPtr<ICoreWebView2Controller> g_doorCtrl;
static ComPtr<ICoreWebView2> g_doorWv;
static bool g_doorReady = false;   // doorman.html geladen -> Fenster darf gezeigt werden
static void onWebMessage(const std::wstring& raw, HWND replyWnd);   // (weiter unten)
static LRESULT CALLBACK doorWndProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    switch (m) {
    case WM_SHELL_DOORMSG: { auto* s = (std::wstring*)l; if (s) { if (g_doorWv) g_doorWv->PostWebMessageAsJson(s->c_str()); delete s; } return 0; }
    case WM_SIZE: if (g_doorCtrl) { RECT rc; GetClientRect(h, &rc); g_doorCtrl->put_Bounds(rc); } return 0;
    }
    return DefWindowProcW(h, m, w, l);
}
// ### GESCHWISTER-FENSTER - Aenderungen hier ueberall nachziehen! ####################
// Sechs Stellen erzeugen ein WebView2-Fenster nach DEMSELBEN Muster (Environment ->
// Controller -> Host-Mappings -> SHIM_JS -> WebMessage-Handler -> Navigate -> sichtbar).
// Zwischen Gaming-OSD und Analyse-OSD sind rund 34 der ~70 Zeilen woertlich identisch.
//   createDoormanWindow()      (hier)
//   createOsdWindow()          - Gaming-OSD, Composition + Click-Through
//   createAnalyzeOsdWindow()   - Analyse-OSD, Composition + Click-Through
//   createOsdEditWindow()      - OSD-Editor, normales Fenster
//   createWerkbankWindow()     - Analyse-Werkbank, normales Fenster (resizable)
//   wWinMain()                 - Hauptfenster, normaler Controller
// Real passiert (bitte NICHT wiederholen): 67a44c7 Klick-durch nur im Gaming-OSD
// gefixt, Analyse-OSD blieb kaputt; db76994 Transparenz/Groesse griffen beim ersten
// Oeffnen nur in einem der beiden; 64dcbc3 Live-Vorschau nachtraeglich nachgezogen.
// Zusammenfuehrung ist vorgemerkt (s. ARCHITEKTUR.md) - bis dahin gilt: wer eine
// dieser Funktionen anfasst, prueft die anderen fuenf.
// ####################################################################################
static void createDoormanWindow() {
    if (g_doorHwnd) return;
    static bool reg = false;
    if (!reg) { WNDCLASSW wc{}; wc.lpfnWndProc = doorWndProc; wc.hInstance = GetModuleHandleW(nullptr); wc.lpszClassName = L"KToolzDoor"; wc.hbrBackground = CreateSolidBrush(RGB(15, 15, 15)); RegisterClassW(&wc); reg = true; }
    HMONITOR hm = MonitorFromPoint({ 0,0 }, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{ sizeof(mi) }; GetMonitorInfoW(hm, &mi);
    UINT dpi = GetDpiForSystem(); if (!dpi) dpi = 96;
    int w = MulDiv(360, dpi, 96), hgt = MulDiv(220, dpi, 96);
    g_doorHwnd = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
        L"KToolzDoor", L"StreamToFriend", WS_POPUP, mi.rcWork.right - w - 16, mi.rcWork.top + 16, w, hgt, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (!g_doorHwnd) return;
    // Runde Ecken vom Fenstermanager - dadurch kann die Karte randlos sitzen (kein
    // sichtbarer Fensterhintergrund mehr) und der blaue Rahmen bildet die Kontur.
    { DWM_WINDOW_CORNER_PREFERENCE cp = DWMWCP_ROUND;
      DwmSetWindowAttribute(g_doorHwnd, DWMWA_WINDOW_CORNER_PREFERENCE, &cp, sizeof(cp)); }
    std::wstring userData = webviewDataDir();
    CreateCoreWebView2EnvironmentWithOptions(nullptr, userData.c_str(), nullptr,
        Callback<ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler>(
            [](HRESULT res, ICoreWebView2Environment* env) -> HRESULT {
                if (FAILED(res) || !env || !g_doorHwnd) return res;
                env->CreateCoreWebView2Controller(g_doorHwnd,
                    Callback<ICoreWebView2CreateCoreWebView2ControllerCompletedHandler>(
                        [](HRESULT r2, ICoreWebView2Controller* ctrl) -> HRESULT {
                            if (FAILED(r2) || !ctrl || !g_doorHwnd) return r2;
                            g_doorCtrl = ctrl; g_doorCtrl->get_CoreWebView2(&g_doorWv);
                            RECT rc; GetClientRect(g_doorHwnd, &rc); g_doorCtrl->put_Bounds(rc);
                            // WebView2 rendert sonst WEISS hinter der Karte - doorman.html ist
                            // transparent mit 8px Rand, dadurch sah man einen weissen Kasten drumherum.
                            // Fensterlos gehostet ist echte Transparenz nicht moeglich -> deckendes
                            // Dunkel passend zur Karte/Fensterklasse (RGB 15,15,15).
                            { ComPtr<ICoreWebView2Controller2> c2; g_doorCtrl.As(&c2);
                              if (c2) { COREWEBVIEW2_COLOR clr{ 255, 15, 15, 15 }; c2->put_DefaultBackgroundColor(clr); } }
                            ComPtr<ICoreWebView2_3> wv3; g_doorWv.As(&wv3);
                            if (wv3) wv3->SetVirtualHostNameToFolderMapping(L"app.k-toolz", g_appDir.c_str(), COREWEBVIEW2_HOST_RESOURCE_ACCESS_KIND_ALLOW);
                            std::wstring shim = SHIM_JS; size_t vp = shim.find(L"%SHELL_VERSION%");
                            if (vp != std::wstring::npos) shim.replace(vp, 15, widen(shellVersion()));
                            g_doorWv->AddScriptToExecuteOnDocumentCreated(shim.c_str(), nullptr);
                            g_doorWv->add_WebMessageReceived(Callback<ICoreWebView2WebMessageReceivedEventHandler>(
                                [](ICoreWebView2*, ICoreWebView2WebMessageReceivedEventArgs* a) -> HRESULT {
                                    LPWSTR j = nullptr;
                                    if (SUCCEEDED(a->get_WebMessageAsJson(&j)) && j) { onWebMessage(j, g_doorHwnd); CoTaskMemFree(j); }
                                    return S_OK;
                                }).Get(), nullptr);
                            // Erst wenn die Seite steht, den aktuellen Stand nachliefern: ein vorher
                            // gepostetes doorman-list ginge ins Leere (Empfaenger noch nicht registriert)
                            // -> genau das zeigte "Keine Anfragen" bis zum naechsten Sync.
                            g_doorWv->add_NavigationCompleted(Callback<ICoreWebView2NavigationCompletedEventHandler>(
                                [](ICoreWebView2*, ICoreWebView2NavigationCompletedEventArgs* na) -> HRESULT {
                                    // Diagnose: schwarzes Fenster kann heissen "Navigation fehlgeschlagen"
                                    // (leere Seite + dunkle Hintergrundfarbe) ODER "Seite da, aber Flaeche 0".
                                    BOOL okNav = FALSE; COREWEBVIEW2_WEB_ERROR_STATUS es = (COREWEBVIEW2_WEB_ERROR_STATUS)0;
                                    if (na) { na->get_IsSuccess(&okNav); na->get_WebErrorStatus(&es); }
                                    RECT br{}; if (g_doorCtrl) g_doorCtrl->get_Bounds(&br);
                                    bool vis = false; if (g_doorCtrl) { BOOL bv = FALSE; g_doorCtrl->get_IsVisible(&bv); vis = !!bv; }
                                    bcLogStream("doorman: nav ok=" + std::to_string(okNav ? 1 : 0) + " err=" + std::to_string((int)es)
                                        + " bounds=" + std::to_string(br.right - br.left) + "x" + std::to_string(br.bottom - br.top)
                                        + " sichtbar=" + std::to_string(vis ? 1 : 0) + " dir=" + narrow(g_appDir));
                                    if (g_doorWv) g_doorWv->ExecuteScript(
                                        L"(function(){var c=document.getElementById('card');return c?(c.getBoundingClientRect().height+'px/'+document.body.innerHTML.length):'KEINE KARTE';})()",
                                        Callback<ICoreWebView2ExecuteScriptCompletedHandler>(
                                            [](HRESULT, LPCWSTR r) -> HRESULT { bcLogStream("doorman: karte=" + narrow(r ? r : L"?")); return S_OK; }).Get());
                                    g_doorReady = true;   // ab jetzt kann die Seite Daten empfangen UND anzeigen
                                    PostMessageW(g_hwnd, WM_SHELL_DOORSYNC, 0, 0);   // DOORSYNC gehoert dem Hauptfenster!
                                    return S_OK;
                                }).Get(), nullptr);
                            g_doorWv->Navigate(L"https://app.k-toolz/doorman.html");
                            return S_OK;
                        }).Get());
                return S_OK;
            }).Get());
}
static void bcSyncDoorman() {   // pending-Anfragen ans Freigabefenster; zeigen OHNE Fokus, leer -> verstecken
    json pend = json::array();
    { std::lock_guard<std::mutex> lk(g_doorMx);
      // Nach ANKUNFT sortiert (vorher Map-Reihenfolge = nach vid): das Freigabefenster zeigt den ersten
      // Eintrag - "Zulassen" traf sonst womoeglich nicht den, der zuerst angeklopft hat.
      std::vector<std::pair<ULONGLONG, std::string>> ord;
      for (auto& [vid, k] : g_knocks) if (k.status == "pending") ord.push_back({ k.at, vid });
      std::sort(ord.begin(), ord.end());
      for (auto& [at, vid] : ord) pend.push_back({ {"vid", vid}, {"name", g_knocks[vid].name}, {"at", (long long)at} }); }
    bool de = uiLang() == L"de";   // echte UI-Sprache (Setting language bzw. Windows-Anzeigesprache)
    if (g_doorHwnd) {
        json m = { {"channel", "doorman-list"}, {"payloads", json::array({ pend, de })} };
        postWStr(g_doorHwnd, WM_SHELL_DOORMSG, jdump(m));
        // Groesse deterministisch aus der Anzahl ableiten (Karte ~182px + 8px Rand oben/unten;
        // mehrere Anfragen fuegen die "+N weitere warten"-Zeile hinzu) - kein Round-Trip zur
        // Seite noetig, damit kann die Anzeige nicht mehr haengen bleiben.
        // Gezeigt wird ERST, wenn die Seite geladen ist (g_doorReady) - sonst saehe man das
        // leere schwarze Hostfenster, solange WebView2 noch startet.
        // WICHTIG: ShowWindow allein reicht NICHT. Das Fenster entsteht absichtlich versteckt
        // (kein Aufblitzen); WebView2 uebernimmt diesen Zustand bei seiner Erzeugung und bleibt
        // danach unsichtbar - man sah nur das leere schwarze Hostfenster. Sichtbarkeit und
        // Flaeche des WebView2 muessen hier explizit mitgezogen werden.
        if (pend.empty()) { if (g_doorCtrl) g_doorCtrl->put_IsVisible(FALSE); ShowWindow(g_doorHwnd, SW_HIDE); }
        else if (g_doorReady) {
            UINT dpi = GetDpiForWindow(g_doorHwnd); if (!dpi) dpi = 96;
            // Karte randlos -> Fensterhoehe = Kartenhoehe (gemessen 183; +22 fuer "+N weitere")
            int pw = MulDiv(360, dpi, 96), ph = MulDiv(pend.size() > 1 ? 205 : 183, dpi, 96);
            MONITORINFO mi{ sizeof(mi) }; GetMonitorInfoW(MonitorFromWindow(g_doorHwnd, MONITOR_DEFAULTTOPRIMARY), &mi);
            int x = mi.rcWork.left + (mi.rcWork.right - mi.rcWork.left - pw) / 2;   // mittig oben
            SetWindowPos(g_doorHwnd, HWND_TOPMOST, x, mi.rcWork.top + 16, pw, ph, SWP_NOACTIVATE | SWP_SHOWWINDOW);
            if (g_doorCtrl) { RECT rc; GetClientRect(g_doorHwnd, &rc); g_doorCtrl->put_Bounds(rc); g_doorCtrl->put_IsVisible(TRUE); }
        }
    }
    sendToUi("doorman-list", pend);   // Haupt-UI weiter mitinformieren
}
// Kennung fuers Protokoll: nur die ersten vier Zeichen (reicht zum Unterscheiden, der Name bleibt draussen).
static std::string bcVidKurz(const std::string& vid) { return vid.empty() ? "ohne Kennung" : "Kennung " + vid.substr(0, 4) + ".."; }
// Protokollzeile zur Beitrittskontrolle. 'art' stammt aus bcApproveGate/bcZutrittPruefen. Zustaende, die
// der Player im Sekundentakt wiederholt (warten, abgewiesen), erscheinen je Kennung hoechstens alle 10 Minuten.
static void bcTuerLog(const std::string& vid, const std::string& art) {
    if (art.empty() || art == "wartet" || art == "gruppe") return;   // wartet = schon gemeldete Anfrage; Gruppe hat ihre eigene Zeile
    std::string text; bool selten = true;
    if (art == "wartet-neu") { text = "Anfrage wartet auf Freigabe - Freigabe-Fenster angefordert"; selten = false; }
    else if (art == "wartet-ohne-namen") text = "Anfrage wartet auf Freigabe - ohne Namen, kein Freigabe-Fenster";
    else if (art.rfind("freigegeben:", 0) == 0) { text = "Zutritt nach Freigabe - Anfrage " + art.substr(12) + " ms nach dem Klick"; selten = false; }
    else if (art == "schon-freigegeben") { text = "Zutritt - in diesem Stream bereits freigegeben"; selten = false; }
    else if (art == "stammgast") { text = "Zutritt als Stammgast"; selten = false; }
    else if (art == "karenz") { text = "Zutritt in der 15-Minuten-Karenz"; selten = false; }
    else if (art == "abgelehnt") text = "abgewiesen - abgelehnt (60 s Sperre)";
    else if (art == "gesperrt") text = "abgewiesen - dauerhaft gesperrt";
    else if (art == "ungueltig") text = "abgewiesen - ungueltige Kennung";
    else if (art == "kein-nachweis") text = "abgewiesen - kein gueltiger Nachweis der Vermittlung";
    else text = art;
    if (selten) {
        static std::mutex mx; static std::map<std::string, ULONGLONG> zuletzt;
        std::lock_guard<std::mutex> lk(mx);
        // Abweisungen ohne gepruefte Kennung zaehlen gemeinsam; insgesamt hoechstens 64 verschiedene Eintraege
        // je 10 Minuten, damit wechselnde Kennungen das Protokoll nicht fluten koennen.
        ULONGLONG now = GetTickCount64();
        std::string k = (art == "kein-nachweis" || art == "ungueltig" ? std::string() : vid.substr(0, 32)) + "|" + art;
        auto z = zuletzt.find(k);
        if (z != zuletzt.end() && now - z->second < 10 * 60 * 1000ull) return;
        if (z == zuletzt.end() && zuletzt.size() >= 64) {
            for (auto e = zuletzt.begin(); e != zuletzt.end();) e = (now - e->second >= 10 * 60 * 1000ull) ? zuletzt.erase(e) : std::next(e);
            if (zuletzt.size() >= 64) return;
        }
        zuletzt[k] = now;
    }
    bcLogStream("tuer: " + text + " (" + bcVidKurz(vid) + ")");
}
static std::string bcApproveGate(const std::string& vid, const std::string& nameRaw, std::string* art = nullptr) {
    auto A = [&](const char* a) { if (art) *art = a; };
    if (!vidGueltig(vid)) { A("ungueltig"); return "denied"; }   // nur [a-zA-Z0-9]{1,32} - landet in Einstellungen und UI-Listen
    json s = loadSettings();
    if (jv(s, "streamBanned", json::object()).contains(vid)) { A("gesperrt"); return "banned"; }     // dauerhaft gesperrt
    if (jv(s, "streamRegulars", json::object()).contains(vid)) { A("stammgast"); return "granted"; }  // Stammgast
    std::lock_guard<std::mutex> lk(g_doorMx);
    auto it = g_knocks.find(vid);
    if (it != g_knocks.end() && it->second.status == "granted") {
        if (art) {   // erste Anfrage nach dem Klick: Abstand zum Klick festhalten (danach "schon freigegeben")
            if (it->second.klickAt) { *art = "freigegeben:" + std::to_string(GetTickCount64() - it->second.klickAt); it->second.klickAt = 0; }
            else *art = "schon-freigegeben";
        }
        return "granted";
    }
    auto pg = g_prevGrants.find(vid);                                   // 15-Min-Karenz
    if (pg != g_prevGrants.end() && GetTickCount64() - pg->second < 15 * 60 * 1000ull) {
        std::string gn = utf8Kuerzen(nameRaw, 24);
        g_knocks[vid] = { gn.empty() ? "Gast" : gn, GetTickCount64(), 0, "granted" };
        A("karenz");
        return "granted";
    }
    if (it != g_knocks.end() && it->second.status == "denied") {        // 60s-Ablehnungs-Cooldown
        if (GetTickCount64() - it->second.deniedAt < 60000) { A("abgelehnt"); return "denied"; }
        g_knocks.erase(it); it = g_knocks.end();
    }
    std::string nm = utf8Kuerzen(nameRaw, 24);   // Zeichen statt Bytes, ungueltiges UTF-8/Steuerzeichen raus
    size_t a = nm.find_first_not_of(' '); if (a == std::string::npos) nm.clear(); else { size_t b = nm.find_last_not_of(' '); nm = nm.substr(a, b - a + 1); }
    if (nm.empty()) { A("wartet-ohne-namen"); return "pending"; }       // ohne Namen KEIN Popup (nur Link geoeffnet)
    if (it == g_knocks.end()) { g_knocks[vid] = { nm, GetTickCount64(), 0, "pending" }; A("wartet-neu"); }
    else { A("wartet"); if (it->second.status == "pending" && it->second.name != nm) it->second.name = nm; }
    PostMessageW(g_hwnd, WM_SHELL_DOORSYNC, 0, 0);   // Fenster-Erstellung+Sync im UI-Thread
    return "pending";
}
// Beitrittskontrolle fuer eine Zuschaueranfrage von aussen. Rueckgabe 0 = zugelassen, sonst der
// HTTP-Status der Ablehnung (Grund in 'grund'). Die Vermittlung kann zwei Nachweise liefern:
//  - mit dem Gruppenschluessel: die Anfrage kam ueber den GRUPPENRAUM. Dort ist der Raumcode die
//    Zutrittsgrenze - keine Einzelfreigabe; dauerhaft gesperrte Kennungen bleiben draussen.
//  - mit dem Einzelstream-Schluessel: Einzelfreigabe je Person wie bisher.
static int bcZutrittPruefen(const std::string& body, const std::string& sig2, const std::string& ts,
                            const std::string& vid, const std::string& name, std::string& grund, bool& ueberGruppe,
                            std::string* art = nullptr) {
    ueberGruppe = bcVerifySigMit(groupViewKey(), body, sig2, ts, vid, name);
    if (ueberGruppe) {
        if (vidGueltig(vid) && jv(loadSettings(), "streamBanned", json::object()).contains(vid)) { if (art) *art = "gesperrt"; grund = "banned"; return 403; }
        if (art) *art = "gruppe";
        grund = "granted";
        return 0;
    }
    if (!bcVerifyDoormanSig(body, sig2, ts, vid, name)) { if (art) *art = "kein-nachweis"; grund = "unauthorized"; return 401; }
    grund = bcApproveGate(vid, name, art);
    return grund == "granted" ? 0 : 403;
}

// TURN-URL aus den Einstellungen pruefen und normalisieren, BEVOR sie an Relay, YAML oder Player geht.
// Eine IPv6-Adresse (turn:2001:db8::1) legte im Relay jede neue Zuschauer-Session lahm
// (rtc::IceServer wirft, HTTP 500), mehrzeilige/gequotete Eingaben brachen das YAML.
// Rueckgabe "" = TURN aus oder Eingabe unbrauchbar (dann wird gar kein TURN-Server gemeldet).
static std::string bcTurnUrl(const json& s) {
    std::string u = jv(s, "streamTurnUrl", "");
    if (!jv(s, "streamTurnEnabled", false)) return "";
    while (!u.empty() && isspace((unsigned char)u.back())) u.pop_back();
    while (!u.empty() && isspace((unsigned char)u.front())) u.erase(u.begin());
    if (u.empty()) return "";
    std::string scheme = "turn:";
    if (u.rfind("turns:", 0) == 0) { scheme = "turns:"; u = u.substr(6); }
    else if (u.rfind("turn:", 0) == 0) u = u.substr(5);
    std::string query; size_t qm = u.find('?');
    if (qm != std::string::npos) { query = u.substr(qm); u = u.substr(0, qm); }
    if (!query.empty() && query != "?transport=udp" && query != "?transport=tcp") return "";
    for (unsigned char c : u) if (!(isalnum(c) || c == '.' || c == '-' || c == ':' || c == '[' || c == ']' || c == '_')) return "";
    if (u.empty()) return "";
    // IPv6-Literal (mit oder ohne Klammern) verwerfen: libdatachannel lehnt turn:[v6]:port grundsaetzlich
    // ab ("Invalid ICE server port", vom Relay gemessen) - nur DNS-Namen oder IPv4 sind nutzbar.
    if (u.find('[') != std::string::npos || std::count(u.begin(), u.end(), ':') > 1) return "";
    return scheme + u + query;
}
// Quelladresse aus dem eigenen Netz (RFC 1918, Loopback, IPv6 link-local fe80::/10, ULA fc00::/7)?
// Ein Zugriff aus dem Internet erreicht 8787 nur ueber die Portfreigabe/das Pinhole und behaelt
// dabei seine oeffentliche Quelladresse; ein Hairpin-Zugriff aus dem eigenen LAN (zweiter PC ueber
// die eigene oeffentliche IPv4) kommt mit LAN- bzw. Router-LAN-Adresse an.
static bool ipAusEigenemNetz(const std::string& ip) {
    if (ip == "::1" || ip.rfind("127.", 0) == 0) return true;
    if (ip.find(':') != std::string::npos) {
        std::string l = ip; for (auto& c : l) c = (char)tolower((unsigned char)c);
        return l.rfind("fe8", 0) == 0 || l.rfind("fe9", 0) == 0 || l.rfind("fea", 0) == 0 || l.rfind("feb", 0) == 0 || l.rfind("fc", 0) == 0 || l.rfind("fd", 0) == 0;
    }
    size_t d = ip.find('.'); if (d == std::string::npos) return false;
    int o0 = atoi(ip.c_str()), o1 = atoi(ip.c_str() + d + 1);
    return o0 == 10 || (o0 == 172 && o1 >= 16 && o1 <= 31) || (o0 == 192 && o1 == 168);
}
// Herkunftspruefung (Pruefbericht 05.12.2026, "hoch": jede Webseite im Browser des Streamers konnte
// per fetch('http://127.0.0.1:8787/whep') den Stream abgreifen - Loopback umging Tuersteher und
// Sperre, CORS '*' gab die Antwort frei).
//  - Origin-Header vorhanden (Browser-Anfrage): muss exakt der eigene Ursprung http(s)://<Host> sein -
//    https genau dann, wenn die Anfrage verschluesselt ankam;
//    der Player wird same-origin von hier ausgeliefert (LAN-IP, oeffentliche IPv4/IPv6, Hairpin);
//    Vermittlung und App senden Server-zu-Server bzw. per WinHTTP und haben keinen Origin.
//  - Quelle Loopback: zusaetzlich Host-Header nur 127.0.0.1/localhost/[::1] (DNS-Rebinding: eine
//    fremde Domain, die auf 127.0.0.1 zeigt, schickt ihren eigenen Namen als Host).
static bool bcHerkunftOk(const lusrv::Request& rq, bool loopSrc) {
    auto hget = [&](const char* k) { auto it = rq.headers.find(k); return it == rq.headers.end() ? std::string() : it->second; };
    std::string host = hget("host"); for (auto& c : host) c = (char)tolower((unsigned char)c);
    if (loopSrc) {
        std::string h = host;
        std::string port = ":" + std::to_string(BROADCAST_PORT);
        if (h.size() > port.size() && h.compare(h.size() - port.size(), port.size(), port) == 0) h.resize(h.size() - port.size());
        if (!(h.empty() || h == "127.0.0.1" || h == "localhost" || h == "[::1]")) return false;
    }
    auto it = rq.headers.find("origin");
    if (it == rq.headers.end()) return true;
    std::string origin = it->second; for (auto& c : origin) c = (char)tolower((unsigned char)c);
    return !host.empty() && origin == (rq.tls ? "https://" : "http://") + host;
}
// Kleine Ratenbegrenzung je Quelladresse (fuer Diagnose-Routen ohne Nachweis).
static bool bcRateOk(std::map<std::string, ULONGLONG>& m, std::mutex& mx, const std::string& key, ULONGLONG minGapMs) {
    std::lock_guard<std::mutex> lk(mx);
    ULONGLONG now = GetTickCount64();
    if (m.size() > 512) m.clear();
    auto it = m.find(key);
    if (it != m.end() && now - it->second < minGapMs) return false;
    m[key] = now;
    return true;
}
static std::map<std::string, ULONGLONG> g_freezeRate; static std::mutex g_freezeRateMx;

// Die Routen des Streaming-Servers (OPTIONS erledigt der Transport, ohne CORS-Freigabe).
static lusrv::Response handleStreamHttp(const lusrv::Request& rq) {
    lusrv::Response rs;
    bool loopSrc = rq.clientIp == "::1" || rq.clientIp.rfind("127.", 0) == 0 || rq.clientIp.empty();
    if (!bcHerkunftOk(rq, loopSrc)) { rs.status = 403; rs.body = "forbidden"; return rs; }
    if (rq.method == "GET" && (rq.path == "/" || rq.path == "/index.html")) {
        std::string html;
        { BC_LOCK; html = g_playerHtmlCache; }
        if (html.empty()) { html = readFile(g_appDir + L"\\player.html"); if (!html.empty()) { BC_LOCK; g_playerHtmlCache = html; } }
        rs.status = 200; rs.body = html.empty() ? zs("<!doctype html><meta charset=utf-8>Player nicht gefunden.", "<!doctype html><meta charset=utf-8>Player not found.") : html;
        rs.headers["Content-Type"] = "text/html; charset=utf-8"; rs.headers["Cache-Control"] = "no-store";
        return rs;
    }
    if (rq.method == "GET" && rq.path == "/cfg") {
        json s = loadSettings();
        json ice = json::array({ { {"urls","stun:stun.l.google.com:19302"} }, { {"urls","stun:stun.cloudflare.com:3478"} } });
        std::string turl = bcTurnUrl(s);
        // Zugangsdaten des eigenen TURN-Servers bei eingeschaltetem Tuersteher nur an Quellen, die ihn
        // bestanden haben (bzw. lokal) - vorher bekam sie jeder, der 8787 erreichte.
        bool turnErlaubt = !turl.empty();
        if (turnErlaubt && !loopSrc && jv(s, "streamDoorman", false)) { BC_LOCK; turnErlaubt = g_grantedIps.count(rq.clientIp) > 0; }
        if (turnErlaubt) {   // WebRTC verlangt bei turn: IMMER username+credential (Platzhalter bei auth-los)
            std::string tu = jv(s, "streamTurnUser", ""), tp = jv(s, "streamTurnPass", "");
            ice.push_back({ {"urls", turl}, {"username", tu.empty() ? "k-toolz" : tu}, {"credential", tp.empty() ? "k-toolz" : tp} });
        }
        json reach = bcReachInfo(); reach["turn"] = turnErlaubt;
        json cfg = { {"buffer", (std::max)(0, jv(s, "streamBufferMs", 120))}, {"iceServers", ice},
                     {"forceRelay", turnErlaubt && jv(s, "streamTurnForce", false)},
                     // Erreichbarkeit des Streamers (gemessen, s. Router-Phase): der Player erklaert damit einem
                     // Zuschauer ohne IPv6 ehrlich, warum nichts kommt, statt endlos "Verbinde..." zu zeigen.
                     {"reach", reach} };
        rs.status = 200; rs.body = jdump(cfg);
        rs.headers["Content-Type"] = "application/json"; rs.headers["Cache-Control"] = "no-store";
        return rs;
    }
    if (rq.method == "GET" && rq.path == "/instanz") {
        // Identitaet fuer Hairpin-Check (eigene Router-Phase) und Erreichbarkeits-Probe der Vermittlung.
        // Den Gruppencode gibt es NUR an Quellen aus dem eigenen Netz (zweiter eigener PC per Hairpin,
        // Auto-Beitritt) - aus dem Internet war er bis 05.12.2026 ohne jeden Nachweis abrufbar.
        extern std::string instanzId(); extern std::string instanzGroup();
        std::string grp = ipAusEigenemNetz(rq.clientIp) ? instanzGroup() : std::string();
        json r = { {"ktoolz", true}, {"lumora", true}, {"id", instanzId()}, {"group", grp.empty() ? json(nullptr) : json(grp)} };
        rs.status = 200; rs.body = jdump(r);
        rs.headers["Content-Type"] = "application/json"; rs.headers["Cache-Control"] = "no-store";
        return rs;
    }
    if (rq.path == "/whep" || rq.path.rfind("/whep/", 0) == 0) {
        bool local = loopSrc;   // Herkunft oben geprueft: nur eigene Anfragen (WinHTTP/Selbsttest/eigener Browser same-origin)
        bool isOffer = rq.method == "POST" && rq.path == "/whep";
        std::string vid, nameDec;
        if (isOffer) {
            { BC_LOCK; if (g_blockedIps.count(rq.clientIp)) { rs.status = 403; rs.body = "blocked"; return rs; } }
            // vid/name kommen rawurlencoded (gruppe.php) bzw. encodeURIComponent (player.html direkt) -
            // beides dekodiert rawurldecode-gleich ('+' bleibt '+'). Signatur v2 gilt fuer die DEKODIERTEN Werte.
            std::string vidRaw = queryRaw(rq.query, "vid");
            vid = urlDecode(vidRaw);
            nameDec = urlDecode(queryRaw(rq.query, "name"));
            if (!vidRaw.empty() && !vidGueltig(vid)) { rs.status = 400; rs.body = "bad-vid"; return rs; }
            if (!vid.empty()) { BC_LOCK; if (g_blockedVids.count(vid)) { rs.status = 403; rs.body = "blocked"; return rs; } }
        }
        // Tuersteher: POST braucht HMAC-Nachweis der Vermittlung (?sig2=&ts=) + individuelle Freigabe (?vid=).
        if (isOffer && !local && jv(loadSettings(), "streamDoorman", false)) {
            std::string grund, art; bool ueberGruppe = false;
            int abl = bcZutrittPruefen(rq.body, queryRaw(rq.query, "sig2"), queryRaw(rq.query, "ts"), vid, nameDec, grund, ueberGruppe, &art);
            bcTuerLog(vid, art);
            if (abl) { rs.status = abl; rs.body = grund; return rs; }
            if (ueberGruppe) bcLogStream("whep: Zutritt ueber den Gruppenraum (Raumcode statt Einzelfreigabe)");
            BC_LOCK; if (g_grantedIps.size() < 256) g_grantedIps.insert(rq.clientIp);
        } else if (isOffer && !local) bcLogStream("tuer: Beitrittskontrolle aus - Zutritt ohne Freigabe (" + bcVidKurz(vid) + ")");
        if (isOffer && !local) {   // Diagnose: welche Adressfamilien bietet der Zuschauer an?
            bool hasV4 = false, hasV6 = false;
            std::string sum = bcSdpCandidateSummary(rq.body, hasV4, hasV6);
            json ri = bcReachInfo(); bool onlyV6 = jv(ri, "v6", false) && !jv(ri, "v4", false);
            bcLogStream("whep: zuschauer " + rq.clientIp + " (" + bcUaShort(rq.headers.count("user-agent") ? rq.headers.at("user-agent") : "") + ") kandidaten " + sum
                + ((onlyV6 && !hasV6 && bcTurnUrl(loadSettings()).empty()) ? " -> KEIN GEMEINSAMER WEG: Streamer nur per IPv6 erreichbar, Zuschauer ohne IPv6-Kandidat" : ""));
        }
        // Zuschauer-Name + Kennung fuer "Wer schaut zu" (geprueft/gekuerzt, neu kodiert); Auth-Query NICHT durchreichen.
        std::string rest = rq.path.substr(5);   // '' oder '/<session>'
        std::string target = std::string("/") + MTX_PATH + "/whep" + rest;
        if (isOffer) {
            std::string nm = utf8Kuerzen(nameDec, 24);
            std::string qs;
            if (!nm.empty()) qs += "name=" + luart::urlEnc(nm);
            if (!vid.empty()) qs += std::string(qs.empty() ? "" : "&") + "vid=" + vid;
            if (!qs.empty()) target += "?" + qs;
        }
        auto pr = lusrv::proxyLocal(MTX_WHEP_PORT, rq.method, target,
            rq.headers.count("content-type") ? rq.headers.at("content-type") : "",
            rq.headers.count("user-agent") ? rq.headers.at("user-agent") : "", rq.body);
        if (pr.status == 0) { rs.status = 502; rs.body = "mediamtx nicht erreichbar"; return rs; }
        if (isOffer && pr.status == 201 && !local) {
            // Tote Kandidaten (s. g_bcDeadCandidates) aus der Antwort streichen, Rest protokollieren -
            // damit ein Fehlschlag spaeter aus dem Log erklaerbar ist.
            std::string out, list, weg; size_t p = 0;
            while (p < pr.body.size()) {
                size_t e = pr.body.find('\n', p); std::string line = pr.body.substr(p, e == std::string::npos ? std::string::npos : e - p + 1);
                p = (e == std::string::npos) ? pr.body.size() : e + 1;
                if (line.rfind("a=candidate:", 0) == 0) {
                    std::istringstream is(line.substr(12));
                    std::string fnd, comp, proto, prio, ip, port, t, typ; is >> fnd >> comp >> proto >> prio >> ip >> port >> t >> typ;
                    if (!ip.empty() && bcIsDead(ip)) { weg += (weg.empty() ? "" : ", ") + ip; continue; }
                    if (!ip.empty()) list += (list.empty() ? "" : ", ") + ip + ":" + port + " " + typ;
                }
                out += line;
            }
            pr.body = out;
            bcLogStream("whep: antwort an " + rq.clientIp + " kandidaten: " + (list.empty() ? "(keine)" : list) + (weg.empty() ? "" : " | gestrichen: " + weg));
        }
        rs.status = pr.status; rs.body = pr.body;
        for (auto& [k, v] : pr.headers) {
            if (k == "Location") {   // http://127.0.0.1:8889/live/whep/<id> -> /whep/<id>
                std::string loc = v; size_t h = loc.find("//");
                if (h != std::string::npos) { size_t sl = loc.find('/', h + 2); loc = sl == std::string::npos ? "/" : loc.substr(sl); }
                std::string pre = std::string("/") + MTX_PATH + "/whep"; size_t pp = loc.find(pre);
                if (pp != std::string::npos) loc = loc.substr(0, pp) + "/whep" + loc.substr(pp + pre.size());
                rs.headers["Location"] = loc;
            } else rs.headers[k] = v;
        }
        return rs;
    }
    if (rq.method == "GET" && rq.path == "/switch-events") { rs.status = 200; rs.takeoverSse = true; return rs; }
    if (rq.method == "POST" && rq.path == "/freeze-log") {
        // Diagnose-Kanal des direkt ausgelieferten Players: begrenzt (1 Eintrag je 2 s und Quelle,
        // gekuerzte Felder ohne Zeilenumbrueche) - vorher bis 300 KB je Anfrage ins Log.
        if (rq.body.size() <= 4096 && bcRateOk(g_freezeRate, g_freezeRateMx, rq.clientIp, 2000)) {
            json d = json::parse(rq.body, nullptr, false);
            if (d.is_object()) {
                auto sv = [&](const char* k, size_t n) { auto it = d.find(k); return (it != d.end() && it->is_string()) ? utf8Kuerzen(it->get<std::string>(), n) : std::string(); };
                long long ms = 0; { auto it = d.find("ms"); if (it != d.end() && it->is_number()) ms = it->get<long long>(); }
                bcLogStream("freeze-client: kind=" + sv("kind", 24) + " reason=" + sv("reason", 80) + " ms=" + std::to_string(ms) + " von=" + rq.clientIp);
            }
        }
        rs.status = 204; return rs;
    }
    if (rq.method == "POST" && rq.path == "/qos") {
        if (rq.body.size() <= 8192) bcQosReport(rq.clientIp, json::parse(rq.body, nullptr, false));
        rs.status = 204; return rs;
    }
    rs.status = 404; rs.body = "not found";
    return rs;
}

// --- Modul: Broadcast-Orchestrierung (nativer Weg; Logik 1:1 aus main.js) ------------
// Die Shell streamt AUSSCHLIESSLICH ueber den nativen C++-Helfer (der FFmpeg-Weg
// stirbt mit Electron). Prozesse: Lumora Media-Relay (mediamtx) + lumora-capture-native.
#define TIMER_VIEWER 102
#define TIMER_ADAPT  103
#define TIMER_BCAPPLY 104   // debounced: Stream-Settings-Aenderung live anwenden
// (MTX_*-Portkonstanten stehen beim Streaming-HTTP-Server weiter oben)
static const int BC_ADAPT_F[] = { 100, 70, 50, 35, 24, 16 };   // Stufen-Faktoren (25 Mbit -> 17,5/12,5/8,8/6,0/4,0)
// Zuletzt noetige Bitrate: ein Neustart innerhalb von 10 min beginnt damit, statt denselben Zuschauer wieder zu ueberfahren.
struct AdaptMerk { int kbit = 0, basis = 0; bool obs = false; ULONGLONG t = 0, sperre = 0; };
static AdaptMerk g_adaptMerk;
static const ULONGLONG ADAPT_MERK_MS = 600000;
static int merkStufe(const AdaptMerk& m, bool obs, int basis, ULONGLONG now) {   // Startstufe, 0 = volle Bitrate
    if (m.kbit <= 0 || basis <= 0 || m.obs != obs || now - m.t > ADAPT_MERK_MS || basis <= m.kbit) return 0;
    const int n = (int)(sizeof(BC_ADAPT_F) / sizeof(int));
    for (int i = 1; i < n; ++i) if (basis * (double)BC_ADAPT_F[i] / 100.0 <= m.kbit * 1.02) return i;
    return n - 1;
}
// Gemessene Erreichbarkeit des Streamers fuer /cfg und das Zuschauer-Protokoll (Router-Phase setzt sie).
static json bcReachInfo() {
    BC_LOCK;
    return { {"known", !jv(g_bcState, "opening", true)}, {"v4", jv(g_bcState, "reachV4", false)},
             {"v6", jv(g_bcState, "reachV6", false)}, {"cgn", jv(g_bcState, "cgn", false)} };
}
// serial: eindeutige Nummer je Start. Watch-Threads arbeiten mit einem EIGENEN Duplikat des
// Prozess-Handles (DuplicateHandle) und erkennen "ihren" Prozess an serial - vorher schlossen
// killChild UND der Watch-Thread dasselbe Handle (doppeltes CloseHandle; laut Microsoft-Doku
// undefiniert, waehrend ein anderer Thread darauf wartet; der frei gewordene Handle-Wert konnte
// schon der neuen Pipe/dem neuen Prozess gehoeren).
struct ChildProc { HANDLE proc = nullptr; HANDLE outRd = nullptr; DWORD pid = 0; bool intentional = false; unsigned serial = 0; };
static ChildProc g_mtx, g_cap;   // unter g_launchMx
static std::atomic<unsigned> g_childSerial{ 0 };
// Job-Objekt fuer ALLE Stream-Helfer. Bisher raeumte nur der regulaere Weg auf
// (killChild beim Stoppen/Beenden) - stuerzte die Shell ab oder wurde sie im
// Task-Manager abgeschossen, LIEFEN Relay und Capture WEITER: Ports 8558/8889/9997/8189
// belegt, der Capture-Helfer encodiert unbemerkt weiter (GPU-Last!), und der naechste
// Lumora-Start scheiterte mit "Port belegt". Mit KILL_ON_JOB_CLOSE beendet Windows die
// Kinder automatisch, sobald der letzte Verweis auf das Job-Objekt faellt - also auch
// beim harten Prozessende. Kostet nichts und braucht keine Aufraeum-Logik.
static HANDLE g_childJob = nullptr;
static void childJobEnsure() {
    if (g_childJob) return;
    g_childJob = CreateJobObjectW(nullptr, nullptr);
    if (!g_childJob) return;
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION li{};
    li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (!SetInformationJobObject(g_childJob, JobObjectExtendedLimitInformation, &li, sizeof(li))) {
        CloseHandle(g_childJob); g_childJob = nullptr;
    }
}
static void childJobAdd(HANDLE proc) {
    childJobEnsure();
    // Fehlschlag ist nicht fatal (z.B. Prozess schon in einem fremden Job): dann gilt
    // weiter nur der regulaere Aufraeumweg - das ist der Stand von vorher.
    if (g_childJob && proc) AssignProcessToJobObject(g_childJob, proc);
}
static std::atomic<bool> g_bcStopping{ false };
static std::string g_bcCapKey; static int g_bcNatKbit = 0; static std::atomic<int> g_capFastFails{ 0 };
static int g_adaptLevel = 0; static ULONGLONG g_adaptLastChange = 0, g_adaptBadSince = 0, g_adaptGoodSince = 0, g_adaptUpAt = 0, g_adaptUpHold = 0;
static ULONGLONG g_bcSince = 0; static int g_bcPeakViewers = 0, g_bcSwitches = 0; static std::set<std::string> g_bcSessionIds;   // unter g_bcMx
static std::map<std::string, long long> g_viewerSince;   // Relay-Session -> erster Sichtzeitpunkt (ms, Epoche), unter g_bcMx
static ULONGLONG g_bcPinholeSetAt = 0;   // fuer die 12h-IPv6-Pinhole-Erneuerung (24h-Lease), unter g_bcMx
// Adressen, die ein Zuschauer von aussen nachweislich NICHT erreichen kann: IPv6-Adressen, fuer die der
// Router das Pinhole abgelehnt hat (verbreitetes Verhalten: UPnP 606 fuer die SLAAC-Adresse), und die
// IPv4 hinter Carrier-NAT. libjuice bietet sie trotzdem als Host-Kandidaten an; der WHEP-Proxy streicht
// sie aus der Antwort, damit kein Zuschauer Zeit an toten Kandidatenpaaren verliert.
static std::mutex g_bcDeadMx; static std::set<std::string> g_bcDeadCandidates;
static void bcDeadAdd(const std::string& ip) { std::lock_guard<std::mutex> lk(g_bcDeadMx); g_bcDeadCandidates.insert(ip); }
static void bcDeadClear() { std::lock_guard<std::mutex> lk(g_bcDeadMx); g_bcDeadCandidates.clear(); }
static bool bcIsDead(const std::string& ip) { std::lock_guard<std::mutex> lk(g_bcDeadMx); return g_bcDeadCandidates.count(ip) > 0; }
// IPv6-Pinholes (Signalisierung 8787/TCP + Medien 8189/UDP) fuer die Hauptadresse (ausgehende Quell-
// adresse, steht als Zuschauer-Link und Push-Kandidat) UND fuer jede weitere globale IPv6-Adresse der
// Schnittstelle - libjuice bietet die SLAAC-Adresse als Host-Kandidat an (s. luupnp::globalIPv6All).
// Rueckgabe: beide Pinholes der Hauptadresse stehen. Die IDs gehen an den Aufrufer (ids), der sie
// nur dann in g_bcPinholeIds uebernimmt, wenn seine Stream-Sitzung noch laeuft (bcAdoptPinholes).
static bool bcAddPinholes(const std::string& primary, std::vector<std::string>& ids) {
    std::vector<std::string> others;
    for (auto& ip : luupnp::globalIPv6All()) if (ip != primary) others.push_back(ip);
    // Erstes Pinhole seriell (waermt die IGDv2-Aufloesung), die weiteren Adressen danach PARALLEL -
    // verbreitete Router brauchen je Pinhole rund eine Sekunde, nacheinander summierte sich das.
    std::string t6 = luupnp::addPinhole(primary, BROADCAST_PORT, "TCP");
    struct Erg { std::string a, b, err; };
    std::vector<Erg> ergs(others.size());
    std::vector<std::thread> th;
    for (size_t i = 0; i < others.size(); ++i) th.emplace_back([&, i]() {
        ergs[i].a = luupnp::addPinhole(others[i], BROADCAST_PORT, "TCP"); ergs[i].b = luupnp::addPinhole(others[i], MTX_ICE_UDP, "UDP");
        if (ergs[i].a.empty() || ergs[i].b.empty()) ergs[i].err = luupnp::lastPinholeError;
    });
    std::string u6 = luupnp::addPinhole(primary, MTX_ICE_UDP, "UDP");
    for (auto& t : th) t.join();
    if (!t6.empty()) ids.push_back(t6);
    if (!u6.empty()) ids.push_back(u6);
    int weitere = 0, fehl = 0;
    for (size_t i = 0; i < others.size(); ++i) {
        if (!ergs[i].a.empty()) ids.push_back(ergs[i].a);
        if (!ergs[i].b.empty()) ids.push_back(ergs[i].b);
        if (!ergs[i].a.empty() && !ergs[i].b.empty()) weitere++; else { fehl++; bcDeadAdd(others[i]); bcLogStream("pinholes: abgelehnt fuer " + others[i] + " (" + ergs[i].err + ")"); }
    }
    bool ok = !t6.empty() && !u6.empty();
    bcLogStream("pinholes: hauptadresse " + std::string(ok ? "ok" : "FEHLT") + ", weitere globale IPv6: " + std::to_string(weitere) + " ok" + (fehl ? ", " + std::to_string(fehl) + " fehlgeschlagen" : ""));
    return ok;
}
// Pinhole-IDs in die Sitzung uebernehmen - oder, wenn die Sitzung inzwischen gestoppt/neu gestartet
// wurde, sofort wieder loeschen (vorher blieben Freigaben aus einer Router-Phase, die den Stopp
// ueberlebte, im Router stehen). Netzaufrufe ausserhalb der Sperre.
static bool bcAdoptPinholes(unsigned gen, const std::vector<std::string>& ids, bool setAt) {
    bool ok;
    { BC_LOCK; ok = g_bcGen.load() == gen && jv(g_bcState, "active", false);
      if (ok) { g_bcPinholeIds.insert(g_bcPinholeIds.end(), ids.begin(), ids.end()); if (setAt) g_bcPinholeSetAt = GetTickCount64(); } }
    if (!ok) for (auto& id : ids) luupnp::deletePinhole(id);
    return ok;
}
// IPv4-Portfreigaben (TCP 8787 + UDP 8189) mit Lease setzen und in die Sitzung uebernehmen; wurde
// waehrend des SOAP-Aufrufs gestoppt, sofort wieder abbauen (Merkzeichen wurde frueher erst
// danach gesetzt -> beim Stopp blieb die Freigabe stehen).
static void bcMapV4(unsigned gen, bool& tcpOk, bool& udpOk) {
    std::thread tudp([&]() { udpOk = luupnp::mapPort(MTX_ICE_UDP, "UDP", "StreamToFriend Medien"); });
    tcpOk = luupnp::mapPort(BROADCAST_PORT, "TCP", "StreamToFriend");
    tudp.join();
    if (!tcpOk && !udpOk) return;
    bool ok;
    { BC_LOCK; ok = g_bcGen.load() == gen && jv(g_bcState, "active", false); if (ok) { g_bcV4Mapped = true; g_bcV4MappedAt = GetTickCount64(); } }
    if (!ok) { luupnp::unmapPort(BROADCAST_PORT, "TCP"); luupnp::unmapPort(MTX_ICE_UDP, "UDP"); }
}
#define TIMER_ZERT 126      // Zertifikate frueherer IP-Adressen widerrufen: 1 min nach dem Start, dann stuendlich
#define TIMER_IPWATCH 109   // IP-Wechsel-Watcher (5 min): Zwangstrennung/IP-Wechsel nachziehen + Lease-Erneuerung
#define WM_SHELL_STREAMTIMER (WM_APP + 11)   // Worker -> UI-Thread: Stream-/Gruppen-Timer setzen (wParam=Timer-ID, lParam=ms, 0 = aus)
// SetTimer/KillTimer auf g_hwnd nur im UI-Thread (Doku: das Fenster muss dem aufrufenden Thread
// gehoeren) - Worker posten den Wunsch, wndProc fuehrt ihn aus.
static void uiTimer(UINT_PTR id, UINT ms) { if (g_hwnd) PostMessageW(g_hwnd, WM_SHELL_STREAMTIMER, (WPARAM)id, (LPARAM)ms); }
static void bcRegisterWatchLink(); static void bcUnregisterWatchLink(bool synchron = false);   // (Gruppen-Modul weiter unten)
static void bcProbeOutside(int& p4, int& p6); static std::string bcShareUrl();   // (ebenfalls Gruppen-Modul)
static bool bcHasWatchCode(); static void bcRoomSyncSelf();
static void notifyForwardIssue();   // Tray-Balloon "Portfreigabe noetig" (Definition nach dem Tray)
static void bcMaybeCopyLink();      // Auto-Copy des Stream-Links nach der Router-Phase (Definition ebd.)
static std::string g_bcCopyPending; // "" | "ui" | "hotkey" - unter g_bcMx (s. bcMaybeCopyLink)
static void bcSetCopyPending(const std::string& v) { BC_LOCK; g_bcCopyPending = v; }
// OBS als Quelle (stream_obs.h): laeuft der aktuelle Stream mit OBS? Dann nie den Aufnahmehelfer starten.
static std::atomic<bool> g_bcObs{ false };
static int obsBasisKbit(bool festhalten); static void obsBasisFrei(); static bool obsUmrechnungKaputt(); static void obsBitrate(int kbit); static int obsMittelKbit();   // stream_obs.h
static const int OBS_RELAY_PORT = 8891;   // interner WHIP-Eingang des Relays
static std::mutex g_obsMx; static std::string g_obsRelayKey;   // Schluessel dafuer, je Relay-Start neu
static void obsTakt(unsigned gen); static void obsBasisSetzen(int kbit); static void obsZuruecksetzen(); static std::string randHex(int bytes);
static json groupJoinCode(const std::string& code);   // Gruppen-Beitritts-Kern (Definition im Gruppen-Modul)
static bool groupIsActive();        // aktive Gruppe? (unter g_groupMx, Gruppen-Modul)
static std::atomic<bool> g_bcForwardNotified{ false };   // Balloon nur einmal je Stream

// Zustand an die UI: Kopie unter g_bcMx, Versand ausserhalb. g_bcPushMx (eigene, nie mit anderen
// Sperren verschachtelte Sperre) haelt nur die Reihenfolge Kopie->Versand zusammen, damit ein
// aelterer Stand einen neueren nicht ueberholt; PostMessage wartet nie auf den Empfaenger.
static std::mutex g_bcPushMx;
static void bcPushState() { std::lock_guard<std::mutex> lk(g_bcPushMx); json st = bcSnapshot(); sendToUi("broadcast-status", st); }
static std::wstring binDir() { return g_appDir + L"\\bin"; }
// Mitgelieferte Treiber-Setups (drivers\ im Paket, seit 4.0.0): PawnIO 2.2.0, ViGEmBus 1.22.0. Leer, wenn die Datei
// fehlt (Entwicklungsbaum ohne Staging) - dann greift der Download von der gepinnten offiziellen Quelle.
static std::wstring bundledSetup(const wchar_t* name) {
    std::wstring p = g_appDir + L"\\drivers\\" + name;
    return GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES ? p : L"";
}
// %TEMP% wie der Capture-Helfer (dessen Steuerdateien liegen dort); fehlt die Variable oder ist sie
// zu lang, GetTempPathW als Rueckfall statt eines Pfads "\<name>" im Wurzelverzeichnis.
static std::wstring tempPath(const wchar_t* name) {
    wchar_t t[MAX_PATH] = {}; DWORD n = GetEnvironmentVariableW(L"TEMP", t, MAX_PATH);
    if (!n || n >= MAX_PATH) { t[0] = 0; GetTempPathW(MAX_PATH, t); size_t l = wcslen(t); if (l && t[l - 1] == L'\\') t[l - 1] = 0; }
    return std::wstring(t) + L"\\" + name;
}
static void bcWriteBitrateControl(int kbit) { writeFile(tempPath(L"k-toolz-bitrate.txt"), std::to_string((std::max)(500, kbit))); }
static void bcWriteSourceControl(const json& cfg) {
    writeFile(tempPath(L"k-toolz-source.txt"), (jv(cfg, "mode", "") == "window" && jv(cfg, "hwnd", 0LL) != 0) ? ("hwnd " + std::to_string(jv(cfg, "hwnd", 0LL)))   /* 64 Bit wie Startargument - als int kam bei Kennungen ueber 2^31 ein anderer Wert an (T3) */ : ("monitor " + std::to_string(jv(cfg, "outputIdx", 0))));
}
static void bcWriteHdrControl() {
    json s = loadSettings();
    int mode = (std::max)(0, (std::min)(3, jv(s, "streamHdrMode", 0)));
    double exp = (std::max)(0.05, (std::min)(3.0, jv(s, "streamHdrExposure", 0.3937)));
    char buf[32]; sprintf_s(buf, "%d %.4f", mode, exp);
    writeFile(tempPath(L"k-toolz-hdr.txt"), buf);
}
static std::string bcLanIp() {
    // bevorzugte lokale IPv4 ueber einen (nie gesendeten) UDP-connect ermitteln
    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == INVALID_SOCKET) return "127.0.0.1";
    sockaddr_in dst{}; dst.sin_family = AF_INET; dst.sin_port = htons(53); inet_pton(AF_INET, "8.8.8.8", &dst.sin_addr);
    std::string ip = "127.0.0.1";
    if (connect(s, (sockaddr*)&dst, sizeof(dst)) == 0) {
        sockaddr_in loc{}; int ll = sizeof(loc);
        if (getsockname(s, (sockaddr*)&loc, &ll) == 0) { char b[64] = {}; inet_ntop(AF_INET, &loc.sin_addr, b, sizeof(b)); ip = b; }
    }
    closesocket(s);
    return ip;
}
// Prozess ausfuehren und stdout ROH zurueckgeben (fuer --list/--hdr-check des Helfers).
static std::string runCaptureOutput(const std::wstring& cmdLine, DWORD timeoutMs) {
    SECURITY_ATTRIBUTES sa{ sizeof(sa) }; sa.bInheritHandle = TRUE;
    HANDLE rd = nullptr, wr = nullptr;
    if (!CreatePipe(&rd, &wr, &sa, 0)) return std::string();   // ohne Pipe kein Lesen (vorher ungeprueft: CreateProcess mit NULL-Handles)
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
    STARTUPINFOW si{ sizeof(si) }; si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW; si.wShowWindow = SW_HIDE;
    si.hStdOutput = wr; si.hStdError = nullptr;
    PROCESS_INFORMATION pi{};
    std::wstring mcmd = cmdLine; std::string out;
    if (CreateProcessW(nullptr, &mcmd[0], nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
        CloseHandle(wr); CloseHandle(pi.hThread);
        // ECHTER Timeout. Vorher: blockierendes ReadFile, die Zeitpruefung stand DAHINTER -
        // sie lief also erst, wenn schon Daten kamen. Ein Kind, das minutenlang NICHTS
        // ausgibt (Anwenderfall: Virenscanner klemmt jeden PowerShell-Start), hielt den
        // Thread unbegrenzt fest - haengender OSD-Einrichtungshelfer (g_osdSetupRunning
        // blieb fuer immer gesetzt) und alle 4s neue haengende runTask-Threads. Jetzt:
        // PeekNamedPipe (blockiert nie) + Prozess-Wait im Wechsel; nach Ablauf wird das
        // Kind hart beendet und der Aufrufer kommt GARANTIERT zurueck.
        ULONGLONG t0 = GetTickCount64();
        char buf[8192]; DWORD got = 0, avail = 0;
        for (;;) {
            while (PeekNamedPipe(rd, nullptr, 0, nullptr, &avail, nullptr) && avail) {
                if (!ReadFile(rd, buf, sizeof(buf), &got, nullptr) || !got) { avail = 0; break; }
                out.append(buf, got);
                if (out.size() > 16 * 1024 * 1024) break;
            }
            if (out.size() > 16 * 1024 * 1024) break;
            if (WaitForSingleObject(pi.hProcess, 50) == WAIT_OBJECT_0) {
                // Kind fertig: Restausgabe abholen (Pipe kann noch gefuellte Puffer halten)
                while (PeekNamedPipe(rd, nullptr, 0, nullptr, &avail, nullptr) && avail
                       && ReadFile(rd, buf, sizeof(buf), &got, nullptr) && got) out.append(buf, got);
                break;
            }
            if (GetTickCount64() - t0 > timeoutMs) break;
        }
        TerminateProcess(pi.hProcess, 0);   // laeuft er noch (Timeout/Ausgabelimit), hart beenden
        CloseHandle(pi.hProcess);
    } else CloseHandle(wr);
    CloseHandle(rd);
    return out;
}
// Kindprozess mit stdout/stderr-Capture starten; Reader-Thread schreibt ins Stream-Log.
// AV1-Faehigkeit des Capture-Helfers (Zeile "codec=av1|h264" auf dessen stdout, kommt nach
// dem Encoder-Init). Default FALSE: bis zur Meldung handelt der Relay nur H.264-Sessions aus -
// H.264 laeuft immer ("immer warm"). Ohne diese Rueckkopplung entschied der Relay die Codec-
// Wahl blind nach dem Settings-Modus (auto -> AV1 erlaubt): auf Hardware OHNE AV1-Encoder
// bekam die Vorschau eine AV1-Session, der Bedarf kippte auf "av1", der Helfer konnte nicht
// liefern -> Blackout (Log-belegt 2026-07-23 10:36, AMD-iGPU ohne AV1). Maschinenfest, wird
// bewusst NICHT je Stream zurueckgesetzt, sondern in den Settings persistiert ("capAv1"):
// beim naechsten App-/Stream-Start ist die Faehigkeit VOR dem Relay-Start bekannt und der
// initiale Codec-Push sofort korrekt (keine Luecke, in der die Vorschau eine AV1-Session
// bekommen koennte, die die Hardware nie bedienen kann).
static bool g_capAv1 = false;          // unter g_bcMx
static bool g_capAv1Loaded = false;    // unter g_bcMx
static void bcPushCodecConfig();
// Eigene Sperre fuer g_mtx/g_cap (vorher g_launchMx des Spielstart-Moduls mitbenutzt). Unter ihr
// nur Handle-/Feldzugriffe und TerminateProcess - kein CreateProcess, kein Warten.
static std::mutex g_childMx;
static void killChild(ChildProc& cp) {   // Aufrufer haelt g_childMx
    if (!cp.proc) { cp.serial = 0; return; }
    cp.intentional = true;
    TerminateProcess(cp.proc, 0); CloseHandle(cp.proc); cp.proc = nullptr; cp.pid = 0; cp.serial = 0;
}
#include "stream_mic.h"
// Kindprozess mit stdout/stderr-Capture starten (in ein LOKALES ChildProc - der Aufrufer uebernimmt
// es unter g_childMx); Reader-Thread schreibt ins Stream-Log.
static bool spawnChild(ChildProc& cp, const std::wstring& cmdLine, const char* logPrefix) {
    SECURITY_ATTRIBUTES sa{ sizeof(sa) }; sa.bInheritHandle = TRUE;
    HANDLE rd = nullptr, wr = nullptr;
    if (!CreatePipe(&rd, &wr, &sa, 0)) { bcLogStream(std::string(logPrefix) + "CreatePipe fehlgeschlagen (" + std::to_string(GetLastError()) + ")"); return false; }
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
    STARTUPINFOW si{ sizeof(si) }; si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW; si.wShowWindow = SW_HIDE;
    si.hStdOutput = wr; si.hStdError = wr; si.hStdInput = nullptr;
    PROCESS_INFORMATION pi{};
    std::wstring mcmd = cmdLine;
    if (!CreateProcessW(nullptr, &mcmd[0], nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
        CloseHandle(rd); CloseHandle(wr); return false;
    }
    CloseHandle(wr); CloseHandle(pi.hThread);
    childJobAdd(pi.hProcess);   // stirbt mit der Shell - auch bei Absturz/Task-Manager (s. childJobEnsure)
    cp.proc = pi.hProcess; cp.outRd = rd; cp.pid = pi.dwProcessId; cp.intentional = false; cp.serial = ++g_childSerial;
    std::string pfx = logPrefix; const unsigned serial = cp.serial;
    fadenStart([rd, pfx, serial]() {   // Ausgaben zeilenweise ins Log (wie die on-data-Handler)
        try {
            std::string acc; char buf[2048]; DWORD got = 0;
            while (ReadFile(rd, buf, sizeof(buf), &got, nullptr) && got) {
                acc.append(buf, got);
                if (acc.size() > 1024 * 1024) acc.clear();   // Zeile ohne Umbruch: nicht unbegrenzt puffern
                size_t nl;
                while ((nl = acc.find('\n')) != std::string::npos) {
                    std::string line = acc.substr(0, nl); acc = acc.substr(nl + 1);
                    while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
                    if ((pfx == "nat: " || pfx == "mic: ") && line.rfind("MIC", 0) == 0 && micZeile(line, pfx == "mic: ")) continue;   // Pegel: nicht ins Protokoll
                    if (!line.empty()) bcLogStream(pfx + line);
                    // Quelle liefert kein Bild (Fenster minimiert) / wieder da: Hinweis im Stream-Tab (s. index.html sourceIdle)
                    if (pfx == "nat: " && line.rfind("SOURCE: kein Bild", 0) == 0) {
                        { BC_LOCK; if (!jv(g_bcState, "active", false)) continue; g_bcState["sourceIdle"] = true; g_bcState["sourceMinimized"] = line.find("minimiert") != std::string::npos; g_bcState["sourceGone"] = line.find("getrennt") != std::string::npos || line.find("geschlossen") != std::string::npos; g_bcState["sourceClosed"] = line.find("geschlossen") != std::string::npos; }
                        bcPushState();
                    }
                    if (pfx == "nat: " && line.rfind("SOURCE: Bild wieder da", 0) == 0) {
                        { BC_LOCK; if (!jv(g_bcState, "active", false)) continue; g_bcState["sourceIdle"] = false; g_bcState["sourceGone"] = false; g_bcState["sourceClosed"] = false; }
                        bcPushState();
                    }
                    // Faehigkeitsmeldung des Capture-Helfers abgreifen (s. g_capAv1 oben).
                    if (pfx == "nat: " && line.rfind("codec=", 0) == 0) {
                        bool cap = line.find("av1") != std::string::npos, neu = false;
                        { BC_LOCK; if (cap != g_capAv1) { g_capAv1 = cap; g_capAv1Loaded = true; neu = true; } }
                        if (neu) {
                            settingsAendern([&](json& s) { s["capAv1"] = cap; });   // persistieren (s.o.) - ohne g_bcMx
                            bcPushCodecConfig();
                        }
                    }
                }
            }
        } catch (...) {}
        CloseHandle(rd);
        if (pfx == "mic: ") micTestEnde(serial);
    }).detach();
    return true;
}
// Eigenes Duplikat des Prozess-Handles fuer einen Watch-Thread (der schliesst NUR dieses).
static HANDLE dupHandle(HANDLE h) {
    HANDLE d = nullptr;
    if (!h || !DuplicateHandle(GetCurrentProcess(), h, GetCurrentProcess(), &d, SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, 0)) return nullptr;
    return d;
}
// Bereitschaftsprobe: TCP-connect auf 127.0.0.1:<port> NICHT blockierend mit Zeitlimit (vorher
// blockierendes connect - bei einem haengenden Port bis zum TCP-Timeout).
static bool tcpProbe(int port, int timeoutMs) {
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) return false;
    u_long nb = 1; ioctlsocket(s, FIONBIO, &nb);
    sockaddr_in a{}; a.sin_family = AF_INET; a.sin_port = htons((u_short)port); inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
    bool ok = false;
    if (connect(s, (sockaddr*)&a, sizeof(a)) == 0) ok = true;
    else if (WSAGetLastError() == WSAEWOULDBLOCK) {
        fd_set w, e; FD_ZERO(&w); FD_ZERO(&e); FD_SET(s, &w); FD_SET(s, &e);
        timeval tv{ timeoutMs / 1000, (timeoutMs % 1000) * 1000 };
        if (select(0, nullptr, &w, &e, &tv) > 0 && FD_ISSET(s, &w)) {
            int err = 0, len = sizeof(err); getsockopt(s, SOL_SOCKET, SO_ERROR, (char*)&err, &len); ok = err == 0;
        }
    }
    closesocket(s);
    return ok;
}
// Wert fuer das mediamtx-YAML in einfache Anfuehrungszeichen (YAML: ' wird zu ''), ohne Zeilenumbrueche -
// vorher gingen TURN-Benutzer/-Passwort roh hinein (ein ':' oder '#' oder Zeilenumbruch brach die Datei).
static std::string yamlQ(std::string v) {
    std::string o = "'";
    for (char c : v) { if (c == '\r' || c == '\n') continue; if (c == '\'') o += "''"; else o += c; }
    return o + "'";
}
// mediamtx-Config (nativer Zweig 1:1: UDP/MPEG-TS-Ingest + alwaysAvailable-Ueberbrueckung).
static std::wstring bcWriteMtxConfig(const std::vector<std::string>& hosts) {
    json s = loadSettings();
    std::string y;
    y += "logLevel: error\n";
    y += "rtspAddress: 127.0.0.1:" + std::to_string(MTX_RTSP_PORT) + "\n";
    y += "rtspTransports: [udp, tcp]\n";
    y += "rtpAddress: 127.0.0.1:" + std::to_string(MTX_RTP_UDP) + "\nrtcpAddress: 127.0.0.1:" + std::to_string(MTX_RTCP_UDP) + "\n";
    y += "udpReadBufferSize: 26214400\n";
    y += "rtmp: no\nhls: no\nsrt: no\nplayback: no\nmetrics: no\npprof: no\n";
    y += "api: yes\napiAddress: 127.0.0.1:" + std::to_string(MTX_API_PORT) + "\n";
    y += "webrtcAddress: 127.0.0.1:" + std::to_string(MTX_WHEP_PORT) + "\n";
    y += "webrtcLocalUDPAddress: :" + std::to_string(MTX_ICE_UDP) + "\nwebrtcLocalTCPAddress: ''\nwebrtcIPsFromInterfaces: yes\n";
    y += "writeQueueSize: 2048\n";
    if (!hosts.empty()) {   // IPv6 MUSS gequotet werden
        y += "webrtcAdditionalHosts: [";
        for (size_t i = 0; i < hosts.size(); ++i) y += std::string(i ? ", " : "") + yamlQ(hosts[i]);
        y += "]\n";
    }
    y += "webrtcHandshakeTimeout: 10s\n";
    std::string turl = bcTurnUrl(s);
    if (!turl.empty()) {
        y += "webrtcICEServers2:\n  - url: " + yamlQ(turl) + "\n";
        if (!jv(s, "streamTurnUser", "").empty()) y += "    username: " + yamlQ(jv(s, "streamTurnUser", "")) + "\n";
        if (!jv(s, "streamTurnPass", "").empty()) y += "    password: " + yamlQ(jv(s, "streamTurnPass", "")) + "\n";
    }
    y += "paths:\n  "; y += MTX_PATH; y += ":\n";
    y += "    source: udp+mpegts://127.0.0.1:" + std::to_string(MTX_TS_UDP) + "\n";   // nativer Helfer publisht per UDP/MPEG-TS
    y += "    alwaysAvailable: yes\n    alwaysAvailableTracks:\n      - codec: H264\n      - codec: Opus\n";
    std::wstring p = tempPath(L"k-toolz-mediamtx.yml");
    writeFile(p, y);
    return p;
}
// Eigener nativer Relay (lumora-relay) statt mediamtx? Standard: ja, sobald das Exe da ist.
// Einstellung useLegacyRelay=true erzwingt mediamtx (Uebergangs-Fallback, ein Release lang).
static bool bcNativeRelay() {
    if (jv(loadSettings(), "useLegacyRelay", false)) return false;
    return GetFileAttributesW((binDir() + L"\\k-toolz-relay.exe").c_str()) != INVALID_FILE_ATTRIBUTES;
}
// Kontroll-API des Relays (127.0.0.1:9997): Anfragen mit Content-Type application/json (der Relay
// verlangt ihn kuenftig - schuetzt die API vor formularartigen Fremdanfragen ohne Preflight).
static const wchar_t* RELAY_API_HDR = L"Content-Type: application/json\r\n";
// ICE-Konfiguration (oeffentliche Hosts + TURN) an den nativen Relay pushen - ersetzt den
// mediamtx-YAML-Hot-Reload. Wirkt nur auf NEUE Zuschauer-Sessions, bestehende bleiben verbunden.
static void bcPushIceConfig(const std::vector<std::string>& hosts) {
    json s = loadSettings();
    json body; json ah = json::array();
    for (auto& h : hosts) ah.push_back(h);
    body["additionalHosts"] = ah;
    json servers = json::array();
    std::string turl = bcTurnUrl(s);
    if (!turl.empty()) servers.push_back({ {"url", turl}, {"user", jv(s, "streamTurnUser", "")}, {"pass", jv(s, "streamTurnPass", "")} });
    else if (jv(s, "streamTurnEnabled", false) && !jv(s, "streamTurnUrl", "").empty()) bcLogStream("ice-push: TURN-Adresse ungueltig -> ohne TURN");
    body["iceServers"] = servers;
    auto r = luart::httpPost("http://127.0.0.1:" + std::to_string(MTX_API_PORT) + "/v3/config/ice", jdump(body), 2000);   // httpPost setzt application/json
    std::string hl; for (auto& h : hosts) hl += (hl.empty() ? "" : " ") + h;   // bis 4.0.1 verschluckt: ob der Relay die Adressen je bekam, war nicht nachvollziehbar
    bcLogStream("ice-push -> [" + hl + "]" + (servers.empty() ? "" : " +TURN") + " (http " + std::to_string(r.status) + ")");
    // 400 = einzelne Eintraege verworfen (Relay: {error, rejected:[...]}), die gueltigen sind trotzdem
    // uebernommen - also kein Totalausfall, sondern ein TURN-Hinweis an den Nutzer.
    if (r.status == 400) {
        json e = json::parse(r.body, nullptr, false);
        std::string rej = (e.is_object() && e.contains("rejected")) ? jdump(e["rejected"]) : r.body.substr(0, 200);
        bcLogStream("ice-push: vom Relay verworfen: " + rej);
        sendToUi("stream-error", zs("Der Relay hat einen ICE/TURN-Eintrag verworfen (TURN: nur DNS-Name oder IPv4) – Stream läuft ohne diesen Eintrag.", "The relay rejected an ICE/TURN entry (TURN: DNS name or IPv4 only) – the stream runs without it."));
    }
}
// Codec-Modus (auto|av1|h264) an den Relay pushen - bestimmt die Codec-Wahl pro Zuschauer.
// Effektiv = Settings-Modus BEGRENZT durch die Hardware-Faehigkeit (g_capAv1): kann der
// Encoder kein AV1, wird dem Relay hart "h264" gemeldet, egal was eingestellt ist - sonst
// handelt er AV1-Sessions aus, die nie Bild bekommen koennen.
static std::string bcEffectiveCodecMode() {
    if (g_bcObs) return "h264";   // OBS liefert genau einen Codec, der Eingang nimmt nur H.264 an
    json st = loadSettings();
    bool cap;
    { BC_LOCK; if (!g_capAv1Loaded) { g_capAv1Loaded = true; g_capAv1 = jv(st, "capAv1", false); } cap = g_capAv1; }   // persistierte Faehigkeit (s. g_capAv1)
    return cap ? jv(st, "streamCodec", "auto") : "h264";
}
static void bcPushCodecConfig() {
    std::string mode = bcEffectiveCodecMode();
    auto r = luart::httpPost("http://127.0.0.1:" + std::to_string(MTX_API_PORT) + "/v3/config/codec",
                    jdump(json({ {"mode", mode} })), 2000);
    bcLogStream("codec-push -> " + mode + " (http " + std::to_string(r.status) + ")");
}
// Gewuenschte Encoder-Menge an den Capture-Helfer signalisieren (bedarfsgesteuert).
// Inhalt: "h264" | "av1" | "h264+av1". Nie leer (Warm-Default h264).
static void bcWriteCodecControl(bool h264, bool av1) {
    std::string v = av1 ? (h264 ? "h264+av1" : "av1") : "h264";
    writeFile(tempPath(L"k-toolz-codec.txt"), v);
}
// Bedarfs-Zustand (bcViewerTick). MUSS bei jedem Stream-Start zurueckgesetzt werden,
// sonst glaubt die Shell noch den Stand des VORIGEN Streams, schreibt nichts Neues und
// die Steuerdatei (vom Start auf "h264" gesetzt) passt nicht mehr zur Codec-Zuteilung
// des Relays -> Vorschau bekommt AV1, Capture liefert H.264 -> schwarzes Bild.
// Unter g_bcMx (g_wantAv1 zusaetzlich atomar, weil die Qualitaetsanzeige ihn liest).
static bool g_wantH264 = true;
static std::atomic<bool> g_wantAv1{ false };
static ULONGLONG g_av1GoneAt = 0, g_h264GoneAt = 0;
static std::string g_lastCodec;
static void bcResetCodecDemand() {
    BC_LOCK;
    g_wantH264 = true; g_wantAv1 = false; g_av1GoneAt = 0; g_h264GoneAt = 0;
    g_lastCodec = "h264";           // deckt sich mit dem, was bcStartNative gleich schreibt
}
// Relay starten + aktiver Ready-Check (TCP-Probe auf den API-/RTSP-Port, wie das Original).
static std::wstring g_mtxCfgPath;   // fuer den Crash-Neustart gemerkt (unter g_mtxStartMx)
static std::mutex g_mtxStartMx;     // Relay-Starts serialisieren (Stream-Start vs. Absturz-Neustart)
static std::atomic<int> g_mtxFastFails{ 0 };
static bool bcStartMtx(const std::wstring& cfgPath, unsigned gen);
static void bcStopFromWorker(const std::string& grund);
// Relay-Absturz mitten im Stream (nicht gewollt beendet): neu starten - der native
// Helfer publisht per UDP/MPEG-TS weiter, mediamtx zieht nach dem Neustart wieder an
// (wie main.js: mtxProc-exit -> bcStartMtx). Ohne das bleibt der Stream tot.
// dup = eigenes Handle-Duplikat (dieser Thread schliesst es), serial = welcher Start.
static void bcMtxExitWatch(HANDLE dup, unsigned serial, unsigned gen, ULONGLONG startedAt) {
    if (!dup) return;
    fadenStart([dup, serial, gen, startedAt]() {
        WaitForSingleObject(dup, INFINITE);
        CloseHandle(dup);
        bool mine;
        { std::lock_guard<std::mutex> lk(g_childMx);
          mine = g_mtx.serial == serial && !g_mtx.intentional;
          if (mine) { CloseHandle(g_mtx.proc); g_mtx.proc = nullptr; g_mtx.pid = 0; g_mtx.serial = 0; } }   // Original-Handle hier freigeben (vorher Leck je Absturz)
        // Gewolltes Ende (Stopp, App-Ende, Neustart) zaehlt nie als Fehlschlag.
        if (!mine || g_bcStopping || g_bcGen.load() != gen || !bcActive()) return;
        if (GetTickCount64() - startedAt < 15000) g_mtxFastFails++; else g_mtxFastFails = 0;
        if (g_mtxFastFails >= 5) { bcStopFromWorker(zs("Der Stream-Relay stuerzt wiederholt ab. Stream beendet.", "The stream relay keeps crashing. Stream ended.")); return; }
        bcLogStream("mtx: unerwartet beendet -> Neustart in 800ms");
        Sleep(800);
        if (!bcActive() || g_bcStopping || g_bcGen.load() != gen) return;
        std::wstring cfg; { std::lock_guard<std::mutex> lk(g_mtxStartMx); cfg = g_mtxCfgPath; }
        if (!bcStartMtx(cfg, gen)) bcStopFromWorker(zs("Der Stream-Relay startet nicht mehr. Stream beendet.", "The stream relay no longer starts. Stream ended."));
    }).detach();
}
static bool bcStartMtx(const std::wstring& cfgPath, unsigned gen) {
    std::lock_guard<std::mutex> startLk(g_mtxStartMx);
    if (g_bcGen.load() != gen) return false;   // Sitzung inzwischen beendet/neu gestartet
    g_mtxCfgPath = cfgPath;
    bool native = bcNativeRelay();
    std::wstring relay = binDir() + (native ? L"\\k-toolz-relay.exe" : L"\\mediamtx.exe");
    if (GetFileAttributesW(relay.c_str()) == INVALID_FILE_ATTRIBUTES) { native = false; relay = binDir() + L"\\mediamtx.exe"; }
    // nativer Relay: keine Config-Datei (ICE kommt per Push nach dem Ready-Check). Der
    // Codec-Modus geht als CLI-Argument mit - ab dem ALLERERSTEN Lauschen korrekt, damit
    // die sofort reconnectende Vorschau nie in ein "auto"-Fenster faellt (Race, s. Push).
    const bool obs = g_bcObs;
    if (obs && !native) return false;   // den OBS-Eingang hat nur das eigene Relay
    std::string cm = bcEffectiveCodecMode();
    std::wstring cmd = native ? (L"\"" + relay + L"\" --codec " + std::wstring(cm.begin(), cm.end()) + (obs ? L" --whip-port " + std::to_wstring(OBS_RELAY_PORT) : L""))
                              : (L"\"" + relay + L"\" \"" + cfgPath + L"\"");
    // Nie einen lebenden Relay ueberschreiben (vorher verwaiste das erste Relay bei Doppelstart).
    { std::lock_guard<std::mutex> lk(g_childMx); if (g_mtx.proc) { bcLogStream("mtx: alter Relay lief noch -> beendet"); killChild(g_mtx); } }
    ChildProc cp;
    if (!spawnChild(cp, cmd, "mtx: ")) return false;
    HANDLE dup = dupHandle(cp.proc);
    { std::lock_guard<std::mutex> lk(g_childMx); g_mtx = cp; }
    bcMtxExitWatch(dup, cp.serial, gen, GetTickCount64());
    // Readiness: nativ = Control-API-Port (lauscht zuletzt), mediamtx = RTSP-Port (wie das Original)
    int readyPort = native ? MTX_API_PORT : MTX_RTSP_PORT;
    for (int i = 0; i < 14; ++i) {   // ~1,1 s Fallback, typisch nach ~150 ms bereit
        if (tcpProbe(readyPort, 100)) {
            if (native) {   // initiale ICE-Hosts/TURN pushen (Cache; Router-Phase pusht spaeter frisch)
                std::vector<std::string> hosts;
                for (auto& h : jv(loadSettings(), "streamLastHosts", json::array())) if (h.is_string()) hosts.push_back(h.get<std::string>());
                bcPushIceConfig(hosts);
                bcPushCodecConfig();   // Codec-Modus (auto|av1|h264) an den Relay
                if (obs) {
                    const std::string key = randHex(16); { std::lock_guard<std::mutex> lk(g_obsMx); g_obsRelayKey = key; }
                    const auto kr = luart::httpPost("http://127.0.0.1:" + std::to_string(MTX_API_PORT) + "/v3/config/whip", jdump(json({ {"token", key} })), 2000);
                    if (kr.status != 200) { bcLogStream("obs: Relay-Eingang nicht bereit (http " + std::to_string(kr.status) + ")"); return false; }
                }
            }
            return true;
        }
        Sleep(60);
    }
    DWORD ec = 0;   // nie bereit geworden: lebt der Prozess ueberhaupt noch? (Port belegt etc.)
    std::lock_guard<std::mutex> lk(g_childMx);
    return g_mtx.proc && g_mtx.serial == cp.serial && GetExitCodeProcess(g_mtx.proc, &ec) && ec == STILL_ACTIVE;
}
// Stream-Konfiguration aus den Einstellungen (bcStreamCfg 1:1; native Monitorhoehe via Win32).
static json bcStreamCfg(const std::string& encoder) {
    json s = loadSettings();
    std::string q = jv(s, "streamQuality", "1080");
    int scaleH = q == "720" ? 720 : q == "1080" ? 1080 : q == "1440" ? 1440 : q == "2160" ? 0 : 0;   // 4K = nativ
    int base = (std::max)(1000, jv(s, "streamUploadKbit", 8000));
    int kbit = base;
    if (g_adaptLevel > 0 && jv(s, "streamAdaptive", true)) kbit = (std::max)(3000, (int)(base * BC_ADAPT_F[g_adaptLevel] / 100.0 / 100.0 + 0.5) * 100);
    std::string src = jv(s, "streamSource", "");
    std::string mode = "monitor"; int outputIdx = 0; long long hwnd = 0;
    if (src == "obs") return { {"encoder", "obs"}, {"fps", 60}, {"kbit", kbit}, {"scaleH", 0}, {"mode", "obs"}, {"outputIdx", 0}, {"hwnd", 0ll} };
    if (src.rfind("window:", 0) == 0) { hwnd = atoll(src.c_str() + 7); if (hwnd) mode = "window"; }
    else if (src.rfind("screen:", 0) == 0) outputIdx = atoi(src.c_str() + 7);
    if (mode == "monitor" && scaleH) {   // Preset >= native Hoehe des GEWAEHLTEN Bildschirms -> nicht skalieren
        struct MP { int want, cur, h; } mp{ outputIdx, 0, 0 };
        EnumDisplayMonitors(nullptr, nullptr, [](HMONITOR hm, HDC, LPRECT, LPARAM lp) -> BOOL {
            auto* p = (MP*)lp; if (p->cur++ == p->want) { MONITORINFO mi{ sizeof(mi) }; if (GetMonitorInfoW(hm, &mi)) p->h = mi.rcMonitor.bottom - mi.rcMonitor.top; return FALSE; } return TRUE;
        }, (LPARAM)&mp);
        if (!mp.h) { HMONITOR hm = MonitorFromPoint({ 0,0 }, MONITOR_DEFAULTTOPRIMARY); MONITORINFO mi{ sizeof(mi) }; if (GetMonitorInfoW(hm, &mi)) mp.h = mi.rcMonitor.bottom - mi.rcMonitor.top; }
        if (mp.h && scaleH >= mp.h) scaleH = 0;
    }
    return { {"encoder", encoder}, {"fps", jv(s, "streamFps", 60)}, {"kbit", kbit}, {"scaleH", scaleH},
             {"mode", mode}, {"outputIdx", outputIdx}, {"hwnd", hwnd} };
}
// Quellen-Schluessel: Fenster ODER Bildschirm-Index. Vorher stand nur das hwnd im Schluessel (0 fuer
// jeden Monitor) - ein Wechsel zwischen zwei Bildschirmen wurde live nie an den Helfer gemeldet.
static std::string bcSrcKey(const json& cfg) {
    return jv(cfg, "mode", "") == "window" ? "w" + std::to_string(jv(cfg, "hwnd", 0ll)) : "m" + std::to_string(jv(cfg, "outputIdx", 0));
}
// Teile, die nur ein Neustart des Helfers aendern kann: fps, Skalierung und Encoder (der Encoder-
// Wechsel wirkte bis 05.12.2026 erst beim naechsten Stream - ohne Hinweis).
static std::string bcHardKey(const json& cfg) {
    return std::to_string(jv(cfg, "fps", 60)) + "|" + std::to_string(jv(cfg, "scaleH", 0)) + "|" + jv(cfg, "encoder", "");
}
static std::string bcQualityLabel(const json& cfg) {
    if (jv(cfg, "mode", "") == "obs") return "OBS";   // Bildrate traegt obsTakt nach
    std::string h = jv(cfg, "scaleH", 0) ? std::to_string(jv(cfg, "scaleH", 0)) + "p" : "nativ";
    std::string enc = jv(cfg, "encoder", ""); size_t us = enc.find('_'); if (us != std::string::npos) enc = enc.substr(us + 1);
    for (auto& c : enc) c = (char)toupper((unsigned char)c);
    // Mbit mit einer Nachkommastelle (17500 kbit -> "17,5", 17000 -> "17,0"; vorher abgeschnitten "17").
    int kbit = jv(cfg, "kbit", 8000);
    int zehntel = (kbit + 50) / 100;
    std::string mbit = std::to_string(zehntel / 10) + "," + std::to_string(zehntel % 10);
    // Eingestellte Bitrate gilt fuer BEIDE Codecs unveraendert (frueher lief AV1 mit der
    // Haelfte - "50 eingestellt, 25 kommt an" war fuer niemanden nachvollziehbar).
    return h + " \xC2\xB7 " + std::to_string(jv(cfg, "fps", 60)) + " fps \xC2\xB7 "
         + mbit + " Mbit" + (g_wantAv1 ? " AV1" : "") + " \xC2\xB7 " + enc;
}
// Nativen Capture-Helfer starten (Args + Steuerdateien + Exit-Watch mit Auto-Neustart).
static std::mutex g_capStartMx;   // Capture-Starts serialisieren (Einstellungs-Neustart vs. Watchdog)
static bool bcStartNative(const json& cfg, unsigned gen);
// Absturz-Neustart mit Obergrenze: 5 schnelle Fehlschlaege (Lauf < 15 s) hintereinander -> Meldung
// an die UI und Stream beenden, statt endlos neu zu starten (vorher ohne Grenze und ohne Meldung;
// der Capture-Helfer beendet sich bei Device-Lost/Encoder-Ausfall kuenftig selbst mit Code != 0).
// Ein gewolltes Ende (killChild setzt intentional/serial VOR TerminateProcess) zaehlt nie.
static void bcNativeExitWatch(HANDLE dup, unsigned serial, ULONGLONG startedAt, unsigned gen) {
    if (!dup) return;
    fadenStart([dup, serial, startedAt, gen]() {
        WaitForSingleObject(dup, INFINITE);
        DWORD code = 0; GetExitCodeProcess(dup, &code);
        CloseHandle(dup);   // NUR das eigene Duplikat - g_cap.proc gehoert g_cap
        bool mine;
        { std::lock_guard<std::mutex> lk(g_childMx);
          mine = g_cap.serial == serial && !g_cap.intentional;
          if (mine) { CloseHandle(g_cap.proc); g_cap.proc = nullptr; g_cap.pid = 0; g_cap.serial = 0; } }
        if (!mine || g_bcStopping || g_bcGen.load() != gen || !bcActive()) return;
        if (GetTickCount64() - startedAt < 15000) g_capFastFails++; else g_capFastFails = 0;
        if (g_capFastFails >= 5) {
            bcLogStream("nat beendet (" + std::to_string(code) + ") - 5 schnelle Fehlschlaege -> kein weiterer Neustart");
            bcStopFromWorker(zs("Die Bildaufnahme bricht wiederholt ab (Grafiktreiber/Encoder). Stream beendet.", "Screen capture keeps failing (graphics driver/encoder). Stream ended."));
            return;
        }
        int delay = g_capFastFails >= 3 ? 4000 : 500;
        bcLogStream("nat beendet (" + std::to_string(code) + ") -> Neustart in " + std::to_string(delay) + "ms");
        Sleep(delay);
        if (bcActive() && !g_bcStopping && g_bcGen.load() == gen)
            if (!bcStartNative(bcStreamCfg(bcStr("encoder")), gen)) bcStopFromWorker(zs("Die Bildaufnahme startet nicht mehr. Stream beendet.", "Screen capture no longer starts. Stream ended."));
    }).detach();
}
static bool bcStartNative(const json& cfg, unsigned gen) {
    std::lock_guard<std::mutex> startLk(g_capStartMx);
    if (g_bcGen.load() != gen) return false;
    if (g_bcObs || jv(cfg, "mode", "") == "obs") { bcLogStream("nat: Quelle ist OBS -> keine Aufnahme"); return g_bcObs; }   // nie ersatzweise den Bildschirm aufnehmen
    DeleteFileW(tempPath(L"k-toolz-preview.jpg").c_str());   // kein Standbild der VORIGEN Sitzung in der neuen Vorschau
    static const std::map<std::string, std::wstring> encMap = { {"h264_nvenc", L"nvenc"}, {"h264_amf", L"amf"}, {"h264_qsv", L"qsv"} };
    auto em = encMap.find(jv(cfg, "encoder", ""));
    std::wstring args = L"--encoder " + (em != encMap.end() ? em->second : L"auto") +
        L" --fps " + std::to_wstring(jv(cfg, "fps", 60)) +
        L" --bitrate " + std::to_wstring((std::max)(1, (int)(jv(cfg, "kbit", 8000) / 1000.0 + 0.5))) +
        L" --mtx-host 127.0.0.1 --mtx-port " + std::to_wstring(MTX_TS_UDP) + L" --audio";
    if (jv(cfg, "scaleH", 0)) args += L" --scale " + std::to_wstring(jv(cfg, "scaleH", 0));
    { std::string cm = jv(loadSettings(), "streamCodec", "auto"); args += L" --codec " + std::wstring(cm.begin(), cm.end()); }
    if (jv(cfg, "mode", "") == "window" && jv(cfg, "hwnd", 0ll)) args += L" --window --hwnd " + std::to_wstring(jv(cfg, "hwnd", 0ll));
    else args += L" --monitor " + std::to_wstring(jv(cfg, "outputIdx", 0));   // gewaehlter Bildschirm
    bcWriteHdrControl();
    bcResetCodecDemand();               // Bedarfs-Zustand des VORIGEN Streams verwerfen
    bcWriteCodecControl(true, false);   // Warm-Default H.264 vor Capture-Start (bcViewerTick zieht bei Bedarf AV1 nach)
    { BC_LOCK; g_bcCapKey = bcSrcKey(cfg) + "#" + bcHardKey(cfg); g_bcNatKbit = jv(cfg, "kbit", 8000); }
    bcWriteBitrateControl(jv(cfg, "kbit", 8000));
    bcWriteSourceControl(cfg);
    // Nie einen lebenden Capture ueberschreiben (sonst zwei Helfer auf demselben UDP-Port).
    { std::lock_guard<std::mutex> lk(g_childMx); if (g_cap.proc) killChild(g_cap); }
    ChildProc cp;
    if (!spawnChild(cp, L"\"" + binDir() + L"\\k-toolz-capture.exe\" " + args, "nat: ")) { bcLogStream("nat: Start fehlgeschlagen"); return false; }
    HANDLE dup = dupHandle(cp.proc);
    { std::lock_guard<std::mutex> lk(g_childMx); g_cap = cp; }
    bcNativeExitWatch(dup, cp.serial, GetTickCount64(), gen);
    return true;
}
// mediamtx-Sessions: echte Zuschauer (state=read, keine 127.x-Vorschau) aus der API.
// Kurzes Zeitlimit: laeuft (seit 05.12.2026) nur noch in Workern, trotzdem nie 15 s haengen.
static json bcMtxReaders() {
    auto r = luart::httpGet("http://127.0.0.1:" + std::to_string(MTX_API_PORT) + "/v3/webrtcsessions/list", RELAY_API_HDR, 1500);
    json out = json::array();
    if (r.status != 200) return out;
    json j = json::parse(r.body, nullptr, false);
    if (!j.is_object() || !j.contains("items") || !j["items"].is_array()) return out;
    for (auto& s : j["items"]) {
        if (!s.is_object()) continue;
        auto sv = [&](const char* k) { auto it = s.find(k); return (it != s.end() && it->is_string()) ? it->get<std::string>() : std::string(); };
        if (sv("path") != MTX_PATH || sv("state") != "read") continue;
        std::string rc = sv("remoteCandidate");
        if (rc.find("127.0.0.1") != std::string::npos || rc.find("::1") != std::string::npos) continue;   // eigene Vorschau
        if (sv("userAgent").find("KToolzPreview") != std::string::npos) continue;                // markierte Vorschau-Session
        out.push_back(s);
    }
    return out;
}
// mediamtx-ICE-Kandidat ist SLASH-getrennt "<typ>/<proto>/<ip>/<port>" -> IP = vorletztes
// Segment (1:1 aus main.js bcExtractIp). Fallback: nackte IPv4 per Regex. Der fruehere
// ip:port-Parser lieferte die falsche Zuschauer-IP + machte die IP-Sperre unwirksam.
static std::string bcExtractIp(const std::string& cand) {
    if (cand.empty()) return "";
    std::vector<std::string> parts; size_t s = 0, c;
    while ((c = cand.find('/', s)) != std::string::npos) { parts.push_back(cand.substr(s, c - s)); s = c + 1; }
    parts.push_back(cand.substr(s));
    if (parts.size() >= 4 && !parts[parts.size() - 2].empty()) return parts[parts.size() - 2];
    std::smatch m;
    if (std::regex_search(cand, m, std::regex("(\\d{1,3}\\.\\d{1,3}\\.\\d{1,3}\\.\\d{1,3})"))) return m[1];
    return "";
}
// User-Agent auf "Browser · OS" kuerzen (1:1 aus main.js bcUaShort) - statt des
// rohen langen UA-Strings in der Zuschauerliste.
static std::string bcUaShort(const std::string& ua) {
    if (ua.empty()) return "";
    auto has = [&](const char* n) { return ua.find(n) != std::string::npos; };
    std::string br = has("Edg/") ? "Edge" : (has("OPR/") || has("Opera")) ? "Opera"
        : has("Firefox/") ? "Firefox" : has("Chrome/") ? "Chrome" : has("Safari/") ? "Safari" : "Browser";
    std::string os = has("Android") ? "Android" : (has("iPhone") || has("iPad") || has("iPod")) ? "iOS"
        : has("Windows") ? "Windows" : has("Mac OS X") ? "macOS" : has("Linux") ? "Linux" : "";
    return os.empty() ? br : br + " · " + os;
}
// Zuschauer-Takt (2 s, TIMER_VIEWER): die Relay-Abfragen liefen bis 05.12.2026 auf dem UI-Thread
// (httpGet mit 15 s Standard-Timeout) - haengte der Relay, fror die ganze Oberflaeche ein. Jetzt im
// Worker (nie doppelt), Zustand nur kurz unter g_bcMx.
static std::atomic<bool> g_viewerBusy{ false };
static void bcViewerWork(unsigned gen) {
    json readers = bcMtxReaders();
    int n = (int)readers.size();
    {
        std::lock_guard<std::mutex> lk(g_qosMx);
        const ULONGLONG t = GetTickCount64(); std::set<std::string> da;
        if (g_bcGen.load() == gen) for (auto& s : readers) {
            const std::string id = jv(s, "id", std::string()); if (id.empty() || !s.contains("rrHoechste") || !s["rrHoechste"].is_number() || !s.contains("rrVerloren") || !s["rrVerloren"].is_number()) continue;
            da.insert(id); long long pakete = 0;
            const double q = rrTakt(g_rrMap[id], s["rrHoechste"].get<uint32_t>(), s["rrVerloren"].get<long long>(), pakete);
            if (q <= 0) continue;
            QosEntry e{}; e.t = e.first = t; e.bad = true; e.lossRate = q; e.badStreak = e.schwerStreak = 2; e.pkts = pakete;
            if (!g_qosMap.count("rr#" + id)) bcLogStream("stau: " + id.substr(0, 6) + " verliert " + std::to_string((int)(q * 100)) + "% (Empfangsbericht an das Relay)");
            g_qosMap["rr#" + id] = e;
            if (g_hwnd) PostMessageW(g_hwnd, WM_TIMER, TIMER_ADAPT, 0);   // sofort senken, nicht erst beim naechsten Regeltakt
        }
        for (auto it = g_rrMap.begin(); it != g_rrMap.end();) it = da.count(it->first) ? std::next(it) : g_rrMap.erase(it);
    }
    // Bedarfsgesteuertes Encoding: Codec-Bedarf der aktuellen Zuschauer vom Relay holen und
    // dem Capture signalisieren. Modus h264 erzwingt reines H.264. Hysterese: einen Codec erst
    // nach ~10s ohne Bedarf abschalten (verhindert Encoder-Flattern bei NAT-Reconnects).
    // Zustand liegt GLOBAL und wird bei jedem Stream-Start zurueckgesetzt (bcResetCodecDemand) -
    // als function-static ueberlebte er das Stream-Ende und log damit gegen die Steuerdatei:
    // Shell glaubte "av1", Datei sagte "h264" -> Vorschau bekam AV1, Capture lieferte nur
    // H.264 -> dauerhaft schwarzes Bild.
    if (g_bcObs) obsTakt(gen);
    std::string mode = g_bcObs ? "h264" : jv(loadSettings(), "streamCodec", "auto");
    auto r = luart::httpGet("http://127.0.0.1:" + std::to_string(MTX_API_PORT) + "/v3/paths/get/live", RELAY_API_HDR, 1500);
    json j = json::parse(r.body, nullptr, false);
    bool needH264 = j.is_object() && j.contains("needH264") && j["needH264"].is_boolean() && j["needH264"].get<bool>();
    bool needAv1 = (mode != "h264") && j.is_object() && j.contains("needAV1") && j["needAV1"].is_boolean() && j["needAV1"].get<bool>();
    ULONGLONG now = GetTickCount64();
    int prev = 0; bool viewersChanged = false, codecChanged = false, wH = true, wA = false; std::string cur;
    {
        BC_LOCK;
        if (g_bcGen.load() != gen || !jv(g_bcState, "active", false)) return;
        if (n > g_bcPeakViewers) g_bcPeakViewers = n;
        long long nowMs = (long long)time(nullptr) * 1000;
        std::set<std::string> ids;
        for (auto& s : readers) if (s.contains("id") && s["id"].is_string()) {
            std::string id = s["id"].get<std::string>(); ids.insert(id); g_bcSessionIds.insert(id);
            if (!g_viewerSince.count(id)) g_viewerSince[id] = nowMs;   // erster Sichtzeitpunkt (list-viewers 'since')
        }
        for (auto it = g_viewerSince.begin(); it != g_viewerSince.end();) it = ids.count(it->first) ? std::next(it) : g_viewerSince.erase(it);
        prev = jv(g_bcState, "viewers", 0);
        if (n != prev) { g_bcState["viewers"] = n; viewersChanged = true; }
        // H.264 ist Warm-Default (immer mindestens einer). AV1 folgt dem Bedarf mit Hysterese.
        if (needH264 || mode == "h264") { g_wantH264 = true; g_h264GoneAt = 0; }
        else if (g_wantH264) { if (!g_h264GoneAt) g_h264GoneAt = now; if (now - g_h264GoneAt > 10000 && g_wantAv1) g_wantH264 = false; }
        if (needAv1) { g_wantAv1 = true; g_av1GoneAt = 0; }
        else if (g_wantAv1) { if (!g_av1GoneAt) g_av1GoneAt = now; if (now - g_av1GoneAt > 10000) g_wantAv1 = false; }
        if (!g_wantH264 && !g_wantAv1) g_wantH264 = true;   // nie leer
        wH = g_wantH264; wA = g_wantAv1;
        cur = wA ? (wH ? "h264+av1" : "av1") : "h264";
        if (cur != g_lastCodec) { g_lastCodec = cur; codecChanged = true; }
    }
    if (viewersChanged) {
        bcLogStream("viewer: " + std::to_string(prev) + " -> " + std::to_string(n));
        bcPushState();
        if (n > prev) sendToUi("viewer-joined", n);
    }
    if (codecChanged && !g_bcObs) {
        bcWriteCodecControl(wH, wA); bcLogStream("codec-bedarf -> " + cur);
        // Qualitaets-Anzeige mitziehen (zeigt den aktiven Codec neben der Bitrate).
        std::string q = bcQualityLabel(bcStreamCfg(bcStr("encoder")));
        if (bcSetIfGen(gen, { {"quality", q} })) bcPushState();
    }
}
static void bcViewerTick() {
    if (!bcActive() || g_viewerBusy.exchange(true)) return;
    unsigned gen = g_bcGen.load();
    fadenStart([gen]() { try { bcViewerWork(gen); } catch (...) {} g_viewerBusy = false; }).detach();
}
// Live-Umstellung (bcDoRestartFfmpeg-Kern): Bitrate + Quelle ueber die Steuerdateien,
// Vollneustart des Helfers nur bei fps/scaleH/Encoder-Aenderung.
static void bcApplyCfg(const json& cfg) {
    if (g_bcObs) return;   // Bild und Bitrate stellt OBS ein, abgesenkt wird in bcAdaptTick
    unsigned gen = g_bcGen.load();
    std::string srcNew = bcSrcKey(cfg), hardNew = bcHardKey(cfg), capKey; int natKbit;
    { BC_LOCK; capKey = g_bcCapKey; natKbit = g_bcNatKbit; }
    size_t p1 = capKey.find('#');
    std::string srcOld = p1 == std::string::npos ? "" : capKey.substr(0, p1);
    std::string hardOld = p1 == std::string::npos ? "" : capKey.substr(p1 + 1);
    bool capAlive; { std::lock_guard<std::mutex> lk(g_childMx); capAlive = g_cap.proc != nullptr; }
    if (capAlive && hardOld == hardNew) {
        if (srcNew != srcOld || bcBool("sourceGone", false)) {   // (Quelle weg: auch dieselbe Auswahl erneut anwenden) Fenster <-> Bildschirm und Bildschirm <-> Bildschirm live (Steuerdatei)
            bcWriteSourceControl(cfg);
            { BC_LOCK; g_bcCapKey = srcNew + "#" + hardNew; }
            bcLogStream("nat: Quelle live -> " + (jv(cfg, "mode", "") == "window" ? "Fenster " + std::to_string(jv(cfg, "hwnd", 0ll)) : "Monitor " + std::to_string(jv(cfg, "outputIdx", 0))) + " (kein Neustart)");
        }
        bcWriteBitrateControl(jv(cfg, "kbit", 8000));
        if (jv(cfg, "kbit", 8000) != natKbit) {
            { BC_LOCK; g_bcNatKbit = jv(cfg, "kbit", 8000); }
            bcBroadcastSwitch("bitrate", jv(cfg, "kbit", 8000));
            bcLogStream("nat: Bitrate live -> " + std::to_string(jv(cfg, "kbit", 8000)) + " kbit (kein Neustart)");
        }
        bcSetIfGen(gen, { {"quality", bcQualityLabel(cfg)} });
        bcPushCodecConfig();   // evtl. geaenderter Codec-Modus -> Relay (bcViewerTick zieht das Encoding nach)
        bcPushState();
        return;
    }
    // Vollneustart (fps/scaleH/Encoder geaendert): Zuschauer einfrieren, Helfer neu.
    g_bcSwitches++;
    sendToUi("switch-freeze", { {"kind", "full"} });   // EIGENE Vorschau friert das letzte Bild ein (wie externe Zuschauer per SSE)
    bcBroadcastSwitch("full", jv(cfg, "kbit", 8000));
    { std::lock_guard<std::mutex> lk(g_childMx); killChild(g_cap); }
    if (!bcStartNative(cfg, gen)) { bcStopFromWorker(zs("Die Bildaufnahme startet mit den neuen Einstellungen nicht. Stream beendet.", "Screen capture does not start with the new settings. Stream ended.")); return; }
    bcSetIfGen(gen, { {"quality", bcQualityLabel(cfg)} });
    bcPushState();
}
// Adaptive Bitrate (bcAdaptTick 1:1: Notabstieg >=12%, runter nach 8s schlecht,
// rauf nach 90s sauber, 20s-Ruhe, gescheiterte Rauf-Probe = 10 min Sperre).
static void bcAdaptTick() {
    if (!bcActive()) return;
    const bool obs = g_bcObs;   // OBS: das Relay laesst das fertige Bild kleiner neu kodieren (obsBitrate)
    auto obsUnveraendert = [&](const char* grund) { g_adaptLevel = 0; g_adaptLastChange = GetTickCount64(); g_adaptBadSince = g_adaptGoodSince = 0; bcLogStream(std::string("adapt: ") + grund); obsBasisFrei(); obsBitrate(0); bcSet("adaptKbit", 0); bcPushState(); };
    if (obs && obsUmrechnungKaputt()) { if (g_adaptLevel > 0) obsUnveraendert("Neu-Kodieren gescheitert -> OBS-Bild unveraendert"); return; }
    if (obs && obsBasisKbit(false) <= 0) return;   // noch keine Messwerte
    json s = loadSettings();
    if (!jv(s, "streamAdaptive", true)) return;
    ULONGLONG now = GetTickCount64();
    bool bad = false; double worstLoss = 0;
    { std::lock_guard<std::mutex> lk(g_qosMx); qosBewerten(g_qosMap, now, bad, worstLoss); }
    const int maxLevel = (int)(sizeof(BC_ADAPT_F) / sizeof(int)) - 1;
    int base = (std::max)(1000, obs ? obsBasisKbit(false) : jv(s, "streamUploadKbit", 8000));
    auto lvKbit = [&](int lv) { return lv <= 0 ? base : (std::max)(obs ? (std::min)(base, 3000) : 3000, (int)(base * BC_ADAPT_F[lv] / 100.0 / 100.0 + 0.5) * 100); };
    // In OBS selbst wurde die Bitrate gesenkt (oder neu verbunden): dann ist das unveraenderte Bild schon klein genug
    if (obs && g_adaptLevel > 0) { const int m = obsMittelKbit(); if (m && m <= lvKbit(g_adaptLevel)) { obsUnveraendert("OBS sendet selbst nicht mehr als das Ziel -> unveraendert"); return; } }
    if (worstLoss >= QOS_SCHWER && g_adaptLevel < maxLevel && now - g_adaptLastChange >= 6000) {   // NOTABSTIEG
        int target = (std::min)(maxLevel, g_adaptLevel + notStufen(worstLoss));
        if (lvKbit(target) < lvKbit(g_adaptLevel)) {
            // Anti-Pendel gilt AUCH hier: ein Notabstieg kurz nach einer Rauf-Probe heisst
            // "Probe gescheitert" - vorher umging der Notabstieg die 10-min-Sperre komplett
            // (return vor der Sperr-Logik), der Zyklus rauf->Notabstieg->rauf pendelte endlos.
            if (g_adaptUpAt && now - g_adaptUpAt < 60000) {
                g_adaptUpHold = now + 600000;
                bcLogStream("adapt: Rauf-Probe gescheitert (Notabstieg) -> naechster Versuch in 10 min");
            }
            g_adaptLevel = target; g_adaptLastChange = now; g_adaptBadSince = 0; g_adaptGoodSince = 0;
            { std::lock_guard<std::mutex> lk(g_qosMx); g_qosMap.clear(); for (auto& [k, r] : g_rrMap) { r.schwer = r.sehr = r.fast = 0; r.ges = r.weg = 0; } }
            bcLogStream("adapt: NOTABSTIEG bei " + std::to_string((int)(worstLoss * 100)) + "% Verlust -> Stufe " + std::to_string(target) + " -> " + std::to_string(lvKbit(target)) + " kbit");
            if (obs) { obsBasisKbit(true); obsBitrate(lvKbit(target)); } else bcApplyCfg(bcStreamCfg(bcStr("encoder")));
            bcSet("adaptKbit", target > 0 ? lvKbit(target) : 0);   // Anzeige auch beim Notabstieg nachziehen (vorher veraltet)
            bcPushState();
        }
        return;
    }
    // Ohne Zuschauer beweist ein ruhiger Verlauf nichts: Stufe halten (der Zuschauer von eben kommt oft gleich wieder),
    // nach 10 min ohne Zuschauer zurueck zur vollen Bitrate.
    static ULONGLONG s_leerSeit = 0; const bool leer = bcInt("viewers", 0) <= 0;
    if (!leer) s_leerSeit = 0; else if (!s_leerSeit) s_leerSeit = now;
    if (leer) g_adaptGoodSince = 0;
    const bool leerLang = leer && g_adaptLevel > 0 && now - (std::max)(s_leerSeit, g_adaptLastChange) > ADAPT_MERK_MS;
    if (worstLoss >= QOS_SCHWER) bad = true;   // an der untersten Stufe oder kurz nach einer Senkung: nie als "sauber" werten
    if (bad) { if (!g_adaptBadSince) g_adaptBadSince = now; g_adaptGoodSince = 0; }
    else { g_adaptBadSince = 0; if (!g_adaptGoodSince && !leer) g_adaptGoodSince = now; }
    int next = g_adaptLevel;
    if (leerLang) next = 0;
    else if (bad && g_adaptBadSince && now - g_adaptBadSince >= 8000 && g_adaptLevel < maxLevel) next = g_adaptLevel + 1;
    else if (!bad && g_adaptGoodSince && now - g_adaptGoodSince >= 90000 && g_adaptLevel > 0 && now >= g_adaptUpHold) next = g_adaptLevel - 1;
    if (next == g_adaptLevel || now - g_adaptLastChange < 20000) return;
    bool goingDown = next > g_adaptLevel;
    if (obs && goingDown && lvKbit(next) >= lvKbit(g_adaptLevel)) return;   // schon an der Untergrenze - nicht umsonst neu kodieren
    if (goingDown && g_adaptUpAt && now - g_adaptUpAt < 60000) {   // Rauf-Probe gescheitert
        g_adaptUpHold = now + 600000;
        bcLogStream("adapt: Rauf-Probe gescheitert -> naechster Versuch in 10 min");
    }
    // Nach einem Aufstieg die 90s-Uhr NEU starten: vorher blieb g_adaptGoodSince stehen,
    // dadurch stiegen Folgestufen im 20s-Takt (nur die Ruhezeit bremste) - 3 Stufen in
    // 60 s, schneller als die Strecke sich beweisen kann, der naechste Einbruch war
    // eingebaut. Jetzt muss JEDE Stufe 90 s sauber bestaetigt sein.
    if (!goingDown) { g_adaptUpAt = now; g_adaptGoodSince = now; }
    g_adaptLevel = next; g_adaptLastChange = now;
    bcLogStream("adapt: Stufe " + std::to_string(next) + " -> " + std::to_string(lvKbit(next)) + " kbit");
    if (obs) { obsBasisKbit(true); obsBitrate(next > 0 ? lvKbit(next) : 0); if (!next) obsBasisFrei(); } else bcApplyCfg(bcStreamCfg(bcStr("encoder")));
    bcSet("adaptKbit", next > 0 ? lvKbit(next) : 0);
    bcPushState();
}
// Encoder-Vendor fuer die Shell (immer nativer Helfer; ohne ffmpeg-Abfrage).
static std::string bcShellEncoder(const char* ohne = "h264_nvenc") {   // ohne = Antwort, wenn keine bekannte Grafikkarte da ist
    json s = loadSettings();
    std::string ov = jv(s, "streamEncoder", "auto");
    if (ov == "nvenc" || ov == "amf" || ov == "qsv") return "h264_" + ov;
    // Vendor via DXGI (wie der Helfer selbst: NVIDIA > AMD > Intel)
    ComPtr<IDXGIFactory1> fac; CreateDXGIFactory1(IID_PPV_ARGS(&fac));
    bool nv = false, amd = false, intel = false;
    if (fac) for (UINT i = 0;; ++i) { ComPtr<IDXGIAdapter1> a; if (fac->EnumAdapters1(i, &a) != S_OK) break; DXGI_ADAPTER_DESC1 d; a->GetDesc1(&d); if (d.VendorId == 0x10DE) nv = true; else if (d.VendorId == 0x1002) amd = true; else if (d.VendorId == 0x8086) intel = true; }
    return nv ? "h264_nvenc" : amd ? "h264_amf" : intel ? "h264_qsv" : ohne;
}
// Start/Stopp-Serialisierung (rekursiv: ein Fehlerpfad im Start darf den Stopp-Kern aufrufen).
static std::recursive_mutex g_bcLifeRMx;
static std::string g_bcLastRawV4, g_bcLastRawV6;   // zuletzt GESEHENE oeffentliche Adressen (IP-Waechter), unter g_bcMx
static json bcStopCore(bool appEnde);
static void bcRouterPhase(std::vector<std::string> hosts, unsigned gen);
static void bcTlsAus();
static json startBroadcast() {
    std::lock_guard<std::recursive_mutex> life(g_bcLifeRMx);   // doppelter Start: der zweite wartet und kehrt dann mit dem laufenden Zustand zurueck
    if (bcActive()) return bcSnapshot();
    bcTlsAus();   // jeder Stream beginnt ohne Zertifikat der vorigen Sitzung
    g_bcStopping = false; g_adaptLevel = 0; g_adaptLastChange = 0; g_adaptBadSince = 0; g_adaptGoodSince = 0; g_adaptUpAt = 0; g_adaptUpHold = 0;
    g_capFastFails = 0; g_mtxFastFails = 0;
    { std::lock_guard<std::mutex> lk(g_qosMx); g_qosMap.clear(); g_rrMap.clear(); }
    bcDeadClear();
    const bool obs = jv(loadSettings(), "streamSource", "") == "obs";
    g_bcObs = obs; obsZuruecksetzen();
    int merkKbit = 0;
    {
        json s = loadSettings(); const int basis = obs ? g_adaptMerk.basis : (std::max)(1000, jv(s, "streamUploadKbit", 8000));
        const ULONGLONG now = GetTickCount64(); const int st = jv(s, "streamAdaptive", true) ? merkStufe(g_adaptMerk, obs, basis, now) : 0;
        if (st > 0) {
            g_adaptLevel = st; g_adaptLastChange = now; g_adaptUpHold = g_adaptMerk.sperre > now ? g_adaptMerk.sperre : 0;
            merkKbit = (std::max)(obs ? (std::min)(basis, 3000) : 3000, (int)(basis * BC_ADAPT_F[st] / 100.0 / 100.0 + 0.5) * 100);
            if (obs) obsBasisSetzen(basis);
            bcLogStream("adapt: Neustart kurz nach einer Absenkung -> beginnt mit Stufe " + std::to_string(st) + " -> " + std::to_string(merkKbit) + " kbit");
        }
    }
    std::string enc = obs ? "obs" : bcShellEncoder();
    std::string lanLink = "http://" + bcLanIp() + ":" + std::to_string(BROADCAST_PORT) + "/";
    unsigned gen;
    {
        BC_LOCK;
        gen = ++g_bcGen;
        g_bcSince = GetTickCount64(); g_bcPeakViewers = 0; g_bcSwitches = 0; g_bcSessionIds.clear(); g_viewerSince.clear(); g_grantedIps.clear();
        g_bcLastRawV4.clear(); g_bcLastRawV6.clear();
        g_bcState = { {"active", true}, {"port", BROADCAST_PORT}, {"link", lanLink}, {"linkV4", ""}, {"linkV6", ""},
                      {"lanLink", lanLink}, {"viewers", 0}, {"quality", ""}, {"internet", false}, {"opening", true},
                      {"reachV4", false}, {"reachV6", false}, {"cgn", false}, {"noInbound", false},
                      {"encoder", enc}, {"obs", obs}, {"since", (long long)time(nullptr) * 1000} };
    }
    g_bcForwardNotified = false;
    micTestStopp(); micZuruecksetzen();   // "an" ist gemerkt, stumm beginnt jeder Stream neu
    micSchreibe(); micMelden();
    bcPushState();
    auto fehlstart = [&](const std::string& meldung, const std::string& log) {
        bcLogStream(log);
        sendToUi("stream-error", meldung);
        { std::lock_guard<std::mutex> lk(g_childMx); killChild(g_cap); killChild(g_mtx); }
        { BC_LOCK; g_bcCopyPending.clear(); ++g_bcGen; g_bcState = { {"active", false} }; g_bcObs = false; }   // Start fehlgeschlagen - nichts zu kopieren
        micZuruecksetzen(); micMelden();
        bcPushState();
        return bcSnapshot();
    };
    // PHASE 1 - LOKAL, SOFORT (gecachte oeffentliche Hosts der letzten Session als ICE-Hosts)
    json s = loadSettings();
    std::vector<std::string> hosts;
    for (auto& h : jv(s, "streamLastHosts", json::array())) if (h.is_string()) hosts.push_back(h.get<std::string>());
    std::wstring cfgPath = bcWriteMtxConfig(hosts);
    if (!bcStartMtx(cfgPath, gen))
        return fehlstart(zs("Stream-Start fehlgeschlagen: Relay startet nicht. Läuft die App doppelt oder streamt noch eine ältere Version?", "The stream could not start: the relay does not start. Is the app running twice, or is an older version still streaming?"),
                         "start: FEHLGESCHLAGEN (Relay startet nicht - Port belegt? Aeltere Version aktiv?)");
    if (!g_streamSrvUp) g_streamSrvUp = g_streamSrv.start(BROADCAST_PORT, handleStreamHttp);
    if (!g_streamSrvUp)
        return fehlstart(zs("Stream-Start fehlgeschlagen: Port 8787 wird von einem anderen Programm belegt.", "The stream could not start: another program is using port 8787."), "start: FEHLGESCHLAGEN (Port 8787 belegt)");
    if (merkKbit) { bcSet("adaptKbit", merkKbit); if (obs) obsBitrate(merkKbit); }
    json cfg = bcStreamCfg(enc);
    const bool mitMic = !obs && jv(s, "streamMic", false);
    g_micStartHinweis = mitMic;   // Hinweis erst, wenn der Helfer meldet, ob das Mikrofon wirklich offen ist
    if (!obs && !bcStartNative(cfg, gen)) {   // vorher blieb der Stream "aktiv" ohne Bild
        if (g_streamSrvUp) { g_streamSrv.stop(); g_streamSrvUp = false; }
        return fehlstart(zs("Stream-Start fehlgeschlagen: Die Bildaufnahme (k-toolz-capture) startet nicht.", "The stream could not start: screen capture (k-toolz-capture) does not start."), "start: FEHLGESCHLAGEN (Capture-Helfer startet nicht)");
    }
    if (!mitMic && !obs) hinweis(HW_LIVE, L"Stream läuft", L"Stream is live", L"Mikrofon aus", L"Microphone off");
    bcSetIfGen(gen, { {"quality", bcQualityLabel(cfg)} });
    bcPushState();   // Medien laufen, Vorschau kann verbinden (opening bleibt true bis Router-Phase durch)
    uiTimer(TIMER_VIEWER, 2000);
    uiTimer(TIMER_ADAPT, 2000);
    uiTimer(TIMER_IPWATCH, 300000);   // 5min: IP-Wechsel, Lease- und Pinhole-Erneuerung
    if (jv(s, "streamTurnEnabled", false) && !jv(s, "streamTurnUrl", "").empty() && bcTurnUrl(s).empty())
        sendToUi("stream-error", zs("TURN-Adresse ungültig (nur DNS-Name oder IPv4, kein IPv6) – Stream läuft ohne TURN.", "Invalid TURN address (DNS name or IPv4 only, no IPv6) – the stream runs without TURN."));
    bcLogStream(std::string("start: ") + (obs ? "" : "nativ ") + enc + " " + bcQualityLabel(cfg) + " " + lanLink);
    // PHASE 2 - ROUTER, PARALLEL (1:1 aus main.js): oeffentliche IPs + Portfreigaben +
    // IPv6-Pinholes; erst danach steht der oeffentliche Link fest -> opening=false.
    fadenStart([hosts, gen]() { try { bcRouterPhase(hosts, gen); } catch (...) { bcLogStream("router-phase: Ausnahme abgefangen"); } }).detach();
    return bcSnapshot();
}
// ---- Verschluesselung der Verbindung (HTTPS auf Port 8787, Schalter "streamHttps") ------------
// Pro Adressfamilie ein Let's-Encrypt-IP-Zertifikat (ip_cert.h, Pruefung http-01 ueber Port 80).
// Rueckfall ohne Zertifikat: diese Familie bleibt UNVERSCHLUESSELT, die Anzeige nennt den Grund
// (Entscheidung des Nutzers vom 15.12.2026 - kein selbstsigniertes Zertifikat).
// Regeln aus der Referenzumsetzung, auf den Stream angepasst:
//  - Wiederverwendung je IP, solange das Zertifikat noch >= 24 h gilt (Let's Encrypt erlaubt nur
//    5 identische Zertifikate pro Woche; ein Stream hat keine feste Dauer wie eine Freigabe).
//  - Nach einem Fehlschlag fuer diese IP 60 Min. kein neuer Versuch (LE sperrt nach 5 fehlgeschlagenen
//    Pruefungen pro Stunde) - der Stream laeuft solange unverschluesselt.
//  - Neue Adresse (IP-Waechter) = neues Zertifikat; ersetzte Zertifikate geben ihren Schluessel erst
//    beim Stopp frei (laufende Verbindungen nutzen ihn noch).
// g_tlsMx wird nie zusammen mit g_bcMx gehalten.
struct TlsSlot { lucert::Info info; std::shared_ptr<lutls::TlsCred> cred; };
static std::mutex g_tlsMx;
static TlsSlot g_tls4, g_tls6;
static std::vector<lucert::Info> g_tlsAlt;
static std::mutex g_acmeMx;   // ein Let's-Encrypt-Lauf zur Zeit (Port 80 gibt es nur einmal)
// Freigaben fuer Port 80 waehrend der Pruefung: gemerkt, damit das App-Ende sie abbauen kann
static std::mutex g_p80Mx; static std::string g_p80Pin; static bool g_p80V4 = false;
static void bcP80Abholen(std::string& pin, bool& v4) {
    std::lock_guard<std::mutex> lk(g_p80Mx);
    pin.swap(g_p80Pin); v4 = g_p80V4; g_p80V4 = false;
}
// Mehrere Laeufe (Start, Adresswechsel, Schalter) koennen sich ueberholen: nur der juengste wendet an.
static std::atomic<unsigned> g_tlsLauf{ 0 };
static std::mutex g_tlsAnwMx;   // Umstellen + Anzeige eines Laufs am Stueck (aussen; innen g_tlsMx bzw. g_bcMx)
static std::atomic<ULONGLONG> g_tlsErneuertAt{ 0 };

// code: "sperre" (60-Min.-Pause nach Fehlschlag, grund = Restminuten) | "le" (Let's Encrypt gescheitert, grund = Detail)
static lucert::Info bcTlsZertifikat(const std::string& ip, bool v6, std::string& code, std::string& grund) {
    const int64_t minRest = 24 * 3600;
    lucert::Info ci;
    // Cache und Sperre; true = Ergebnis steht fest (Zertifikat oder Pause)
    auto fertig = [&]() -> bool {
    try { ci = lucert::findCached(ip, "letsencrypt", minRest); } catch (...) { ci = lucert::Info(); }
    if (ci.ctx) { bcLogStream(std::string("tls: Zertifikat ") + (v6 ? "IPv6" : "IPv4") + " wiederverwendet (noch " + std::to_string((ci.notAfter - lucert::unixNow()) / 3600) + " Std. gueltig)"); return true; }
    int64_t lastFail = 0;
    { json st = loadSettings(); auto it = st.find("streamLeFail"); if (it != st.end() && it->is_object()) lastFail = jv(*it, ip, (int64_t)0); }
    if (lastFail && lucert::unixNow() - lastFail < 3600) {
        code = "sperre"; grund = std::to_string(60 - (lucert::unixNow() - lastFail) / 60);
        return true;
    }
    return false;
    };
    if (fertig()) return ci;
    std::lock_guard<std::mutex> lk(g_acmeMx);
    if (fertig()) return ci;   // ein paralleler Lauf hat das Zertifikat inzwischen geholt (oder ist gescheitert)
    lucert::ChallengeServer chs;
    lucert::Acme acme;
    acme.progress = [](const std::string& m) { bcLogStream("tls: " + m); };
    acme.prepareHttp01 = [&](const std::string& tok, const std::string& ka, std::string* err) {
        if (!chs.start(tok, ka, err)) return false;
        if (v6) {
            std::string pin = luupnp::addPinhole(ip, 80, "TCP", 3600);
            if (pin.empty()) bcLogStream("tls: Port 80 (IPv6) per UPnP nicht freigegeben");
            std::lock_guard<std::mutex> pl(g_p80Mx); g_p80Pin = pin;
        } else {
            bool ok = luupnp::mapPort(80, "TCP", "K-Toolz Zertifikatspruefung", 600);
            if (!ok) bcLogStream("tls: Port 80 (IPv4) per UPnP nicht freigegeben");
            std::lock_guard<std::mutex> pl(g_p80Mx); g_p80V4 = ok;
        }
        return true;
    };
    acme.cleanupHttp01 = [&]() {
        chs.stop();
        std::string pin; bool v4Map; bcP80Abholen(pin, v4Map);
        if (!pin.empty()) luupnp::deletePinhole(pin);
        if (v4Map) luupnp::unmapPort(80, "TCP");
    };
    std::string e;
    try { ci = acme.issue(ip, &e); }
    catch (const std::exception& ex) { acme.cleanupHttp01(); ci = lucert::Info(); e = std::string(zs("unerwartete Antwort (", "unexpected response (")) + ex.what() + ")"; }
    const int treffer = chs.hits();
    settingsAendern([&](json& st) {
        json lf = (st.contains("streamLeFail") && st["streamLeFail"].is_object()) ? st["streamLeFail"] : json::object();
        for (auto it = lf.begin(); it != lf.end();) { if (!it->is_number() || lucert::unixNow() - it->get<int64_t>() > 86400) it = lf.erase(it); else ++it; }
        if (ci.ctx) lf.erase(ip); else lf[ip] = lucert::unixNow();
        st["streamLeFail"] = lf;
    });
    if (!ci.ctx) {
        code = "le"; grund = e.empty() ? std::string(zs("unbekannter Fehler", "unknown error")) : e;
        bcLogStream(std::string("tls: ") + (v6 ? "IPv6" : "IPv4") + " ohne Zertifikat: " + grund + " (Pruefanfragen am PC angekommen: " + std::to_string(treffer) + ")");
    } else bcLogStream(std::string("tls: Let's-Encrypt-Zertifikat ") + (v6 ? "IPv6" : "IPv4") + " ausgestellt");
    return ci;
}
// Alle Zertifikate freigeben (Stopp): Server zuerst auf Klartext, dann Schluessel aus dem Windows-Speicher.
static void bcTlsAus() {
    std::vector<lucert::Info> weg;
    {
        std::lock_guard<std::mutex> lk(g_tlsMx);
        g_streamSrv.setTls(nullptr, nullptr);
        if (g_tls4.info.ctx) weg.push_back(g_tls4.info);
        if (g_tls6.info.ctx) weg.push_back(g_tls6.info);
        for (auto& i : g_tlsAlt) weg.push_back(i);
        g_tls4 = TlsSlot(); g_tls6 = TlsSlot(); g_tlsAlt.clear();
    }
    for (auto& i : weg) lucert::release(i);
}
// http:// <-> https:// fuer die Links einer Familie umschreiben (nur exakt diese Adresse + Port).
static std::string bcLinkSchema(const std::string& link, const std::string& hostTeil, bool https) {
    const std::string h = "http://" + hostTeil + ":", hs = "https://" + hostTeil + ":";
    if (https && link.rfind(h, 0) == 0) return "https://" + link.substr(7);
    if (!https && link.rfind(hs, 0) == 0) return "http://" + link.substr(8);
    return link;
}
// ---- Zertifikate frueherer Adressen widerrufen (Nutzungsvertrag von Let's Encrypt, 3.2) ----
// Gehoert die Adresse eines Zertifikats noch zu diesem PC? 0 = ja oder nicht feststellbar, 1 = nein,
// 2 = wahrscheinlich nein (der Router nennt seine Adresse nicht; ein VPN saehe genauso aus).
static int bcZertAdresseWeg(const std::string& ip, const std::string& routerIp, const std::string& stunIp, const std::vector<std::string>& v6Da) {
    if (ip.find(':') != std::string::npos) {
        if (v6Da.empty()) return 0;   // gerade kein IPv6 - sagt nichts aus
        return std::find(v6Da.begin(), v6Da.end(), ip) == v6Da.end() ? 1 : 0;
    }
    if (ip == routerIp || ip == stunIp) return 0;
    const bool routerOeffentlich = !routerIp.empty() && routerIp.rfind("0.", 0) != 0 && !bcIsCgnRange(routerIp) && !lusrv::istLokaleAdresse(routerIp);
    if (routerOeffentlich) return 1;
    return stunIp.empty() ? 0 : 2;
}
// Unsichere Faelle erst nach einer Stunde. dir leer = Let's Encrypt. Gibt die Zahl der Widerrufe zurueck.
static int bcZertAufraeumen(const std::string& dir, const std::function<std::string()>& router, const std::string& stunIp, const std::vector<std::string>& v6Da, int64_t jetzt) {
    static std::map<std::string, int64_t> unklarSeit;   // nur unter g_acmeMx
    std::lock_guard<std::mutex> lk(g_acmeMx);
    int n = 0; bool gefragt = false; std::string routerIp;
    for (auto& a : lucert::leAkten()) {
        { std::lock_guard<std::mutex> tl(g_tlsMx); if (g_tls4.info.ip == a.ip || g_tls6.info.ip == a.ip) continue; }   // in Benutzung
        const bool v6 = a.ip.find(':') != std::string::npos;
        if (!v6 && !gefragt) { gefragt = true; routerIp = router(); }
        const int weg = bcZertAdresseWeg(a.ip, routerIp, stunIp, v6Da);
        if (weg == 0) { unklarSeit.erase(a.ip); continue; }
        if (weg == 2) { auto it = unklarSeit.emplace(a.ip, jetzt).first; if (jetzt - it->second < 3600) continue; }
        std::string e; bool endgueltig = false, ok = false;
        try { if (dir.empty()) { lucert::Acme acme; ok = acme.revoke(a.der, &e, &endgueltig); } else { lucert::Acme acme(dir); ok = acme.revoke(a.der, &e, &endgueltig); } }
        catch (const std::exception& ex) { e = std::string(zs("unerwartete Antwort (", "unexpected response (")) + ex.what() + ")"; }
        const char* art = v6 ? "IPv6" : "IPv4";
        if (ok) { ++n; bcLogStream(std::string("tls: Zertifikat einer frueheren ") + art + "-Adresse widerrufen"); }
        else bcLogStream(std::string("tls: Widerruf (") + art + ") " + (endgueltig ? "abgelehnt, Zertifikat und Schluessel geloescht: " : "gescheitert, naechster Versuch spaeter: ") + e);
        if (ok || endgueltig) { DeleteFileW(a.datei.c_str()); unklarSeit.erase(a.ip); }
        else break;   // kein Netz o. ae. - die uebrigen beim naechsten Mal
    }
    return n;
}
static void bcZertAufraeumenStart(const std::string& stunIp) {
    fadenStart([stunIp]() {
        if (lucert::leAkten().empty()) return;   // Verschluesselung nie benutzt: nichts tun, niemanden fragen
        std::vector<std::string> v6 = luupnp::publicIPv6().empty() ? std::vector<std::string>() : luupnp::globalIPv6Zugewiesen();
        bcZertAufraeumen("", []() { return luupnp::getExternalIp(); }, stunIp, v6, lucert::unixNow());
    }).detach();
}
// Nach Router-Phase, IP-Wechsel oder Umschalten: je erreichbarer Familie Zertifikat besorgen, Server
// umstellen, Links umschreiben, Raum aktualisieren. Laeuft im Hintergrund (Let's Encrypt braucht Sekunden).
static void bcTlsAnwenden(unsigned gen, const std::string& ip4, bool r4, const std::string& ip6, bool r6) {
    const unsigned lauf = ++g_tlsLauf;
    auto lebt = [&]() { return g_bcGen.load() == gen && bcActive() && g_tlsLauf.load() == lauf; };
    const bool an = jv(loadSettings(), "streamHttps", false);
    lucert::Info i4, i6; std::string g4, g6, k4, k6;
    if (an) {
        bcSetIfGen(gen, { {"tls", { {"an", true}, {"laeuft", true} }} }); bcPushState();
        if (!ip4.empty() && r4) i4 = bcTlsZertifikat(ip4, false, k4, g4); else k4 = ip4.empty() ? "keine" : "unerreichbar";
        if (!ip6.empty() && r6 && lebt()) i6 = bcTlsZertifikat(ip6, true, k6, g6); else k6 = ip6.empty() ? "keine" : "unerreichbar";
    }
    if (!lebt()) { if (i4.ctx) lucert::release(i4); if (i6.ctx) lucert::release(i6); return; }
    auto mk = [](lucert::Info& i, std::string& k, std::string& g) -> std::shared_ptr<lutls::TlsCred> {
        if (!i.ctx) return nullptr;
        auto c = std::make_shared<lutls::TlsCred>(); std::string e;
        if (!c->init(i.ctx, &e)) { k = "tls"; g = e; lucert::release(i); return nullptr; }
        return c;
    };
    auto c4 = mk(i4, k4, g4), c6 = mk(i6, k6, g6);
    std::lock_guard<std::mutex> anw(g_tlsAnwMx);
    {
        std::lock_guard<std::mutex> lk(g_tlsMx);
        if (!lebt()) {   // inzwischen gestoppt oder ueberholt (bcTlsAus erhoeht vorher die Sitzungsnummer)
            c4.reset(); c6.reset();
            if (i4.ctx) lucert::release(i4); if (i6.ctx) lucert::release(i6);
            return;
        }
        auto setze = [&](TlsSlot& slot, lucert::Info& i, std::shared_ptr<lutls::TlsCred>& c, const std::string& ip, bool r) {
            // Erneuerung gescheitert, das bisherige Zertifikat dieser Adresse gilt aber noch -> behalten
            if (an && r && !c && slot.cred && slot.info.ip == ip && slot.info.notAfter > lucert::unixNow() + 600) { c = slot.cred; i = slot.info; return; }
            if (slot.info.ctx) g_tlsAlt.push_back(slot.info);
            slot = { c ? i : lucert::Info(), c };
        };
        setze(g_tls4, i4, c4, ip4, r4); setze(g_tls6, i6, c6, ip6, r6);
        g_streamSrv.setTls(c4, c6);
    }
    json st = bcSnapshot(), patch = json::object();
    for (const char* k : { "link", "linkV4", "linkV6" }) {
        std::string v = jv(st, k, std::string());
        if (v.empty()) continue;
        std::string n = v;
        if (!ip4.empty()) n = bcLinkSchema(n, ip4, (bool)c4);
        if (!ip6.empty()) n = bcLinkSchema(n, "[" + ip6 + "]", (bool)c6);
        if (n != v) patch[k] = n;
    }
    patch["tls"] = { {"an", an}, {"laeuft", false}, {"v4", (bool)c4}, {"v6", (bool)c6},
                     {"code4", c4 ? "" : k4}, {"code6", c6 ? "" : k6}, {"grund4", c4 ? "" : g4}, {"grund6", c6 ? "" : g6},
                     {"bis4", c4 ? i4.notAfter : 0}, {"bis6", c6 ? i6.notAfter : 0} };
    if (!bcSetIfGen(gen, patch)) return;
    if (bcHasWatchCode()) bcRoomSyncSelf();   // Raum bekommt die https-Adressen (bzw. wieder http)
    bcPushState();
    if (an) bcLogStream(std::string("tls: IPv4 ") + (c4 ? "verschluesselt" : "unverschluesselt") + ", IPv6 " + (c6 ? "verschluesselt" : "unverschluesselt"));
    bcZertAufraeumenStart(ip4);   // Adresse gewechselt? Dann das alte Zertifikat sofort widerrufen
}

static void bcRouterPhase(std::vector<std::string> hosts, unsigned gen) {
    ULONGLONG t0 = GetTickCount64();
    json s = loadSettings();
    bool forceV6 = jv(s, "streamForceIPv6", false);
    auto lebt = [&]() { return g_bcGen.load() == gen && bcActive(); };
    // BESCHLEUNIGT (vorher 4-7s, alles sequenziell): der IPv6-Zweig (eigene Adresse +
    // 2 Firewall-Pinholes, eigene IGDv2-Discovery) ist vom IPv4-Zweig (externe IP +
    // Hairpin-Check + 2 Portfreigaben) komplett unabhaengig -> parallel. Die beiden
    // Portfreigaben untereinander ebenfalls (verbreitete Router brauchen je ~1-2s, weil sie
    // jede Freigabe persistieren). Inhaltlich identisches Verhalten/Ergebnis.
    std::string pubIp, pubIp6;
    bool tcpOk = false, udpOk = false, v6Ok = false, v4Occupied = false;
    std::string v4Group;   // laeuft auf der ANDEREN eigenen Instanz im Netz eine Gruppe? -> Auto-Join (s.u.)
    ULONGLONG tPin = 0, tV4 = 0, tReg = 0, tProbe = 0;   // Dauer je Schritt (ms) fuer die zeiten:-Logzeile
    std::thread tv6([&]() {
        ULONGLONG a = GetTickCount64();
        pubIp6 = luupnp::publicIPv6();
        if (!pubIp6.empty()) {
            std::vector<std::string> ids;
            v6Ok = bcAddPinholes(pubIp6, ids);   // Signalisierung + Medien, fuer alle globalen IPv6-Adressen
            bcAdoptPinholes(gen, ids, v6Ok);     // Startzeit fuer die 12h-Erneuerung; nach Stopp sofort wieder weg
        }
        tPin = GetTickCount64() - a;
    });
    ULONGLONG a4 = GetTickCount64();
    std::string routerIp = luupnp::getExternalIp();   // WAN-Adresse des Routers (waermt zugleich den resolveControl-Cache fuer mapPort)
    pubIp = bcStunIPv4();                              // Adresse, wie das INTERNET sie sieht - nur die ist von aussen adressierbar
    if (pubIp.empty()) pubIp = routerIp;               // keine STUN-Antwort (UDP zu?) -> wie bisher die Router-Angabe
    // Carrier-NAT: Router-WAN-Adresse aus 100.64.0.0/10 oder ungleich der STUN-Sicht. Dann endet
    // eingehendes IPv4 beim Provider - die Portfreigabe im Router aendert daran nichts.
    bool cgn = !pubIp.empty() && (bcIsCgnRange(routerIp) || (!routerIp.empty() && routerIp != pubIp));
    if (cgn) { bcDeadAdd(pubIp); if (!routerIp.empty()) bcDeadAdd(routerIp); }
    // Hinter Carrier-NAT ist eingehendes IPv4 tot: Hairpin-Check (1,5 s Timeout), Portfreigaben
    // und IPv4-Link entfallen dann komplett - gemessen 31.10.2026 kostete das rund 5 s bis zum Link.
    if (!forceV6 && !cgn && !pubIp.empty()) {
        // Zweiter PC im selben Netz: antwortet unter der oeffentlichen IPv4 schon eine
        // ANDERE Lumora-Instanz, deren Mapping NICHT stehlen (Hairpin-Check, 1.5s wie Electron).
        // Antwortet die EIGENE Instanz (verwaiste Freigabe auf diesen PC, z.B. nach Absturz), ist
        // das KEINE andere Instanz - vorher fehlte der Vergleich mit instanzId() und es gab dann
        // keinen IPv4-Link.
        extern std::string instanzId();
        auto r = luart::httpGet("http://" + pubIp + ":" + std::to_string(BROADCAST_PORT) + "/instanz", L"", 1500);
        if (r.status == 301) r = luart::httpGet("https://" + pubIp + ":" + std::to_string(BROADCAST_PORT) + "/instanz", L"", 1500);   // dort ist die Verschluesselung an
        json j = json::parse(r.body, nullptr, false);
        if (r.status == 200 && j.is_object() && ((j.contains("ktoolz") && j["ktoolz"] == true) || (j.contains("lumora") && j["lumora"] == true))
            && j.contains("id") && j["id"].is_string() && j["id"].get<std::string>() != instanzId()) {
            v4Occupied = true;   // fremde (Electron-/Zweit-)Instanz mit Identitaet
            if (j.contains("group") && j["group"].is_string()) v4Group = j["group"].get<std::string>();
        }
    }
    if (!v4Occupied && !forceV6 && !cgn && lebt()) bcMapV4(gen, tcpOk, udpOk);
    tV4 = GetTickCount64() - a4;
    tv6.join();
    if (!lebt()) {   // waehrend der Router-Phase gestoppt (Freigaben/Pinholes hat bcMapV4/bcAdoptPinholes schon wieder abgebaut)
        BC_LOCK; if (g_bcGen.load() == gen) g_bcCopyPending.clear();   // Sicherheitsnetz: nach dem Stopp nichts mehr kopieren
        return;
    }
    { BC_LOCK; if (g_bcGen.load() == gen) { g_bcLastRawV4 = pubIp; g_bcLastRawV6 = pubIp6; } }
    bcLogStream("router-phase: " + std::to_string(GetTickCount64() - t0) + " ms (v4-freigabe=" + (cgn ? "uebersprungen, Carrier-NAT" : ((tcpOk && udpOk) ? "ok" : "nein")) + " v6-pinhole=" + (v6Ok ? "ok" : "nein") + (v4Occupied ? ", IPv4 belegt von anderer Instanz" : "") + ")");
    bool v4Mapped = tcpOk && udpOk && !pubIp.empty();
    std::string l4 = v4Mapped ? ("http://" + pubIp + ":" + std::to_string(BROADCAST_PORT) + "/") : "";
    std::string l6 = (v6Ok && !pubIp6.empty()) ? ("http://[" + pubIp6 + "]:" + std::to_string(BROADCAST_PORT) + "/") : "";
    // Erreichbarkeit VON AUSSEN messen statt annehmen: Raum mit beiden Kandidaten registrieren,
    // dann klopft der Vermittlungsserver an (bcProbeOutside). Was er nicht erreicht, bekommt kein
    // Zuschauer als Link oder ICE-Kandidat. Bis 4.0.0 galt "Freigabe im Router angenommen =
    // erreichbar" - hinter Carrier-NAT falsch, und ein Zuschauer ohne IPv6 bekam nie ein Bild.
    if (!bcSetIfGen(gen, { {"linkV4", l4}, {"linkV6", l6} })) return;
    int p4 = cgn ? 0 : -1, p6 = -1;   // Carrier-NAT: IPv4 ist gemessen tot (31.10.2026), keine Messung noetig
    if (!l4.empty() || !l6.empty()) {
        ULONGLONG a = GetTickCount64(); bcRegisterWatchLink(); tReg = GetTickCount64() - a;
        // Link SOFORT zeigen - er steht mit der Registrierung fest. Die Messung danach aendert nur
        // den Hinweis daneben (solange: "Erreichbarkeit wird geprueft").
        if (bcHasWatchCode() && bcSetIfGen(gen, { {"opening", false}, {"probing", true} })) bcPushState();
        a = GetTickCount64(); bcProbeOutside(p4, p6); tProbe = GetTickCount64() - a;
        if (cgn) p4 = 0;   // bcProbeOutside setzt beide Werte zurueck - hinter Carrier-NAT bleibt IPv4 gemessen tot
    }
    if (!lebt()) return;
    bool v4Reachable = !l4.empty() && p4 != 0;   // Messung unbekannt (Vermittlung nicht erreichbar) -> wie bisher annehmen
    bool v6Reachable = !l6.empty() && p6 != 0;
    if (!v4Reachable) l4 = "";
    if (!v6Reachable) l6 = "";
    auto pw = [](int p) { return p < 0 ? "unbekannt" : (p ? "ja" : "nein"); };
    bcLogStream(std::string("erreichbarkeit: v4=") + pw(p4) + (cgn ? " (Carrier-NAT)" : "") + " v6=" + pw(p6) + " (Router " + (routerIp.empty() ? "-" : routerIp) + ", Internet " + (pubIp.empty() ? "-" : pubIp) + (cgn ? ", Carrier-NAT" : "") + ")");
    if ((p4 == 0 || p6 == 0) && bcHasWatchCode() && bcSetIfGen(gen, { {"linkV4", l4}, {"linkV6", l6} })) bcRoomSyncSelf();   // toten Weg sofort aus dem Raum nehmen
    // ICE-Hosts fuer den Relay: nur Adressen, die nicht als unerreichbar gemessen wurden
    std::vector<std::string> fresh;
    if (!forceV6 && !pubIp.empty() && p4 != 0) fresh.push_back(pubIp);
    if (!pubIp6.empty() && p6 != 0) fresh.push_back(pubIp6);
    if (fresh != hosts && lebt()) {
        bcWriteMtxConfig(fresh);       // mediamtx: Hot-Reload der YAML
        bcPushIceConfig(fresh);        // nativer Relay: Push (bei mediamtx wirkungslos, API kennt den Pfad nicht)
        settingsAendern([&](json& s2) { json arr = json::array(); for (auto& h : fresh) arr.push_back(h); s2["streamLastHosts"] = arr; });   // ohne g_bcMx
    }
    bool needsForward = !pubIp.empty() && !v4Reachable && !v6Reachable && !cgn;   // Anleitung nur, wenn sie helfen kann - hinter Carrier-NAT hilft sie nicht
    json hintJ = nullptr;
    if (needsForward) {   // herstellerspezifische Portfreigabe-Anleitung (in der UI-Sprache) + Toast
        lurouter::RouterHint hint = lurouter::routerUpnpHint(luupnp::routerName(), uiLang() == L"de", BROADCAST_PORT, MTX_ICE_UDP);
        hintJ = { {"router", hint.router}, {"steps", hint.steps} };
    }
    json patch = { {"linkV4", l4}, {"linkV6", l6}, {"reachV4", v4Reachable}, {"reachV6", v6Reachable}, {"cgn", cgn},
                   {"internet", v4Reachable || v6Reachable}, {"ipv6Only", !v4Reachable && v6Reachable},
                   {"needsForward", needsForward}, {"noInbound", cgn && !v6Reachable},   // von aussen gar nicht erreichbar: nur ein Relay (TURN) hilft
                   {"forwardHint", hintJ}, {"opening", false}, {"probing", false} };
    if (v4Reachable) patch["link"] = l4;                       // Link-Prioritaet wie das Original
    else if (v6Reachable) patch["link"] = l6;
    else if (!pubIp.empty()) patch["link"] = "http://" + pubIp + ":" + std::to_string(BROADCAST_PORT) + "/";
    if (!bcSetIfGen(gen, patch)) return;
    if (needsForward) notifyForwardIssue();
    if (!(v4Reachable || v6Reachable)) { if (bcHasWatchCode()) bcUnregisterWatchLink(); }   // nichts Erreichbares -> keine Teilen-URL
    else { std::string su = bcShareUrl(); if (!su.empty()) bcSetIfGen(gen, { {"link", su} }); }   // schoene stream.php-Teilen-URL statt IP
    bcPushState();
    bcLogStream("zeiten: v4-zweig " + std::to_string(tV4) + " ms, pinholes " + std::to_string(tPin) + " ms, registrierung " + std::to_string(tReg) + " ms, messung " + std::to_string(tProbe) + " ms, fertig nach " + std::to_string(GetTickCount64() - t0) + " ms");
    if (lebt()) bcMaybeCopyLink();   // Auto-Copy JETZT (Link final - stream.php-URL oder IP-Fallback)
    // Verschluesselung erst NACH der Erreichbarkeitsmessung: nur fuer Wege, die von aussen ankommen
    // (sonst scheitert die Pruefung von Let's Encrypt sicher und zaehlt gegen deren Stundengrenze).
    if (lebt() && jv(loadSettings(), "streamHttps", false)) bcTlsAnwenden(gen, forceV6 ? std::string() : pubIp, v4Reachable, pubIp6, v6Reachable);
    // Zweiter eigener PC im selben Netz: laeuft auf der anderen Lumora-Instanz bereits
    // eine Gruppe, automatisch per Raumcode beitreten - der Nutzer startet auf Rechner 2
    // nur den Stream und ist dabei, ohne Code-Kopieren (1:1 Electron-Verhalten).
    // Nur mit gueltigem Raumcode (vorher ungeprueft uebernommen).
    if (lulan::validCode(v4Group) && !groupIsActive() && lebt()) {
        bcLogStream("gruppe: Auto-Join in Raum " + v4Group + " (andere eigene Instanz im Netz)");
        json st = groupJoinCode(v4Group);
        if (st.is_object() && jv(st, "active", false)) sendToUi("group-autojoin", json::object());
        else bcLogStream("gruppe: Auto-Join fehlgeschlagen: " + jdump(st));
    }
}
// Router-Abbau: IPv4-Freigaben + Pinholes der Sitzung. Beim App-Ende SYNCHRON mit kurzem Zeitlimit
// (vorher abgekoppelter Thread, den das Prozessende abschnitt -> Freigaben blieben stehen), sonst
// im Hintergrund (SOAP darf den Stopp nicht verzoegern).
static void bcRouterTeardown(const std::vector<std::string>& pins, bool unmap, bool synchron, DWORD limitMs, bool unmap80 = false) {
    if (!unmap && !unmap80 && pins.empty()) return;
    auto fertig = std::make_shared<std::atomic<bool>>(false);
    fadenStart([pins, unmap, unmap80, fertig]() {
        if (unmap80) luupnp::unmapPort(80, "TCP");
        if (unmap) { luupnp::unmapPort(BROADCAST_PORT, "TCP"); luupnp::unmapPort(MTX_ICE_UDP, "UDP"); }
        for (auto& id : pins) luupnp::deletePinhole(id);
        *fertig = true;
    }).detach();
    if (!synchron) return;
    ULONGLONG t0 = GetTickCount64();
    while (!*fertig && GetTickCount64() - t0 < limitMs) Sleep(25);
    if (!*fertig) bcLogStream("stop: Router-Abbau nicht rechtzeitig fertig (Lease laeuft ab)");
}
static json bcStopCore(bool appEnde) {
    bool wasActive = bcActive();
    if (wasActive) {
        g_adaptMerk = {}; g_adaptMerk.obs = g_bcObs; g_adaptMerk.kbit = g_adaptLevel > 0 ? bcInt("adaptKbit", 0) : 0; g_adaptMerk.t = GetTickCount64(); g_adaptMerk.sperre = g_adaptUpHold;
        g_adaptMerk.basis = g_bcObs ? obsBasisKbit(false) : 0;
    }
    ULONGLONG since; int peak, switches, total;
    { BC_LOCK; since = g_bcSince; peak = g_bcPeakViewers; switches = g_bcSwitches; total = (int)g_bcSessionIds.size(); }
    if (wasActive && !appEnde && GetTickCount64() - since >= 10000) {   // Abschluss-Statistik
        json s = loadSettings();
        // Ingest-Bytes vom Relay (bevor er unten beendet wird): mediamtx UND nativer Relay
        // liefern "bytesReceived" unter /v3/paths/get/<pfad>. Encoder-seitige Datenmenge,
        // nicht Zuschauer-Summe - ehrlicher Wert unabhaengig von der Zuschauerzahl.
        long long bytes = 0;
        {
            auto r = luart::httpGet("http://127.0.0.1:" + std::to_string(MTX_API_PORT) + "/v3/paths/get/" + MTX_PATH, RELAY_API_HDR, 1500);
            json j = json::parse(r.body, nullptr, false);
            if (r.status == 200 && j.is_object() && j.contains("bytesReceived") && j["bytesReceived"].is_number()) bytes = j["bytesReceived"].get<long long>();
        }
        long long durMs = (long long)(GetTickCount64() - since);
        double avgMbit = durMs > 0 ? (double)bytes * 8.0 / ((double)durMs / 1000.0) / 1e6 : 0.0;
        avgMbit = std::round(avgMbit * 10.0) / 10.0;   // UI zeigt den Wert unformatiert an
        sendToUi("stream-summary", { {"durMs", durMs}, {"peakViewers", peak},
            {"totalViewers", total}, {"bytes", bytes}, {"avgMbit", avgMbit}, {"switches", switches},
            {"quality", jv(s, "streamQuality", "1080")}, {"fps", jv(s, "streamFps", 60)}, {"kbit", jv(s, "streamUploadKbit", 8000)}, {"obs", g_bcObs.load()}, {"obsFps", bcSnapshot().value("obsFps", 0)} });   // Standard wie bcStreamCfg/Reiter
    }
    g_bcStopping = true;
    ++g_bcGen;   // alte Router-Phase, IP-Waechter und Watchdogs ab jetzt wirkungslos
    bcUnregisterWatchLink(appEnde);   // Teilen-URL abmelden (5-Min-Karenz laeuft)
    {   // Freigegebene Zuschauer in die 15-Min-Karenz uebernehmen (Neustart fragt nicht erneut)
        std::lock_guard<std::mutex> lk(g_doorMx);
        for (auto& [vid, k] : g_knocks) if (k.status == "granted") g_prevGrants[vid] = GetTickCount64();
        g_knocks.clear();
    }
    uiTimer(TIMER_VIEWER, 0); uiTimer(TIMER_ADAPT, 0); uiTimer(TIMER_IPWATCH, 0);
    { std::lock_guard<std::mutex> lk(g_childMx); killChild(g_cap); killChild(g_mtx); }
    std::vector<std::string> pins; bool unmap;
    { BC_LOCK; pins.swap(g_bcPinholeIds); unmap = g_bcV4Mapped; g_bcV4Mapped = false; g_bcV4MappedAt = 0; g_bcPinholeSetAt = 0; }
    bool unmap80 = false;
    if (appEnde) {   // laufende Zertifikatspruefung wird abgeschnitten -> ihre Port-80-Freigabe gleich mit abbauen
        std::string p80; bcP80Abholen(p80, unmap80);
        if (!p80.empty()) pins.insert(pins.begin(), p80);
    }
    bcRouterTeardown(pins, unmap, appEnde, 2500, unmap80);
    if (g_streamSrvUp) { g_streamSrv.stop(); g_streamSrvUp = false; }
    bcTlsAus();   // Schluessel aus dem Windows-Speicher (die .ktcert-Datei bleibt als Cache)
    {
        BC_LOCK;
        g_grantedIps.clear(); g_viewerSince.clear();
        g_bcState = { {"active", false}, {"port", BROADCAST_PORT}, {"link", ""}, {"linkV4", ""}, {"linkV6", ""},
                      {"lanLink", ""}, {"viewers", 0}, {"quality", ""}, {"internet", false}, {"opening", false} };
    }
    g_bcObs = false; obsZuruecksetzen();
    micZuruecksetzen(); micMelden();
    bcPushState();
    if (wasActive) bcLogStream("stop: Stream beendet");
    return bcSnapshot();
}
static json stopBroadcast(bool appEnde = false) {
    std::lock_guard<std::recursive_mutex> life(g_bcLifeRMx);
    return bcStopCore(appEnde);
}
// Stopp aus einem Watchdog/Worker heraus (eigener Thread: der Aufrufer darf selbst einer der
// Threads sein, die der Stopp abraeumt) + Fehlermeldung an die UI.
static void bcStopFromWorker(const std::string& grund) {
    unsigned gen = g_bcGen.load();
    bcLogStream("stop: " + grund);
    sendToUi("stream-error", grund);
    fadenStart([gen]() {
        std::lock_guard<std::recursive_mutex> life(g_bcLifeRMx);
        if (g_bcGen.load() != gen || !bcActive()) return;   // inzwischen schon gestoppt/neu gestartet
        bcSetCopyPending(""); bcStopCore(false);
    }).detach();
}

// Quellen-Liste (Monitore nativ + Fenster via Helfer --list). Genutzt vom IPC-Handler
// "list-sources" UND vom Quellen-Watcher (sources-updated-Push bei Fensteraenderungen).
static json enumSources() {
    json out = json::array();
    struct MonCtx { json* out; int i; };
    MonCtx mc{ &out, 0 };
    EnumDisplayMonitors(nullptr, nullptr, [](HMONITOR hm, HDC, LPRECT, LPARAM lp) -> BOOL {
        auto* c = (MonCtx*)lp;
        MONITORINFO mi{ sizeof(mi) }; GetMonitorInfoW(hm, &mi);
        std::string label = zs("Bildschirm ", "Screen ") + std::to_string(c->i + 1) + " \xE2\x80\x93 " +
            std::to_string(mi.rcMonitor.right - mi.rcMonitor.left) + "\xC3\x97" + std::to_string(mi.rcMonitor.bottom - mi.rcMonitor.top);
        if (mi.dwFlags & MONITORINFOF_PRIMARY) label += zs(" · Haupt", " · Primary");
        c->out->push_back({ {"value", "screen:" + std::to_string(c->i)}, {"label", label}, {"icon", ""}, {"kind", "screen"} });
        c->i++;
        return TRUE;
    }, (LPARAM)&mc);
    if (bcNativeRelay()) out.push_back({ {"value", "obs"}, {"label", "OBS Studio"}, {"icon", ""}, {"kind", "obs"} });
    // Fenster: Helfer --list (Zeilen "hwnd\ttitel\ticonDataUrl")
    std::string raw = runCaptureOutput(L"\"" + binDir() + L"\\k-toolz-capture.exe\" --list", 15000);
    std::istringstream ls(raw); std::string line;
    while (std::getline(ls, line)) {
        while (!line.empty() && (line.back() == '\r')) line.pop_back();
        size_t t1 = line.find('\t'); if (t1 == std::string::npos) continue;
        size_t t2 = line.find('\t', t1 + 1);
        std::string hwnd = line.substr(0, t1);
        std::string title = t2 == std::string::npos ? line.substr(t1 + 1) : line.substr(t1 + 1, t2 - t1 - 1);
        std::string icon = t2 == std::string::npos ? "" : line.substr(t2 + 1);
        if (hwnd.empty() || title.empty()) continue;
        std::string tl = title; for (auto& c : tl) c = (char)tolower((unsigned char)c);
        if (title == "Program Manager") continue;   // Desktop ausblenden
        { DWORD pid = 0; GetWindowThreadProcessId((HWND)(intptr_t)_strtoi64(hwnd.c_str(), nullptr, 10), &pid);
          if (pid == GetCurrentProcessId()) continue; }   // eigene Fenster (Haupt-, OSD-, Werkbank-Fenster) nie als Quelle anbieten
        // Helfer liefert ROHES PNG-Base64 - das data-URL-Praefix ergaenzt die App (User-Befund: Icons kaputt)
        out.push_back({ {"value", "window:" + hwnd}, {"label", title}, {"icon", icon.empty() ? "" : "data:image/png;base64," + icon}, {"kind", "window"} });
    }
    return out;
}
// Quellen-Watcher (sources-updated, 1:1 Electron-Verhalten): billiger Fenster-Fingerprint
// alle 3s (EnumWindows, KEIN Helfer-Spawn); nur bei ECHTER Aenderung (Fenster auf/zu/
// umbenannt) wird die volle Liste im Worker enumeriert und an die UI gepusht.
static uint64_t g_srcFp = 0; static std::atomic<bool> g_srcEnumBusy{ false };
static void srcWatchTick() {
    if (!IsWindowVisible(g_hwnd) || g_srcEnumBusy) return;   // UI zu/keine Anzeige -> sparen
    uint64_t fp = 1469598103934665603ull;   // FNV-1a ueber (hwnd, Titel-Laenge) sichtbarer Fenster
    EnumWindows([](HWND h, LPARAM lp) -> BOOL {
        if (!IsWindowVisible(h) || GetWindowTextLengthW(h) == 0) return TRUE;
        int cloaked = 0; DwmGetWindowAttribute(h, 14 /*DWMWA_CLOAKED*/, &cloaked, sizeof(cloaked));
        if (cloaked) return TRUE;
        auto* f = (uint64_t*)lp;
        uint64_t v = (uint64_t)(uintptr_t)h ^ ((uint64_t)GetWindowTextLengthW(h) << 48);
        *f = (*f ^ v) * 1099511628211ull;
        return TRUE;
    }, (LPARAM)&fp);
    if (fp == g_srcFp) return;
    bool first = (g_srcFp == 0); g_srcFp = fp;
    if (first) return;   // Erstlauf: nur Referenz merken, kein Push
    g_srcEnumBusy = true;
    fadenStart([]() { sendToUi("sources-updated", enumSources()); g_srcEnumBusy = false; }).detach();
}

// --- Modul: Gruppe + Vermittlung + Teilen-URL (1:1 aus main.js) ------------------
#define TIMER_GROUP 105   // 8s-Anwesenheits-Heartbeat
#define TIMER_WATCH 106   // 20s-Refresh der Einzelstream-Registrierung
static const char* GROUP_RELAY_DEFAULT = "https://k-toolz.de/gruppe.php";   // seit K-Toolz: neue Domain (gleiche Docroot, alte bleibt als API-Bruecke)
// g_group: {code, members, relayFails[, keyError]} oder null. Eigene Sperre g_groupMx - NIE zusammen
// mit g_bcMx gehalten (Gruppen-Funktionen lesen den Stream-Zustand nur ueber die bc*-Zugriffe, die
// g_bcMx selbst kurz nehmen, und zwar ausserhalb von g_groupMx). Unter g_groupMx nur Speicherzugriffe.
// g_groupOpMx serialisiert die ABLAEUFE Start/Beitritt/Auto-Beitritt (Netz erlaubt - reine
// Ablaufsperre, nie unter g_groupMx/g_bcMx genommen): vorher erzeugten ein gleichzeitiges group-start
// und der automatische Beitritt zwei Raeume.
static std::recursive_mutex g_groupMx;
static json g_group = nullptr;
static std::mutex g_groupOpMx;
#define GROUP_LOCK std::lock_guard<std::recursive_mutex> grpLk_(g_groupMx)
static std::string g_accessKey, g_watchCode, g_prevWatchCode;   // unter g_bcMx
// Eigener Nachweis-Schluessel fuer den GRUPPENRAUM (unter g_bcMx): Einzelstream-Raum und Gruppenraum
// bekamen vorher denselben Schluessel - die App konnte nicht erkennen, ueber welchen Raum ein Zuschauer
// kommt. Mit getrennten Schluesseln gilt bei eingeschalteter Beitrittskontrolle: Einzellink = Einzelfreigabe,
// Gruppenraum = der Raumcode ist die Zutrittsgrenze. Neu bei jedem Beitritt/jeder Gruendung, leer ohne Gruppe.
static std::string g_groupKey;
static ULONGLONG g_prevWatchAt = 0;                             // unter g_bcMx
static std::atomic<bool> g_groupTickBusy{ false };
static std::atomic<bool> g_lastCodeAlive{ false };   // gemerkter Code existiert beim Server noch (einmal beim Start geprueft)
static std::mutex g_watchRegMx;                       // Einzelstream-Registrierung nie doppelt (Router-Phase vs. IP-Waechter)

// Kryptografischer Zufall (BCryptGenRandom, System-RNG) als Hex.
static std::string randHex(int bytes) {
    std::vector<unsigned char> b((size_t)bytes);
    if (BCryptGenRandom(nullptr, b.data(), (ULONG)b.size(), BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0) {
        std::random_device rd; for (auto& x : b) x = (unsigned char)(rd() & 0xFF);   // Rueckfall (MSVC: rand_s)
    }
    std::string o; char h[3];
    for (unsigned char x : b) { sprintf_s(h, "%02x", (unsigned)x); o += h; }
    return o;
}
#include "stream_obs.h"
static std::string groupRelayUrl() {
    json s = loadSettings();
    std::string u = (s.contains("groupRelayUrl") && s["groupRelayUrl"].is_string()) ? s["groupRelayUrl"].get<std::string>() : std::string();
    while (!u.empty() && (u.back() == ' ')) u.pop_back();
    return u.empty() ? GROUP_RELAY_DEFAULT : u;
}
// Raumcode aus einer Eingabe lesen: Gruppenlink (?code=), Einzelstream-Link (stream.php?s=) oder nackter
// Code. 10 Zeichen (neu) oder 6 Zeichen (Raeume aelterer Apps); im nackten Code sind Leerzeichen und
// Bindestriche erlaubt (abgetippt oder diktiert in Gruppen wie "TG7KP 2MX4Q"). "" = kein gueltiger Code.
static std::string groupCodeAusEingabe(const std::string& eingabe) {
    std::string raw = eingabe; for (auto& ch : raw) ch = (char)toupper((unsigned char)ch);
    std::string nackt; for (char ch : raw) if (!isspace((unsigned char)ch) && ch != '-') nackt.push_back(ch);
    std::smatch m; std::string code;
    try {
        if (std::regex_search(raw, m, std::regex("[?&](?:CODE|S)=([A-Z2-9]{10}|[A-Z2-9]{6})(?![A-Z0-9])"))) code = m[1];
        else if (std::regex_match(nackt, m, std::regex("([A-Z2-9]{10}|[A-Z2-9]{6})"))) code = m[1];
    } catch (const std::regex_error&) { return std::string(); }
    return lulan::validCode(code) ? code : std::string();
}
// Beitritt per Link: Vermittlungsserver aus dem Link ermitteln. linkRelay bleibt leer, wenn der Text
// kein Link ist oder auf den eigenen Server zeigt (gleicher Host; die beiden Produkt-Domains gelten als
// derselbe Server - gleiche Docroot). Rueckgabe: Fehlercode oder "". Nur https (die Vermittlung
// bekommt den Mitgliedsschluessel und den Tuersteher-Schluessel).
static std::string groupLinkServer(const std::string& text, std::string& linkRelay) {
    linkRelay.clear();
    std::smatch m;
    static const std::regex re("^\\s*(https?)://([A-Za-z0-9.-]{1,253}(?::[0-9]{1,5})?)(/(?:[A-Za-z0-9._~-]+/)*)(?:gruppe|stream)\\.php\\?", std::regex::icase);
    // Sehr lange Eingaben (viele Pfadteile) lassen den Regex-Automaten mit error_stack werfen - dann ist
    // es schlicht kein erkannter Link, keine Ausnahme bis in den Kanal (Pruefbericht 09.12., T6).
    try { if (!std::regex_search(text, m, re)) return ""; } catch (const std::regex_error&) { return ""; }
    auto lower = [](std::string s) { for (auto& c : s) c = (char)tolower((unsigned char)c); return s; };
    std::string scheme = lower(m[1]), host = lower(m[2]), path = m[3];
    auto hostOf = [&](const std::string& u) { std::smatch h; static const std::regex rh("^\\s*https?://([^/?#]+)", std::regex::icase); return std::regex_search(u, h, rh) ? lower(h[1]) : std::string(); };
    auto produkt = [](const std::string& h) { return h == "k-toolz.de" || h == "www.k-toolz.de" || h == "lumora-streaming.de" || h == "www.lumora-streaming.de"; };
    std::string own = hostOf(groupRelayUrl());
    if (host == own || (produkt(host) && produkt(own))) return "";
    if (scheme != "https") return "bad-server";
    linkRelay = "https://" + host + path + "gruppe.php";
    return "";
}
static std::string streamShareUrl() {
    std::string u = groupRelayUrl();
    size_t p = u.rfind("gruppe.php");
    return p != std::string::npos ? u.substr(0, p) + "stream.php" : u;
}
// Dauerhafter Einstellungs-Wert (einmal erzeugt, danach aus dem Speicher). settingsAendern nimmt nur
// die Einstellungs-Sperre - Aufrufer halten dabei weder g_bcMx noch g_groupMx.
static std::string groupDauerWert(const char* key, int bytes) {
    static std::mutex mx; static std::map<std::string, std::string> cache;
    { std::lock_guard<std::mutex> lk(mx); auto it = cache.find(key); if (it != cache.end()) return it->second; }
    std::string v;
    settingsAendern([&](json& s) {
        auto it = s.find(key);
        if (it != s.end() && it->is_string() && !it->get<std::string>().empty()) v = it->get<std::string>();
        else { v = randHex(bytes); s[key] = v; }
    });
    std::lock_guard<std::mutex> lk(mx); cache[key] = v;
    return v;
}
static std::string groupMemberId() { return groupDauerWert("groupMemberId", 6); }
// Mitgliedsschluessel mk (32 Hex, Schnittstelle zu gruppe.php): bei jedem a=update/a=leave mitgesendet.
// Nur wer ihn kennt, darf den eigenen Mitgliedseintrag aendern oder entfernen (Pruefbericht: vorher
// konnte jeder mit dem Code fremde Eintraege uebernehmen, umleiten und den Raum aufloesen).
static std::string groupMemberKey() { return groupDauerWert("groupMemberKey", 16); }
// Windows-Anmeldename, UTF-8-sicher auf 24 Zeichen (vorher Byte-substr - ein Umlaut an der Grenze ergab
// ungueltiges UTF-8 und liess dump() werfen). Bewusst NICHT GetUserNameExW(NameDisplay): das waere der
// volle buergerliche Name - mehr persoenliche Daten im Raum und im LAN-Beacon, nicht weniger.
static std::string groupDisplayName() {
    wchar_t name[257] = {}; DWORD n = 257;
    if (GetUserNameW(name, &n) && name[0]) { std::string s = utf8Kuerzen(narrow(name), 24); if (!s.empty()) return s; }
    return zs("Spieler", "Player");
}
// HTTP an die Vermittlung (GET ohne / POST mit Body). Lernt aus der Date-Antwortzeile den Versatz
// PC-Uhr <-> Server (WINHTTP_QUERY_DATE | WINHTTP_QUERY_FLAG_SYSTEMTIME, Microsoft-Doku zu
// WinHttpQueryHeaders) fuer die Signaturpruefung (bcVerifyDoormanSig).
struct GroupResp { int status = 0; std::string body; };
static GroupResp groupHttp(const std::string& url8, const std::string* body, int timeoutMs) {
    GroupResp r; std::wstring url = widen(url8);
    URL_COMPONENTS uc{ sizeof(uc) }; wchar_t host[256] = {}, path[4096] = {};
    uc.lpszHostName = host; uc.dwHostNameLength = 255; uc.lpszUrlPath = path; uc.dwUrlPathLength = 4095;
    if (!WinHttpCrackUrl(url.c_str(), 0, 0, &uc)) return r;
    std::wstring pq = path; if (uc.dwExtraInfoLength && uc.lpszExtraInfo) pq.append(uc.lpszExtraInfo, uc.dwExtraInfoLength);
    HINTERNET ses = WinHttpOpen(L"K-Toolz/1.0", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    HINTERNET con = ses ? WinHttpConnect(ses, host, uc.nPort, 0) : nullptr;
    HINTERNET req = con ? WinHttpOpenRequest(con, body ? L"POST" : L"GET", pq.c_str(), nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
        (uc.nScheme == INTERNET_SCHEME_HTTPS) ? WINHTTP_FLAG_SECURE : 0) : nullptr;
    if (req) {
        WinHttpSetTimeouts(req, timeoutMs, timeoutMs, timeoutMs, timeoutMs);
        const wchar_t* hdr = body ? L"Content-Type: application/json\r\n" : WINHTTP_NO_ADDITIONAL_HEADERS;
        if (WinHttpSendRequest(req, hdr, body ? (DWORD)-1 : 0, body ? (LPVOID)body->data() : WINHTTP_NO_REQUEST_DATA,
                body ? (DWORD)body->size() : 0, body ? (DWORD)body->size() : 0, 0) && WinHttpReceiveResponse(req, nullptr)) {
            DWORD st = 0, sz = sizeof(st);
            WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &st, &sz, WINHTTP_NO_HEADER_INDEX);
            r.status = (int)st;
            SYSTEMTIME dt{}; DWORD dsz = sizeof(dt);
            if (WinHttpQueryHeaders(req, WINHTTP_QUERY_DATE | WINHTTP_QUERY_FLAG_SYSTEMTIME, WINHTTP_HEADER_NAME_BY_INDEX, &dt, &dsz, WINHTTP_NO_HEADER_INDEX)) {
                FILETIME ft; ULARGE_INTEGER u;
                if (SystemTimeToFileTime(&dt, &ft)) {   // FILETIME: 100 ns seit 1601 (UTC) -> Unix-Sekunden
                    u.LowPart = ft.dwLowDateTime; u.HighPart = ft.dwHighDateTime;
                    long long srv = (long long)(u.QuadPart / 10000000ULL) - 11644473600LL;
                    long long off = srv - (long long)time(nullptr);
                    bool warn = llabs(off) > 60 && (!g_srvTimeKnown || llabs(g_srvTimeOffset.load() - off) > 30);
                    g_srvTimeOffset = off; g_srvTimeKnown = true;
                    if (warn) bcLogStream("vermittlung: PC-Uhr weicht " + std::to_string(off) + " s von der Serverzeit ab - Signaturpruefung nutzt die Serverzeit");
                }
            }
            for (;;) { DWORD avail = 0; if (!WinHttpQueryDataAvailable(req, &avail) || !avail) break;
                size_t o = r.body.size(); r.body.resize(o + avail); DWORD got = 0;
                if (!WinHttpReadData(req, &r.body[o], avail, &got)) { r.body.resize(o); break; }
                r.body.resize(o + got); if (!got) break;
                if (r.body.size() > 1024 * 1024) break; }
        }
    }
    if (req) WinHttpCloseHandle(req); if (con) WinHttpCloseHandle(con); if (ses) WinHttpCloseHandle(ses);
    return r;
}
// Anfrage an die Vermittlung; niemals werfen, null bei Fehler. HTTP 429 ohne JSON -> {error:rate-limit}.
static json groupRelay(const std::string& action, const json& params, const json* bodyObj) {
    try {
        std::string url = groupRelayUrl() + "?a=" + action;
        if (params.is_object()) for (auto& [k, v] : params.items()) url += "&" + k + "=" + luart::urlEnc(v.is_string() ? v.get<std::string>() : jdump(v));
        std::string body = bodyObj ? jdump(*bodyObj) : std::string();
        GroupResp r = groupHttp(url, bodyObj ? &body : nullptr, 8000);
        json j = json::parse(r.body, nullptr, false);
        if (j.is_object()) return j;
        if (r.status == 429) return { {"ok", false}, {"error", "rate-limit"} };
    } catch (...) {}
    return json(nullptr);
}
static std::string relayErr(const json& r) {
    return (r.is_object() && r.contains("error") && r["error"].is_string()) ? r["error"].get<std::string>() : std::string("relay-unreachable");
}
static bool relayOk(const json& r) { return r.is_object() && r.contains("ok") && r["ok"] == true; }
static std::string ensureAccessKey() { BC_LOCK; if (g_accessKey.empty()) g_accessKey = randHex(16); return g_accessKey; }   // Tuersteher-Schluessel je Session
static std::string ensureGroupKey() { BC_LOCK; if (g_groupKey.empty()) g_groupKey = randHex(16); return g_groupKey; }
static void groupKeyNeu() { BC_LOCK; g_groupKey = randHex(16); }
static void groupKeyWeg() { BC_LOCK; g_groupKey.clear(); }
// fuerGruppe: Eintrag fuer den Gruppenraum (eigener Schluessel), sonst fuer den Einzelstream-Raum.
static json groupSelfEntry(bool fuerGruppe) {
    std::string vk = fuerGruppe ? ensureGroupKey() : ensureAccessKey();
    std::string l4 = bcStr("linkV4"), l6 = bcStr("linkV6");
    return { {"id", groupMemberId()}, {"mk", groupMemberKey()}, {"name", groupDisplayName()},
             {"linkV4", l4.empty() ? json(nullptr) : json(l4)}, {"linkV6", l6.empty() ? json(nullptr) : json(l6)},
             {"streaming", bcActive()}, {"vk", vk} };
}
static json groupLeaveBody() { return { {"id", groupMemberId()}, {"mk", groupMemberKey()} }; }
static std::string groupLastCodeSetting() {   // typgeprueft (value() wirft bei falschem Typ)
    json s = loadSettings(); auto it = s.find("groupLastCode");
    return (it != s.end() && it->is_string()) ? it->get<std::string>() : std::string();
}
static bool groupIsActive() { GROUP_LOCK; return !g_group.is_null(); }
static std::string groupCode() { GROUP_LOCK; return g_group.is_null() ? std::string() : jv(g_group, "code", ""); }
static json groupPublicState() {
    json g; { GROUP_LOCK; g = g_group; }
    if (g.is_null()) return { {"active", false}, {"lastCode", groupLastCodeSetting()}, {"lastCodeAlive", g_lastCodeAlive.load()} };
    std::string self = groupMemberId();
    json members = json::array();
    if (g.contains("members") && g["members"].is_array())
        for (auto& m : g["members"]) {
            if (!m.is_object()) continue;
            auto sv = [&](const char* k) { auto it = m.find(k); return (it != m.end() && it->is_string()) ? it->get<std::string>() : std::string(); };
            bool streaming = !m.contains("streaming") || !m["streaming"].is_boolean() || m["streaming"].get<bool>();
            members.push_back({ {"id", sv("id")}, {"name", utf8Kuerzen(sv("name"), 24)}, {"isSelf", sv("id") == self}, {"streaming", streaming} });
        }
    return { {"active", true}, {"code", jv(g, "code", "")},
             {"link", groupRelayUrl() + "?code=" + jv(g, "code", "")},
             {"members", members}, {"relayUnreachable", jv(g, "relayFails", 0) > 0},
             {"keyError", jv(g, "keyError", false)} };   // bad-key: der Server erkennt unseren Mitgliedsschluessel nicht
}
static void groupPushState() { sendToUi("group-status", groupPublicState()); }
static std::string bcShareUrl() {
    std::string gc = groupCode();
    if (!gc.empty()) return groupRelayUrl() + "?code=" + gc;
    std::string wc; { BC_LOCK; wc = g_watchCode; }
    if (!wc.empty()) return streamShareUrl() + "?s=" + wc;
    return "";
}
// Gruppe lokal uebernehmen (nach erfolgreichem update) + Heartbeat/LAN-Beacon.
static bool g_lanAnkuendigen = true;   // nur der Selbsttest schaltet das ab (sonst meldete er seine Testgruppe an andere PCs im Netz)
static json groupAdopt(const std::string& code, const json& members) {
    { GROUP_LOCK; g_group = { {"code", code}, {"members", members.is_array() ? members : json::array()}, {"relayFails", 0} }; }
    settingsAendern([&](json& s) { s["groupLastCode"] = code; });
    g_lastCodeAlive = true;
    uiTimer(TIMER_GROUP, 8000);
    if (g_lanAnkuendigen) lulan::beaconStart(code, groupDisplayName(), groupMemberId());   // eigene Gruppe im LAN bewerben
    bcLogStream("gruppe: aktiv, Mitglieder " + std::to_string(members.is_array() ? members.size() : 0));   // ohne Code (steht sonst im Klartext im Protokoll)
    groupPushState();
    std::string su = bcShareUrl(); if (!su.empty() && bcActive()) { bcSet("link", su); bcPushState(); }
    return groupPublicState();
}
// Gehoert der Code zum EIGENEN Einzelstream (laufend oder zuletzt)? Dann darf er nicht als Gruppenraum
// dienen: derselbe Raumeintrag bekaeme abwechselnd den Einzelstream- und den Gruppenschluessel, und der
// Stream-Stopp meldet sich aus diesem Raum ab. Die Eingabe bedeutet "Gruppe gruenden".
static bool eigenerEinzelcode(const std::string& code) { BC_LOCK; return !code.empty() && (code == g_watchCode || code == g_prevWatchCode); }
// Beitritts-Kern (Code ist bereits validiert, eigener Stream laeuft): Vermittlung updaten,
// Gruppe uebernehmen, Heartbeat/LAN-Beacon starten. Genutzt vom IPC-Handler "group-join"
// UND vom Auto-Join des Router-Threads (zweiter eigener PC im selben Netz).
static json groupJoinCode(const std::string& code) {
    if (!lulan::validCode(code)) return { {"active", false}, {"error", "bad-code"} };
    std::lock_guard<std::mutex> op(g_groupOpMx);
    if (groupIsActive()) return { {"active", false}, {"error", "already-in-group"} };
    groupKeyNeu();
    json self = groupSelfEntry(true);
    json r = groupRelay("update", { {"code", code} }, &self);
    if (!relayOk(r)) return { {"active", false}, {"error", relayErr(r)} };   // u.a. bad-key, rate-limit, no-room, room-full
    return groupAdopt(code, jv(r, "members", json::array()));
}
// Gruppe gruenden (Stream ggf. mit hochziehen, Router-Phase abwarten). g_group wird erst gesetzt,
// wenn alles steht - vorher konnte eine Ausnahme (dump) die Shell halb "in der Gruppe" lassen.
static json groupStart() {
    std::lock_guard<std::mutex> op(g_groupOpMx);
    if (groupIsActive()) return groupPublicState();
    if (!bcActive()) {   // Ein-Klick: Stream automatisch mit hochziehen
        startBroadcast();
        if (!bcActive()) return { {"active", false}, {"error", "stream-start-failed"} };
    }
    for (int i = 0; i < 40 && bcActive() && bcBool("opening", true); ++i) Sleep(500);   // Router-Phase abwarten (linkV4/V6!)
    if (!bcActive()) return { {"active", false}, {"error", "abgebrochen"} };   // waehrend der Einrichtung gestoppt: keine Gruppe ohne Stream anlegen
    json empty = json::object();
    json c = groupRelay("create", { {"len", "10"} }, &empty);   // 10-Zeichen-Code anfordern (aeltere Vermittlungen liefern weiter 6)
    std::string code = (c.is_object() && c.contains("code") && c["code"].is_string()) ? c["code"].get<std::string>() : "";
    if (!relayOk(c) || !lulan::validCode(code)) return { {"active", false}, {"error", relayErr(c)} };
    groupKeyNeu();
    json self = groupSelfEntry(true);
    json r = groupRelay("update", { {"code", code} }, &self);
    if (!relayOk(r)) return { {"active", false}, {"error", relayErr(r)} };
    return groupAdopt(code, jv(r, "members", json::array()));
}
// Heartbeat (nur ueber groupTickGuarded - nie doppelt, auch nicht vom IP-Waechter an der Sperre vorbei).
static void groupTickOnce() {
    std::string code = groupCode();
    if (code.empty()) return;
    json self = groupSelfEntry(true);
    json r = groupRelay("update", { {"code", code} }, &self);
    bool ende = false;
    {
        GROUP_LOCK;
        // Gruppe inzwischen verlassen/gewechselt: Antwort verwerfen. Vorher machte g_group["relayFails"]=0
        // aus dem null-Wert ein Objekt ohne Code ("auferstandene" Gruppe, Beitritt dann already-in-group).
        if (g_group.is_null() || jv(g_group, "code", "") != code) return;
        std::string err = relayErr(r);
        if (relayOk(r)) { g_group["relayFails"] = 0; g_group["keyError"] = false; g_group["members"] = jv(r, "members", json::array()); }
        else if (r.is_object() && err == "no-room") { g_group = nullptr; ende = true; }   // TTL abgelaufen -> lokal beenden
        else if (r.is_object() && err == "bad-key") g_group["keyError"] = true;           // Fehler melden, Gruppe NICHT beenden
        else if (r.is_object() && err == "rate-limit") return;                            // spaeter erneut (naechster Takt), kein Zaehler
        else g_group["relayFails"] = jv(g_group, "relayFails", 0) + 1;
    }
    if (ende) { groupKeyWeg(); uiTimer(TIMER_GROUP, 0); lulan::beaconStop(); }   // LAN-Beacon einstellen (weiter lauschen)
    groupPushState();
}
static void groupTickGuarded() {
    if (g_groupTickBusy.exchange(true)) return;
    fadenStart([]() { try { groupTickOnce(); } catch (...) {} g_groupTickBusy = false; }).detach();
}
// Gruppe verlassen. synchron (App-Ende): leave mit kurzem Zeitlimit abwarten - der abgekoppelte
// Thread wurde vorher vom Prozessende abgeschnitten, die Raumdatei blieb bis zur Server-TTL stehen.
static json groupLeave(bool synchron, DWORD limitMs) {
    std::string code;
    { GROUP_LOCK; if (g_group.is_null()) return groupPublicState(); code = jv(g_group, "code", ""); g_group = nullptr; }
    groupKeyWeg();
    uiTimer(TIMER_GROUP, 0); lulan::beaconStop();   // LAN-Beacon einstellen (weiter lauschen)
    json leave = groupLeaveBody();
    auto fertig = std::make_shared<std::atomic<bool>>(false);
    fadenStart([code, leave, fertig]() { groupRelay("leave", { {"code", code} }, &leave); *fertig = true; }).detach();
    if (synchron) { ULONGLONG t0 = GetTickCount64(); while (!*fertig && GetTickCount64() - t0 < limitMs) Sleep(25); }
    else { ULONGLONG t0 = GetTickCount64(); while (!*fertig && GetTickCount64() - t0 < 8500) Sleep(25); }   // Worker-Kanal: wie vorher auf die Antwort warten
    groupPushState();
    std::string su = bcShareUrl();
    if (bcActive()) { if (!su.empty()) bcSet("link", su); else if (!bcStr("linkV4").empty()) bcSet("link", bcStr("linkV4")); bcPushState(); }
    return groupPublicState();
}
// Teilen-URL (stream.php?s=CODE) registrieren - Logik 1:1 inkl. 5-Min-Code-Karenz.
static void bcRegisterWatchLink() {
    std::lock_guard<std::mutex> reg(g_watchRegMx);
    unsigned gen = g_bcGen.load();
    if (bcHasWatchCode()) { std::string su = bcShareUrl(); if (!su.empty() && bcSetIfGen(gen, { {"link", su} })) bcPushState(); return; }
    if (bcStr("linkV4").empty() && bcStr("linkV6").empty()) return;   // nur LAN
    json params = { {"len", "10"} };   // 10-Zeichen-Code anfordern (aeltere Vermittlungen liefern weiter 6)
    { BC_LOCK; if (!g_prevWatchCode.empty() && GetTickCount64() - g_prevWatchAt < 300000) params["want"] = g_prevWatchCode; }
    json empty = json::object();
    json c = groupRelay("create", params, &empty);
    std::string code = (c.is_object() && c.contains("code") && c["code"].is_string()) ? c["code"].get<std::string>() : "";
    if (!relayOk(c) || code.empty()) { bcLogStream("watch-link: Vermittlung nicht erreichbar (" + relayErr(c) + ") -> IP-Link bleibt"); return; }
    json self = groupSelfEntry(false);
    json r = groupRelay("update", { {"code", code} }, &self);
    if (!relayOk(r)) { bcLogStream("watch-link: Registrierung fehlgeschlagen (" + relayErr(r) + ") -> IP-Link bleibt"); return; }
    bool ok;
    { BC_LOCK; ok = g_bcGen.load() == gen && jv(g_bcState, "active", false); if (ok) g_watchCode = code; }
    if (!ok) { json leave = groupLeaveBody(); groupRelay("leave", { {"code", code} }, &leave); return; }
    // In einer Gruppe bleibt der Gruppenlink DER Link (vorher stand nach einem Stream-Neustart kurz der Einzellink da).
    std::string su = bcShareUrl(); if (!su.empty()) bcSetIfGen(gen, { {"link", su} });
    bcLogStream("watch-link: " + streamShareUrl() + "?s=" + code);
    uiTimer(TIMER_WATCH, 20000);
    bcPushState();
}
// Erreichbarkeit von AUSSEN messen: stream.php?a=probe laesst den Vermittlungsserver an den im Raum
// registrierten Adressen anklopfen (GET /instanz, id-Abgleich). Ergebnis je Weg: 1 erreichbar,
// 0 nicht, -1 unbekannt (kein Raum, Vermittlung nicht erreichbar, Weg nicht registriert).
static bool bcHasWatchCode() { BC_LOCK; return !g_watchCode.empty(); }
static std::string bcWatchCode() { BC_LOCK; return g_watchCode; }
static void bcRoomSyncSelf() {   // eigenen Raumeintrag (Links) sofort nachziehen
    std::string wc = bcWatchCode();
    if (wc.empty()) return;
    json self = groupSelfEntry(false); json r = groupRelay("update", { {"code", wc} }, &self);
    if (r.is_object() && !relayOk(r)) bcLogStream("watch-link: update -> " + relayErr(r));
}
static void bcProbeOutside(int& p4, int& p6) {
    p4 = -1; p6 = -1;
    std::string wc = bcWatchCode();
    if (wc.empty()) return;
    json r = groupRelay("probe", { {"code", wc}, {"id", groupMemberId()} }, nullptr);
    if (!relayOk(r)) { bcLogStream("probe: Vermittlung antwortet nicht -> Erreichbarkeit unbekannt"); return; }
    if (r.contains("v4") && r["v4"].is_boolean()) p4 = r["v4"].get<bool>() ? 1 : 0;
    if (r.contains("v6") && r["v6"].is_boolean()) p6 = r["v6"].get<bool>() ? 1 : 0;
}
// /instanz-Identitaet + Tuersteher-Schluessel (Vorwaertsdeklarationen; nicht-static wegen extern)
std::string instanzId() { return groupMemberId(); }
std::string instanzGroup() { return groupCode(); }
std::string groupViewKey() { if (!groupIsActive()) return std::string(); BC_LOCK; return g_groupKey; }
std::string doormanAccessKey() { BC_LOCK; if (g_accessKey.empty() && jv(g_bcState, "active", false)) g_accessKey = randHex(16); return g_accessKey; }
static void bcUnregisterWatchLink(bool synchron) {
    std::string code;
    {
        BC_LOCK;
        g_accessKey.clear();   // naechster Stream bekommt einen frischen Tuersteher-Schluessel
        if (!g_watchCode.empty()) { g_prevWatchCode = g_watchCode; g_prevWatchAt = GetTickCount64(); code = g_watchCode; g_watchCode.clear(); }   // 5-Min-Karenz
    }
    uiTimer(TIMER_WATCH, 0);
    if (code.empty()) return;
    json leave = groupLeaveBody();
    auto fertig = std::make_shared<std::atomic<bool>>(false);
    fadenStart([code, leave, fertig]() { groupRelay("leave", { {"code", code} }, &leave); *fertig = true; }).detach();
    if (synchron) { ULONGLONG t0 = GetTickCount64(); while (!*fertig && GetTickCount64() - t0 < 2000) Sleep(25); }
}
// Einmal beim Start (Worker): existiert der gemerkte Gruppencode beim Server noch? (UI fuellt das
// Wiederbeitritts-Feld nur dann vor - vorher wurde lastCodeAlive nie geliefert.) Ein einzelnes a=list.
static void groupCheckLastCodeAsync() {
    std::string code = groupLastCodeSetting();
    if (!lulan::validCode(code)) return;
    fadenStart([code]() {
        json r = groupRelay("list", { {"code", code} }, nullptr);
        g_lastCodeAlive = relayOk(r);
        if (!groupIsActive()) groupPushState();
    }).detach();
}

// --- Modul: Tray + Hotkeys + Autostart + Deep-Link (1:1-Verhalten aus main.js) ---
#define WM_SHELL_TRAY (WM_APP + 2)
#define HK_TOGGLE 1
#define HK_STREAM 2
#define HK_OSD 3
#define HK_OSDEDIT 5
#define HK_OSDAB 6
#define TIMER_REFOCUS 117   // one-shot kurz nach showMainWindow: Fokus nochmal ins WebView holen
static NOTIFYICONDATAW g_nid{};
static bool g_trayOn = false, g_quitting = false;
// Infobereich-Symbol soll da sein (unabhaengig davon, ob es gerade angelegt ist). Startet der Explorer neu,
// raeumt Windows alle Symbole ab und schickt "TaskbarCreated" - ohne Auswertung blieb unser Symbol bis zum
// App-Neustart weg (Befund 05.12.2026: Explorer 15:24 neu, K-Toolz seit 09:57, kein Symbol). Ebenso kann
// NIM_ADD beim Autostart fehlschlagen, wenn der Infobereich noch nicht bereit ist -> Wiederholung per Timer.
static bool g_trayWanted = false;
static UINT g_wmTaskbarCreated = 0;
static int g_trayRetries = 0;
#define TIMER_TRAYRETRY 125
static bool g_pendingRestart = false;   // Komponenten-Update hat die Shell getauscht -> Neustart offen

// Fenster, dem wir beim Hochholen den Fokus genommen haben (i.d.R. das Spiel) -
// beim Verstecken geben wir ihn exakt dorthin zurueck (1:1 aus main.js).
static HWND g_prevGameHwnd = nullptr;
static HWND g_osdHwnd = nullptr;   // OSD-Overlay-Fenster (nicht als "Vorgaenger" merken)
// Gemerkte Update-Meldung, die noch nicht SICHTBAR wurde (Fenster war beim Fund versteckt/
// minimiert). Wird beim Tray-Balloon-Klick UND bei JEDEM Fenster-Oeffnen frisch zugestellt -
// so geht ein Update nie mehr verloren, selbst wenn der Balloon verpasst wird (real passiert:
// Komponenten-Update bei minimiertem Autostart -> update-restart verpuffte in der unsichtbaren UI).
static json g_pendingUpdate;
static std::string g_pendingUpdateChannel = "update-available";
static void deliverPendingUpdate() {
    if (!g_pendingUpdate.is_object() || g_pendingUpdate.empty()) return;
    sendToUi(g_pendingUpdateChannel, g_pendingUpdate);
    bcLogStream("update: gemerkte Meldung (" + g_pendingUpdateChannel + ") beim Fenster-Oeffnen zugestellt");
    g_pendingUpdate = json();   // zugestellt (Fenster ist sichtbar, WebView laeuft)
}
static void restoreGameFocus() {
    if (!g_prevGameHwnd) return;
    if (!IsWindow(g_prevGameHwnd)) { g_prevGameHwnd = nullptr; return; }   // Spiel inzwischen beendet
    if (IsIconic(g_prevGameHwnd)) ShowWindow(g_prevGameHwnd, SW_RESTORE);   // Vollbild kickte sich beim Fokusverlust
    SetForegroundWindow(g_prevGameHwnd);
    g_prevGameHwnd = nullptr;
}
// Robustes Nach-vorn-Holen gegen die Windows-Foreground-Sperre. Ein SetForegroundWindow aus einem
// nicht-aktiven Prozess (Lumora ist beim Gamepad-Hotkey nicht die Vordergrund-App) wird sonst
// blockiert: das Fenster erscheint, BLINKT aber nur in der Taskleiste und bekommt KEINEN Fokus
// (genau der "erst nach Mausklick"-Bug). Standard-Trick: den Eingabezustand kurz an den aktuellen
// Vordergrund-Thread anhaengen (AttachThreadInput) - dann darf SetForegroundWindow wirklich wechseln.
static void forceForeground(HWND hwnd) {
    HWND fg = GetForegroundWindow();
    DWORD fgTid = fg ? GetWindowThreadProcessId(fg, nullptr) : 0;
    DWORD myTid = GetCurrentThreadId();
    bool attached = (fgTid && fgTid != myTid && AttachThreadInput(myTid, fgTid, TRUE));
    SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    SetWindowPos(hwnd, HWND_NOTOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    BringWindowToTop(hwnd);
    SetForegroundWindow(hwnd);
    SetActiveWindow(hwnd);
    SetFocus(hwnd);
    if (attached) AttachThreadInput(myTid, fgTid, FALSE);
}
// Gespeicherter Maximiert-Zustand aus window-state.json (in wWinMain gesetzt) und die
// Frage, ob das Hauptfenster in dieser Sitzung schon EINMAL gezeigt wurde.
// Hintergrund: Beim Autostart mit --minimized ruft wWinMain gar kein ShowWindow auf (nur
// createTray) - der gespeicherte Zustand wird dort also nie angewendet. Oeffnete der Nutzer
// das Fenster spaeter per Tray/Hotkey, zeigte showMainWindow es mit SW_SHOW in NORMALgroesse,
// und die maximierte Ansicht war weg (User-Befund: "kommt nach Neustart nicht im Vollbild").
// Darum den gespeicherten Zustand beim ERSTEN Zeigen nachziehen - danach nicht mehr, sonst
// wuerde ein bewusst verkleinertes Fenster bei jedem Tray-Oeffnen wieder aufgerissen.
static bool g_startMaximized = false;
static bool g_mainShownOnce = false;
static void showMainWindow() {
    // Diagnose "schwarzes Fenster nach --minimized-Autostart": dieselbe Fehlerklasse wie
    // beim Tuersteher-Fenster (WebView2 entsteht gegen ein noch verstecktes Hostfenster
    // und bleibt danach unsichtbar, auch wenn das Fenster spaeter gezeigt wird). Erst
    // messen statt vermuten.
    if (g_controller) {
        BOOL visBefore = FALSE; g_controller->get_IsVisible(&visBefore);
        bcLogStream("show-main: WebView2 sichtbar VOR ShowWindow=" + std::to_string(visBefore ? 1 : 0));
    }
    HWND fg = GetForegroundWindow();
    if (fg && fg != g_hwnd && fg != g_osdHwnd) g_prevGameHwnd = fg;   // merken, wem wir den Fokus nehmen
    if (!g_mainShownOnce && g_startMaximized && !IsIconic(g_hwnd)) ShowWindow(g_hwnd, SW_MAXIMIZE);   // erstes Zeigen nach --minimized-Autostart
    else if (IsIconic(g_hwnd)) ShowWindow(g_hwnd, SW_RESTORE);
    else ShowWindow(g_hwnd, SW_SHOW);
    g_mainShownOnce = true;
    // Fix: WebView2 entsteht bei --minimized-Autostart gegen ein noch verstecktes
    // Hostfenster (der Controller wird VOR dem ersten ShowWindow erzeugt) und bleibt
    // danach unsichtbar - ShowWindow auf das Hostfenster zieht das NICHT automatisch
    // nach. Sichtbarkeit + Flaeche hier explizit nachziehen (gleicher Fund/Fix wie beim
    // Tuersteher-Fenster).
    if (g_controller) { placeWebView(g_hwnd); g_controller->put_IsVisible(TRUE); }
    // Geometrie-Beweis ins Log: bei "Fenster ist abgeschnitten" muss die Messung aus
    // der ECHTEN Sitzung kommen - von aussen (anderer Desktop, gesperrter Bildschirm)
    // ist sie nicht zuverlaessig zu bekommen.
    {
        RECT wr{}, cr{}; GetWindowRect(g_hwnd, &wr); GetClientRect(g_hwnd, &cr);
        POINT co{ 0, 0 }; ClientToScreen(g_hwnd, &co);
        MONITORINFO mi{ sizeof(mi) }; GetMonitorInfoW(MonitorFromWindow(g_hwnd, MONITOR_DEFAULTTONEAREST), &mi);
        bcLogStream("show-main: zoom=" + std::to_string(IsZoomed(g_hwnd) ? 1 : 0)
            + " fenster=" + std::to_string(wr.left) + "," + std::to_string(wr.top) + "-" + std::to_string(wr.right) + "," + std::to_string(wr.bottom)
            + " client=" + std::to_string(co.x) + "," + std::to_string(co.y) + "-" + std::to_string(co.x + cr.right) + "," + std::to_string(co.y + cr.bottom)
            + " arbeit=" + std::to_string(mi.rcWork.left) + "," + std::to_string(mi.rcWork.top) + "-" + std::to_string(mi.rcWork.right) + "," + std::to_string(mi.rcWork.bottom));
    }
    // Echtes Nach-vorn-Holen (hebt die Foreground-Sperre per AttachThreadInput auf - sonst blinkt
    // das Fenster nur in der Taskleiste und bleibt ohne Fokus).
    forceForeground(g_hwnd);
    // Fallback: Vollbild-Spiel mit Input-Besitz blockt selbst das noch. Dann per synthetischem
    // Alt-Tipp entsperren + nochmal erzwingen.
    if (GetForegroundWindow() != g_hwnd) {
        keybd_event(VK_MENU, 0, 0, 0); keybd_event(VK_MENU, 0, KEYEVENTF_KEYUP, 0);
        forceForeground(g_hwnd); ShowWindow(g_hwnd, SW_SHOW);
    }
    // Fokus INS WebView2 setzen: Chromium liefert Gamepad-Input (navigator.getGamepads) nur bei
    // Dokument-Fokus (und die UI-Navigation prueft document.hasFocus()). Ohne das musste nach dem
    // Gamepad-Hotkey erst einmal mit der Maus in die UI geklickt werden.
    if (g_controller) g_controller->MoveFocus(COREWEBVIEW2_MOVE_FOCUS_REASON_PROGRAMMATIC);
    // ABER: SetForegroundWindow/der Aktivierungswechsel ist ASYNCHRON - das MoveFocus oben laeuft oft,
    // bevor das Fenster wirklich vorne ist, und der Dokument-Fokus greift dann nicht (genau der
    // "erst nach Mausklick"-Bug). Darum den Fokus kurz danach nochmal holen, wenn der Wechsel durch ist.
    SetTimer(g_hwnd, TIMER_REFOCUS, 80, nullptr);
    deliverPendingUpdate();   // wartende Update-Meldung JETZT sichtbar zustellen (Fenster ist offen)
}
static ULONGLONG g_mainShownTick = 0;   // wann showMainWindow zuletzt lief (Foreground-Nachlauf ueberbruecken)
static void toggleMainWindow() {
    // Klemme bei schnellem Hotkey-Toggeln (Gamepad/Tastatur, schon in der Electron-Version): die
    // Richtung wurde aus GetForegroundWindow()==g_hwnd entschieden, aber der Vordergrund LAEUFT dem
    // Zeigen nach (SetForegroundWindow/Alt-Tipp sind asynchron). Ein schneller Zweitdruck sah dann
    // "sichtbar, aber nicht vorne" -> zeigte statt zu verstecken -> Fenster liess sich nicht schliessen.
    // Fix: gerade selbst gezeigt (< 700 ms) zaehlt als "vorne". Das erhaelt zugleich das gewuenschte
    // Verhalten "hinter dem Spiel sichtbar -> Hotkey holt nach vorne" fuer spaetere Druecke.
    bool shown = IsWindowVisible(g_hwnd) && !IsIconic(g_hwnd);
    bool fg = (GetForegroundWindow() == g_hwnd);
    bool ours = fg || (g_mainShownTick && GetTickCount64() - g_mainShownTick < 700);
    if (shown && ours) {
        restoreGameFocus();   // ERST dem Spiel den Vordergrund sauber zurueckgeben, DANN verstecken
        ShowWindow(g_hwnd, SW_HIDE);
        g_mainShownTick = 0;
    } else {
        showMainWindow();
        g_mainShownTick = GetTickCount64();
    }
}
// --- Gamepad-Hotkeys (nativer XInput-Poll wie Electrons pollNativeHotkeys: laeuft
// fokusunabhaengig, auch waehrend ein Spiel im Vordergrund ist) ---
#define TIMER_XINPUT 108
// Hotkey-Poll laeuft in einem EIGENEN Thread (nicht mehr im UI-Timer): so hungert die schwere
// Toggle-Arbeit (showOsd/Broker-Init, DComp-Commit, WebView2) den Eingabe-Poll nicht mehr aus.
// Der Poll-Thread erkennt nur die Flanke und schickt das Kommando (WM_HOTKEY_CMD) an den UI-Thread;
// selbst wenn die UI kurz beschaeftigt ist, landen die Druecke in der Nachrichten-Queue statt
// verloren zu gehen. Genau das war die Ursache fuer "schnelles Toggeln kommt nicht an": Poll und
// Toggle teilten sich den UI-Thread, der Toggle blockierte den Poll (nicht-deterministisch).
#define WM_HOTKEY_CMD (WM_APP + 7)
enum { HKC_MAIN = 1, HKC_OSD = 2, HKC_OSDEDIT = 3, HKC_AB = 4, HKC_STREAM = 5, HKC_ANALYZE = 6, HKC_PROF = 7, HKC_MIC = 8 };
static void toggleOsdSetting();   // (unten definiert)
static void analyzeToggle();      // Ruckler-Blackbox: Messung an/aus (unten definiert)
static void showAnalyzeOsd(bool on);                                   // Analyse-Overlay (unten)
static void applyAnalyzeOsdConfig();                                   // Groesse/Deckkraft/Ecke (unten)
static void anMakeChildrenClickThrough();                              // Click-Through nachziehen (unten)
static void sendToAnalyzeOsd(const std::string& channel, const json& payload);   // dito
static void setOsdEditMode(bool on);
// Standard-Gamepad-API-Index -> XINPUT_GAMEPAD-Pruefung (Masken 1:1 aus main.js XI_MASK)
static bool xiButtonDown(const XINPUT_GAMEPAD& g, int idx) {
    switch (idx) {
    case 0: return (g.wButtons & 0x1000) != 0; case 1: return (g.wButtons & 0x2000) != 0;
    case 2: return (g.wButtons & 0x4000) != 0; case 3: return (g.wButtons & 0x8000) != 0;
    case 4: return (g.wButtons & 0x0100) != 0; case 5: return (g.wButtons & 0x0200) != 0;
    case 6: return g.bLeftTrigger > 40;        case 7: return g.bRightTrigger > 40;
    case 8: return (g.wButtons & 0x0020) != 0; case 9: return (g.wButtons & 0x0010) != 0;
    case 10: return (g.wButtons & 0x0040) != 0; case 11: return (g.wButtons & 0x0080) != 0;
    case 12: return (g.wButtons & 0x0001) != 0; case 13: return (g.wButtons & 0x0002) != 0;
    case 14: return (g.wButtons & 0x0004) != 0; case 15: return (g.wButtons & 0x0008) != 0;
    }
    return false;
}
// Zustand aller 4 Plaetze, EINMAL pro Tick geholt.
// Wichtig: XInputGetState auf einen LEEREN Platz stoesst jedes Mal eine komplette
// Geraete-Neuermittlung an - Microsoft rat ausdruecklich davon ab, das haeufig zu tun.
// Vorher wurden alle 4 Plaetze 25x/s abgefragt (~100 Durchlaeufe/s am HID-Stack), was
// per Bluetooth angebundene Controller aus der Verbindung warf: sie fielen nach Sekunden
// weg und kamen erst nach dem Beenden von Lumora zur Ruhe. Verbundene Plaetze werden
// weiter jeden Tick gelesen (Hotkeys bleiben unmittelbar), leere nur alle 2 s geprueft.
struct PadSlot { bool on = false; XINPUT_STATE st{}; ULONGLONG nextProbe = 0, since = 0; };
static PadSlot g_pads[4];
// Leere Plaetze werden NICHT mehr zyklisch angetastet - jede XInputGetState-Abfrage auf
// einen leeren Platz stoesst die komplette Geraete-Neuermittlung an und warf den Xbox-
// Controller am Wireless-Dongle direkt nach dem Reconnect wieder raus (User-Befund:
// "verbindet sich fuer eine Sekunde, dann sofort weg", bis Lumora beendet wurde).
// Probe-Zeitpunkt: FRUEHER galt "2 s Ruhe nach dem LETZTEN WM_DEVICECHANGE" - waehrend
// des Verbindungsaufbaus feuern aber MEHRERE dieser Meldungen kurz hintereinander, jede
// schob die Frist neu an -> Lumora reagierte erst mehrere Sekunden nach dem Einschalten
// (User-Befund 2026-07-27). Jetzt: Frist laeuft ab der ERSTEN Meldung eines Schubs
// (nicht verlaengerbar), erster Probe-Durchlauf nach 750 ms, und falls der Controller da
// noch mitten im Handshake ist (kein Pad gefunden), genau EIN Nachversuch 2 s spaeter.
// Damit bleiben es maximal zwei einmalige Abfragen pro Einschaltvorgang - weiterhin
// KEIN zyklisches Antasten leerer Plaetze (das war der Reconnect-Killer-Kontext).
static std::atomic<ULONGLONG> g_padProbeAt{ 0 };
static std::atomic<int> g_padProbesLeft{ 0 };
static void padPoll() {
    ULONGLONG now = GetTickCount64();
    bool probeNow = g_padProbesLeft.load() > 0 && now >= g_padProbeAt.load();
    for (DWORD i = 0; i < 4; ++i) {
        PadSlot& p = g_pads[i];
        if (!p.on && !probeNow) continue;   // leere Plaetze ausserhalb des einen Probe-Durchlaufs ganz in Ruhe lassen
        XINPUT_STATE st{};
        bool on = XInputGetState(i, &st) == ERROR_SUCCESS;
        if (on) p.st = st;
        if (on != p.on) {
            std::string ago = p.since ? (" nach " + std::to_string((now - p.since) / 1000) + "s") : "";
            bcLogStream("pad: Platz " + std::to_string(i) + (on ? " verbunden" : " WEG") + ago
                // g_feeding ist die Wahrheit ueber "Bruecke laeuft". Vorher stand hier nur
                // g_vigemSlot - der ist -1, wenn ViGEm den Platz nicht meldet, und das las
                // sich faelschlich als "virtuelles Pad: aus", obwohl es lief.
                + " (Bruecke: " + (lubridge::g_feeding.load() ? "AN" : "aus")
                + ", virtueller Platz: " + (lubridge::g_vigemSlot.load() >= 0
                    ? std::to_string(lubridge::g_vigemSlot.load()) : "unbekannt") + ")");
            p.on = on; p.since = now;
        }
    }
    if (probeNow) {
        bool anyOn = g_pads[0].on || g_pads[1].on || g_pads[2].on || g_pads[3].on;
        if (anyOn) g_padProbesLeft = 0;                                  // gefunden - fertig
        else { int left = g_padProbesLeft.load() - 1; g_padProbesLeft = left;
               if (left > 0) g_padProbeAt = now + 1200; }                // Handshake lief evtl. noch: EIN Nachversuch
    }
}
// Kombi auf irgendeinem der 4 XInput-Slots vollstaendig gedrueckt? (nutzt den Tick-Zustand)
static bool gamepadComboDown(const json& combo) {
    if (!combo.is_array() || combo.empty()) return false;
    for (DWORD slot = 0; slot < 4; ++slot) {
        if ((LONG)slot == lubridge::g_vigemSlot.load()) continue;   // eigenes virtuelles Pad: gemappte Eingaben duerfen keine Hotkeys ausloesen
        if (!g_pads[slot].on) continue;
        const XINPUT_STATE& st = g_pads[slot].st;
        bool all = true;
        for (auto& b : combo) { if (!b.is_number_integer() || !xiButtonDown(st.Gamepad, b.get<int>())) { all = false; break; } }
        if (all) return true;
    }
    return false;
}
// Tastatur-Hotkeys: fokusunabhaengiger GetAsyncKeyState-Poll (wie main.js
// pollNativeHotkeys) - greift auch im Vollbild-Spiel, wo RegisterHotKey/globaler
// Shortcut vom Spiel/UIPI abgefangen wird. Die Liste baut rebuildKbHotkeys().
struct KbHotkey { UINT vk; bool alt, ctrl, shift; std::function<void()> action; bool down; };
static std::vector<KbHotkey> g_kbHotkeys;
static std::mutex g_kbMx;
static std::string g_anHotkeyTxt;   // aktiver Mess-Hotkey fuers Analyse-OSD ("" = aus/ungueltig), unter g_kbMx
// Nur einen EINZELNEN XInput-Leseaussetzer (1 Tick = 40 ms) einer GEHALTENEN Kombi ueberbruecken,
// damit ein Glitch waehrend des Haltens keine zweite Umschaltung ausloest. Frueher 150 ms - das
// verschluckte aber jeden bewussten schnellen Wiederholdruck innerhalb von 150 ms (Ursache des
// "blockiert bei zu schnellem Gamepad-Toggeln", gemessen im Log als GESCHLUCKT(bruecke)).
// Bei 125-Hz-Abtastung (8 ms/Tick) reichen 40 ms locker fuer mehrere ausgefallene Lesevorgaenge einer
// GEHALTENEN Kombi; gleichzeitig bleiben echte schnelle Wiederholdrucke ab ~48 ms frei (~20/s, schneller
// als ein Mensch bewusst toggelt). Frueher 150/80 ms - das verschluckte zusammen mit dem groben 40-ms-Takt
// schnelles Gamepad-Toggeln (Kombi nie im selben Abtastfenster beisammen -> gar keine Flanke).
static const ULONGLONG GP_RELEASE_MS = 40;
static bool g_gpMainWas = false, g_gpOsdWas = false, g_gpAnalyzeWas = false, g_gpAbWas = false, g_gpProfWas = false;
static ULONGLONG g_gpMainSeen = 0, g_gpOsdSeen = 0, g_gpAnalyzeSeen = 0, g_gpAbSeen = 0, g_gpProfSeen = 0;
// --- Hotkeys je Vordergrund-Programm aussetzen (Einstellung "hotkeyPauseExes") -------
// Anlass: Virtual Pinball (und aehnliche Spiele) belegen genau die Tasten, aus denen
// Hotkey-Kombis meist bestehen - ein Tastendruck im Spiel loeste ungewollt Lumora-
// Aktionen aus. Die Loesung sitzt HIER zentral, weil sowohl die Gamepad-Kombis als
// auch der Tastatur-Poll (unten in derselben Funktion) durch diesen einen Tick laufen.
static std::string foregroundExeNameLow(HWND fg) {
    if (!fg) return "";
    DWORD pid = 0; GetWindowThreadProcessId(fg, &pid);
    if (!pid) return "";
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) return "";
    wchar_t buf[MAX_PATH]; DWORD n = MAX_PATH;
    std::string out;
    if (QueryFullProcessImageNameW(h, 0, buf, &n) && n > 0) {
        std::wstring full(buf, n);
        size_t p = full.find_last_of(L"\\/");
        std::wstring base = (p == std::wstring::npos) ? full : full.substr(p + 1);
        out = narrow(base);
        for (auto& c : out) c = (char)tolower((unsigned char)c);
    }
    CloseHandle(h);
    return out;
}
// Vergleich OHNE ".exe"-Endung auf beiden Seiten - der Nutzer soll die Endung in der
// Einstellung weglassen duerfen, ohne dass die Kombi lautlos nie greift.
static std::string stripExeSuffix(std::string n) {
    if (n.size() > 4 && _stricmp(n.c_str() + n.size() - 4, ".exe") == 0) n.resize(n.size() - 4);
    return n;
}
static bool hotkeysPausedFor(std::string fgExeLow, const json& settings) {
    if (fgExeLow.empty()) return false;
    std::string liste = jv(settings, "hotkeyPauseExes", std::string());
    if (liste.empty()) return false;
    // Klein schreiben statt vom Aufrufer zu verlangen - foregroundExeNameLow liefert zwar
    // immer schon Kleinbuchstaben, aber die Funktion soll auch robust bleiben, wenn sie
    // (z.B. in einem Test) direkt mit einem Rohwert aufgerufen wird.
    for (auto& c : fgExeLow) c = (char)tolower((unsigned char)c);
    const std::string ziel = stripExeSuffix(fgExeLow);
    size_t start = 0;
    while (start <= liste.size()) {
        size_t komma = liste.find(',', start);
        std::string tok = liste.substr(start, komma == std::string::npos ? std::string::npos : komma - start);
        size_t a = tok.find_first_not_of(" \t");
        if (a != std::string::npos) {
            size_t b = tok.find_last_not_of(" \t");
            tok = tok.substr(a, b - a + 1);
            for (auto& c : tok) c = (char)tolower((unsigned char)c);
            if (stripExeSuffix(tok) == ziel) return true;
        }
        if (komma == std::string::npos) break;
        start = komma + 1;
    }
    return false;
}
static void xinputTick() {   // 125 Hz; Flanke = einmal ausloesen pro Druck
    padPoll();   // EINE Abfrage pro Platz und Tick (leere Plaetze nur alle 2 s)
    ULONGLONG now = GetTickCount64();
    // Settings NICHT 125x/s von der Platte lesen (I/O + Kollision mit writeFile beim Toggeln):
    // die Hotkey-Kombis aendern sich selten -> alle 200 ms cachen reicht (Aenderung greift <=200ms).
    static json s_cached; static ULONGLONG s_cachedAt = 0;
    if (now - s_cachedAt > 200 || s_cached.is_null()) {
        json fresh = loadSettings();   // bei Teil-Lesung (gleichzeitiger writeFile) liefert das {} -> alten Cache behalten
        if (!fresh.empty()) { s_cached = fresh; s_cachedAt = now; }
        else if (s_cached.is_null()) { s_cached = fresh; s_cachedAt = now; }   // Erststart: noch nichts im Cache
    }
    const json& s = s_cached;
    // Vordergrund-Programm nur bei WECHSEL neu abfragen (OpenProcess/QueryFullProcessImageName
    // 125x/s waeren unnoetiger Aufwand) - der HWND-Vergleich selbst ist praktisch kostenlos.
    static HWND s_hkFgWnd = nullptr; static std::string s_hkFgExe;
    HWND fgNow = GetForegroundWindow();
    if (fgNow != s_hkFgWnd) { s_hkFgWnd = fgNow; s_hkFgExe = foregroundExeNameLow(fgNow); }
    const bool hkPaused = hotkeysPausedFor(s_hkFgExe, s);
    // 1) Gamepad-Kombis (XInput) mit Release-Debounce gegen Read-Aussetzer.
    bool rawM = gamepadComboDown(jv(s, "gamepadHotkey", json::array()));
    if (rawM) g_gpMainSeen = now;
    bool m = rawM || (g_gpMainSeen && now - g_gpMainSeen < GP_RELEASE_MS);
    bool rawO = gamepadComboDown(jv(s, "gamepadOsdHotkey", json::array()));
    if (rawO) g_gpOsdSeen = now;
    bool o = rawO || (g_gpOsdSeen && now - g_gpOsdSeen < GP_RELEASE_MS);
    bool rawA = gamepadComboDown(jv(s, "gamepadAnalyzeHotkey", json::array()));
    if (rawA) g_gpAnalyzeSeen = now;
    bool a = rawA || (g_gpAnalyzeSeen && now - g_gpAnalyzeSeen < GP_RELEASE_MS);
    bool rawB = gamepadComboDown(jv(s, "gamepadAbHotkey", json::array()));   // Afterburner-OSD (RTSS) ein/aus
    if (rawB) g_gpAbSeen = now;
    bool ab = rawB || (g_gpAbSeen && now - g_gpAbSeen < GP_RELEASE_MS);
    bool rawP = gamepadComboDown(jv(s, "gamepadOsdProfHotkey", json::array()));   // naechstes PlainOSD-Profil
    if (rawP) g_gpProfSeen = now;
    bool pr = rawP || (g_gpProfSeen && now - g_gpProfSeen < GP_RELEASE_MS);
    // Zustand IMMER nachziehen, auch waehrend pausiert ist (g_gpMainWas etc.) - sonst
    // loest ein Tastendruck, der WAEHREND des Spielens gehalten wurde, beim Zurueckwechseln
    // zu Lumora eine nachtraegliche Flanke aus. Nur das AUSLOESEN wird unterdrueckt.
    if (m && !g_gpMainWas && !hkPaused) PostMessageW(g_hwnd, WM_HOTKEY_CMD, HKC_MAIN, 0);
    if (o && !g_gpOsdWas && !hkPaused) PostMessageW(g_hwnd, WM_HOTKEY_CMD, HKC_OSD, 0);
    if (a && !g_gpAnalyzeWas && !hkPaused) PostMessageW(g_hwnd, WM_HOTKEY_CMD, HKC_ANALYZE, 0);
    if (ab && !g_gpAbWas && !hkPaused) PostMessageW(g_hwnd, WM_HOTKEY_CMD, HKC_AB, 0);
    if (pr && !g_gpProfWas && !hkPaused) PostMessageW(g_hwnd, WM_HOTKEY_CMD, HKC_PROF, 0);
    g_gpMainWas = m; g_gpOsdWas = o; g_gpAnalyzeWas = a; g_gpAbWas = ab; g_gpProfWas = pr;
    // 1b) Controller-Zustand an die UI pushen (~30 Hz, nur bei sichtbarem Fenster).
    // Die UI darf navigator.getGamepads NICHT mehr benutzen: allein die Registrierung
    // von gamepadconnected-Listenern startet Chromiums Gamepad-Monitor im Browser-
    // prozess, dessen Dauerpoll der leeren XInput-Plaetze den Xbox-Controller am
    // Wireless-Dongle nach jedem Reconnect sofort wieder rauswarf (per Diagnose-
    // Bisektion bewiesen: about:blank/gestubbte Listener ok, echte UI kaputt).
    {
        static ULONGLONG lastPush = 0; static bool wasConn = false;
        if (now - lastPush >= 33) {
            lastPush = now;
            int slot = -1;
            for (DWORD i = 0; i < 4; ++i) if (g_pads[i].on && (LONG)i != lubridge::g_vigemSlot.load()) { slot = (int)i; break; }
            bool conn = slot >= 0;
            // Verbindungs-UEBERGAENGE immer melden (echter Geraetezustand, unabhaengig von der
            // Fenster-Sichtbarkeit - sonst meldet die UI bei jedem Einblenden faelschlich
            // "Controller verbunden"); nur der 30-Hz-Datenstrom pausiert bei verstecktem Fenster.
            if (conn != wasConn) { wasConn = conn; sendToUi("gp-state", conn
                ? json{ {"connected", true}, {"buttons", json::array()}, {"axes", { 0.0, 0.0, 0.0, 0.0 }} }
                : json{ {"connected", false} }); }
            if (conn && g_hwnd && IsWindowVisible(g_hwnd)) {
                const XINPUT_GAMEPAD& g = g_pads[slot].st.Gamepad;
                json btns = json::array();
                for (int bi = 0; bi <= 15; ++bi) btns.push_back(xiButtonDown(g, bi));
                json ax = { g.sThumbLX / 32767.0, -(g.sThumbLY / 32767.0), g.sThumbRX / 32767.0, -(g.sThumbRY / 32767.0) };
                sendToUi("gp-state", { {"connected", true}, {"buttons", btns}, {"axes", ax} });
            }
        }
    }
    // 2) Tastatur-Hotkeys (steigende Flanke, EXAKTE Modifier wie main.js).
    std::lock_guard<std::mutex> lk(g_kbMx);
    if (!g_kbHotkeys.empty()) {
        auto dn = [](int vk) { return (GetAsyncKeyState(vk) & 0x8000) != 0; };
        bool alt = dn(VK_MENU), ctrl = dn(VK_CONTROL), shift = dn(VK_SHIFT);
        for (auto& h : g_kbHotkeys) {
            bool on = dn((int)h.vk) && h.alt == alt && h.ctrl == ctrl && h.shift == shift;
            // Wie bei den Gamepad-Kombis: h.down wird IMMER nachgezogen, nur das Ausloesen
            // wird gesperrt - sonst zaehlt eine Taste, die schon waehrend des Spielens
            // gedrueckt gehalten wurde, als frische Flanke, sobald Lumora wieder vorn ist.
            if (on && !h.down && !hkPaused) h.action();
            h.down = on;
        }
    }
}
// Poll-Thread: laeuft konstant mit ~125 Hz, UNABHAENGIG von der UI-Last. So kann die schwere
// Toggle-Arbeit (auf dem UI-Thread via WM_HOTKEY_CMD) den Eingabe-Poll nicht mehr aushungern -
// Flanken werden gepostet, nicht verloren. (Vorher lief xinputTick im UI-Timer und stand still,
// solange ein Toggle den UI-Thread blockierte -> "schnelles Toggeln kommt nicht an".)
static std::atomic<bool> g_hotkeyRun{ false };
static std::thread g_hotkeyThread;
static void startHotkeyPollThread() {
    if (g_hotkeyRun.exchange(true)) return;   // laeuft bereits
    // Start-Probe: beim App-Start bereits eingeschaltete Controller einmal einsammeln
    // (danach loest nur noch WM_DEVICECHANGE einen weiteren Einzel-Durchlauf aus).
    g_padProbeAt = GetTickCount64();
    g_padProbesLeft = 1;
    g_hotkeyThread = fadenStart([]() {
        while (g_hotkeyRun.load()) { xinputTick(); Sleep(8); }
    });
}
static void stopHotkeyPollThread() {
    if (!g_hotkeyRun.exchange(false)) return;
    if (g_hotkeyThread.joinable()) g_hotkeyThread.join();
}
// IP-Wechsel-Watcher (5-min-Tick, 1:1 aus main.js bcIpWatchTick): DSL-Zwangstrennung/
// IP-Wechsel mitten im Stream nachziehen (mtx-Config, Portfreigaben, Links, Roster) +
// IPv6-Pinhole-12h-Erneuerung (24h-Lease) + IPv4-Lease-Erneuerung (Freigaben laufen nach 1 h ab,
// Erneuerung nach 30 min). Laeuft im Worker (SOAP blockiert nicht), nie doppelt (g_ipWatchBusy).
// Angeglichen an die Router-Phase: Vergleich gegen die zuletzt GESEHENEN Rohadressen (vorher gegen
// streamLastHosts = die gefilterte, erreichbare Liste -> ein toter Weg galt alle 5 min als "Wechsel"),
// Carrier-NAT-Erkennung, Hairpin-Pruefung, Freigaben nur ohne Carrier-NAT, Link nur bei Erfolg,
// Pinholes VOR der Messung, Ergebnis nur fuer die eigene Stream-Sitzung (gen).
// Steht hinter dem Gruppen-Modul, weil es bcShareUrl/groupSelfEntry/g_watchCode nutzt.
static std::atomic<bool> g_ipWatchBusy{ false };
static void bcIpWatchWork(unsigned gen) {
    auto lebt = [&]() { return g_bcGen.load() == gen && bcActive(); };
    std::string routerIp = luupnp::getExternalIp();
    std::string ip = bcStunIPv4(); if (ip.empty()) ip = routerIp;   // wie in der Router-Phase: Internet-Sicht, nicht Router-WAN
    std::string ip6 = luupnp::publicIPv6();
    if (ip.empty() && ip6.empty()) return;   // gerade kein Netz -> nichts anfassen
    json s = loadSettings();
    bool forceV6 = jv(s, "streamForceIPv6", false);
    std::string lastV4, lastV6; ULONGLONG pinAt = 0, v4At = 0; bool v4Mapped = false;
    { BC_LOCK; if (g_bcGen.load() != gen) return; lastV4 = g_bcLastRawV4; lastV6 = g_bcLastRawV6; pinAt = g_bcPinholeSetAt; v4At = g_bcV4MappedAt; v4Mapped = g_bcV4Mapped; }
    ULONGLONG now = GetTickCount64();
    // Eine kurz leere Antwort (STUN/UPnP-Aussetzer) ist kein Wechsel - nur neue, nicht leere Adressen zaehlen.
    bool changed = (!ip.empty() && ip != lastV4) || (!ip6.empty() && ip6 != lastV6);
    bool renewPinholes = !ip6.empty() && pinAt > 0 && now - pinAt > 12ull * 3600 * 1000;
    bool renewV4 = v4Mapped && v4At > 0 && now - v4At > 1800ull * 1000;
    // Zertifikat laeuft waehrend eines langen Streams ab: rechtzeitig erneuern (hoechstens stuendlich versuchen)
    if (!changed && jv(s, "streamHttps", false) && now - g_tlsErneuertAt.load() > 3600ull * 1000) {
        bool faellig = false;
        {
            std::lock_guard<std::mutex> lk(g_tlsMx);
            for (TlsSlot* t : { &g_tls4, &g_tls6 }) if (t->info.ctx && t->info.notAfter - lucert::unixNow() < 12 * 3600) faellig = true;
        }
        if (faellig && lebt()) {
            g_tlsErneuertAt = now;
            bcLogStream("tls: Zertifikat laeuft bald ab - wird erneuert");
            json st = bcSnapshot();
            bcTlsAnwenden(gen, forceV6 ? std::string() : lastV4, jv(st, "reachV4", false), lastV6, jv(st, "reachV6", false));
        }
    }
    if (!changed && !renewPinholes && !renewV4) return;
    if (!lebt()) return;
    bool cgn = !ip.empty() && (bcIsCgnRange(routerIp) || (!routerIp.empty() && routerIp != ip));
    if (!changed) {   // nur Erneuerung - Links, Raum und Messung bleiben
        if (renewV4 && !cgn) { bool t = false, u = false; bcMapV4(gen, t, u); bcLogStream(std::string("ipwatch: IPv4-Freigabe erneuert (tcp=") + (t ? "ok" : "nein") + " udp=" + (u ? "ok" : "nein") + ")"); }
        if (renewPinholes) {
            std::vector<std::string> alt; { BC_LOCK; if (g_bcGen.load() != gen) return; alt.swap(g_bcPinholeIds); }
            for (auto& id : alt) luupnp::deletePinhole(id);
            std::vector<std::string> ids; bool ok = bcAddPinholes(ip6, ids); bcAdoptPinholes(gen, ids, ok);
            bcLogStream("ipwatch: IPv6-Pinholes erneuert");
        }
        return;
    }
    bcLogStream("ipwatch: oeffentliche Adresse geaendert");
    // Nur die geaenderte Adresse faellt auf http zurueck, bis bcTlsAnwenden ihr Zertifikat hat (sonst leitete der
    // Server die Messung auf https um). Die unveraenderte behaelt Zertifikat und https-Link durchgehend.
    bool tls4 = false, tls6 = false;
    {
        std::lock_guard<std::mutex> anw(g_tlsAnwMx); std::lock_guard<std::mutex> lk(g_tlsMx);
        if (!lebt()) return;
        tls4 = g_tls4.cred && !ip.empty() && g_tls4.info.ip == ip;
        tls6 = g_tls6.cred && !ip6.empty() && g_tls6.info.ip == ip6;
        g_streamSrv.setTls(tls4 ? g_tls4.cred : nullptr, tls6 ? g_tls6.cred : nullptr);
    }
    if (cgn) { bcDeadAdd(ip); if (!routerIp.empty()) bcDeadAdd(routerIp); }
    // IPv4: Hairpin-Pruefung wie in der Router-Phase (andere eigene Instanz unter der neuen Adresse?)
    bool v4Occupied = false, tcpOk = false, udpOk = false;
    if (!forceV6 && !cgn && !ip.empty()) {
        auto r = luart::httpGet("http://" + ip + ":" + std::to_string(BROADCAST_PORT) + "/instanz", L"", 1500);
        if (r.status == 301) r = luart::httpGet("https://" + ip + ":" + std::to_string(BROADCAST_PORT) + "/instanz", L"", 1500);
        json j = json::parse(r.body, nullptr, false);
        if (r.status == 200 && j.is_object() && ((j.contains("ktoolz") && j["ktoolz"] == true) || (j.contains("lumora") && j["lumora"] == true))
            && j.contains("id") && j["id"].is_string() && j["id"].get<std::string>() != instanzId()) v4Occupied = true;
        if (!v4Occupied && lebt()) bcMapV4(gen, tcpOk, udpOk);
    }
    // IPv6: Pinholes fuer die neue Adresse VOR der Messung (vorher erst danach -> Messung sah keine Freigabe)
    bool v6Ok = false;
    if (!ip6.empty() && lebt()) {
        std::vector<std::string> alt; { BC_LOCK; if (g_bcGen.load() == gen) alt.swap(g_bcPinholeIds); }
        for (auto& id : alt) luupnp::deletePinhole(id);
        std::vector<std::string> ids; v6Ok = bcAddPinholes(ip6, ids); bcAdoptPinholes(gen, ids, v6Ok);
        bcLogStream("ipwatch: IPv6-Pinholes neu gesetzt");
    }
    if (!lebt()) return;
    { BC_LOCK; if (g_bcGen.load() == gen) { if (!ip.empty()) g_bcLastRawV4 = ip; if (!ip6.empty()) g_bcLastRawV6 = ip6; } }
    std::string l4 = (tcpOk && udpOk && !ip.empty()) ? ((tls4 ? "https://" : "http://") + ip + ":" + std::to_string(BROADCAST_PORT) + "/") : "";
    std::string l6 = (v6Ok && !ip6.empty()) ? ((tls6 ? "https://[" : "http://[") + ip6 + "]:" + std::to_string(BROADCAST_PORT) + "/") : "";
    if (!bcSetIfGen(gen, { {"linkV4", l4}, {"linkV6", l6} })) return;
    if (bcHasWatchCode()) bcRoomSyncSelf();
    else if (!l4.empty() || !l6.empty()) bcRegisterWatchLink();
    // Neue Adresse -> Erreichbarkeit neu messen (wie in der Router-Phase); ein tot gewordener Weg
    // verschwindet aus Link, Raum und Anzeige, statt Zuschauer ins Leere laufen zu lassen.
    int p4 = -1, p6 = -1;
    if (!l4.empty() || !l6.empty()) bcProbeOutside(p4, p6);
    if (cgn) p4 = 0;
    if (!lebt()) return;
    bool r4 = !l4.empty() && p4 != 0, r6 = !l6.empty() && p6 != 0;
    if (!r4) l4 = "";
    if (!r6) l6 = "";
    json patch = { {"linkV4", l4}, {"linkV6", l6}, {"reachV4", r4}, {"reachV6", r6}, {"cgn", cgn},
                   {"internet", r4 || r6}, {"ipv6Only", !r4 && r6}, {"noInbound", cgn && !r6} };
    std::string su = (r4 || r6) ? bcShareUrl() : std::string();
    patch["link"] = !su.empty() ? su : (!l4.empty() ? l4 : (!l6.empty() ? l6 : (!ip.empty() ? "http://" + ip + ":" + std::to_string(BROADCAST_PORT) + "/" : std::string())));
    if (!bcSetIfGen(gen, patch)) return;
    if ((p4 == 0 || p6 == 0) && bcHasWatchCode()) bcRoomSyncSelf();   // toten Weg sofort aus dem Raum nehmen
    if (jv(s, "streamHttps", false) && lebt()) bcTlsAnwenden(gen, forceV6 ? std::string() : ip, r4, ip6, r6);
    // ICE-Hosts fuer den Relay: nur Adressen, die nicht als unerreichbar gemessen wurden
    std::vector<std::string> fresh, cur;
    if (!forceV6 && !ip.empty() && p4 != 0) fresh.push_back(ip);
    if (!ip6.empty() && p6 != 0) fresh.push_back(ip6);
    if (s.contains("streamLastHosts") && s["streamLastHosts"].is_array())
        for (auto& h : s["streamLastHosts"]) if (h.is_string()) cur.push_back(h.get<std::string>());
    if (!fresh.empty() && fresh != cur) {
        bcWriteMtxConfig(fresh);   // mediamtx-Hot-Reload
        bcPushIceConfig(fresh);    // nativer Relay: Push (Sessions bleiben verbunden)
        settingsAendern([&](json& s2) { json arr = json::array(); for (auto& h : fresh) arr.push_back(h); s2["streamLastHosts"] = arr; });   // ohne g_bcMx
    }
    auto pw = [](int p) { return p < 0 ? "unbekannt" : (p ? "ja" : "nein"); };
    bcLogStream(std::string("ipwatch: erreichbarkeit v4=") + pw(p4) + " v6=" + pw(p6) + (v4Occupied ? " (IPv4 belegt von anderer Instanz)" : "") + (cgn ? " (Carrier-NAT)" : ""));
    bcPushState();
    if (groupIsActive()) { groupPushState(); groupTickGuarded(); }   // ueber die Busy-Sperre, nie doppelt
}
static void bcIpWatchTick() {
    if (!bcActive() || bcBool("opening", true)) return;
    if (g_ipWatchBusy.exchange(true)) return;
    unsigned gen = g_bcGen.load();
    fadenStart([gen]() {
        try { bcIpWatchWork(gen); } catch (...) { bcLogStream("ipwatch: Ausnahme abgefangen"); }
        g_ipWatchBusy = false;
    }).detach();
}
static void createTray() {
    if (g_trayOn) return;
    g_nid = {}; g_nid.cbSize = sizeof(g_nid); g_nid.hWnd = g_hwnd; g_nid.uID = 1;
    g_nid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
    g_nid.uCallbackMessage = WM_SHELL_TRAY;
    { json s = loadSettings(); g_nid.hIcon = appIcon(s, GetSystemMetrics(SM_CXSMICON)); wcscpy_s(g_nid.szTip, appDisplayName(s).c_str()); }
    g_trayWanted = true;
    g_trayOn = Shell_NotifyIconW(NIM_ADD, &g_nid) != FALSE;
    if (g_trayOn) { if (g_trayRetries) bcLogStream("tray: Symbol angelegt (Versuch " + std::to_string(g_trayRetries + 1) + ")"); g_trayRetries = 0; KillTimer(g_hwnd, TIMER_TRAYRETRY); }
    else if (g_trayRetries < 40) {   // bis ~2 Minuten: Infobereich beim Autostart noch nicht bereit
        if (!g_trayRetries) bcLogStream("tray: NIM_ADD fehlgeschlagen (Fehler " + std::to_string(GetLastError()) + ") - versuche es erneut");
        ++g_trayRetries; SetTimer(g_hwnd, TIMER_TRAYRETRY, 3000, nullptr);
    } else bcLogStream("tray: Symbol nach 40 Versuchen nicht angelegt");
}
// Anzeigename + Icon auf Hauptfenster und Tray anwenden - beim Start und nach jedem
// Wechsel der aktiven Module (set-app-settings mit activeModules).
static void applyIdentity() {
    json s = loadSettings();
    writeFile(dataDir() + L"\\identity.json", appIdentityJson().dump(2));   // fuer get-app-identity-sync im Shim
    syncStartMenuShortcuts();
    std::wstring name = appDisplayName(s);
    if (g_hwnd) {
        SetWindowTextW(g_hwnd, name.c_str());
        SendMessageW(g_hwnd, WM_SETICON, ICON_SMALL, (LPARAM)appIcon(s, GetSystemMetrics(SM_CXSMICON)));
        SendMessageW(g_hwnd, WM_SETICON, ICON_BIG, (LPARAM)appIcon(s, GetSystemMetrics(SM_CXICON)));
    }
    if (g_trayOn) {
        g_nid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
        g_nid.hIcon = appIcon(s, GetSystemMetrics(SM_CXSMICON)); wcscpy_s(g_nid.szTip, name.c_str());
        Shell_NotifyIconW(NIM_MODIFY, &g_nid);
    }
}
static void destroyTray() {
    g_trayWanted = false; g_trayRetries = 0; KillTimer(g_hwnd, TIMER_TRAYRETRY);
    if (!g_trayOn) return;
    Shell_NotifyIconW(NIM_DELETE, &g_nid);
    g_trayOn = false;
}
// Tray-Balloon "Portfreigabe noetig" (Pendant zu Electrons Notification). Nur mit
// aktivem Tray-Icon; sonst zeigt die UI die Anleitung ohnehin (broadcastState.forwardHint).
// "Link automatisch kopieren, SOBALD er feststeht" (1:1 aus main.js bcMaybeCopyLink): beim
// Start-Klick der UI ('ui') bzw. Hotkey-Start ('hotkey') gemerkt; ausgeloest am ENDE der
// Router-Phase (nach der stream.php-Registrierung - Erfolg ODER Fehlschlag), denn der Link
// durchlaeuft zwei Stufen (roher IP-Link -> schoene stream.php-URL). Vorher zu kopieren
// gaebe dem Nutzer genau die falsche (rohe) Adresse.
// g_bcCopyPending ist oben (unter g_bcMx) definiert; hier nur Kopie unter Sperre, Zwischenablage/
// Balloon/UI-Nachricht ausserhalb.
static void bcMaybeCopyLink() {
    std::string mode, link;
    { BC_LOCK; if (g_bcCopyPending.empty()) return; mode = g_bcCopyPending; g_bcCopyPending.clear();
      auto it = g_bcState.find("link"); if (it != g_bcState.end() && it->is_string()) link = it->get<std::string>(); }
    if (link.empty()) return;
    if (mode == "hotkey") {
        // Nutzer ist im Spiel, UI unsichtbar -> Win32-Clipboard (fokus-unabhaengig) + Tray-Balloon.
        std::wstring wl(link.begin(), link.end());
        if (OpenClipboard(g_hwnd)) {
            EmptyClipboard();
            HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE, (wl.size() + 1) * sizeof(wchar_t));
            if (h) { memcpy(GlobalLock(h), wl.c_str(), (wl.size() + 1) * sizeof(wchar_t)); GlobalUnlock(h); SetClipboardData(CF_UNICODETEXT, h); }
            CloseClipboard();
        }
        if (g_trayOn) {
            NOTIFYICONDATAW n{}; n.cbSize = sizeof(n); n.hWnd = g_hwnd; n.uID = 1; n.uFlags = NIF_INFO;
            const bool en = uiLang() == L"en";
            wcscpy_s(n.szInfoTitle, en ? L"\U0001F4CB Stream link copied" : L"\U0001F4CB Stream-Link kopiert");
            wcscpy_s(n.szInfo, en ? L"Just paste it into a chat (Ctrl+V), e.g. in your Discord channel." : L"Einfach im Chat einfügen (Strg+V) – z. B. in deinem Discord-Channel.");
            n.dwInfoFlags = NIIF_INFO;
            Shell_NotifyIconW(NIM_MODIFY, &n);
        }
        return;
    }
    sendToUi("copy-stream-link", link);   // UI kopiert + zeigt Toast/Blink (Handler existiert bereits)
}
static void notifyForwardIssue() {
    if (g_bcForwardNotified || !g_trayOn) return;
    g_bcForwardNotified = true;
    NOTIFYICONDATAW n{}; n.cbSize = sizeof(n); n.hWnd = g_hwnd; n.uID = 1; n.uFlags = NIF_INFO;
    wcscpy_s(n.szInfoTitle, zs(L"Stream nur im lokalen Netz erreichbar", L"Stream only reachable on your local network"));
    wcscpy_s(n.szInfo, zs(L"Dein Router öffnet die Ports nicht automatisch. Klick hier für die Anleitung.", L"Your router does not open the ports automatically. Click here for instructions."));
    n.dwInfoFlags = NIIF_WARNING;
    Shell_NotifyIconW(NIM_MODIFY, &n);
}
// Autostart-minimiert: der Update-Dialog steckt im versteckten Fenster und war unsichtbar.
// Loesung: Tray-Benachrichtigung statt Fenster-Pop (reisst keinen Vollbild-Spieler raus).
// Klick auf den Balloon zeigt das Fenster -> der bereits gesendete Update-Dialog wird sichtbar.
#define WM_SHELL_UPDATEBALLOON (WM_APP + 6)
static bool g_updateBalloonPending = false;
static std::wstring g_updBalloonVer;
// Tray-Balloon fuer beide Update-Wege: "verfuegbar" (voller Installer, Zustimmung noetig) und
// "installiert - Neustart aktiviert es" (Komponenten-Update lief bereits still durch).
static bool g_updBalloonRestart = false;
static void notifyUpdateAvailable() {
    bcLogStream(std::string("update: Tray-Balloon anzeigen (trayOn=") + (g_trayOn ? "1" : "0") + (g_updBalloonRestart ? ", Neustart-Fall" : ", Installer-Fall") + ")");
    if (!g_trayOn) return;
    g_updateBalloonPending = true;
    NOTIFYICONDATAW n{}; n.cbSize = sizeof(n); n.hWnd = g_hwnd; n.uID = 1; n.uFlags = NIF_INFO;
    if (g_updBalloonRestart) {
        wcscpy_s(n.szInfoTitle, (appDisplayName() + L" " + g_updBalloonVer + zs(L" installiert", L" installed")).c_str());
        wcscpy_s(n.szInfo, zs(L"Ein Neustart aktiviert das Update. Hier klicken für das Neustart-Angebot.", L"A restart activates the update. Click here to restart."));
    } else {
        wcscpy_s(n.szInfoTitle, (appDisplayName() + L" " + g_updBalloonVer + zs(L" verfügbar", L" available")).c_str());
        wcscpy_s(n.szInfo, zs(L"Ein Update steht bereit. Hier klicken, um es anzuzeigen.", L"An update is ready. Click here to view it."));
    }
    n.dwInfoFlags = NIIF_INFO;
    Shell_NotifyIconW(NIM_MODIFY, &n);
}
// Accelerator "Alt+L" / "Ctrl+Shift+F1" -> RegisterHotKey-Parameter.
static bool parseAccelerator(const std::string& acc, UINT& mods, UINT& vk) {
    mods = 0; vk = 0;
    std::string rest = acc; size_t p;
    while ((p = rest.find('+')) != std::string::npos) {
        std::string part = rest.substr(0, p); rest = rest.substr(p + 1);
        for (auto& c : part) c = (char)tolower((unsigned char)c);
        if (part == "alt") mods |= MOD_ALT; else if (part == "ctrl" || part == "control" || part == "commandorcontrol" || part == "cmdorctrl") mods |= MOD_CONTROL;
        else if (part == "shift") mods |= MOD_SHIFT; else if (part == "super" || part == "win") mods |= MOD_WIN;
    }
    if (rest.empty()) return false;
    if (rest.size() == 1) { char c = (char)toupper((unsigned char)rest[0]); vk = (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') ? c : VkKeyScanA(rest[0]) & 0xFF; }
    else if ((rest[0] == 'F' || rest[0] == 'f') && rest.size() <= 3) { int f = atoi(rest.c_str() + 1); if (f >= 1 && f <= 24) vk = VK_F1 + f - 1; }
    else { std::string r = rest; for (auto& c : r) c = (char)tolower((unsigned char)c);
        if (r == "space") vk = VK_SPACE; else if (r == "tab") vk = VK_TAB; else if (r == "escape" || r == "esc") vk = VK_ESCAPE;
        else if (r == "home") vk = VK_HOME; else if (r == "end") vk = VK_END; else if (r == "pageup") vk = VK_PRIOR; else if (r == "pagedown") vk = VK_NEXT; }
    return vk != 0;
}
static void rebuildKbHotkeys();   // Poll-Liste (unten definiert; nutzt startBroadcast etc.)
static bool registerHotkeys() {
    // Die Shell pollt die Tastatur-Hotkeys fokusunabhaengig (xinputTick/GetAsyncKeyState),
    // damit sie AUCH im Vollbild-Spiel greifen - RegisterHotKey/globaler Shortcut wird
    // dort vom Spiel/UIPI abgefangen. Alte RegisterHotKey-Bindungen sicherheitshalber loesen.
    UnregisterHotKey(g_hwnd, HK_TOGGLE); UnregisterHotKey(g_hwnd, HK_STREAM); UnregisterHotKey(g_hwnd, HK_OSD); UnregisterHotKey(g_hwnd, HK_OSDEDIT); UnregisterHotKey(g_hwnd, HK_OSDAB);
    rebuildKbHotkeys();
    return true;
}
// Autostart: HKCU-Run-Key "Lumora" + Legacy-/Doppel-Keys raeumen (der bekannte
// "Autostart startet im Vordergrund"-Bug entstand durch ZWEI Run-Keys derselben App).
// PARALLELBETRIEB-SCHUTZ: Im Beta-Betrieb NEBEN der Electron-App bleibt das ein No-op -
// sonst wuerde die Shell den Electron-Key com.lumora.app loeschen und sich selbst
// eintragen (beim User real autostart=true!). SCHARF erst mit dem Installer (Phase 4):
// dann Legacy-Keys ('electron.app.HDR Launcher','electron.app.Lumora','com.lumora.app')
// loeschen + eigenen Key "K-Toolz" -> "<exe>" [--minimized] setzen/entfernen.
// Seit dem K-Toolz-Umbau heisst der Key "K-Toolz" (sichtbar in Task-Manager > Autostart);
// der alte Key "Lumora" wandert in die Aufraeum-Liste.
// Einmaliger Umzug %APPDATA%\lumora -> %APPDATA%\K-Toolz (Rename auf demselben Laufwerk). Danach werden in den
// JSON-Dateien des Ordners alle gespeicherten absoluten Pfade in den alten Ordner auf den neuen gezogen
// (gemessen: games.json speichert Cover/Icon/Hero als "...\AppData\Roaming\lumora\media\..."). Schlaegt der
// Umzug fehl (Datei gesperrt), bleibt der alte Ordner in Gebrauch (dataDir) und der naechste Start versucht es erneut.
static void migrateDataDir() {
    std::wstring ad = knownFolder(L"APPDATA", FOLDERID_RoamingAppData);
    if (ad.empty()) return;
    std::wstring neu = ad + L"\\K-Toolz", alt = ad + L"\\lumora";
    if (GetFileAttributesW(neu.c_str()) != INVALID_FILE_ATTRIBUTES || GetFileAttributesW(alt.c_str()) == INVALID_FILE_ATTRIBUTES) return;
    if (!MoveFileExW(alt.c_str(), neu.c_str(), 0)) {
        bcLogStream("datenordner: Umzug nach K-Toolz fehlgeschlagen (Fehler " + std::to_string(GetLastError()) + ") - alter Ordner bleibt in Gebrauch");
        return;
    }
    const std::wstring altPre = alt + L"\\";
    int pfade = 0, dateien = 0;
    std::function<bool(json&)> walk = [&](json& v) -> bool {
        bool ch = false;
        if (v.is_string()) {
            std::wstring s = widen(v.get<std::string>());
            if (s.size() > altPre.size() && _wcsnicmp(s.c_str(), altPre.c_str(), altPre.size()) == 0) { v = narrow(neu + L"\\" + s.substr(altPre.size())); ++pfade; ch = true; }
        } else if (v.is_array() || v.is_object()) {
            for (auto& e : v) if (walk(e)) ch = true;
        }
        return ch;
    };
    WIN32_FIND_DATAW fd; HANDLE h = FindFirstFileW((neu + L"\\*.json").c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            std::wstring p = neu + L"\\" + fd.cFileName;
            json j = json::parse(readFile(p), nullptr, false);
            if (!j.is_discarded() && walk(j)) { writeFile(p, j.dump(2)); ++dateien; }
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    bcLogStream("datenordner: nach K-Toolz umgezogen, " + std::to_string(pfade) + " Pfade in " + std::to_string(dateien) + " Datei(en) angepasst");
}
static void applyAutostart() {
    // 1:1 aus main.js cleanupLegacyAutostart+applyAutostart. Umstiegs-scharf: entfernt die
    // Electron-/Rebrand-Autostart-Keys (Doppelstart-Bug) und setzt EINEN eigenen Key.
    const wchar_t* run = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
    for (const wchar_t* k : { L"electron.app.HDR Launcher", L"electron.app.Lumora", L"com.lumora.app", L"Lumora" })
        RegDeleteKeyValueW(HKEY_CURRENT_USER, run, k);   // verwaiste/doppelte Eintraege raeumen
    json s = loadSettings();
    HKEY h;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, run, 0, KEY_SET_VALUE, &h) == ERROR_SUCCESS) {
        if (jv(s, "autostart", false)) {
            wchar_t exe[MAX_PATH] = {}; GetModuleFileNameW(nullptr, exe, MAX_PATH);
            std::wstring cmd = std::wstring(L"\"") + exe + L"\"" + (jv(s, "startMinimized", true) ? L" --minimized" : L"");
            RegSetValueExW(h, L"K-Toolz", 0, REG_SZ, (const BYTE*)cmd.c_str(), (DWORD)((cmd.size() + 1) * sizeof(wchar_t)));
        } else RegDeleteValueW(h, L"K-Toolz");
        RegCloseKey(h);
    }
}
// lumora://-Protokoll auf die native exe registrieren (HKCU, kein Admin). Uebernimmt
// den Handler beim Umstieg von der Electron-App. Idempotent, bei jedem Start aufgerufen.
// ktoolz:// ist das Protokoll; lumora:// bleibt registriert, damit bereits verschickte Einladungslinks
// (Gruppen-Seite aelterer Stände) weiter die App oeffnen.
static void registerProtocol() {
    wchar_t exe[MAX_PATH] = {}; GetModuleFileNameW(nullptr, exe, MAX_PATH);
    for (const wchar_t* scheme : { L"ktoolz", L"lumora" }) {
        std::wstring base = std::wstring(L"Software\\Classes\\") + scheme;
        HKEY k;
        if (RegCreateKeyExW(HKEY_CURRENT_USER, base.c_str(), 0, nullptr, 0, KEY_WRITE, nullptr, &k, nullptr) == ERROR_SUCCESS) {
            const wchar_t* desc = L"URL:K-Toolz Protocol";
            RegSetValueExW(k, nullptr, 0, REG_SZ, (const BYTE*)desc, (DWORD)((wcslen(desc) + 1) * sizeof(wchar_t)));
            RegSetValueExW(k, L"URL Protocol", 0, REG_SZ, (const BYTE*)L"", sizeof(wchar_t));
            RegCloseKey(k);
        }
        HKEY c;
        if (RegCreateKeyExW(HKEY_CURRENT_USER, (base + L"\\shell\\open\\command").c_str(), 0, nullptr, 0, KEY_WRITE, nullptr, &c, nullptr) == ERROR_SUCCESS) {
            std::wstring cmd = std::wstring(L"\"") + exe + L"\" \"%1\"";
            RegSetValueExW(c, nullptr, 0, REG_SZ, (const BYTE*)cmd.c_str(), (DWORD)((cmd.size() + 1) * sizeof(wchar_t)));
            RegCloseKey(c);
        }
    }
}
// Deep-Link (lumora://...) verarbeiten. Die PROTOKOLL-Registrierung uebernimmt erst der
// Installer (Phase 4) - sonst wuerde die Beta-Shell der produktiven Electron-App den
// lumora://-Handler wegnehmen. Verarbeiten kann die Shell die Links aber schon (Argument
// beim Start bzw. WM_COPYDATA einer Zweitinstanz).
static std::string g_coldDeepLink;   // Kaltstart-Deep-Link, wird per TIMER_COLDLINK nachgereicht (s. wWinMain)
static void handleDeepLink(const std::string& url) {
    std::smatch m;
    if (std::regex_search(url, m, std::regex("^(?:ktoolz|lumora)://join/([A-Za-z0-9]+)", std::regex::icase))) {
        std::string code = m[1]; for (auto& c : code) c = (char)toupper((unsigned char)c);
        showMainWindow();
        sendToUi("deep-join", { {"code", code} });
    } else if (url.rfind("ktoolz://forward-help", 0) == 0 || url.rfind("lumora://forward-help", 0) == 0) {
        showMainWindow();
        sendToUi("show-forward-help", nullptr);
    }
}

// --- Modul: OSD-Overlay (zweites WebView2-Fenster mit osd.html; wie Electrons
// frame:false/transparent/focusable:false-Overlay: click-through, hoechste Ebene,
// stiehlt dem Spiel nie den Fokus). Sensorik (osd-data) folgt als eigener Schritt -
// Fenster, Konfiguration (Ecke/Deckkraft/Theme/Felder/Zoom) und Kanaele sind komplett.
#define WM_SHELL_OSDMSG (WM_APP + 3)
#define WM_SHELL_OSDEDITGONE (WM_APP + 9)   // Live-Editor-Fenster wurde von aussen zerstoert -> Editor-Zustand aufraeumen
#define WM_SHELL_OSDEDITBG (WM_APP + 10)    // Desktop-Schnappschuss fuer den Live-Editor fertig (Worker) -> Fenster anlegen
static ComPtr<ICoreWebView2Controller> g_osdCtrl;
static ComPtr<ICoreWebView2> g_osdWv;
static bool g_osdLoaded = false;

static void sendToOsd(const std::string& channel, const json& payload);
#define TIMER_OSDDATA 107
#define TIMER_OSDFPS 110   // schneller Frametime-Graph-Tick (~30 Hz), getrennt von den 5-Hz-Sensoren
#define TIMER_LANPUSH 111  // LAN-Gruppen (Beacon-Empfang) alle 5 s an die UI melden
#define TIMER_COLDLINK 112 // Kaltstart-Deep-Link (lumora://...) nachreichen, sobald die UI geladen ist
#define TIMER_SRCWATCH 113 // Quellen-Watcher: Fenster-Fingerprint alle 3s -> sources-updated bei Aenderung
#define TIMER_OSDPRELOAD 114 // one-shot ~3s nach Start: OSD-WebView2 vorwaermen -> Oeffnen ist sofort statt "Gedenksekunde"
#define TIMER_OSDHIDE 115    // one-shot: Fenster erst NACH dem DComp-Ausblenden verstecken
#define TIMER_OSDPROFZEIGEN 124 // Profil-Hotkey bei ausgeschaltetem Overlay: nach 2,5 s wieder ausblenden
#define TIMER_OSDPREVIEWWD 123 // Watchdog: Vorschau (Regler/Menue/Farbwaehler) endet spaetestens 15 s nach dem letzten 'osd-preview true' -
                               // sonst blieb das OSD bei ausgeschalteter Einstellung sichtbar, wenn der Reiter das Ende nie schickte
// --- OSD-Sensorik Teil 1 (treiberfrei): PDH-CPU/GPU-Last, RAM, DXGI-VRAM.
// Temp/Takt/Power (NVML/ADL/PawnIO) + FPS (PresentMon) folgen als Teil 2.
static PDH_HQUERY g_pdhQ = nullptr;
static PDH_HCOUNTER g_pdhCpu = nullptr, g_pdhGpu = nullptr, g_pdhCpuPerf = nullptr, g_pdhVram = nullptr;
static bool g_pdhInit = false;
// OSD-Einstellungen fuer die Sensor-Ticks (5 Hz + 30 Hz): hoechstens 2x/s von Platte statt
// bei jedem Tick (vorher bis zu ~32 Datei-Lese-/Parse-Vorgaenge je Sekunde).
struct OsdSensorSet { bool declined = false; std::string fpsSrc = "auto", gpuSel = "auto"; };
static std::mutex g_osdSetMx;
static OsdSensorSet g_osdSet; static ULONGLONG g_osdSetAt = 0;
static OsdSensorSet osdSensorSettings() {
    std::lock_guard<std::mutex> lk(g_osdSetMx);
    ULONGLONG now = GetTickCount64();
    if (!g_osdSetAt || now - g_osdSetAt > 500) {
        json s = loadSettings();
        g_osdSet.declined = jv(s, "osdSetupDeclined", false);
        g_osdSet.fpsSrc = jv(s, "osdFpsSource", std::string("auto"));
        g_osdSet.gpuSel = jv(s, "osdGpu", std::string("auto"));
        g_osdSetAt = now;
    }
    return g_osdSet;
}
static void sensorsInit() {
    if (g_pdhInit) return;
    g_pdhInit = true;
    if (PdhOpenQueryW(nullptr, 0, &g_pdhQ) != ERROR_SUCCESS) return;
    // % Processor Utility = die Taskmanager-Metrik (turbo-normiert); GPU-3D-Last je Engine (Auswertung: lubroker::pdhGpu3dLast)
    PdhAddEnglishCounterW(g_pdhQ, L"\\Processor Information(_Total)\\% Processor Utility", 0, &g_pdhCpu);
    PdhAddEnglishCounterW(g_pdhQ, L"\\GPU Engine(*engtype_3D)\\Utilization Percentage", 0, &g_pdhGpu);
    // VRAM-Belegung des ADAPTERS (alle Prozesse) - Instanz je Adapter "luid_0x..._0x..._phys_N", ohne pid.
    // Vorher IDXGIAdapter3::QueryVideoMemoryInfo: das liefert laut Doku nur den Verbrauch des
    // AUFRUFENDEN Prozesses (also von K-Toolz, nicht vom Spiel).
    if (PdhAddEnglishCounterW(g_pdhQ, L"\\GPU Adapter Memory(*)\\Dedicated Usage", 0, &g_pdhVram) != ERROR_SUCCESS) g_pdhVram = nullptr;
    // % Processor Performance = Ist-Takt-Faktor (kann >100 = Boost) * Basis-MHz -> CPU-Takt
    // OHNE Afterburner (genau der vom User gemeldete fehlende clock-Wert). Registrierung
    // ging beim git-Reset verloren; readCpuNative nutzt g_pdhCpuPerf, es war aber nullptr.
    PdhAddEnglishCounterW(g_pdhQ, L"\\Processor Information(_Total)\\% Processor Performance", 0, &g_pdhCpuPerf);
    PdhCollectQueryData(g_pdhQ);   // Basissample (Delta-Zaehler)
    luadl::setup();   // AMD-GPU-Sensoren (atiadlxx.dll) einmalig - inert ohne AMD-Treiber
}
static json readMahm();       // MSI-Afterburner-Sensoren (Definition weiter unten)
static json readSenseCpu();   // PawnIO-Broker (Definition weiter unten)
static bool g_osdEdit = false; // Live-Edit (Alt+Shift+O): Overlay faengt die Maus
static json readCpuNative() {
    // Marke/Modell/Basis-Takt aus der Registry, Bereinigung wie readCpu in main.js. Aendert sich
    // zur Laufzeit nicht -> EINMAL ermitteln (vorher je 200-ms-Tick zwei Registry-Lesungen + drei Regex-Bauten).
    static std::string brand, model; static DWORD baseMhz = 0; static bool cpuIdOk = false;
    if (!cpuIdOk) {
        cpuIdOk = true;
        wchar_t nm[128] = {}; DWORD sz = sizeof(nm);
        RegGetValueW(HKEY_LOCAL_MACHINE, L"HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0", L"ProcessorNameString", RRF_RT_REG_SZ, nullptr, nm, &sz);
        std::string raw = narrow(nm), low = raw; for (auto& c : low) c = (char)tolower((unsigned char)c);
        brand = low.find("intel") != std::string::npos ? "INTEL" : (low.find("amd") != std::string::npos || low.find("ryzen") != std::string::npos) ? "AMD" : "CPU";
        model = std::regex_replace(raw, std::regex("\\((R|TM)\\)", std::regex::icase), "");
        model = std::regex_replace(model, std::regex("^AMD\\s+|^Intel\\s+", std::regex::icase), "");
        model = std::regex_replace(model, std::regex("\\s+w/.*$|\\s+with\\s+.*$|\\s+\\d+-Core Processor.*$|\\s+CPU.*$", std::regex::icase), "");
        size_t a = model.find_first_not_of(' '), b2 = model.find_last_not_of(' ');
        if (a != std::string::npos) model = model.substr(a, b2 - a + 1);
        DWORD msz = sizeof(baseMhz);
        RegGetValueW(HKEY_LOCAL_MACHINE, L"HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0", L"~MHz", RRF_RT_REG_DWORD, nullptr, &baseMhz, &msz);
    }
    json load = nullptr;
    PDH_FMT_COUNTERVALUE v;
    if (g_pdhCpu && PdhGetFormattedCounterValue(g_pdhCpu, PDH_FMT_DOUBLE, nullptr, &v) == ERROR_SUCCESS)
        load = (int)(std::min)(100.0, v.doubleValue + 0.5);
    MEMORYSTATUSEX ms{ sizeof(ms) }; GlobalMemoryStatusEx(&ms);
    json clock = nullptr;   // Ist-Takt = Basis-MHz (Registry ~MHz) * % Processor Performance
    if (g_pdhCpuPerf && baseMhz && PdhGetFormattedCounterValue(g_pdhCpuPerf, PDH_FMT_DOUBLE, nullptr, &v) == ERROR_SUCCESS && v.doubleValue > 0)
        clock = (int)(baseMhz * v.doubleValue / 100.0 + 0.5);
    // CPU-Temp/Takt/Power-Kette 1:1 wie Electrons readCpu: Afterburner (MAHM) hat
    // Vorrang und liefert alle drei; sonst PawnIO-Broker (temp/power) + PDH-Takt.
    json temp = nullptr, power = nullptr;
    json m = readMahm();
    if (m.is_object() && m.contains("cpuTemp")) {
        temp = m["cpuTemp"];
        if (m.contains("cpuClock")) clock = m["cpuClock"];
        if (m.contains("cpuPower")) power = m["cpuPower"];
    } else {
        json sense = readSenseCpu();
        if (sense.is_object()) { temp = sense["temp"]; power = sense["power"]; }
    }
    return { {"brand", brand}, {"name", model}, {"load", load},
             {"ram", (long long)((ms.ullTotalPhys - ms.ullAvailPhys) / 1048576)},
             {"temp", temp}, {"clock", clock}, {"power", power} };
}
// --- FPS-/Sensor-Broker-Anbindung (Shared Memory, Layout 1:1 aus main.js) ---
// Die elevated Broker (geplante Aufgaben K-Toolz-FPS / K-Toolz-Sensors)
// existieren bereits (Electron-Infrastruktur); die Shell liest dieselben Sections
// und sendet denselben Heartbeat (appTick@24, wanted@28). Eigene Broker-Modi der
// Shell folgen mit Phase 4 - bis dahin teilen sich beide Apps die Datenquelle.
#pragma pack(push, 1)
struct FpsShmFull { uint32_t magic, brokerTick, fps, frametimeX100, apiCode, pid, appTick, wanted; };
struct SenseShmFull { uint32_t magic, brokerTick; int32_t tempX10, powerX10; uint32_t pid, _r, appTick, wanted; };
#pragma pack(pop)
static const uint32_t FPS_MAGIC = 0x4C4F5344, SENSE_MAGIC = 0x4C4F5345;   // 'LOSD'/'LOSE'
struct ShmMap { HANDLE h = nullptr; };
static ShmMap g_fpsShm, g_senseShm;
static bool shmOpen(ShmMap& m, const char* name) {
    if (m.h) return true;
    m.h = CreateFileMappingA(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, 64, name);
    return m.h != nullptr;
}
template<typename T> static bool shmRead(ShmMap& m, T& out) {   // frisches Mapping je Zugriff (Kohaerenz-Lehre)
    if (!m.h) return false;
    void* p = MapViewOfFile(m.h, FILE_MAP_ALL_ACCESS, 0, 0, 0);
    if (!p) return false;
    memcpy(&out, p, sizeof(T)); UnmapViewOfFile(p);
    return true;
}
static void shmWriteApp(ShmMap& m, uint32_t wanted) {   // Heartbeat @24 (appTick, wanted)
    if (!m.h) return;
    void* p = MapViewOfFile(m.h, FILE_MAP_ALL_ACCESS, 0, 0, 0);
    if (!p) return;
    ((uint32_t*)p)[6] = GetTickCount(); ((uint32_t*)p)[7] = wanted;
    UnmapViewOfFile(p);
}
static bool runTask(const wchar_t* task) {   // geplante Broker-Aufgabe starten (elevated ohne UAC)
    ULONGLONG t0 = GetTickCount64();
    std::string out = runCaptureOutput(std::wstring(L"schtasks /run /tn \"") + task + L"\"", 8000);
    ULONGLONG ms = GetTickCount64() - t0;
    if (ms > 2000 || out.empty()) bcLogStream("runTask(" + narrow(task) + "): " + std::to_string(ms) + "ms, Ausgabe " + (out.empty() ? "LEER" : "ok"));
    return out.find("ERROR") == std::string::npos && out.find("FEHLER") == std::string::npos;
}
// FPS lesen (Frische: magic + brokerTick-Alter <= 1500ms; 1,5s-Ueberbrueckung wie main.js)
static json g_lastFps = nullptr; static ULONGLONG g_lastFpsAt = 0;
static json readBrokerFps() {
    if (!shmOpen(g_fpsShm, "Local\\KToolzOSDFps")) return nullptr;
    uint32_t now = GetTickCount();
    shmWriteApp(g_fpsShm, 1);
    FpsShmFull s{};
    if (shmRead(g_fpsShm, s) && s.magic == FPS_MAGIC && (uint32_t)(now - s.brokerTick) <= 1500 && s.fps) {
        g_lastFps = { {"fps", s.fps}, {"frametime", s.frametimeX100 / 100.0} };
        g_lastFpsAt = GetTickCount64();
        return g_lastFps;
    }
    if (!g_lastFps.is_null() && GetTickCount64() - g_lastFpsAt < 1500) return g_lastFps;
    return nullptr;
}
// === Netzwerk-Statistik (zuschaltbar, Einstellung "netStats") ======================
// Der elevated FPS-Broker zaehlt per Kernel-ETW die Netz-Bytes des laufenden Spiels
// (TCP+UDP, Spiel + Kindprozesse). Die Shell meldet ihm die Ziel-PID ueber SHM [8]
// und liest [9..12] (in/out als 64-bit) sowie [13] (bestaetigte PID, 0 = aus).
#define TIMER_NETSTAT 120
static std::string g_netGamePath;      // laufende Zaehlung gilt fuer dieses Spiel
static ULONGLONG g_netSpawnAt = 0;
static void shmPoke(ShmMap& m, int idx, uint32_t v) {
    if (!m.h) return;
    void* p = MapViewOfFile(m.h, FILE_MAP_ALL_ACCESS, 0, 0, 0);
    if (!p) return;
    ((uint32_t*)p)[idx] = v; UnmapViewOfFile(p);
}
static bool shmPeek16(ShmMap& m, uint32_t out[16]) {
    if (!m.h) return false;
    void* p = MapViewOfFile(m.h, FILE_MAP_ALL_ACCESS, 0, 0, 0);
    if (!p) return false;
    memcpy(out, p, 64); UnmapViewOfFile(p);
    return true;
}
static bool fpsBrokerAlive() {
    if (!shmOpen(g_fpsShm, "Local\\KToolzOSDFps")) return false;
    FpsShmFull s{};
    return shmRead(g_fpsShm, s) && s.magic == FPS_MAGIC && (uint32_t)(GetTickCount() - s.brokerTick) <= 3000;
}
// PID zum EXE-Namen (lowercase, ohne Pfad): fuer Steam-/Registry-Starts kennt die
// Session keine PID - die Zaehlung braucht aber eine.
static uint32_t netPidByExe(const std::string& exeLow) {
    if (exeLow.empty()) return 0;
    uint32_t pid = 0;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return 0;
    PROCESSENTRY32W pe{ sizeof(pe) };
    if (Process32FirstW(snap, &pe)) do {
        std::string n = narrow(pe.szExeFile);
        for (auto& c : n) c = (char)tolower((unsigned char)c);
        if (n == exeLow) { pid = pe.th32ProcessID; break; }
    } while (Process32NextW(snap, &pe));
    CloseHandle(snap);
    return pid;
}
// Nullpunkt der LAUFENDEN Zaehlung. Der Broker zaehlt je Spielsitzung stur hoch und
// kennt kein Ruecksetzen; loescht der Nutzer den Zaehler mitten im Spiel, merken wir
// uns hier den Stand und ziehen ihn ab. Ohne das kaeme die schon geloeschte Menge
// beim Spielende ueber net-session doch wieder auf dem Konto an.
static uint64_t g_netNullIn = 0, g_netNullOut = 0;
static bool netRawRead(uint64_t& in, uint64_t& out, bool& an) {
    // Der Broker schreibt die 64-bit-Zaehler in zwei 32-bit-Haelften ohne Sequenznummer.
    // Leserseitig konsistent: zweimal lesen, bis beide Lesungen uebereinstimmen (Layout bleibt).
    uint32_t w[16] = {}, w2[16] = {};
    if (!shmOpen(g_fpsShm, "Local\\KToolzOSDFps") || !shmPeek16(g_fpsShm, w)) return false;
    for (int versuch = 0; versuch < 4; ++versuch) {
        if (!shmPeek16(g_fpsShm, w2)) return false;
        if (memcmp(w + 9, w2 + 9, 5 * sizeof(uint32_t)) == 0) break;
        memcpy(w, w2, sizeof(w));
    }
    in = ((uint64_t)w[10] << 32) | w[9];
    out = ((uint64_t)w[12] << 32) | w[11];
    an = w[13] != 0;
    return true;
}
static json netStatSnapshot() {   // {an, inBytes, outBytes} - an=false, wenn der Broker (noch) nicht zaehlt
    uint64_t in = 0, out = 0; bool an = false;
    if (!netRawRead(in, out, an)) return nullptr;
    // Zaehler unter dem Nullpunkt = Broker hat neu angefangen (neue Ziel-PID, Broker-Neustart):
    // dann gilt der alte Nullpunkt nicht mehr.
    if (in < g_netNullIn || out < g_netNullOut) g_netNullIn = g_netNullOut = 0;
    in = in > g_netNullIn ? in - g_netNullIn : 0;
    out = out > g_netNullOut ? out - g_netNullOut : 0;
    return { {"an", an}, {"inBytes", (double)in}, {"outBytes", (double)out}, {"gamePath", g_netGamePath} };
}
// 1-Hz-Tick (UI-Thread, wie extWatchTick): laeuft ein Spiel und ist die Statistik an,
// Ziel-PID melden + Broker am Leben halten - auch OHNE eingeschaltetes OSD.
static void netStatTick() {
    bool an = jv(loadSettings(), "netStats", false);
    std::string path, exe; uint32_t pid = 0;
    if (an) {
        {
            std::lock_guard<std::mutex> lk(g_launchMx);
            for (auto& s : g_launches) if (!s.done && s.started) {
                path = narrow(s.gamePath); pid = s.pid;
                exe = narrow(s.exeName); for (auto& c : exe) c = (char)tolower((unsigned char)c);
                break;
            }
        }
        if (path.empty()) for (auto& [k, es] : g_extSessions) { path = es.gamePath; exe = k; break; }
    }
    if (path.empty()) {
        // Kein Spiel (oder Statistik aus): Zaehlung beim Broker abmelden. Die Sitzungs-
        // summe hat netSessionFinish beim Spielende bereits gemeldet.
        if (!g_netGamePath.empty()) { shmPoke(g_fpsShm, 8, 0); g_netGamePath.clear(); g_netNullIn = g_netNullOut = 0; }
        return;
    }
    if (!pid) pid = netPidByExe(exe);
    if (!pid) return;                      // Prozess (noch) nicht auffindbar -> naechster Tick
    if (!shmOpen(g_fpsShm, "Local\\KToolzOSDFps")) return;
    shmWriteApp(g_fpsShm, 1);              // Heartbeat: Broker lebt, solange gezaehlt wird
    shmPoke(g_fpsShm, 8, pid);
    // Neues Spiel: der Broker faengt bei 0 an, also muss auch der Nullpunkt weg. Massgeblich
    // ist die PID (der Broker setzt bei jeder neuen Ziel-PID zurueck, NetTrace::setTarget) -
    // ein Neustart DESSELBEN Spiels (gleicher Pfad) behielt sonst den alten Nullpunkt und
    // zeigte 0, bis die neue Sitzung die geloeschte Menge wieder ueberholt hatte.
    static uint32_t netPidLast = 0;
    if (g_netGamePath != path || netPidLast != pid) { g_netGamePath = path; g_netNullIn = g_netNullOut = 0; }
    netPidLast = pid;
    if (!fpsBrokerAlive() && GetTickCount64() - g_netSpawnAt > 8000) {
        g_netSpawnAt = GetTickCount64();
        fadenStart([]() { runTask(L"K-Toolz-FPS"); }).detach();
    }
}
static void netSessionFinish(const std::string& gamePath) {
    if (g_netGamePath.empty() || g_netGamePath != gamePath) return;
    json s = netStatSnapshot();
    if (!s.is_null() && jv(s, "an", false))
        sendToUi("net-session", { {"gamePath", gamePath}, {"inBytes", s["inBytes"]}, {"outBytes", s["outBytes"]} });
    shmPoke(g_fpsShm, 8, 0);
    g_netGamePath.clear();
}

// FPS-Quelle waehlen (osdFpsSource, 1:1 main.js): 'rtss' -> RTSS, 'presentmon' ->
// PresentMon-Broker, 'auto' -> RTSS, WENN es gerade einen frischen Wert liefert, sonst Broker.
// Vorher nahm 'auto' RivaTuner schon, sobald dessen Shared Memory existierte - auch ohne
// gehookte Anwendung (OSD zeigte dann dauerhaft "..."). g_fpsUseRtss merkt sich, ob der
// letzte Wert von RTSS kam (osdFpsTick startet den Broker nur, wenn nicht).
static bool g_fpsUseRtss = false;
static json readFps() {   // ~30 Hz aufrufbar: Quelle aus dem 2x/s-Settings-Cache (kein Datei-I/O je Frame)
    std::string src = osdSensorSettings().fpsSrc;
    if (src != "presentmon") {   // 'rtss' oder 'auto'
        lurtss::FpsOut r = lurtss::readFps();
        if (r.ok) { g_fpsUseRtss = true; return json{ {"fps", r.fps}, {"frametime", r.frametime} }; }
        if (src == "rtss") { g_fpsUseRtss = true; return json(nullptr); }
    }
    g_fpsUseRtss = false;
    return readBrokerFps();
}
// MSI Afterburner "MAHMSharedMemory" (1:1 aus main.js readMahmRaw): laeuft Afterburner,
// liefert es CPU-Temp/-Takt/-Watt. Layout laut MAHMSharedMemory.h (Afterburner-SDK):
// Header {dwSignature 'MAHM', dwVersion, dwHeaderSize, dwNumEntries, dwEntrySize, time,
// ab v2.0: dwNumGpuEntries, dwGpuEntrySize}; Eintrag = szSrcName, szSrcUnits, szLocalized-
// SrcName, szLocalizedSrcUnits, szRecommendedFormat (je char[260]), float data @1300,
// minLimit, maxLimit, dwFlags, ab v2.0 dwGpu @1316 + dwSrcId @1320. GPU-Eintraege folgen dem
// Hauptfeld (szGpuId, szFamily, szDevice @520, ...). 150ms-Cache.
static std::mutex g_mahmMx;   // readMahm laeuft im UI-Thread UND im Einrichtungs-Thread (sensorsNeedSetup)
static json g_mahmVal = nullptr; static ULONGLONG g_mahmValAt = 0;
static json readMahmRaw() {
    HANDLE h = OpenFileMappingA(FILE_MAP_READ, FALSE, "MAHMSharedMemory");
    if (!h) return nullptr;
    json out = nullptr;
    void* base = MapViewOfFile(h, FILE_MAP_READ, 0, 0, 0);
    if (base) {
        MEMORY_BASIC_INFORMATION mbi{};
        uint64_t region = VirtualQuery(base, &mbi, sizeof(mbi)) ? (uint64_t)mbi.RegionSize : 0;
        const uint8_t* b = (const uint8_t*)base;
        const uint32_t* hdr = (const uint32_t*)base;
        const uint64_t E_DATA = 5 * 260, E_GPU = E_DATA + 16, E_SRCID = E_DATA + 20, E_V2 = E_DATA + 24;
        // Kopf gegen den abgebildeten Bereich pruefen, bevor irgendein Feld gelesen wird
        if (region >= 20 && hdr[0] == 0x4D41484D /*'MAHM'*/ && hdr[3] && hdr[2] >= 20 && hdr[4] >= E_DATA + 4) {
            uint32_t headerSize = hdr[2], numEntries = hdr[3], entrySize = hdr[4];
            if ((uint64_t)headerSize + (uint64_t)numEntries * entrySize > region)
                numEntries = (uint32_t)((region > headerSize ? region - headerSize : 0) / entrySize);
            bool v2 = (hdr[1] >> 16) >= 2 && entrySize >= E_V2 && headerSize >= 32 && region >= 32;
            // Ab v2.0 Quell-ID + GPU-Index (MONITORING_SOURCE_ID_* aus dem SDK): eindeutig auch bei
            // mehreren GPUs ("GPU1 temperature"...) und trennt Leistung in W (GPU_ABS_POWER 0x61)
            // von Leistung in % (GPU_REL_POWER 0x60). Bei mehreren GPUs gewinnt die mit dem
            // KLEINSTEN Index (vorher: der zuletzt gelesene Eintrag).
            static const std::pair<const char*, uint32_t> GPU_ID[] = {
                {"gpuTemp", 0x00}, {"gpuClock", 0x20}, {"gpuPower", 0x61}, {"gpuLoad", 0x30}, {"gpuVram", 0x31} };
            // v1 bzw. CPU-Werte: per Name; Leistung nur mit Einheit "W" (Afterburners "Power" ist je nach Karte Prozent)
            static const std::pair<const char*, const char*> WANT[] = {
                {"cpuTemp", "CPU temperature"}, {"cpuClock", "CPU clock"}, {"cpuPower", "CPU power"},
                {"gpuTemp", "GPU temperature"}, {"gpuClock", "Core clock"}, {"gpuPower", "Power"},
                {"gpuLoad", "GPU usage"}, {"gpuVram", "Memory usage"} };
            json o = json::object();
            // Vorlauf (v2): EINE GPU waehlen (kleinster Index mit GPU-Quellen), damit Temperatur, Takt,
            // Last usw. nicht von verschiedenen Karten gemischt werden
            uint32_t gpuChosen = 0xFFFFFFFF;
            if (v2) for (uint32_t i = 0; i < numEntries; ++i) {
                const char* e = (const char*)b + headerSize + (size_t)i * entrySize;
                uint32_t gpu, srcId; memcpy(&gpu, e + E_GPU, 4); memcpy(&srcId, e + E_SRCID, 4);
                for (auto& gi : GPU_ID) if (srcId == gi.second && gpu != 0xFFFFFFFF) gpuChosen = (std::min)(gpuChosen, gpu);
            }
            for (uint32_t i = 0; i < numEntries; ++i) {
                const char* e = (const char*)b + headerSize + (size_t)i * entrySize;
                float f; memcpy(&f, e + E_DATA, 4);
                // FLT_MAX = "gerade nicht verfuegbar" (SDK-Kommentar zu data); als int ergab das -2147483648
                if (!std::isfinite(f) || f >= (std::numeric_limits<float>::max)() || std::fabs(f) > 1.0e7f) continue;
                int iv = (int)(f >= 0 ? f + 0.5f : f - 0.5f);
                char name[261] = {}, units[261] = {};
                memcpy(name, e, 260); memcpy(units, e + 260, 260);
                bool unitW = _stricmp(units, "W") == 0;
                if (v2) {
                    uint32_t gpu, srcId; memcpy(&gpu, e + E_GPU, 4); memcpy(&srcId, e + E_SRCID, 4);
                    bool gpuQuelle = false;
                    if (gpu != 0xFFFFFFFF) for (auto& [key, id] : GPU_ID) if (srcId == id) {
                        gpuQuelle = true;
                        if (gpu == gpuChosen) o[key] = iv;   // nur die gewaehlte Karte
                    }
                    if (gpuQuelle) continue;   // GPU-Werte ab v2.0 nur ueber Quell-ID + Index
                }
                for (auto& [key, nm] : WANT) {
                    if (strcmp(name, nm) != 0 || o.contains(key)) continue;   // erster Treffer gewinnt
                    if ((strcmp(key, "cpuPower") == 0 || strcmp(key, "gpuPower") == 0) && !unitW) continue;
                    o[key] = iv;   // (ein spaeterer v2-Eintrag mit passender Quell-ID ueberschreibt)
                }
            }
            // Modellname der GPU, deren Werte gezeigt werden (szDevice des GPU-Eintrags) - sonst
            // stuende bei mehreren Karten der Name der ersten DXGI-Karte neben fremden Werten
            if (v2 && gpuChosen != 0xFFFFFFFF && hdr[6] > gpuChosen && hdr[7] >= 3 * 260) {
                uint64_t off = (uint64_t)headerSize + (uint64_t)hdr[3] * entrySize + (uint64_t)gpuChosen * hdr[7] + 2 * 260;
                if (off + 260 <= region) {
                    char dev[261] = {}; memcpy(dev, b + off, 260);
                    if (dev[0]) o["gpuName"] = std::string(dev);
                }
            }
            if (!o.empty()) out = o;
        }
        UnmapViewOfFile(base);
    }
    CloseHandle(h);
    return out;
}
static json readMahm() {
    std::lock_guard<std::mutex> lk(g_mahmMx);
    ULONGLONG now = GetTickCount64();
    if (g_mahmValAt && now - g_mahmValAt < 150) return g_mahmVal;
    g_mahmVal = readMahmRaw(); g_mahmValAt = now;
    return g_mahmVal;
}
// Laeuft der Sensor-Broker gerade (frischer brokerTick)? Fuer die Quellen-Anzeige.
static bool senseBrokerAlive() {
    if (!shmOpen(g_senseShm, "Local\\KToolzOSDSense")) return false;
    SenseShmFull s{}; uint32_t now = GetTickCount();
    return shmRead(g_senseShm, s) && s.magic == SENSE_MAGIC && (uint32_t)(now - s.brokerTick) <= 3000;
}
// --- Broker-Starts nur bei Bedarf ---------------------------------------------
// Vorher startete brokersEnsure alle 4 s BEIDE Aufgaben (schtasks.exe + je ein erhoehter
// Broker-Prozess), sobald keine FPS kamen - also ohne laufendes Spiel dauerhaft, obwohl der
// FPS-Broker laengst lief (er beendet sich als Zweitinstanz sofort wieder). Jetzt: Aufgabe nur,
// wenn der zugehoerige Broker NICHT lebt; kommt er nicht hoch (Aufgabe fehlt, CPU/PawnIO nicht
// da), verdoppelt sich der Abstand bis 60 s. Der Sensor-Broker wird nur gestartet, wenn er
// ueberhaupt etwas liefern kann und Afterburner die CPU-Temperatur nicht schon hat.
static bool pawnioInstalled();   // (weiter unten definiert)
struct BrokerSpawn { ULONGLONG at = 0, gap = 4000; };
static std::mutex g_spawnMx;
static BrokerSpawn g_fpsSpawn, g_senseSpawn;
static bool brokerSpawnDue(BrokerSpawn& s, bool alive) {
    std::lock_guard<std::mutex> lk(g_spawnMx);
    ULONGLONG now = GetTickCount64();
    if (alive) { s.gap = 4000; return false; }
    if (s.at && now - s.at < s.gap) return false;
    if (s.at) s.gap = (std::min)(s.gap * 2, (ULONGLONG)60000);
    s.at = now;
    return true;
}
static void brokerSpawnReset() { std::lock_guard<std::mutex> lk(g_spawnMx); g_fpsSpawn = {}; g_senseSpawn = {}; }
static void senseEnsure() {
    if (!lubroker::cpuSensorModule() || !pawnioInstalled()) return;   // Broker koennte nichts liefern
    json m = readMahm();
    if (m.is_object() && m.contains("cpuTemp")) return;              // Afterburner liefert bereits
    if (brokerSpawnDue(g_senseSpawn, senseBrokerAlive())) fadenStart([]() { runTask(L"K-Toolz-Sensors"); }).detach();
}
static json readSenseCpu() {   // CPU-Temp/-Watt vom PawnIO-Broker
    if (!shmOpen(g_senseShm, "Local\\KToolzOSDSense")) return nullptr;
    uint32_t now = GetTickCount();
    shmWriteApp(g_senseShm, 1);
    SenseShmFull s{};
    bool frisch = shmRead(g_senseShm, s) && s.magic == SENSE_MAGIC && (uint32_t)(now - s.brokerTick) <= 3000;
    // Jeder Wert fuer sich: frueher verwarf eine fehlende Temperatur auch einen gueltigen Verbrauch (P7).
    if (frisch && (s.tempX10 > 0 || s.powerX10 > 0))
        return { {"temp", s.tempX10 > 0 ? json(s.tempX10 / 10.0) : json(nullptr)}, {"power", s.powerX10 > 0 ? json(s.powerX10 / 10.0) : json(nullptr)} };
    // Broker weg (beendet/abgestuerzt) waehrend das OSD laeuft: wieder anstossen - vorher geschah
    // das nur ueber den FPS-Pfad und nie, solange FPS ankamen (gedrosselt, siehe brokerSpawnDue)
    if (!frisch) senseEnsure();
    return nullptr;
}
static void brokersEnsure() {   // Broker anstossen, die nicht laufen (idempotent, gedrosselt)
    // Das wanted=1-Flag IMMER setzen (billig) - sonst zeigt das OSD bei schnellem Aus/An kurz keine
    // Werte, weil hideOsd wanted=0 schrieb. Nur der (teure) TASK-Start ist bedingt/gedrosselt.
    // WICHTIG (wie Electrons startBroker): Sections App-first erstellen UND wanted=1 VOR dem
    // Task-Start schreiben - der Broker prueft das Flag beim Hochkommen und beendet sich sonst sofort.
    shmOpen(g_fpsShm, "Local\\KToolzOSDFps"); shmWriteApp(g_fpsShm, 1);
    shmOpen(g_senseShm, "Local\\KToolzOSDSense"); shmWriteApp(g_senseShm, 1);
    if (brokerSpawnDue(g_fpsSpawn, fpsBrokerAlive())) fadenStart([]() { runTask(L"K-Toolz-FPS"); }).detach();
    senseEnsure();
}

// --- OSD-Ersteinrichtung (EIN Erklaer-Dialog, EIN UAC) ------------------------
// Beim OSD-Einschalten das einrichten, was fuer die Vollausstattung fehlt: FPS-Task
// (PresentMon), PawnIO-Treiber (Download + Authenticode-Pruefung von der offiziellen
// Quelle + Silent-Install) und Sensor-Task. Alles Elevated in EINEM Aufruf ueber
// k-toolz-elevate.exe -> genau EIN UAC-Dialog (zeigt Lumora, nicht "PowerShell").
// 1:1 aus main.js ensureOsdSetup portiert.
static std::atomic<bool> g_osdSetupRunning{ false };
static std::atomic<bool> g_osdSetupChecked{ false };   // die (teuren) schtask-Checks pro Sitzung nur EINMAL
static std::wstring pawnioDirW() {
    wchar_t pf[MAX_PATH]; if (!GetEnvironmentVariableW(L"ProgramFiles", pf, MAX_PATH)) wcscpy_s(pf, L"C:\\Program Files");
    return std::wstring(pf) + L"\\PawnIO";
}
static bool pawnioInstalled() { return GetFileAttributesW((pawnioDirW() + L"\\PawnIOLib.dll").c_str()) != INVALID_FILE_ATTRIBUTES; }
// Prueft nicht nur, OB die Aufgabe existiert, sondern ob ihre Action auf DIESE exe
// zeigt. Grund: nach einem Umstieg Electron->nativ (oder wenn der Installationsordner
// sich sonst aendert) blieb eine alte Aufgabe bestehen, die noch auf die alte exe zeigte -
// schtasks /run startete dann nichts Sichtbares (Pfad ungueltig bzw. falsche Version).
// Der Installer raeumt das beim Update selbst mit auf, das hier ist die zusaetzliche
// Absicherung fuer alle anderen Faelle (z.B. Installationsordner manuell verschoben).
// Ergebnis-Cache je Aufgabe. Jede Messung kostet einen PowerShell-Start (gemessen
// 0,3 s warm bis ~8 s auf frischen/kleinen Maschinen) - und ein realer Anwenderfall
// hat gezeigt, was passiert, wenn so eine Messung den UI-Thread erwischt: der Thread
// pumpt beim windowed WebView2 auch die EINGABEN, die App wirkt sekundenlang tot
// (Tab-Wechsel -> osd-sources -> zwei PowerShell-Laeufe SYNCHRON). Messende Aufrufer
// (unten) fuellen den Cache; der UI-Thread liest ihn NUR (schtaskPresentUi).
static std::mutex g_schtaskMx;
static std::map<std::wstring, bool> g_schtaskCache;
static std::atomic<bool> g_schtaskAlt{ false };   // eine Aufgabe von vor dem Umzug in den geschuetzten Ordner gefunden
static bool schtaskPresent(const wchar_t* task) {
    ULONGLONG t0 = GetTickCount64();
    std::string out = runCaptureOutput(
        // Ausgabe ausdruecklich UTF-8: sonst kommt ein Umlaut im Benutzernamen in der Konsolen-Codepage an,
        // der Pfadvergleich unten scheitert und die Aufgabe gilt nie als eingerichtet (gemessen 24.12.).
        std::wstring(L"powershell -NoProfile -Command \"[Console]::OutputEncoding=[Text.Encoding]::UTF8; $x=(Get-ScheduledTask -TaskName '") + task +
        L"' -ErrorAction SilentlyContinue).Actions; if ($x) { $x.Execute + '|' + $x.Arguments }\"", 8000);
    // Dauer festhalten: auf schwacher Hardware brauchte allein der PowerShell-Start ~8s,
    // bei einem Anwender kam offenbar nie etwas zurueck - genau das soll im Log sichtbar sein.
    ULONGLONG ms = GetTickCount64() - t0;
    if (ms > 2000 || out.empty()) bcLogStream("schtaskPresent(" + narrow(task) + "): " + std::to_string(ms) + "ms, Ausgabe " + (out.empty() ? "LEER" : "ok"));
    while (!out.empty() && (out.back() == '\n' || out.back() == '\r' || out.back() == ' ')) out.pop_back();
    // Eingerichtet heisst (Pruefbericht StutterHunter H1): die Aufgabe startet die GESCHUETZTE
    // Kopie (broker_copy.h) mit --quelle <diese exe>, und die Kopie kann diese exe bedienen
    // (gleicher Stand oder gleich signiert -> Selbstaktualisierung). Alte Aufgaben, die noch die
    // exe im Benutzerprofil starten, gelten als nicht eingerichtet -> einmal neu einrichten.
    bool da = false;
    if (!out.empty()) {
        wchar_t exeW[MAX_PATH]; GetModuleFileNameW(nullptr, exeW, MAX_PATH);
        std::wstring o = widen(out), kopie = lucopy::protectedExe();
        size_t bar = o.find(L'|');
        std::wstring ex = bar == std::wstring::npos ? o : o.substr(0, bar), ar = bar == std::wstring::npos ? L"" : o.substr(bar + 1);
        std::wstring soll = L"--quelle \"" + std::wstring(exeW) + L"\"";
        auto lower = [](std::wstring v) { for (auto& c : v) c = (wchar_t)towlower(c); return v; };
        da = !kopie.empty() && _wcsicmp(ex.c_str(), kopie.c_str()) == 0
             && lower(ar).find(lower(soll)) != std::wstring::npos
             && lucopy::copyServes(kopie, exeW);
        if (!da && _wcsicmp(ex.c_str(), exeW) == 0) g_schtaskAlt = true;
        if (!da && _wcsicmp(ex.c_str(), exeW) == 0) bcLogStream("schtaskPresent(" + narrow(task) + "): alte Aufgabe startet die exe im Benutzerprofil - wird neu eingerichtet (geschuetzte Kopie)");
        else if (!da && !kopie.empty() && _wcsicmp(ex.c_str(), kopie.c_str()) == 0) bcLogStream("schtaskPresent(" + narrow(task) + "): geschuetzte Kopie kann diese exe nicht bedienen (anderer Stand, nicht gleich signiert) - wird neu eingerichtet");
    }
    { std::lock_guard<std::mutex> lk(g_schtaskMx); g_schtaskCache[task] = da; }
    return da;
}
// Nie-blockierende Sicht fuer den UI-Thread: Cache-Treffer -> Wert; sonst wird die
// Messung in einen Hintergrund-Thread geschoben und fuer JETZT "nein" gemeldet. Das
// ist bewusst nur fuer ANZEIGEN gedacht (osd-sources-Infozeile) - Entscheidungen
// (Setup noetig? UAC zeigen?) treffen weiterhin die messenden Aufrufer im Thread.
static bool schtaskPresentUi(const wchar_t* task) {
    {
        std::lock_guard<std::mutex> lk(g_schtaskMx);
        auto it = g_schtaskCache.find(task);
        if (it != g_schtaskCache.end()) return it->second;
    }
    std::wstring t = task;
    fadenStart([t]() { schtaskPresent(t.c_str()); }).detach();
    return false;
}
static bool fpsTaskPresent()   { return schtaskPresent(L"K-Toolz-FPS"); }
// Aufgaben aus Lumora-Zeiten: hiessen LumoraOSD-FPS/-Sensors/-Analyze und stehen so in der
// Aufgabenplanung. Werden beim Start im Hintergrund geloescht (schtasks /Delete geht ohne
// Erhoehung fuer eigene Aufgaben - der Installer tut dasselbe); die neuen Namen entstehen
// beim naechsten Einschalten von OSD/Messung mit einer UAC-Abfrage - wie nach jedem Update.
// GEMESSEN (2026-10-25): schtasks /Delete ohne Erhoehung liefert "Zugriff verweigert" - die Aufgaben-
// datei gibt dem Nutzer nur Leserechte, Loeschen nur Administratoren. Darum loescht jeder erhoehte
// Registrierungslauf (OSD, Netzwerk-Statistik, Analyse) die alten Namen gleich mit (kUnregisterLegacy);
// hier wird nur festgehalten, dass noch alte Aufgaben vorhanden sind.
static const wchar_t* const kUnregisterLegacy =
    L"Get-ScheduledTask -TaskName 'LumoraOSD-FPS','LumoraOSD-Sensors','LumoraOSD-Analyze' -ErrorAction SilentlyContinue | Unregister-ScheduledTask -Confirm:$false -ErrorAction SilentlyContinue; "
    L"Get-NetFirewallApplicationFilter -ErrorAction SilentlyContinue | Where-Object { $_.Program -match '\\\\lumora-(shell|capture-native|media-relay|elevate)\\.exe$' } | Get-NetFirewallRule -ErrorAction SilentlyContinue | Remove-NetFirewallRule -ErrorAction SilentlyContinue; ";
// PowerShell-Baustein fuer die ERHOEHTEN Registrierungen (H1): diese exe + PawnIO-Module in den
// geschuetzten Ordner %ProgramFiles%\K-Toolz\<SID> kopieren und $kx (Kopie) / $kq (Quelle) setzen.
// Ist die App selbst gueltig signiert, wird die Signatur der Quelle UND der Kopie auf genau
// dieses Zertifikat geprueft (kein Tausch zwischen UAC-Bestaetigung und Kopieren). Die laufende
// alte Kopie (z. B. FPS-Broker) wird nur umbenannt - eine laufende exe darf man umbenennen.
static std::wstring psBrokerCopy() {
    auto q = [](std::wstring v) { size_t p = 0; while ((p = v.find(L'\'', p)) != std::wstring::npos) { v.insert(p, 1, L'\''); p += 2; } return v; };
    wchar_t exeW[MAX_PATH]; GetModuleFileNameW(nullptr, exeW, MAX_PATH);
    std::wstring src = exeW, srcDir = src.substr(0, src.find_last_of(L'\\')), dst = lucopy::protectedDir();
    std::wstring th = widen(lucopy::signerThumbprint(src));
    auto sigCheck = [&](const std::wstring& pathExpr, const std::wstring& onFail) {
        return th.empty() ? std::wstring() :
            L"$sg=Get-AuthenticodeSignature -LiteralPath " + pathExpr + L"; if ($sg.Status -ne 'Valid' -or $sg.SignerCertificate.Thumbprint -ne '" + th + L"') { " + onFail + L"throw 'K-Toolz: Signatur passt nicht' }; ";
    };
    return L"$kq='" + q(src) + L"'; $kd='" + q(dst) + L"'; New-Item -ItemType Directory -Force -Path $kd | Out-Null; "
        + sigCheck(L"$kq", L"")
        + L"$kx=Join-Path $kd 'k-toolz.exe'; Copy-Item -LiteralPath $kq -Destination ($kx+'.neu') -Force; "
        + sigCheck(L"($kx+'.neu')", L"Remove-Item -LiteralPath ($kx+'.neu') -Force; ")
        + L"if (Test-Path -LiteralPath $kx) { Move-Item -LiteralPath $kx -Destination (Join-Path $kd ('k-toolz.alt-' + [guid]::NewGuid().ToString('N') + '.exe')) -Force }; "
          L"Move-Item -LiteralPath ($kx+'.neu') -Destination $kx -Force; "
          L"foreach ($m in 'AMDFamily17.bin','IntelMSR.bin') { $mq=Join-Path '" + q(srcDir) + L"' $m; if (Test-Path -LiteralPath $mq) { Copy-Item -LiteralPath $mq -Destination (Join-Path $kd $m) -Force } }; "
          // Alle schon vorhandenen Aufgaben, die noch die exe im Benutzerprofil mit Adminrechten starten,
          // gleich mit umstellen - eine Bestaetigung genuegt fuer FPS, Sensoren und Analyse.
          L"foreach ($kt in @(@('K-Toolz-FPS','--fps-broker'),@('K-Toolz-Sensors','--sensor-broker'),@('K-Toolz-Analyze','--analyze-broker'))) { "
          L"$kv=Get-ScheduledTask -TaskName $kt[0] -ErrorAction SilentlyContinue; "
          L"if ($kv -and (([string]@($kv.Actions)[0].Execute).Trim([char]34) -ieq $kq)) { "
          L"Set-ScheduledTask -TaskName $kt[0] -Action (New-ScheduledTaskAction -Execute $kx -Argument ($kt[1] + ' --quelle \"' + $kq + '\"')) -ErrorAction SilentlyContinue | Out-Null } }; ";
}
// Begruendung in den Einrichtungsfenstern: wer schon eingerichtet hatte, soll verstehen, warum noch einmal.
static std::wstring einrichtungWarum(bool en) {
    if (!g_schtaskAlt.load()) return L"";
    return en ? L"\n\nWhy again? The background service now runs from a protected Windows folder that other programs cannot modify. "
                L"This one confirmation is needed for the move; services you have already set up are moved along with it."
              : L"\n\nWarum noch einmal? Der Hintergrunddienst läuft jetzt aus einem geschützten Windows-Ordner, den andere Programme nicht verändern können. "
                L"Für den Umzug ist diese eine Bestätigung nötig; bereits eingerichtete Dienste ziehen dabei mit um.";
}
// Aktion der Aufgabe: geschuetzte Kopie mit Modus + --quelle (PowerShell-Ausdruck)
static std::wstring psBrokerAction(const wchar_t* var, const wchar_t* mode) {
    return std::wstring(L"$") + var + L"=New-ScheduledTaskAction -Execute $kx -Argument ('" + mode + L" --quelle \"' + $kq + '\"'); ";
}
static bool fpsNeedsSetup();
static bool sensorsNeedSetup();
// "Einrichtung abgelehnt" zuruecknehmen, sobald alles eingerichtet ist (z. B. ueber StutterHunter mit
// umgestellt oder nach einer Zeitueberschreitung doch noch fertig geworden) - sonst blieben die Werte aus.
static void osdAblehnungPruefen() {
    if (!jv(loadSettings(), "osdSetupDeclined", false) || fpsNeedsSetup() || sensorsNeedSetup()) return;
    settingsAendern([](json& s) { s["osdSetupDeclined"] = false; });
    bcLogStream("osd-setup: alles eingerichtet - fruehere Ablehnung aufgehoben");
    sendToUi("osd-setup-ok", nullptr);
}
static void migrateLegacyTasks() {
    fadenStart([]() {
        osdAblehnungPruefen();
        for (const wchar_t* alt : { L"LumoraOSD-FPS", L"LumoraOSD-Sensors", L"LumoraOSD-Analyze" })
            if (schtaskPresent(alt)) bcLogStream("aufgaben: alte Aufgabe " + narrow(alt) + " vorhanden - wird bei der naechsten Einrichtung (erhoeht) ersetzt");
    }).detach();
}
static bool senseTaskPresent() { return schtaskPresent(L"K-Toolz-Sensors"); }
static bool fpsNeedsSetup() {
    std::string src = jv(loadSettings(), "osdFpsSource", std::string("auto"));
    bool useRtss = (src == "rtss");   // RTSS-Weg (Task #24) braucht keinen FPS-Task
    return !useRtss && !fpsTaskPresent();
}
static bool sensorsNeedSetup() {
    if (!lubroker::cpuSensorModule()) return false;   // CPU nicht von PawnIO abgedeckt
    json m = readMahm();
    if (!m.is_null() && m.contains("cpuTemp")) return false;   // Afterburner liefert bereits
    return !pawnioInstalled() || !senseTaskPresent();
}
// Netzwerk-Statistik eingeschaltet, aber der Messdienst (FPS-Broker-Aufgabe) wurde nie
// eingerichtet - z.B. weil das OSD nie benutzt wurde. Dann einmalig registrieren
// (Muster ensureAnalyzeSetup: EIN Erklaer-Dialog, EIN UAC, kein Treiber).
static void netEnsureTask() {
    static std::atomic<bool> laeuft{ false };
    if (laeuft.exchange(true)) return;
    fadenStart([]() {
        if (fpsTaskPresent()) { laeuft = false; return; }
        const bool en = uiLang() == L"en";
        std::wstring dlg = (en
            ? L"For the network statistics, " + appDisplayName() + L" sets up a background service once\n"
              L"(reads Windows performance data: network bytes of the game process).\n\n"
              L"Windows will ask for your confirmation ONCE (administrator rights).\n"
              L"NO driver is installed."
            : L"Für die Netzwerk-Statistik richtet " + appDisplayName() + L" einmalig einen Hintergrunddienst ein\n"
              L"(Windows-Leistungsdaten lesen: Netzwerk-Bytes des Spielprozesses).\n\n"
              L"Gleich fragt Windows EINMAL nach deiner Bestätigung (Administratorrechte).\n"
              L"Es wird KEIN Treiber installiert.") + einrichtungWarum(en) +
            (en ? L"\n\nIf you cancel, the network statistics are turned off." : L"\n\nBei „Abbrechen“ wird die Netzwerk-Statistik ausgeschaltet.");
        if (MessageBoxW(g_hwnd, dlg.c_str(), en ? L"Set up network statistics" : L"Netzwerk-Statistik einrichten", MB_OKCANCEL | MB_ICONINFORMATION | MB_SETFOREGROUND) != IDOK) {
            // Schalter zuruecknehmen - sonst fragt jeder Spielstart erneut
            settingsAendern([&](json& s) { s["netStats"] = false; });
            sendToUi("net-stat-off", nullptr);
            laeuft = false; return;
        }
        auto q = [](std::wstring s) { size_t p = 0; while ((p = s.find(L'\'', p)) != std::wstring::npos) { s.insert(p, 1, L'\''); p += 2; } return s; };
        wchar_t exeW[MAX_PATH]; GetModuleFileNameW(nullptr, exeW, MAX_PATH);
        (void)exeW;
        std::wstring inner = std::wstring(kUnregisterLegacy) + psBrokerCopy() + psBrokerAction(L"a", L"--fps-broker") +
            L"$p=New-ScheduledTaskPrincipal -UserId $env:USERNAME -RunLevel Highest -LogonType Interactive; "
            L"$s=New-ScheduledTaskSettingsSet -AllowStartIfOnBatteries -DontStopIfGoingOnBatteries -ExecutionTimeLimit ([TimeSpan]::Zero) -MultipleInstances IgnoreNew; "
            L"Register-ScheduledTask -TaskName 'K-Toolz-FPS' -Description 'K-Toolz (PlainOSD / Netzwerk-Statistik): FPS- und Netzwerk-Messung über Windows-ETW. Startet nur auf Anforderung der App, kein Autostart.' -Action $a -Principal $p -Settings $s -Force";
        std::string b64 = b64encode((const uint8_t*)inner.data(), inner.size() * 2);
        std::wstring b64w = widen(b64);
        std::wstring elevExe = binDir() + L"\\k-toolz-elevate.exe";
        std::wstring outer = (GetFileAttributesW(elevExe.c_str()) != INVALID_FILE_ATTRIBUTES)
            ? L"Start-Process -FilePath '" + q(elevExe) + L"' -Verb RunAs -WindowStyle Hidden -ArgumentList '--ps-encoded','" + b64w + L"'"
            : L"Start-Process powershell -Verb RunAs -WindowStyle Hidden -ArgumentList '-NoProfile -EncodedCommand " + b64w + L"'";
        runCaptureOutput(L"powershell -NoProfile -Command \"" + outer + L"\"", 20000);
        bool ok = false;
        for (int i = 0; i < 30 && !ok; ++i) { if (fpsTaskPresent()) ok = true; else Sleep(1000); }
        bcLogStream(std::string("netstat: Aufgaben-Einrichtung ") + (ok ? "ok" : "NICHT abgeschlossen"));
        if (ok) osdAblehnungPruefen();
        laeuft = false;
    }).detach();
}
static void ensureOsdSetup() {
    // NICHTS Teures auf dem Aufrufer-Thread (showOsd/UI): frueher liefen die schtask-Checks
    // (fpsNeedsSetup/senseTaskPresent -> PowerShell, bis 8s je Aufruf) SYNCHRON beim OSD-Einschalten
    // und blockierten den UI-Thread bei JEDEM Toggle. Jetzt komplett im Hintergrund + pro Sitzung nur
    // einmal (g_osdSetupChecked). Der Sicht-Pfad bleibt so blitzschnell wie beim Hauptfenster.
    if (g_osdSetupRunning.load() || g_osdSetupChecked.load()) return;
    if (jv(loadSettings(), "osdSetupDeclined", false)) return;
    g_osdSetupRunning = true;
    fadenStart([]() {
        bool needFps = fpsNeedsSetup();          // teure Checks JETZT im Hintergrund
        bool sensorGap = sensorsNeedSetup();
        bool needPawnio = sensorGap && !pawnioInstalled();
        bool needSense = sensorGap && !senseTaskPresent();
        if (!needFps && !needPawnio && !needSense) { g_osdSetupChecked = true; g_osdSetupRunning = false; return; }
        auto q = [](std::wstring s) { size_t p = 0; while ((p = s.find(L'\'', p)) != std::wstring::npos) { s.insert(p, 1, L'\''); p += 2; } return s; };
        // 0) Erklaer-Dialog - listet nur, was wirklich fehlt.
        const bool en = uiLang() == L"en";
        std::wstring parts;
        if (needFps)        parts += en ? L"• FPS measurement: small background service of " + appDisplayName() + L" (reads Windows performance data, no driver)\n"
                                        : L"• FPS-Messung: kleiner Hintergrunddienst von " + appDisplayName() + L" (liest Windows-Leistungsdaten, kein Treiber)\n";
        if (needPawnio)     parts += en ? L"• CPU temperature & power: signed open-source driver PawnIO (included in the package, signature is checked)\n"
                                        : L"• CPU-Temperatur & -Verbrauch: signierter Open-Source-Treiber PawnIO (liegt dem Paket bei, Signatur wird geprüft)\n";
        else if (needSense) parts += en ? L"• CPU temperature & power: background service for the PawnIO driver\n"
                                        : L"• CPU-Temperatur & -Verbrauch: Hintergrunddienst für den PawnIO-Treiber\n";
        std::wstring dlg = (en
            ? L"So that the OSD can show all values, " + appDisplayName() + L" sets up once:\n\n" + parts +
              L"\nWindows will ask for your confirmation ONCE (administrator rights). After that everything runs automatically – without further prompts."
            : L"Damit das OSD alle Werte anzeigen kann, richtet " + appDisplayName() + L" einmalig ein:\n\n" + parts +
              L"\nGleich fragt Windows EINMAL nach deiner Bestätigung (Administratorrechte). Danach läuft alles automatisch – ohne weitere Nachfragen.")
            + einrichtungWarum(en) +
            (en ? L"\n\nIf you cancel, these values stay off until you make up for it via \"Set up now\"."
                : L"\n\nBei „Abbrechen“ bleiben diese Werte aus, bis du es über „Jetzt einrichten“ nachholst.");
        // Bei offenem Live-Editor (topmost Vollbildfenster) lag der Dialog sonst unsichtbar dahinter.
        if (MessageBoxW(g_hwnd, dlg.c_str(), en ? L"Set up PlainOSD" : L"PlainOSD einrichten", MB_OKCANCEL | MB_ICONINFORMATION | MB_SETFOREGROUND | (g_osdEdit ? MB_TOPMOST : 0)) != IDOK) {
            settingsAendern([&](json& s) { s["osdSetupDeclined"] = true; });
            sendToUi("osd-fps-off", nullptr);   // Schalter zurueck auf "aus", nicht staendig neu fragen
            g_osdSetupRunning = false; return;
        }
        auto status     = [](const std::string& m) { sendToUiMulti("osd-setup-status", json::array({ m, false })); };
        auto statusDone = [](const std::string& m) { sendToUiMulti("osd-setup-status", json::array({ m, true })); };
        auto statusOff  = []()                      { sendToUiMulti("osd-setup-status", json::array({ nullptr, false })); };
        // 1) PawnIO-Installer non-elevated laden + Authenticode-Signatur pruefen.
        std::wstring setupExe;
        if (needPawnio) {
            // Mitgeliefertes Setup bevorzugen (offline, getestete Version); Rueckfall: gepinnter Download 2.2.0.
            setupExe = bundledSetup(L"PawnIO_setup.exe");
            std::wstring dl;
            if (!setupExe.empty()) {
                status(zs("OSD-Einrichtung: Prüfe die Signatur des mitgelieferten PawnIO-Installers ...", "OSD setup: checking the signature of the included PawnIO installer ..."));
                dl = L"(Get-AuthenticodeSignature '" + q(setupExe) + L"').Status";
                bcLogStream("osd-setup: PawnIO aus dem Paket: " + narrow(setupExe));
            } else {
                status(zs("OSD-Einrichtung: Lade PawnIO-Treiber herunter und prüfe die Signatur ...", "OSD setup: downloading the PawnIO driver and checking its signature ..."));
                wchar_t tmp[MAX_PATH]; GetTempPathW(MAX_PATH, tmp);
                setupExe = std::wstring(tmp) + L"PawnIO_setup.exe";
                dl = L"Invoke-WebRequest -Uri 'https://github.com/namazso/PawnIO.Setup/releases/download/2.2.0/PawnIO_setup.exe' -OutFile '"
                    + q(setupExe) + L"' -UseBasicParsing; (Get-AuthenticodeSignature '" + q(setupExe) + L"').Status";
            }
            std::string out = runCaptureOutput(L"powershell -NoProfile -Command \"" + dl + L"\"", 180000);
            if (out.find("Valid") == std::string::npos) {
                statusOff();
                MessageBoxW(g_hwnd, en
                    ? L"The PawnIO driver could not be downloaded or verified.\nPlease check your internet connection - setup will be offered again the next time you turn on the OSD."
                    : L"Der PawnIO-Treiber konnte nicht geladen oder verifiziert werden.\nBitte Internetverbindung prüfen - die Einrichtung wird beim nächsten Einschalten des OSD erneut angeboten.",
                    en ? L"PawnIO download failed" : L"PawnIO-Download fehlgeschlagen", MB_OK | MB_ICONERROR);
                g_osdSetupRunning = false; return;
            }
        }
        // 2) EIN elevated Aufruf: [PawnIO-Silent-Install] + [FPS-Task] + [Sensor-Task].
        wchar_t exeW[MAX_PATH]; GetModuleFileNameW(nullptr, exeW, MAX_PATH);
        std::wstring exe = q(exeW);
        // Beschreibung je Aufgabe: die Aufgabenplanung zeigt sie - der Nutzer soll sehen, was das ist
        auto taskPs = [&](const std::wstring& task, const std::wstring& arg, const std::wstring& v) -> std::wstring {
            std::wstring desc = (arg == L"--fps-broker")
                ? L"K-Toolz (PlainOSD): FPS-Messung über Windows-ETW. Startet nur auf Anforderung der App, kein Autostart."
                : L"K-Toolz (PlainOSD): CPU-Sensoren (Temperatur, Verbrauch) über den PawnIO-Treiber. Startet nur mit dem OSD, kein Autostart.";
            return std::wstring(v.empty() ? kUnregisterLegacy : L"") + psBrokerAction((L"a" + v).c_str(), arg.c_str()) +
                   L"$p" + v + L"=New-ScheduledTaskPrincipal -UserId $env:USERNAME -RunLevel Highest -LogonType Interactive; "
                   L"$s" + v + L"=New-ScheduledTaskSettingsSet -AllowStartIfOnBatteries -DontStopIfGoingOnBatteries -ExecutionTimeLimit ([TimeSpan]::Zero) -MultipleInstances IgnoreNew; "
                   L"Register-ScheduledTask -TaskName '" + task + L"' -Description '" + desc + L"' -Action $a" + v + L" -Principal $p" + v + L" -Settings $s" + v + L" -Force";
        };
        std::vector<std::wstring> ps;
        // Wie bei ViGEmBus: die erhoehte Seite kopiert das Setup zuerst nach %ProgramFiles% (fuer normale
        // Benutzer nur lesbar), prueft die KOPIE und startet nur sie - kein Tausch zwischen Pruefung und
        // Bestaetigung. SHA-256 = Version 2.2.0, dieselbe wie in build-installer.ps1.
        if (needPawnio) ps.push_back(
            L"$pd = Join-Path $env:ProgramFiles ('K-Toolz-Setup-' + [guid]::NewGuid().ToString('N')); "
            L"New-Item -ItemType Directory -Path $pd -Force | Out-Null; $pe = Join-Path $pd 'PawnIO_setup.exe'; "
            L"try { Copy-Item -LiteralPath '" + q(setupExe) + L"' -Destination $pe -Force; "
            L"if ((Get-AuthenticodeSignature -LiteralPath $pe).Status -eq 'Valid' -and (Get-FileHash -LiteralPath $pe -Algorithm SHA256).Hash -eq '1F519A22E47187F70A1379A48CA604981C4FCF694F4E65B734AAA74A9FBA3032') { "
            L"Start-Process -FilePath $pe -ArgumentList '-install','-silent' -Wait } } "
            L"finally { Remove-Item -LiteralPath $pd -Recurse -Force -ErrorAction SilentlyContinue }");
        if (needFps || needSense || needPawnio) ps.push_back(psBrokerCopy());   // geschuetzte Kopie fuer beide Aufgaben (H1)
        if (needFps)    ps.push_back(taskPs(L"K-Toolz-FPS", L"--fps-broker", L""));
        if (needSense || needPawnio) ps.push_back(taskPs(L"K-Toolz-Sensors", L"--sensor-broker", L"2"));
        std::wstring inner; for (size_t i = 0; i < ps.size(); ++i) { if (i) inner += L"; "; inner += ps[i]; }
        std::string b64 = b64encode((const uint8_t*)inner.data(), inner.size() * 2);   // UTF-16LE wie PowerShell -EncodedCommand
        std::wstring b64w = widen(b64);
        std::wstring elevExe = binDir() + L"\\k-toolz-elevate.exe";
        std::wstring outer = (GetFileAttributesW(elevExe.c_str()) != INVALID_FILE_ATTRIBUTES)
            ? L"Start-Process -FilePath '" + q(elevExe) + L"' -Verb RunAs -WindowStyle Hidden -ArgumentList '--ps-encoded','" + b64w + L"'"
            : L"Start-Process powershell -Verb RunAs -WindowStyle Hidden -ArgumentList '-NoProfile -EncodedCommand " + b64w + L"'";
        status(zs("OSD-Einrichtung: Warte auf deine Bestaetigung (Windows-Sicherheitsabfrage) ...", "OSD setup: waiting for your confirmation (Windows security prompt) ..."));
        // Ablehnung der Windows-Abfrage direkt erkennen (Start-Process wirft dann) - wie bei StutterHunter.
        // Frueher lief danach die Warteschleife bis zu 90 Durchlaeufe weiter (Pruefbericht 09.12., P5).
        std::string elevOut = runCaptureOutput(L"powershell -NoProfile -Command \"try { " + outer + L" -ErrorAction Stop; 'ELEV-OK' } catch { 'ELEV-ABGELEHNT' }\"", 20000);
        const bool abgelehnt = elevOut.find("ELEV-ABGELEHNT") != std::string::npos;
        if (abgelehnt) bcLogStream("osd-setup: Windows-Abfrage abgelehnt");
        // 3) Warten, bis alles da ist (Install braucht Momente), dann Broker anwerfen.
        bool working = false, ok = false;
        for (int tries = 0; tries < 90 && !abgelehnt; ++tries) {
            bool fpsOk = !needFps || fpsTaskPresent();
            bool pioOk = !needPawnio || pawnioInstalled();
            bool senseOk = (!needSense && !needPawnio) || senseTaskPresent();
            bool progressed = (needPawnio && pawnioInstalled()) || (needFps && fpsTaskPresent()) || ((needSense || needPawnio) && senseTaskPresent());
            if (!working && progressed) { working = true; status(zs("OSD-Einrichtung: Installiere und richte Hintergrunddienste ein ...", "OSD setup: installing and setting up background services ...")); }
            if (fpsOk && pioOk && senseOk) { ok = true; break; }
            Sleep(1000);
        }
        statusDone(ok ? zs("OSD-Einrichtung abgeschlossen - alle Werte kommen gleich rein. ✓", "OSD setup complete - all values will appear in a moment. ✓")
                      : zs("OSD-Einrichtung nicht abgeschlossen - erneut ueber Einstellungen → Overlay.", "OSD setup not completed - try again under Settings → Overlay."));
        brokerSpawnReset(); brokersEnsure();   // Broker sofort anwerfen (Spawn-Sperre/Backoff zuruecksetzen)
        if (ok) { g_osdSetupChecked = true; sendToUi("osd-setup-ok", nullptr); }   // Sitzung gilt als geprueft; Hinweis im Reiter ausblenden
        else {
            // Nicht abgeschlossen (abgelehnt/Zeitueberschreitung): wie ein "Abbrechen" im Erklaerdialog
            // behandeln - nicht bei jedem Einschalten neu fragen, aber die Zeile "Jetzt einrichten"
            // zeigen. Frueher galt die Sitzung als "geprueft": kein Knopf, kein zweiter Versuch bis
            // zum App-Neustart, obwohl die Meldung auf die Einstellungen verwies (Pruefbericht 09.12., P1).
            settingsAendern([&](json& s) { s["osdSetupDeclined"] = true; });
            sendToUi("osd-fps-off", nullptr);
        }
        g_osdSetupRunning = false;
    }).detach();
}

// === Ruckler-Blackbox: Shell-Seite (Mess-Session steuern, Befunde einsammeln) =========
// Design: capture-cpp/BOTTLENECK-PLAN.md. Der eigentliche Messer ist der elevated
// Analyze-Broker (--analyze-broker, geplante Aufgabe K-Toolz-Analyze, LAZY beim
// ersten Start registriert - ensureOsdSetup bleibt unangetastet, Bestandsnutzer sehen
// nur dann einen UAC-Dialog, wenn sie das Feature wirklich benutzen). Die Shell:
// schreibt context.json (Spiel/Aufloesung/HDR/Streaming/Build), setzt wanted=1 im
// Kontroll-SHM, startet die Aufgabe, tailt findings.jsonl (Byte-Offset) und pusht
// Status/Befunde an UI + Analyse-OSD. Beim Stop wartet sie auf den fertigen Bericht.
#define TIMER_ANALYZE 119
static HANDLE g_anShm = nullptr;
static std::atomic<bool> g_anMeasuring{ false };   // auch aus dem Slow-Channel-Thread gelesen (analyzeRescueFindings)
static bool g_anStopping = false;
static uint64_t g_anTailOff = 0;
static uint32_t g_anLastFindingPushed = 0;
static bool g_anSeenAlive = false;      // Broker hat in DIESER Messung schon einmal gelebt
static uint32_t g_anStartTick = 0;      // Messstart (fuer die Nie-Gestartet-Grenze)
static uint32_t g_anSid = 0;            // Sitzungsnummer dieser Messung (SHM mem[15], Broker spiegelt sie in mem[14]/[63])
// Ergebnis der letzten Messung fuer die UI (bleibt bis zum naechsten Start stehen):
// 0 ok/keins, 1 Broker kam nicht hoch, 2 Broker unerwartet weg, 3 Messquelle nicht startbar, 4 Bericht nicht gespeichert
static std::atomic<int> g_anErr{ 0 };
static std::atomic<bool> g_anSetupRunning{ false };
static std::atomic<int> g_anReady{ -1 };   // -1 unbekannt (Check laeuft), 0 nicht eingerichtet, 1 bereit
static std::atomic<int> g_anSense{ 1 };    // Empfindlichkeit 0/1/2 (Cache des Settings analyzeSense)
static std::atomic<bool> g_anPreview{ false };   // Analyse-OSD-Vorschau aktiv (Regler wird gezogen)
static bool g_osdPreview = false;                // Gaming-OSD-Vorschau aktiv (Regler im Overlay-Reiter)
static bool g_osdPrevData = false;               // PlainOSD-Reiter offen: Messwerte zusaetzlich ans Hauptfenster (Vorschau-Overlay mit echter Hardware)
static std::wstring analyzeDirW() { return dataDir() + L"\\analyze"; }
static bool anShmOpen() {
    if (g_anShm) return true;
    g_anShm = CreateFileMappingA(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, 256, "Local\\KToolzOSDAnalyze");
    return g_anShm != nullptr;
}
static void anShmWriteApp(uint32_t wanted, uint32_t targetPid, uint32_t mode) {
    if (!anShmOpen()) return;
    void* p = MapViewOfFile(g_anShm, FILE_MAP_ALL_ACCESS, 0, 0, 0);
    if (!p) return;
    uint32_t* m = (uint32_t*)p;
    m[15] = g_anSid;
    m[16] = GetTickCount(); m[17] = wanted; m[18] = targetPid;
    m[19] = mode | ((uint32_t)(g_anSense.load() & 3) << 4);   // Bits 4-5: Empfindlichkeits-Regler
    UnmapViewOfFile(p);
}
static bool anShmRead(uint32_t out[64]) {
    if (!anShmOpen()) return false;
    void* p = MapViewOfFile(g_anShm, FILE_MAP_ALL_ACCESS, 0, 0, 0);
    if (!p) return false;
    memcpy(out, p, 256); UnmapViewOfFile(p);
    return true;
}
static bool analyzeTaskPresent() { return schtaskPresent(L"K-Toolz-Analyze"); }
// Kontext-Metadaten fuer den Bericht (User-Kernanforderung "Laeufe vergleichen"):
// ohne Spiel/Aufloesung/HDR/Streaming/Buildstand sind zwei Laeufe nicht vergleichbar.
static void analyzeWriteContext() {
    json ctx;
    {   // laufendes Spiel aus Eigen-/Fremdstart-Erkennung (Fallback: leer -> Broker nimmt Praesentierer)
        std::lock_guard<std::mutex> lk(g_launchMx);
        for (auto& s : g_launches) if (s.started && !s.done) { ctx["game"] = narrow(s.gamePath); break; }
        if (!ctx.contains("game")) for (auto& [exe, es] : g_extSessions) { ctx["game"] = es.gamePath; break; }
    }
    HMONITOR hm = MonitorFromPoint({ 0, 0 }, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFOEXW mi{}; mi.cbSize = sizeof(mi); GetMonitorInfoW(hm, &mi);
    DEVMODEW dm{}; dm.dmSize = sizeof(dm);
    if (EnumDisplaySettingsW(mi.szDevice, ENUM_CURRENT_SETTINGS, &dm))
        ctx["resolution"] = std::to_string(dm.dmPelsWidth) + "x" + std::to_string(dm.dmPelsHeight) + "@" + std::to_string(dm.dmDisplayFrequency);
    ctx["hdr"] = lulaunch::hdrState().enabled;   // tatsaechlicher Zustand - vorher nur "vom Launcher geschaltet" (S5)
    ctx["streaming"] = g_streamSrvUp;
    RTL_OSVERSIONINFOW vi{ sizeof(vi) };
    { auto f = (LONG(WINAPI*)(RTL_OSVERSIONINFOW*))GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlGetVersion");
      if (f && f(&vi) == 0) ctx["winBuild"] = (int)vi.dwBuildNumber; }
    ctx["appVersion"] = shellVersion();
    CreateDirectoryW(analyzeDirW().c_str(), nullptr);
    CreateDirectoryW((analyzeDirW() + L"\\current").c_str(), nullptr);
    writeFile(analyzeDirW() + L"\\current\\context.json", ctx.dump());
}
static void analyzePushStatus() {   // UI-Statuszeile (Reiter) + Analyse-OSD speisen
    uint32_t m[64] = {};
    bool have = anShmRead(m);
    json st = { {"measuring", g_anMeasuring.load()}, {"stopping", g_anStopping},
                {"state", have ? (int)m[2] : 0}, {"spikes", have ? (int)m[3] : 0},
                {"sec", have ? (int)m[12] : 0}, {"avgFps", have ? m[6] / 10.0 : 0},
                {"medianFt", have ? m[5] / 100.0 : 0}, {"cswPerSec", have ? (int)m[7] : 0},
                {"selfPermille", have ? (int)m[8] : 0}, {"err", have ? (int)m[9] : 0},
                {"target", have && m[11] ? luetw::pidExeName(m[11]) : ""},
                {"ready", g_anReady.load()}, {"setupRunning", g_anSetupRunning.load()},
                {"lastError", g_anErr.load()} };
    sendToUi("analyze-status", st);
}
// Analyse-OSD-Feed (JEDER 200-ms-Tick): Status + die ECHTEN letzten Frametimes aus dem
// SHM-Ring (mem[20]=Frame-Zaehler, mem[21..60]=ftX100) - erst damit lebt der Schrieb;
// der 1-Hz-Median allein sah aus wie ein Lineal (User-Befund "0,0 WOW").
static void analyzeFeedOsd() {
    uint32_t m[64] = {};
    if (!anShmRead(m)) return;
    json fts = json::array();
    for (int i = 0; i < 40; ++i) if (m[21 + i]) fts.push_back(m[21 + i] / 100.0);
    static const char* LIMKEY[] = { "unknown", "gpu", "cpu", "cpu-core", "framecap", "throttle", "vram" };
    json d = { {"sec", (int)m[12]}, {"spikes", (int)m[3]}, {"avgFps", m[6] / 10.0},
               {"medianFt", m[5] / 100.0}, {"frameNo", m[20]}, {"fts", fts},
               {"selfPermille", (int)m[8]}, {"err", (int)m[9]},
               {"limit", LIMKEY[m[13] < 7 ? m[13] : 0]},
               {"target", m[11] ? luetw::pidExeName(m[11]) : ""} };
    { std::lock_guard<std::mutex> lk(g_kbMx); d["hotkey"] = g_anHotkeyTxt; }
    sendToAnalyzeOsd("an-data", d);
}
static void analyzeTailFindings() {   // neue Befund-Zeilen aus findings.jsonl an UI/OSD pushen
    FILE* f = nullptr;
    if (_wfopen_s(&f, (analyzeDirW() + L"\\current\\findings.jsonl").c_str(), L"rb") != 0 || !f) return;
    _fseeki64(f, 0, SEEK_END);
    int64_t sz = _ftelli64(f);
    if (sz > (int64_t)g_anTailOff) {
        _fseeki64(f, g_anTailOff, SEEK_SET);
        std::string chunk((size_t)(sz - g_anTailOff), 0);
        fread(chunk.data(), 1, chunk.size(), f);
        g_anTailOff = (uint64_t)sz;
        size_t pos = 0;
        while (pos < chunk.size()) {
            size_t nl = chunk.find('\n', pos);
            if (nl == std::string::npos) { g_anTailOff -= (chunk.size() - pos); break; }   // halbe Zeile: naechster Tick
            std::string line = chunk.substr(pos, nl - pos);
            pos = nl + 1;
            json j = json::parse(line, nullptr, false);
            if (j.is_object()) sendToAnalyzeOsd("an-finding", j);   // die Haupt-UI hat keinen Empfaenger (analyze-finding entfernt)
        }
    }
    fclose(f);
}
static void analyzeEnsureReadyCheck();
// Broker fertig (oder aufgegeben) -> GENAU den Bericht dieser Sitzung melden, aufraeumen.
// Frueher wurde der juengste report-*.json nach Schreibzeit gemeldet: nach Absturz, Nie-
// Gestartet oder langem Abschluss oeffnete die Werkbank so einen ALTEN Lauf als Ergebnis.
// report = Dateiname (leer = kein Bericht), err = Grund fuer die UI (g_anErr-Codes).
static void analyzeFinish(const std::wstring& report, int err) {
    KillTimer(g_hwnd, TIMER_ANALYZE);
    g_anMeasuring = false; g_anStopping = false; g_anTailOff = 0;
    anShmWriteApp(0, 0, 0);   // ein spaeter noch anlaufender Broker dieser Sitzung beendet sich sofort
    showAnalyzeOsd(false);
    std::wstring newest = report;
    if (!newest.empty() && GetFileAttributesW((analyzeDirW() + L"\\" + newest).c_str()) == INVALID_FILE_ATTRIBUTES) {
        bcLogStream("analyze: gemeldeter Bericht fehlt: " + narrow(newest));
        newest.clear(); if (!err) err = 4;
    }
    g_anErr = err;
    if (err == 1) { g_anReady = -1; analyzeEnsureReadyCheck(); }   // Aufgabe weg? -> Einrichten wieder anbieten
    analyzePushStatus();
    sendToUi("analyze-done", newest.empty() ? json(nullptr) : json(narrow(newest)));
    bcLogStream("analyze: Messung beendet" + (newest.empty() ? std::string(" ohne Bericht (Grund ") + std::to_string(err) + ")" : " -> " + narrow(newest)));
}
// Berichtsdateien: Verlauf, Laden, Notiz, Loeschen und das Retten der Blackbox laufen im
// Hintergrund (Slow-Channel) und teilen sich diese Sperre (Meta-Cache, Lesen/Schreiben).
static std::mutex g_anFileMx;
// Blackbox retten (Pruefbericht M2): Endete eine Messung ohne Bericht (Broker-Absturz,
// Herunterfahren, Bericht nicht schreibbar), liegt current\\findings.jsonl noch da. Vorher
// loeschte der naechste Start sie ungelesen. Jetzt wird daraus ein als unvollstaendig
// markierter Bericht: Befunde + Urteil, ohne Frame-Kurve. Nie waehrend ein Broker arbeitet.
static void analyzeRescueFindings() {
    std::lock_guard<std::mutex> lk(g_anFileMx);
    if (g_anMeasuring) return;
    uint32_t m[64] = {};
    if (anShmRead(m) && (m[2] == 1 || m[2] == 3) && (uint32_t)(GetTickCount() - m[1]) < 5000) return;
    const std::wstring cur = analyzeDirW() + L"\\current", jf = cur + L"\\findings.jsonl";
    WIN32_FILE_ATTRIBUTE_DATA fa{};
    if (!GetFileAttributesExW(jf.c_str(), GetFileExInfoStandard, &fa)) return;
    const std::string raw = readFile(jf);
    json fs = json::array();
    size_t a = 0;
    while (a < raw.size() && fs.size() < 5000) {
        size_t e = raw.find('\n', a); if (e == std::string::npos) e = raw.size();
        json f = json::parse(raw.substr(a, e - a), nullptr, false);   // letzte Zeile evtl. abgeschnitten -> verworfen
        if (f.is_object() && f.contains("suspects") && f["suspects"].is_array() && jv(f, "t", -1.0) >= 0) fs.push_back(std::move(f));
        a = e + 1;
    }
    if (fs.empty()) { DeleteFileW(jf.c_str()); return; }
    FILETIME lft{}; SYSTEMTIME st{};
    FileTimeToLocalFileTime(&fa.ftLastWriteTime, &lft); FileTimeToSystemTime(&lft, &st);
    char ts[32], wall[32];
    sprintf_s(ts, "%04d%02d%02d-%02d%02d%02d", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    sprintf_s(wall, "%04d-%02d-%02dT%02d:%02d:%02d", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    double durS = 0;
    std::vector<std::pair<std::pair<std::string, std::string>, int>> agg;   // je Befund nur der Hauptverdaechtige (wie der Broker)
    for (auto& f : fs) {
        durS = (std::max)(durS, jv(f, "t", 0.0));
        if (f["suspects"].empty() || !f["suspects"][0].is_object()) continue;
        auto key = std::make_pair(jv(f["suspects"][0], "kind", ""), jv(f["suspects"][0], "name", ""));
        bool da = false; for (auto& x : agg) if (x.first == key) { x.second++; da = true; break; }
        if (!da) agg.push_back({ key, 1 });
    }
    std::stable_sort(agg.begin(), agg.end(), [](const auto& x, const auto& y) { return x.second > y.second; });
    json ctx = json::parse(readFile(cur + L"\\context.json"), nullptr, false);
    if (!ctx.is_object()) ctx = json::object();
    std::string game = jv(ctx, "game", "");
    { size_t sl = game.find_last_of("\\/"); if (sl != std::string::npos) game = game.substr(sl + 1); }
    json ag = json::array();
    for (size_t i = 0; i < agg.size() && i < 8; ++i) ag.push_back({ {"kind", agg[i].first.first}, {"name", agg[i].first.second}, {"hits", agg[i].second} });
    json rep = { {"version", 2}, {"incomplete", true}, {"wall", wall}, {"durS", std::ceil(durS)}, {"pid", 0}, {"frames", 0},
                 {"avgFps", 0}, {"p1LowFps", 0}, {"medianFtMs", 0}, {"p99FtMs", 0},
                 {"spikes", (int)fs.size()}, {"spikesPerMin", durS > 0 ? fs.size() * 60.0 / durS : 0.0},
                 {"verdictKey", agg.empty() ? "clean" : agg[0].first.first}, {"verdictHits", agg.empty() ? 0 : agg[0].second},
                 {"verdictName", agg.empty() ? "" : agg[0].first.second}, {"game", game}, {"gpu", ""}, {"gpuDriver", ""},
                 {"context", ctx}, {"note", ""}, {"ftSeries", json::array()}, {"findings", fs}, {"aggregate", ag} };
    const std::wstring out = analyzeDirW() + L"\\report-" + widen(ts) + L".json";
    if (GetFileAttributesW(out.c_str()) == INVALID_FILE_ATTRIBUTES && !writeFile(out, rep.dump(-1, ' ', false, json::error_handler_t::replace))) return;   // nicht schreibbar: Blackbox liegen lassen
    DeleteFileW(jf.c_str());
    bcLogStream("analyze: Blackbox einer abgebrochenen Messung gerettet (" + std::to_string(fs.size()) + " Befunde)");
}
static uint32_t g_anDeadSince = 0;   // Totmann: seit wann der Broker-Herzschlag fehlt (0 = lebt)
static void analyzeStartMeasurement() {
    if (g_anMeasuring) return;
    analyzeRescueFindings();   // VOR dem neuen Kontext: context.json gehoert noch zur abgebrochenen Messung
    analyzeWriteContext();
    g_anTailOff = 0; g_anLastFindingPushed = 0;
    DeleteFileW((analyzeDirW() + L"\\current\\findings.jsonl").c_str());
    uint32_t target = 0;
    { std::lock_guard<std::mutex> lk(g_launchMx); (void)target; }   // Ziel-PID waehlt der Broker (aktivster Praesentierer)
    g_anSense = jv(loadSettings(), "analyzeSense", 1);   // Empfindlichkeits-Regler -> SHM-Bits
    { uint32_t n = GetTickCount() | 1; if (n == g_anSid) n += 2; g_anSid = n; }   // neue Sitzung
    anShmWriteApp(1, 0, 0);
    g_anMeasuring = true; g_anStopping = false; g_anErr = 0;
    g_anSeenAlive = false; g_anDeadSince = 0; g_anStartTick = GetTickCount();   // Totmann erst scharf, wenn der Broker einmal lebte
    showAnalyzeOsd(true);   // eigenes Analyse-Overlay einblenden (nur waehrend der Messung)
    applyAnalyzeOsdConfig();   // Groesse/Deckkraft/Ecke aus den Settings anwenden
    SetTimer(g_hwnd, TIMER_ANALYZE, 100, nullptr);   // 100ms = Takt des Broker-SHM-Schriebs; 200ms liess jeden 2. Schrieb aus -> ruckelige Kurve
    fadenStart([]() { runTask(L"K-Toolz-Analyze"); }).detach();
    bcLogStream("analyze: Messung gestartet");
    analyzePushStatus();
}
// Hintergrund-Check "ist die Aufgabe eingerichtet?" (PowerShell, bis 8s) - einmalig,
// gefuettert wird g_anReady; die UI zeigt danach "Einrichten" ODER "Messung starten".
static void analyzeEnsureReadyCheck() {
    static std::atomic<bool> running{ false };
    if (g_anReady.load() != -1 || running.exchange(true)) return;
    fadenStart([]() {
        g_anReady = analyzeTaskPresent() ? 1 : 0;
        running = false;   // wiederholbar (nach "Broker kam nicht hoch" wird neu geprueft)
        analyzePushStatus();
    }).detach();
}
// EXPLIZITER Einrichtungs-Schritt (User-Vorgabe): bewusst VOR dem ersten Spielstart
// durchfuehrbar, startet danach KEINE Messung automatisch - so ist der erste echte
// Messlauf sauber (keine UAC-/Setup-/Spielstart-Stoergeraeusche im Ergebnis).
static void ensureAnalyzeSetup() {
    if (g_anSetupRunning.exchange(true)) return;
    analyzePushStatus();
    fadenStart([]() {
        if (analyzeTaskPresent()) {
            g_anReady = 1; g_anSetupRunning = false; analyzePushStatus(); return;
        }
        const bool en = uiLang() == L"en";   // Einrichtungs-Meldungen in der Oberflaechensprache (Pruefbericht, Anzeige)
        std::wstring dlg = en
            ? L"For measuring, " + appDisplayName() + L" sets up a background service once\n"
              L"(reads Windows performance data: frame times, driver latencies, process load).\n\n"
              L"Windows will ask for your confirmation ONCE (administrator rights).\n"
              L"NO driver is installed."
            : L"Für die Messung richtet " + appDisplayName() + L" einmalig einen Hintergrunddienst ein\n"
              L"(Windows-Leistungsdaten lesen: Frametimes, Treiber-Latenzen, Prozess-Last).\n\n"
              L"Gleich fragt Windows EINMAL nach deiner Bestätigung (Administratorrechte).\n"
              L"Es wird KEIN Treiber installiert.";
        dlg += einrichtungWarum(en);
        if (MessageBoxW(g_hwnd, dlg.c_str(), en ? L"Set up StutterHunter" : L"StutterHunter einrichten", MB_OKCANCEL | MB_ICONINFORMATION | MB_SETFOREGROUND) != IDOK) {
            g_anSetupRunning = false; analyzePushStatus(); return;
        }
        auto q = [](std::wstring s) { size_t p = 0; while ((p = s.find(L'\'', p)) != std::wstring::npos) { s.insert(p, 1, L'\''); p += 2; } return s; };
        wchar_t exeW[MAX_PATH]; GetModuleFileNameW(nullptr, exeW, MAX_PATH);
        (void)exeW;
        std::wstring inner = std::wstring(kUnregisterLegacy) + psBrokerCopy() + psBrokerAction(L"a", L"--analyze-broker") +
            L"$p=New-ScheduledTaskPrincipal -UserId $env:USERNAME -RunLevel Highest -LogonType Interactive; "
            L"$s=New-ScheduledTaskSettingsSet -AllowStartIfOnBatteries -DontStopIfGoingOnBatteries -ExecutionTimeLimit ([TimeSpan]::Zero) -MultipleInstances IgnoreNew; "
            L"Register-ScheduledTask -TaskName 'K-Toolz-Analyze' -Description 'K-Toolz (StutterHunter): Mess-Broker von StutterHunter (Frametimes, Treiber-Latenzen, Prozesslast über Windows-ETW). Startet nur für eine Messung, kein Autostart.' -Action $a -Principal $p -Settings $s -Force";
        std::string b64 = b64encode((const uint8_t*)inner.data(), inner.size() * 2);
        std::wstring b64w = widen(b64);
        std::wstring elevExe = binDir() + L"\\k-toolz-elevate.exe";
        std::wstring outer = (GetFileAttributesW(elevExe.c_str()) != INVALID_FILE_ATTRIBUTES)
            ? L"Start-Process -FilePath '" + q(elevExe) + L"' -Verb RunAs -WindowStyle Hidden -ArgumentList '--ps-encoded','" + b64w + L"'"
            : L"Start-Process powershell -Verb RunAs -WindowStyle Hidden -ArgumentList '-NoProfile -EncodedCommand " + b64w + L"'";
        // Ablehnung der Windows-Abfrage direkt erkennen: Start-Process wirft dann. Frueher
        // wurde danach noch bis zu 30x (je bis 8 s PowerShell) nach der Aufgabe gefragt -
        // minutenlang "Einrichtung laeuft", Hotkey gesperrt.
        std::string elevOut = runCaptureOutput(L"powershell -NoProfile -Command \"try { " + outer + L" -ErrorAction Stop; 'ELEV-OK' } catch { 'ELEV-ABGELEHNT' }\"", 20000);
        bool abgelehnt = elevOut.find("ELEV-ABGELEHNT") != std::string::npos;
        if (abgelehnt) bcLogStream("analyze-setup: Windows-Abfrage abgelehnt");
        bool ok = false;
        for (int i = 0; i < 30 && !ok && !abgelehnt; ++i) { if (analyzeTaskPresent()) ok = true; else Sleep(1000); }
        g_anReady = ok ? 1 : 0;
        if (ok) osdAblehnungPruefen();   // FPS/Sensoren sind ggf. mit umgestellt worden
        g_anSetupRunning = false;
        analyzePushStatus();
        // KEIN Auto-Messstart: bewusst getrennter Schritt, damit der erste echte Lauf
        // ohne Setup-/UAC-Stoergeraeusche ablaeuft (am besten VOR dem Spielstart einrichten).
        if (ok) MessageBoxW(g_hwnd, en
                ? L"Setup complete. ✓\n\nStutterHunter is ready - ideally start a measurement\nBEFORE you launch the game, or while the game is already running smoothly."
                : L"Einrichtung abgeschlossen. ✓\n\nStutterHunter ist jetzt bereit - starte eine Messung am besten,\nBEVOR du das Spiel startest bzw. während das Spiel bereits ruhig läuft.",
                L"StutterHunter", MB_OK | MB_ICONINFORMATION);
        else if (abgelehnt) MessageBoxW(g_hwnd, en
                ? L"The Windows security prompt was declined, so setup was not completed.\nJust start again whenever you want to use the analysis."
                : L"Die Windows-Sicherheitsabfrage wurde abgelehnt, die Einrichtung ist nicht abgeschlossen.\nEinfach erneut starten, wenn du die Analyse nutzen möchtest.",
                L"StutterHunter", MB_OK | MB_ICONWARNING);
        else MessageBoxW(g_hwnd, en
                ? L"Setup was not completed.\nJust start again whenever you want to use the analysis."
                : L"Die Einrichtung wurde nicht abgeschlossen.\nEinfach erneut starten, wenn du die Analyse nutzen möchtest.",
                L"StutterHunter", MB_OK | MB_ICONWARNING);
    }).detach();
}
static void analyzeStop() {
    if (!g_anMeasuring) return;
    g_anStopping = true;
    anShmWriteApp(0, 0, 0);   // Broker finalisiert und schreibt den Bericht
    bcLogStream("analyze: Stop angefordert - warte auf Bericht");
    analyzePushStatus();
}
static void analyzeToggle() {
    if (g_anMeasuring) { analyzeStop(); return; }
    if (g_anSetupRunning.load()) return;
    if (g_anReady.load() == 1) { analyzeStartMeasurement(); return; }   // eingerichtet -> direkt messen
    ensureAnalyzeSetup();   // sonst: expliziter Einrichtungs-Schritt (ohne Auto-Start)
}
static void analyzeTick() {   // TIMER_ANALYZE (100 ms): Heartbeat, Tail, Statuspush, Ende-Erkennung
    if (!g_anMeasuring) { KillTimer(g_hwnd, TIMER_ANALYZE); return; }
    anShmWriteApp(g_anStopping ? 0 : 1, 0, 0);
    analyzeTailFindings();
    analyzeFeedOsd();   // Analyse-OSD bei JEDEM Tick (10 Hz) mit echten Frametimes speisen
    {   // Click-Through periodisch nachziehen (1 Hz): Chromium kann seine internen Fenster
        // jederzeit (neu) erzeugen/verschieben - der einmalige Durchlauf bei Erstellung
        // liess Teilflaechen klick-blockierend zurueck (User-Befund "nicht an jeder Stelle").
        static uint32_t lastCt = 0;
        if (GetTickCount() - lastCt >= 1000) { lastCt = GetTickCount(); anMakeChildrenClickThrough(); }
    }
    static uint32_t lastPush = 0;
    uint32_t now = GetTickCount();
    if (now - lastPush >= 1000) { lastPush = now; analyzePushStatus(); }
    uint32_t m[64] = {};
    if (anShmRead(m)) {
        // Nur Lebenszeichen DIESER Sitzung zaehlen (mem[14] = Echo der Sitzungsnummer): der
        // Tick eines gerade beendeten Vorgaengers galt frueher als "lebt" - ein Neustart kurz
        // nach dem Stopp endete dann nach ~13 s als "Absturz?".
        const bool mine = m[14] == g_anSid;
        bool brokerAlive = mine && m[1] && (uint32_t)(GetTickCount() - m[1]) < 3000;
        if (brokerAlive) g_anSeenAlive = true;
        // Ergebnis dieser Sitzung steht fest: Broker meldet Berichtsnamen bzw. Fehlercode.
        if (m[63] == g_anSid) {
            std::wstring rep;
            if (m[61] && m[62]) { wchar_t nb[64]; swprintf_s(nb, L"report-%08u-%06u.json", m[61], m[62]); rep = nb; }
            analyzeFinish(rep, rep.empty() ? (m[9] == 100 ? 3 : 4) : 0);
            return;
        }
        // Stopp, bevor der Broker je lebte: nichts gemessen -> ohne Bericht, ohne Fehler
        // (wanted=0 aus analyzeFinish laesst einen spaet anlaufenden Broker sofort enden).
        if (g_anStopping && !g_anSeenAlive) { analyzeFinish(L"", 0); return; }
        // Totmann: Broker lebte, Herzschlag seit 10 s weg (auch waehrend der Auswertung gibt
        // er jetzt Herzschlag, state 3) -> ehrlich ohne Bericht beenden, keinen alten zeigen.
        // Erst SCHARF, wenn der Broker einmal gelebt hat (langsamer Aufgabenstart).
        // g_anDeadSince: je Messung zurueckgesetzt (analyzeStartMeasurement) - als function-static blieb der Stand der vorigen Messung stehen (S6)
        if (g_anSeenAlive && !brokerAlive) {
            if (!g_anDeadSince) g_anDeadSince = now;
            if (now - g_anDeadSince > 10000) {
                g_anDeadSince = 0;
                bcLogStream("analyze: Broker-Heartbeat weg - beende Messung (Absturz?)");
                analyzeFinish(L"", 2);
                return;
            }
        } else g_anDeadSince = 0;
        if (!g_anStopping && !g_anSeenAlive && (uint32_t)(now - g_anStartTick) > 30000) {
            bcLogStream("analyze: Broker kam nicht hoch (30s) - Messung beendet (Aufgabe eingerichtet? schtasks langsam?)");
            analyzeFinish(L"", 1);
            return;
        }
    }
}

// --- Eingabe-Bruecke: ViGEmBus-Ersteinrichtung (Muster ensureOsdSetup: Einwilligung,
// Setup aus dem Paket (drivers\), Authenticode-Pruefung, EIN UAC; Download nur als Rueckfall). Version
// GEPINNT: das Projekt ist archiviert, v1.22.0 ist der finale Stand - "latest"
// waere hier Zufall. Deinstallation macht der ViGEmBus-Installer selbst ueber
// Apps & Features (registriert sich dort als "Nefarius Virtual Gamepad Emulation Bus").
static std::atomic<bool> g_vigemSetupRunning{ false };
static std::mutex g_bridgePendingMx;            // Worker-Thread (input-bridge-start) vs. Setup-Thread
static json g_bridgePendingProfile;   // Profil, mit dem nach dem Treiber-Setup automatisch gestartet wird
static std::string g_bridgePendingId;           // dessen Profil-ID
static std::atomic<bool> g_bridgeStartAfterSetup{ false };   // true, wenn der Nutzer "Aktivieren" geklickt hat (nicht nur Setup)
static void ensureVigemSetup() {
    if (g_vigemSetupRunning.load() || lubridge::busInstalled()) return;
    if (jv(loadSettings(), "inputBridgeSetupDeclined", false)) return;
    g_vigemSetupRunning = true;
    fadenStart([]() {
        auto q = [](std::wstring s) { size_t p = 0; while ((p = s.find(L'\'', p)) != std::wstring::npos) { s.insert(p, 1, L'\''); p += 2; } return s; };
        auto status     = [](const std::string& m) { sendToUiMulti("input-bridge-setup-status", json::array({ m, false })); };
        auto statusDone = [](const std::string& m) { sendToUiMulti("input-bridge-setup-status", json::array({ m, true })); };
        auto statusOff  = []()                      { sendToUiMulti("input-bridge-setup-status", json::array({ nullptr, false })); };
        if (MessageBoxW(g_hwnd,
            (zs(L"Für WheelToPad (Joystick/Lenkrad als virtuelles Xbox-Gamepad) richtet ", L"For WheelToPad (joystick/wheel as a virtual Xbox gamepad), ") + appDisplayName() + zs(L" einmalig ein:\n\n"
            L"• Virtueller-Gamepad-Treiber ViGEmBus (signierter Open-Source-Treiber, liegt dem Paket bei, Signatur wird geprüft)\n\n"
            L"Gleich fragt Windows EINMAL nach deiner Bestätigung (Administratorrechte). Der Treiber lässt sich jederzeit über Apps & Features wieder deinstallieren.",
            L" sets up once:\n\n"
            L"• Virtual gamepad driver ViGEmBus (signed open-source driver, included in the package, signature is checked)\n\n"
            L"Windows will ask for your confirmation ONCE (administrator rights). You can uninstall the driver at any time via Apps & Features.")).c_str(),
            zs(L"WheelToPad einrichten", L"Set up WheelToPad"), MB_OKCANCEL | MB_ICONINFORMATION | MB_SETFOREGROUND) != IDOK) {
            settingsAendern([&](json& s) { s["inputBridgeSetupDeclined"] = true; });
            statusOff();   // Schalter zurueck, nicht staendig neu fragen
            g_vigemSetupRunning = false; return;
        }
        // 1) Installer non-elevated laden + pruefen: Authenticode-Signatur UND SHA-256-Pin.
        //    "Status = Valid" allein hiess nur "irgendwer hat gueltig signiert" - eine beliebige
        //    signierte EXE unter diesem Namen (der Paketordner ist benutzerbeschreibbar) haette
        //    gereicht. Der Pin ist derselbe wie in build-installer.ps1 (dort gemessen); beide
        //    nur gemeinsam und bewusst aendern.
        static const wchar_t* VIGEM_SHA256 = L"89220A7865076B342892F98865F3499FB7C4CFD673159E89D352C360FD014C6A";
        auto pruefPs = [&](const std::wstring& p) {
            return L"$f='" + q(p) + L"'; if ((Get-AuthenticodeSignature $f).Status -eq 'Valid' -and (Get-FileHash $f -Algorithm SHA256).Hash -eq '"
                + VIGEM_SHA256 + L"') { 'PRUEFUNG-OK' }";
        };
        std::wstring setupExe = bundledSetup(L"ViGEmBus_1.22.0_x64_x86_arm64.exe"), dl;
        if (!setupExe.empty()) {
            status(zs("WheelToPad: Prüfe die Signatur des mitgelieferten ViGEmBus-Installers ...", "WheelToPad: checking the signature of the included ViGEmBus installer ..."));
            dl = pruefPs(setupExe);
            bcLogStream("vigem-setup: ViGEmBus aus dem Paket: " + narrow(setupExe));
        } else {
            status(zs("WheelToPad: Lade ViGEmBus-Treiber herunter und prüfe die Signatur ...", "WheelToPad: downloading the ViGEmBus driver and checking its signature ..."));
            wchar_t tmp[MAX_PATH]; GetTempPathW(MAX_PATH, tmp);
            setupExe = std::wstring(tmp) + L"ViGEmBus_1.22.0_x64_x86_arm64.exe";
            dl = L"Invoke-WebRequest -Uri 'https://github.com/nefarius/ViGEmBus/releases/download/v1.22.0/ViGEmBus_1.22.0_x64_x86_arm64.exe' -OutFile '"
                + q(setupExe) + L"' -UseBasicParsing; " + pruefPs(setupExe);
        }
        std::string out = runCaptureOutput(L"powershell -NoProfile -Command \"" + dl + L"\"", 180000);
        if (out.find("PRUEFUNG-OK") == std::string::npos) {
            statusOff();
            MessageBoxW(g_hwnd, zs(L"Der ViGEmBus-Treiber konnte nicht geladen oder verifiziert werden.\nBitte Internetverbindung prüfen - die Einrichtung wird beim nächsten Aktivieren erneut angeboten.", L"The ViGEmBus driver could not be downloaded or verified.\nPlease check your internet connection - setup will be offered again the next time you turn it on."),
                zs(L"ViGEmBus-Download fehlgeschlagen", L"ViGEmBus download failed"), MB_OK | MB_ICONERROR);
            g_vigemSetupRunning = false; return;
        }
        // 2) EIN elevated Aufruf: Silent-Install (Advanced-Installer-Bundle: /exenoui /qn /norestart).
        //    Die erhoehte Seite kopiert den Installer zuerst nach %ProgramFiles% (fuer normale
        //    Benutzer nur lesbar, per icacls gemessen), prueft die KOPIE erneut und startet nur
        //    sie. Sonst haette Schadcode mit Benutzerrechten die Datei zwischen Pruefung und
        //    UAC-Bestaetigung austauschen koennen - und als Admin laufen lassen.
        std::wstring inner =
            L"$d = Join-Path $env:ProgramFiles ('K-Toolz-Setup-' + [guid]::NewGuid().ToString('N')); "
            L"New-Item -ItemType Directory -Path $d -Force | Out-Null; $e = Join-Path $d 'ViGEmBus-Setup.exe'; "
            L"try { Copy-Item -LiteralPath '" + q(setupExe) + L"' -Destination $e -Force; "
            L"if ((Get-AuthenticodeSignature $e).Status -eq 'Valid' -and (Get-FileHash $e -Algorithm SHA256).Hash -eq '" + std::wstring(VIGEM_SHA256) + L"') { "
            L"Start-Process -FilePath $e -ArgumentList '/exenoui','/qn','/norestart' -Wait } } "
            L"finally { Remove-Item -LiteralPath $d -Recurse -Force -ErrorAction SilentlyContinue }";
        std::string b64 = b64encode((const uint8_t*)inner.data(), inner.size() * 2);   // UTF-16LE wie PowerShell -EncodedCommand
        std::wstring b64w = widen(b64);
        std::wstring elevExe = binDir() + L"\\k-toolz-elevate.exe";
        std::wstring outer = (GetFileAttributesW(elevExe.c_str()) != INVALID_FILE_ATTRIBUTES)
            ? L"Start-Process -FilePath '" + q(elevExe) + L"' -Verb RunAs -WindowStyle Hidden -ArgumentList '--ps-encoded','" + b64w + L"'"
            : L"Start-Process powershell -Verb RunAs -WindowStyle Hidden -ArgumentList '-NoProfile -EncodedCommand " + b64w + L"'";
        status(zs("WheelToPad: Warte auf deine Bestätigung (Windows-Sicherheitsabfrage) ...", "WheelToPad: waiting for your confirmation (Windows security prompt) ..."));
        runCaptureOutput(L"powershell -NoProfile -Command \"" + outer + L"\"", 20000);
        // 3) Warten bis der Bus-Dienst da ist, dann Vollzug melden.
        bool ok = false;
        for (int i = 0; i < 90 && !(ok = lubridge::busInstalled()); ++i) Sleep(1000);
        // Der Nutzer hat "Aktivieren" geklickt (nicht nur eingerichtet) -> Bruecke jetzt auch
        // WIRKLICH starten, sonst bliebe der Schalter trotz erfolgreicher Installation auf "aus".
        // lubridge::start pusht input-bridge-active -> die UI kippt den Schalter auf "an".
        bool aktiviert = false;
        if (ok && g_bridgeStartAfterSetup) {
            json prof; std::string id;
            { std::lock_guard<std::mutex> lk(g_bridgePendingMx); prof = g_bridgePendingProfile; id = g_bridgePendingId; }
            bridgeAutoSet(""); aktiviert = lubridge::start(prof, "nach-setup", false, id);
        }
        g_bridgeStartAfterSetup = false;
        // Meldung nach dem TATSAECHLICHEN Ergebnis: frueher hiess es "aktiviert", auch wenn das
        // Aktivieren direkt nach der Installation scheiterte (Pruefbericht 09.12., W6).
        statusDone(!ok ? zs("Einrichtung nicht abgeschlossen - erneut über Einstellungen → WheelToPad.", "Setup not completed - try again under Settings → WheelToPad.")
                 : aktiviert ? zs("WheelToPad eingerichtet und aktiviert - das virtuelle Gamepad ist an. ✓", "WheelToPad is set up and enabled - the virtual gamepad is on. ✓")
                             : zs("WheelToPad eingerichtet. ✓ Das virtuelle Gamepad kannst du jetzt mit „Aktivieren“ einschalten.", "WheelToPad is set up. ✓ You can now turn on the virtual gamepad with “Enable”."));
        g_vigemSetupRunning = false;
    }).detach();
}
static json readGpuPdh();
// --- NVML (NVIDIA-Treiber-API, nvml.dll): temp/power/clock/vram wie readNvmlHandle ---
struct NvmlUtil { unsigned int gpu, mem; };
struct NvmlMem { unsigned long long total, freeB, used; };
static struct {
    bool tried = false, ok = false;
    int (*init)() = nullptr;
    int (*count)(unsigned int*) = nullptr;
    int (*byIndex)(unsigned int, void**) = nullptr;
    int (*name)(void*, char*, unsigned int) = nullptr;
    int (*util)(void*, NvmlUtil*) = nullptr;
    int (*temp)(void*, int, unsigned int*) = nullptr;
    int (*power)(void*, unsigned int*) = nullptr;
    int (*clock)(void*, int, unsigned int*) = nullptr;
    int (*mem)(void*, NvmlMem*) = nullptr;
    std::vector<std::pair<void*, std::string>> devices;   // handle + Modellname
} g_nvml;
// NVIDIA-Namen kuerzen (1:1 aus main.js:341): "NVIDIA "- und "GeForce "-Vorbau weg,
// sonst passt "RTX 4080 SUPER" nicht in die OSD-/Anzeige-Breite (Electron hatte das schon).
static std::string cleanNvidiaName(const std::string& raw) {
    // Regex einmal bauen (statisch) statt bei jedem Sensor-Tick
    static const std::regex reNv("^NVIDIA\\s+", std::regex::icase), reGf("GeForce\\s+", std::regex::icase);
    std::string n = raw;
    n = std::regex_replace(n, reNv, "");
    n = std::regex_replace(n, reGf, "");
    size_t a = n.find_first_not_of(" \t"), b = n.find_last_not_of(" \t");
    return a == std::string::npos ? std::string("NVIDIA") : n.substr(a, b - a + 1);
}
static void nvmlInitOnce() {
    if (g_nvml.tried) return;
    g_nvml.tried = true;
    HMODULE m = LoadLibraryW(L"nvml.dll");
    if (!m) m = LoadLibraryW(L"C:\\Program Files\\NVIDIA Corporation\\NVSMI\\nvml.dll");
    if (!m) return;
    g_nvml.init = (int(*)())GetProcAddress(m, "nvmlInit_v2");
    g_nvml.count = (int(*)(unsigned int*))GetProcAddress(m, "nvmlDeviceGetCount_v2");
    g_nvml.byIndex = (int(*)(unsigned int, void**))GetProcAddress(m, "nvmlDeviceGetHandleByIndex_v2");
    g_nvml.name = (int(*)(void*, char*, unsigned int))GetProcAddress(m, "nvmlDeviceGetName");
    g_nvml.util = (int(*)(void*, NvmlUtil*))GetProcAddress(m, "nvmlDeviceGetUtilizationRates");
    g_nvml.temp = (int(*)(void*, int, unsigned int*))GetProcAddress(m, "nvmlDeviceGetTemperature");
    g_nvml.power = (int(*)(void*, unsigned int*))GetProcAddress(m, "nvmlDeviceGetPowerUsage");
    g_nvml.clock = (int(*)(void*, int, unsigned int*))GetProcAddress(m, "nvmlDeviceGetClockInfo");
    g_nvml.mem = (int(*)(void*, NvmlMem*))GetProcAddress(m, "nvmlDeviceGetMemoryInfo");
    if (!g_nvml.init || !g_nvml.count || !g_nvml.byIndex || !g_nvml.util || g_nvml.init() != 0) return;
    unsigned int n = 0; g_nvml.count(&n);
    for (unsigned int i = 0; i < n; ++i) {
        void* h = nullptr;
        if (g_nvml.byIndex(i, &h) != 0 || !h) continue;
        char nm[96] = {}; if (g_nvml.name) g_nvml.name(h, nm, sizeof(nm));
        g_nvml.devices.push_back({ h, nm[0] ? cleanNvidiaName(nm) : "NVIDIA" });
    }
    g_nvml.ok = !g_nvml.devices.empty();
}
// Letzter gueltiger NVML-Datensatz je Handle + Zeitpunkt. Hintergrund (Notebook mit
// Hybrid-Grafik, gemeldet: "OSD pulsiert, GPU-Name wechselt sekuendlich"): schlaegt EIN
// NVML-Aufruf fehl (dGPU gerade im Runtime-D3-Schlaf, Treiber kurz beschaeftigt), fiel
// readGpuNative sofort auf den DXGI/PDH-Zweig zurueck - anderer Name (ungekuerzt),
// temp/power/clock = null -> Zeilen klappen im OSD weg und wieder auf. Jetzt ueberbrueckt
// der letzte gute Wert kurze Aussetzer; erst nach NVML_HOLD_MS wird umgeschaltet.
static const ULONGLONG NVML_HOLD_MS = 5000;
static std::unordered_map<void*, std::pair<json, ULONGLONG>> g_nvmlLast;
static json readNvmlHandle(void* h, const std::string& model) {
    NvmlUtil u{}; int rc = g_nvml.util(h, &u);
    if (rc != 0) {
        static ULONGLONG lastLog = 0; ULONGLONG now = GetTickCount64();
        if (now - lastLog > 10000) { lastLog = now; bcLogStream("osd-gpu: NVML-Auslastung fehlgeschlagen rc=" + std::to_string(rc) + " (" + model + ") - letzter Wert wird gehalten"); }
        auto it = g_nvmlLast.find(h);
        if (it != g_nvmlLast.end() && now - it->second.second < NVML_HOLD_MS) return it->second.first;
        return nullptr;
    }
    // Jeden Rueckgabecode pruefen (0 = NVML_SUCCESS): ein fehlgeschlagener Aufruf (z. B.
    // NVML_ERROR_NOT_SUPPORTED fuer Leistung auf manchen Notebook-GPUs) ergab vorher "0 W"/"0 Grad".
    // Jetzt bleibt das Feld null -> das OSD zeigt den Strich.
    unsigned int t = 0, mw = 0, c = 0; NvmlMem mem{};
    bool tOk = g_nvml.temp && g_nvml.temp(h, 0, &t) == 0;           // 0 = NVML_TEMPERATURE_GPU
    bool pOk = g_nvml.power && g_nvml.power(h, &mw) == 0;
    bool cOk = g_nvml.clock && g_nvml.clock(h, 0, &c) == 0;         // 0 = NVML_CLOCK_GRAPHICS
    bool mOk = g_nvml.mem && g_nvml.mem(h, &mem) == 0;
    json r = { {"brand", "NVIDIA"}, {"name", model}, {"load", u.gpu},
               {"temp", tOk ? json(t) : json(nullptr)},
               {"power", pOk ? json((double)((int)(mw / 100.0 + 0.5)) / 10.0) : json(nullptr)},   // W mit 1 Nachkommastelle wie main.js
               {"clock", cOk ? json(c) : json(nullptr)},
               {"vram", mOk ? json((long long)(mem.used / 1048576)) : json(nullptr)} };
    g_nvmlLast[h] = { r, GetTickCount64() };
    return r;
}
// AMD-Namen bereinigen (wie main.js): (R)/(TM) raus, "AMD "-Prefix + " Graphics"-Suffix weg.
static std::string cleanAmdName(const std::string& raw) {
    static const std::regex reRtm("\\((R|TM)\\)", std::regex::icase), reAmd("^AMD\\s+", std::regex::icase),
                            reGfx("\\s+Graphics$", std::regex::icase);   // einmal bauen statt je Tick
    std::string n = raw;
    n = std::regex_replace(n, reRtm, "");
    n = std::regex_replace(n, reAmd, "");
    n = std::regex_replace(n, reGfx, "");
    size_t a = n.find_first_not_of(" \t"), b = n.find_last_not_of(" \t");
    return a == std::string::npos ? std::string() : n.substr(a, b - a + 1);
}
// --- DXGI-Adapterliste (gecacht) + PDH-Werte je Adapter-LUID ---------------------
// Adapter aendern sich zur Laufzeit praktisch nie; vorher entstand je 200-ms-Tick bis zu
// zweimal eine neue DXGI-Fabrik. Jetzt alle 30 s neu einlesen. luidKey = Praefix der PDH-
// Instanznamen ("luid_0x<HighPart>_0x<LowPart>", 8 Hex-Stellen je Teil).
struct GpuAdapterInfo { UINT vendor = 0; std::string name; std::wstring luidKey; };   // name gekuerzt wie im OSD
static std::mutex g_dxgiAdMx;
static std::vector<GpuAdapterInfo> g_dxgiAd; static ULONGLONG g_dxgiAdAt = 0;
static std::vector<GpuAdapterInfo> dxgiAdapters() {
    std::lock_guard<std::mutex> lk(g_dxgiAdMx);
    ULONGLONG now = GetTickCount64();
    if (g_dxgiAdAt && now - g_dxgiAdAt < 30000) return g_dxgiAd;
    g_dxgiAdAt = now; g_dxgiAd.clear();
    ComPtr<IDXGIFactory1> fac; CreateDXGIFactory1(IID_PPV_ARGS(&fac));
    if (fac) for (UINT i = 0;; ++i) {
        ComPtr<IDXGIAdapter1> ad; if (fac->EnumAdapters1(i, &ad) != S_OK) break;
        DXGI_ADAPTER_DESC1 d{}; if (FAILED(ad->GetDesc1(&d))) continue;
        if (d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) continue;
        wchar_t k[64]; swprintf_s(k, L"luid_0x%08X_0x%08X", (unsigned)d.AdapterLuid.HighPart, (unsigned)d.AdapterLuid.LowPart);
        // Vorbau kuerzen wie in den NVML-/ADL-Zweigen (Anzeige-Breite)
        g_dxgiAd.push_back({ d.VendorId, cleanNvidiaName(cleanAmdName(narrow(d.Description))), k });
    }
    return g_dxgiAd;
}
// Name des ersten echten (nicht Software-)DXGI-Adapters, fuer den MAHM-Zweig (Rueckfall).
static std::string gpuNameFirst() {
    auto ads = dxgiAdapters();
    return ads.empty() ? std::string("GPU") : ads[0].name;
}
// GPU-3D-Last EINES Adapters wie der Taskmanager (busiest 3D-Engine; Auswertung in
// lubroker::pdhGpu3dLast) - vorher Summe ueber alle Engines und alle Grafikkarten.
// Einzelne ungueltige Lesungen ueberbrueckt der letzte gute Wert (2 s), statt sofort auf den
// springenden ADL-Wert zurueckzufallen. null = kein Wert.
static json pdhGpuLoad(const std::wstring& luidKey) {
    static std::map<std::wstring, std::pair<int, ULONGLONG>> last;
    ULONGLONG now = GetTickCount64();
    double v = 0;
    if (g_pdhGpu && lubroker::pdhGpu3dLast(g_pdhGpu, luidKey.empty() ? nullptr : luidKey.c_str(), v)) {
        int iv = (int)(v + 0.5); last[luidKey] = { iv, now }; return iv;
    }
    auto it = last.find(luidKey);
    if (it != last.end() && now - it->second.second < 2000) return it->second.first;
    return nullptr;
}
// VRAM-Belegung (MB) eines Adapters ueber "\GPU Adapter Memory(luid_..._phys_N)\Dedicated Usage":
// Adapter-Zaehler (Instanz ohne pid) = alle Prozesse, wie die Taskmanager-Leistungsansicht.
// null = Zaehler fehlt oder Adapter unbekannt (lieber kein Wert als der falsche).
static json pdhVramMb(const std::wstring& luidKey) {
    if (!g_pdhVram || luidKey.empty()) return nullptr;
    DWORD bs = 0, cnt = 0;
    PDH_STATUS st = PdhGetFormattedCounterArrayW(g_pdhVram, PDH_FMT_LARGE, &bs, &cnt, nullptr);
    if (((DWORD)st != PDH_MORE_DATA && st != ERROR_SUCCESS) || !bs) return nullptr;
    std::vector<uint8_t> buf(bs);
    auto* items = (PDH_FMT_COUNTERVALUE_ITEM_W*)buf.data();
    if (PdhGetFormattedCounterArrayW(g_pdhVram, PDH_FMT_LARGE, &bs, &cnt, items) != ERROR_SUCCESS) return nullptr;
    long long sum = 0; bool any = false;
    for (DWORD i = 0; i < cnt; ++i) {
        DWORD cs = items[i].FmtValue.CStatus;
        if (cs != PDH_CSTATUS_VALID_DATA && cs != PDH_CSTATUS_NEW_DATA) continue;
        if (!items[i].szName || _wcsnicmp(items[i].szName, luidKey.c_str(), luidKey.size()) != 0) continue;
        sum += items[i].FmtValue.largeValue; any = true;   // je physischem Teiladapter (phys_N) desselben LUID
    }
    return any ? json(sum / 1048576) : json(nullptr);
}
// DXGI-Adapter (LUID) zu einem ADL-Adapter: per Namen (ADL-Adaptername vs. DXGI-Description,
// beide gleich gekuerzt). Eindeutiger Treffer -> dessen LUID; sonst, wenn es nur EINEN AMD-
// Adapter gibt, dieser; sonst leer. Vorher galt pauschal der ERSTE AMD-Adapter - bei APU +
// Radeon also oft die APU, waehrend Name/Temperatur von der Radeon kamen.
static std::wstring amdLuidForAdlName(const std::string& adlName) {
    std::string want = cleanNvidiaName(cleanAmdName(adlName));
    std::wstring hit, only; int nHit = 0, nAmd = 0;
    for (auto& a : dxgiAdapters()) {
        if (a.vendor != 0x1002) continue;
        nAmd++; only = a.luidKey;
        if (_stricmp(a.name.c_str(), want.c_str()) == 0) { nHit++; hit = a.luidKey; }
    }
    if (nHit == 1) return hit;
    if (nAmd == 1) return only;
    return std::wstring();
}
// ADL-Sensoren eines Adapters -> GPU-JSON (temp/clock/power/load), Last + VRAM per PDH desselben Adapters.
static json readAdlGpu(int idx, const std::string& rawName) {
    // Einzelne ADL-Lesefehler ueberbruecken wie bei NVML (NVML_HOLD_MS) - sonst sprang das OSD
    // fuer einen Tick auf den MAHM-/PDH-Zweig (anderer Name, Felder weg).
    static std::map<int, std::pair<json, ULONGLONG>> last;
    ULONGLONG now = GetTickCount64();
    luadl::GpuVals v = luadl::read(idx, rawName);
    if (!v.ok) {
        auto it = last.find(idx);
        if (it != last.end() && now - it->second.second < NVML_HOLD_MS) return it->second.first;
        return nullptr;
    }
    // Auslastung: ADL liefert gfxActivity als Momentaufnahme - auf APUs springt sie zwischen 0, 66 und 99 (Befund
    // 02.11., Taskmanager zeigte stetig 13-15 %). Deshalb zuerst die 3D-Engine-Last DIESES Adapters (Taskmanager-
    // Metrik), der Treiberwert nur als Ersatz, wenn Zaehler oder Adapterzuordnung fehlen.
    std::wstring luid = amdLuidForAdlName(v.name);
    json load = luid.empty() ? json(nullptr) : pdhGpuLoad(luid);
    if (load.is_null() && v.hasLoad) load = v.load;
    json r = { {"brand", "AMD"}, {"name", cleanAmdName(v.name)},
               {"load", load},
               {"temp", v.hasTemp ? json(v.temp) : json(nullptr)},
               {"power", v.hasPower ? json(v.power) : json(nullptr)},
               {"clock", v.hasClock ? json(v.clock) : json(nullptr)},
               {"vram", pdhVramMb(luid)} };
    last[idx] = { r, now };
    return r;
}
// Automatik: NVIDIA (NVML) -> AMD (ADL) -> Afterburner (MAHM) -> DXGI/PDH.
// Feste Auswahl (osdGpu nvml:N / adl:N) hat Vorrang, faellt sonst auf Automatik.
static json readGpuNative() {
    nvmlInitOnce();
    std::string sel = osdSensorSettings().gpuSel;   // 2x/s-Cache statt Datei je Tick
    // "nvml:N" / "adl:N" ohne Regex zerlegen (vorher je Tick ein neu gebauter std::regex)
    size_t colon = sel.find(':');
    if (sel != "auto" && colon != std::string::npos && colon + 1 < sel.size() && sel.size() - colon - 1 <= 6
        && sel.find_first_not_of("0123456789", colon + 1) == std::string::npos) {
        std::string kind = sel.substr(0, colon); int n = atoi(sel.c_str() + colon + 1);
        if (kind == "nvml" && g_nvml.ok && (size_t)n < g_nvml.devices.size()) {
            json r = readNvmlHandle(g_nvml.devices[n].first, g_nvml.devices[n].second); if (!r.is_null()) return r;
        }
        if (kind == "adl" && luadl::available()) {
            std::string nm;
            if (const luadl::Adapter* a = luadl::cardOf(luadl::adapters(), n)) { nm = a->name; n = a->idx; }   // auch alte Auswahl eines weiteren Ausgangs
            json r = readAdlGpu(n, nm); if (!r.is_null()) return r;
        }
    }
    if (g_nvml.ok) { json r = readNvmlHandle(g_nvml.devices[0].first, g_nvml.devices[0].second); if (!r.is_null()) return r; }
    if (luadl::available()) { json r = readAdlGpu(luadl::activeIdx(), luadl::activeName()); if (!r.is_null()) return r; }
    json m = readMahm();
    if (!m.is_null() && m.contains("gpuTemp")) {
        // Name der GPU, von der Afterburner die Werte liefert (szDevice), sonst erste DXGI-Karte
        std::string nm = m.contains("gpuName") && m["gpuName"].is_string()
            ? cleanNvidiaName(cleanAmdName(m["gpuName"].get<std::string>())) : gpuNameFirst();
        return { {"brand", "GPU"}, {"name", nm},
                 {"load", jv(m, "gpuLoad", json(nullptr))}, {"temp", m["gpuTemp"]},
                 {"power", jv(m, "gpuPower", json(nullptr))}, {"clock", jv(m, "gpuClock", json(nullptr))},
                 {"vram", jv(m, "gpuVram", json(nullptr))} };
    }
    return readGpuPdh();
}
static json readGpuPdh() {
    // Erste NVIDIA-, sonst AMD-, sonst Intel-Karte (wie bisher); Last UND VRAM von genau dieser
    // Karte (LUID) - vorher Last aller Karten summiert und VRAM des eigenen Prozesses.
    auto ads = dxgiAdapters();
    const GpuAdapterInfo* pick = nullptr;
    for (UINT want : { 0x10DEu, 0x1002u, 0x8086u }) {
        for (auto& a : ads) if (a.vendor == want) { pick = &a; break; }
        if (pick) break;
    }
    if (!pick) return nullptr;
    // Name ist (in dxgiAdapters) GENAUSO gekuerzt wie in den NVML-/ADL-Zweigen: wechselt die Quelle
    // (z. B. NVML-Aussetzer -> PDH), springt der Name nicht zwischen Kurzname und "NVIDIA GeForce ..."-Langname.
    std::string brand = pick->vendor == 0x10DE ? "NVIDIA" : pick->vendor == 0x1002 ? "AMD" : pick->vendor == 0x8086 ? "INTEL" : "GPU";
    return { {"brand", brand}, {"name", pick->name}, {"load", pdhGpuLoad(pick->luidKey)}, {"temp", nullptr},
             {"power", nullptr}, {"clock", nullptr}, {"vram", pdhVramMb(pick->luidKey)} };
}
static void osdDataTick() {
    // Auch bei OFFENEM Edit-Fenster liefern (Overlay ist dann versteckt): sonst zeigt der
    // Live-Edit nur Striche statt Werten (real passiert - wirkte "wie ein anderes OSD").
    // Ebenso bei offenem PlainOSD-Reiter (g_osdPrevData): die Vorschau im Reiter zeigt die echten Werte.
    const bool osdSichtbar = g_osdHwnd && IsWindowVisible(g_osdHwnd);
    if (!g_osdEdit && !g_osdPrevData && !osdSichtbar) return;
    // Oberste Lage NACHDRUECKEN (wie Electrons moveTop je Anzeige): ein startendes
    // Spiel setzt sich sonst ueber das TOPMOST-Overlay (User-Befund: OSD weg im Spiel).
    if (!g_osdEdit && osdSichtbar) SetWindowPos(g_osdHwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    {   // DIAGNOSE "OSD weg im Spiel": Vordergrund-Fenster bei Wechsel protokollieren
        static HWND lastFg = nullptr; HWND fg = GetForegroundWindow();
        if (fg && fg != lastFg && fg != g_osdHwnd) { lastFg = fg;
            RECT fr{}; GetWindowRect(fg, &fr);
            HMONITOR hm2 = MonitorFromWindow(fg, MONITOR_DEFAULTTOPRIMARY); MONITORINFO mi2{ sizeof(mi2) }; GetMonitorInfoW(hm2, &mi2);
            bool full = fr.left <= mi2.rcMonitor.left && fr.top <= mi2.rcMonitor.top && fr.right >= mi2.rcMonitor.right && fr.bottom >= mi2.rcMonitor.bottom;
            wchar_t cls[64] = {}, ti[64] = {}; GetClassNameW(fg, cls, 63); GetWindowTextW(fg, ti, 63);
            // Exklusives Vollbild (D3D-Fullscreen-Exclusive) messen: DARUEBER kann ein
            // DirectComposition-Overlay NICHT gezeichnet werden (DWM umgangen) - das
            // unterscheidet den Fall "OSD dauerhaft weg" von blossem Z-Order-Flackern.
            QUERY_USER_NOTIFICATION_STATE quns = (QUERY_USER_NOTIFICATION_STATE)0; SHQueryUserNotificationState(&quns);
            LONG_PTR fgEx = GetWindowLongPtrW(fg, GWL_EXSTYLE); LONG_PTR fgSt = GetWindowLongPtrW(fg, GWL_STYLE);
            bcLogStream("osd-fg: '" + narrow(ti) + "' klasse=" + narrow(cls) + " vollbild=" + std::to_string(full)
                + " exklusivVollbild=" + std::to_string(quns == QUNS_RUNNING_D3D_FULL_SCREEN) + " quns=" + std::to_string((int)quns)
                + " fgTopmost=" + std::to_string((fgEx & WS_EX_TOPMOST) != 0) + " fgPopup=" + std::to_string((fgSt & WS_POPUP) != 0)
                + " osdSichtbar=" + std::to_string(IsWindowVisible(g_osdHwnd) != 0));
        }
    }
    PdhCollectQueryData(g_pdhQ);   // frisches Sample fuer die Delta-Zaehler
    json payload = { {"gpu", readGpuNative()}, {"cpu", readCpuNative()} };
    // Bei abgelehnter Einrichtung sendet der schnelle FPS-Tick nichts -> hier "—".
    if (osdSensorSettings().declined) payload["fps"] = "\xE2\x80\x94";
    // Netzwerk-Statistik ins OSD: Rate aus dem Zaehlerstand ableiten (1-s-Fenster -
    // der 200-ms-Tick selbst waere zu zappelig) und fertige Texte schicken, damit
    // OSD und Bibliothek dieselbe Formatierung zeigen. null = Gruppe ausblenden.
    {
        static uint64_t lastIn = 0, lastOut = 0; static ULONGLONG lastAt = 0;
        static double rateIn = 0, rateOut = 0;
        json net = nullptr;
        json ns = netStatSnapshot();
        if (!ns.is_null() && jv(ns, "an", false)) {
            uint64_t in = (uint64_t)jv(ns, "inBytes", 0.0), out = (uint64_t)jv(ns, "outBytes", 0.0);
            ULONGLONG now = GetTickCount64();
            if (in < lastIn || out < lastOut) { lastIn = in; lastOut = out; lastAt = now; rateIn = rateOut = 0; }   // neue Sitzung: Zaehler sprang zurueck
            if (lastAt && now - lastAt >= 1000) {
                double dt = (now - lastAt) / 1000.0;
                rateIn = (in - lastIn) / dt; rateOut = (out - lastOut) / dt;
                lastIn = in; lastOut = out; lastAt = now;
            } else if (!lastAt) { lastIn = in; lastOut = out; lastAt = now; }
            auto mb = [](double b) {
                char t[32];
                double m = b / 1048576.0;
                if (m >= 1024) sprintf_s(t, "%.2f GB", m / 1024.0);
                else sprintf_s(t, m >= 100 ? "%.0f MB" : "%.1f MB", m);
                return std::string(t);
            };
            // Unter 0,1 MB/s in KB/s anzeigen - sonst steht bei typischem Spiel-Traffic
            // (Telemetrie, Mehrspieler-Ticks) dauerhaft "0.0" da und wirkt kaputt.
            auto rateTxt = [](double bps) {
                char t[24];
                if (bps >= 104857.0) sprintf_s(t, "%.1f MB/s", bps / 1048576.0);
                else sprintf_s(t, "%.0f KB/s", bps / 1024.0);
                return std::string(t);
            };
            std::string rate = "\xE2\x86\x93" + rateTxt(rateIn) + " \xE2\x86\x91" + rateTxt(rateOut);
            net = { {"rate", rate}, {"total", mb((double)in + (double)out)} };
        } else { lastAt = 0; rateIn = rateOut = 0; }
        payload["net"] = net;
    }
    sendToOsd("osd-data", payload);
    if (g_osdPrevData) sendToUi("osd-data", payload);   // Vorschau im Reiter
}
// Schneller FPS/Frametime-Tick (~30 Hz) fuer den lebendigen Frametime-Graphen; die
// Zahlen drosselt osd.html selbst auf lesbare ~4 Hz (1:1 aus main.js startFps).
static void osdFpsTick() {
    if (!g_osdEdit && !g_osdPrevData && (!g_osdHwnd || !IsWindowVisible(g_osdHwnd))) return;   // Edit-Fenster und Reiter-Vorschau brauchen die FPS ebenfalls
    if (osdSensorSettings().declined) return;   // dann liefert der Sensor-Tick fps:"—" (Settings-Cache statt Datei je 33-ms-Tick)
    json f = readFps();   // RTSS oder PresentMon-Broker je nach osdFpsSource (Quelle gecacht)
    json d = f.is_object() ? json{ {"fps", f["fps"]}, {"frametime", f["frametime"]} } : json{ {"fps", "\xE2\x80\xA6"} };
    sendToOsd("osd-data", d);
    if (g_osdPrevData) sendToUi("osd-data", d);
    // Broker-Pruefung hoechstens 1x/s (Heartbeat schreibt readBrokerFps ohnehin bei jedem Tick);
    // ob wirklich eine Aufgabe startet, entscheidet brokersEnsure (nur wenn der Broker nicht lebt)
    static ULONGLONG lastEnsure = 0;
    if (!f.is_object() && !g_fpsUseRtss && GetTickCount64() - lastEnsure >= 1000) { lastEnsure = GetTickCount64(); brokersEnsure(); }
}
// Live-Edit-Fenster (windowed WebView2, eigene Instanz von osd.html im Edit-Zustand).
static HWND g_osdEditHwnd = nullptr;
static ComPtr<ICoreWebView2Controller> g_osdEditCtrl;
static ComPtr<ICoreWebView2> g_osdEditWv;
static void sendToOsd(const std::string& channel, const json& payload) {   // threadsicher wie sendToUi
    json m = { {"channel", channel}, {"payload", payload} };
    // Daten/Config an BEIDE Instanzen (Anzeige-Overlay + Edit-Fenster). Das 'osd-edit'-Signal
    // geht NIE hier durch (nur gezielt ans Edit-Fenster) - sonst haengt das Anzeige-Overlay
    // im Edit-Zustand fest (real passiert: Editbar im kleinen Panel, keine Werte mehr).
    std::string d = jdump(m);
    postWStr(g_osdHwnd, WM_SHELL_OSDMSG, d);
    postWStr(g_osdEditHwnd, WM_SHELL_OSDMSG, d);
}
static void sendToOsdEdit(const std::string& channel, const json& payload) {   // NUR ans Edit-Fenster
    if (!g_osdEditHwnd) return;
    json m = { {"channel", channel}, {"payload", payload} };
    postWStr(g_osdEditHwnd, WM_SHELL_OSDMSG, jdump(m));
}
static void applyOsdConfig() {
    if (!g_osdWv && !g_osdEditWv) return;
    json s = loadSettings();
    double z = (std::max)(0.4, (std::min)(3.0, jv(s, "osdScale", 1.0)));
    if (g_osdCtrl) g_osdCtrl->put_ZoomFactor(z);
    if (g_osdEditCtrl) g_osdEditCtrl->put_ZoomFactor(z);   // Mausrad-Groesse wirkt live auch im Edit-Fenster
    sendToOsd("osd-config", { {"corner", jv(s, "osdCorner", "tl")}, {"opacity", jv(s, "osdOpacity", 0.55)},
                              {"theme", jv(s, "osdTheme", "bar")}, {"fields", jv(s, "osdFields", json())},
                              {"order", jv(s, "osdOrder", json())},   // freie Gruppen-Reihenfolge
                              {"accent", jv(s, "osdAccent", "#74e857")},
                              // Paket 1 (Designvielfalt): Palette, eigene Farben, Grenzwerte, Layout-Baukasten
                              {"palette", jv(s, "osdPalette", "standard")}, {"colors", jv(s, "osdColors", json())},
                              {"limits", jv(s, "osdLimits", json())}, {"layout", jv(s, "osdLayout", json())},
                              {"font", jv(s, "osdFont", "")},     // Schriftart ('' = Standard)
                              {"profil", opAktivName()},          // Name des aktiven PlainOSD-Profils (Editor-Leiste)
                              {"uiLang", narrow(uiLang())} });     // Sprache fuer Editorleiste/Farbwaehler/Profil-Hinweis im Overlay
}
static ComPtr<IDCompositionDevice> g_dcompDev;
static ComPtr<IDCompositionTarget> g_dcompTarget;
static ComPtr<IDCompositionVisual> g_dcompVisual;
static ComPtr<ICoreWebView2CompositionController> g_osdComp;
// Panel-Flaeche (physische px, Monitor-relativ), die osd.html via 'osd-bounds' meldet.
// Das OSD-Fenster wird auf genau diese Flaeche verkleinert (der WebView2-Inhalt rendert
// weiter Vollbild, nur Fenster + DComp-Visual werden versetzt) -> das Overlay deckt nie
// mehr den ganzen Desktop ab und kann Desktop-Symbole nicht blockieren.
static int g_osdW = 0, g_osdH = 0;        // gewuenschte Fenstergroesse (physische px) inkl. Rand
static std::string g_osdCorner = "tl";    // Ziel-Ecke (tl/tr/bl/br)
static bool g_osdHoriz = false;           // zentrierte Themes (Leiste/Kacheln) -> oben/unten mittig
static bool g_osdHavePanel = false;
static RECT osdMonitorRect() { HMONITOR hm = MonitorFromPoint({ 0,0 }, MONITOR_DEFAULTTOPRIMARY); MONITORINFO mi{ sizeof(mi) }; GetMonitorInfoW(hm, &mi); return mi.rcMonitor; }
// Das Anzeige-Overlay ist IMMER click-through und traegt KEINE Edit-Verantwortung mehr.
// Der Live-Edit laeuft in einem EIGENEN windowed WebView2-Fenster (createOsdEditWindow) mit
// eingefrorenem Desktop als Hintergrund: dort verarbeitet WebView2 Maus/Pointer/Capture/DPI
// selbst - wie Hauptfenster/Tuersteher, die nachweislich funktionieren. Die handgebaute
// SendMouseInput-Weiterleitung des Composition-Modus ist ENDGUELTIG raus: Klicks gingen je
// nach Hintergrund/Z-Order/DPI verloren oder daneben (mehrfach real gemessen, nie stabil).
// WebView2 erzeugt auch im Composition-Modus interne Eingabe-Kindfenster in UNSEREM
// Fensterbaum (Chrome_WidgetWin_1 -> Chrome_RenderWidgetHostHWND, msedgewebview2-Prozess).
// Die haben KEIN WS_EX_TRANSPARENT, nehmen am Hit-Test teil und schlucken Desktop-Klicks
// exakt auf der Panel-Flaeche - auch wenn unser eigenes Fenster korrekt durchlaessig ist
// (gemessen per WindowFromPoint: Chrome-Kind bekam die Klicks; nach Style-Nachziehen im
// Live-Test wanderte der Klick korrekt zum Explorer durch). Nur auf Programmfenster
// DARUNTER fiel es nicht auf - die liegen in der Z-Ordnung ueber dem Kind; betroffen war
// genau der nackte Desktop. Styles muessen NACHGEZOGEN werden, sobald/so oft Chromium
// seine Kinder (neu) erzeugt - idempotent und billig.
static void osdMakeChildrenClickThrough() {
    if (!g_osdHwnd) return;
    // 1) Kinder in unserem eigenen Fensterbaum (falls Chromium welche dort einhaengt).
    EnumChildWindows(g_osdHwnd, [](HWND c, LPARAM) -> BOOL {
        LONG_PTR ex = GetWindowLongPtrW(c, GWL_EXSTYLE);
        if (!(ex & WS_EX_TRANSPARENT)) SetWindowLongPtrW(c, GWL_EXSTYLE, ex | WS_EX_TRANSPARENT | WS_EX_LAYERED | WS_EX_NOACTIVATE);
        return TRUE;
    }, 0);
    // 2) Chromiums TOP-LEVEL-Zwischenfenster: im Composition-Modus haengt das
    //    Chrome_WidgetWin_1 NICHT in unserem Baum (GetParent=NULL, gemessen), sondern
    //    steht als eigenes msedgewebview2-Fenster exakt auf unserer Fensterflaeche.
    //    Es hat LAYERED, aber KEIN WS_EX_TRANSPARENT - sein RenderWidgetHost-Kind
    //    faengt dadurch Desktop-Klicks auf der Panel-Flaeche (nur der nackte Desktop
    //    ist betroffen; Programmfenster liegen in der Z-Ordnung darueber). Erkennung
    //    ueber Klasse + exakte Rect-Gleichheit mit unserem OSD-Fenster (die windowed
    //    WebView2s von Haupt-UI/Doorman sind KINDER ihrer Fenster -> keine Kollision).
    RECT mine{}; GetWindowRect(g_osdHwnd, &mine);
    EnumWindows([](HWND w, LPARAM lp) -> BOOL {
        const RECT* m = (const RECT*)lp;
        wchar_t cls[32] = {}; GetClassNameW(w, cls, 31);
        if (wcscmp(cls, L"Chrome_WidgetWin_1") != 0) return TRUE;
        RECT r{}; GetWindowRect(w, &r);
        if (r.left != m->left || r.top != m->top || r.right != m->right || r.bottom != m->bottom) return TRUE;
        LONG_PTR ex = GetWindowLongPtrW(w, GWL_EXSTYLE);
        if (!(ex & WS_EX_TRANSPARENT)) SetWindowLongPtrW(w, GWL_EXSTYLE, ex | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE);
        return TRUE;
    }, (LPARAM)&mine);
}
static LRESULT CALLBACK osdWndProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    switch (m) {
    case WM_NCHITTEST: return HTTRANSPARENT;
    case WM_SETCURSOR: return TRUE;
    case WM_SHELL_OSDMSG: { auto* s = (std::wstring*)l; if (s) { if (g_osdWv) g_osdWv->PostWebMessageAsJson(s->c_str()); delete s; } return 0; }
    // Controller-Bounds = Fenster-Client (der WebView2-Viewport ist das kleine Fenster;
    // osd.html rendert das Panel oben-links passend hinein). DPI-natuerlich.
    case WM_SIZE: if (g_osdCtrl) { RECT rc; GetClientRect(h, &rc); g_osdCtrl->put_Bounds(rc); osdMakeChildrenClickThrough(); } return 0;
    case WM_DESTROY: return 0;
    }
    return DefWindowProcW(h, m, w, l);
}
// ### GESCHWISTER-FENSTER - Aenderungen hier ueberall nachziehen!
// Gleiches Muster in createDoormanWindow/createOsdWindow/createAnalyzeOsdWindow/
// createOsdEditWindow/createWerkbankWindow + Hauptfenster (wWinMain). Ausfuehrliche Begruendung und die
// real passierten Faelle stehen ueber createDoormanWindow. Wer hier etwas aendert,
// prueft die anderen fuenf.
static void createOsdWindow() {
    if (g_osdHwnd) return;
    static bool reg = false;
    if (!reg) { WNDCLASSW wc{}; wc.lpfnWndProc = osdWndProc; wc.hInstance = GetModuleHandleW(nullptr); wc.lpszClassName = L"KToolzOsd"; RegisterClassW(&wc); reg = true; }
    // Hauptmonitor-Flaeche minus 1px unten (bricht die Vollbild-Erkennung von Windows nicht).
    // WS_EX_NOREDIRECTIONBITMAP: keine eigene Redirection-Surface -> DirectComposition scheint
    // per-pixel-transparent durch (Voraussetzung fuer echte WebView2-Transparenz). KEIN
    // WS_EX_LAYERED (das killte das WebView2-Rendering); click-through via WS_EX_TRANSPARENT.
    HMONITOR hm = MonitorFromPoint({ 0,0 }, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{ sizeof(mi) }; GetMonitorInfoW(hm, &mi);
    int w = 480, hgt = 360;   // Startgroesse (versteckt); osd.html meldet die echte Panel-Flaeche -> Fenster wird nachgezogen
    // Click-through zu FREMDEN Fenstern verlangt WS_EX_LAYERED|WS_EX_TRANSPARENT
    // (HTTRANSPARENT wirkt nur thread-intern - MS-Doku; User-Befund: nichts mehr
    // anklickbar). Mit WS_EX_NOREDIRECTIONBITMAP ist LAYERED unkritisch: es gibt
    // keine Redirection-Surface, SetLayeredWindowAttributes ENTFAELLT (dessen
    // Aufruf hatte frueher das HWND-Controller-Rendering gekillt) - der DComp-
    // Visual-Baum wird unabhaengig composited (Standard-Overlay-Kombi).
    g_osdHwnd = CreateWindowExW(WS_EX_TOPMOST | WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_NOREDIRECTIONBITMAP | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW,
        L"KToolzOsd", L"", WS_POPUP, mi.rcMonitor.left, mi.rcMonitor.top, w, hgt, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (!g_osdHwnd) { bcLogStream("osd: CreateWindowExW fehlgeschlagen err=" + std::to_string(GetLastError())); return; }
    bcLogStream("osd: Overlay-Fenster erstellt (Composition)");
    std::wstring userData = webviewDataDir();
    CreateCoreWebView2EnvironmentWithOptions(nullptr, userData.c_str(), nullptr,
        Callback<ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler>(
            [](HRESULT res, ICoreWebView2Environment* env) -> HRESULT {
                ComPtr<ICoreWebView2Environment3> env3;
                if (FAILED(res) || !env || !g_osdHwnd || FAILED(env->QueryInterface(IID_PPV_ARGS(&env3))) || !env3) { bcLogStream("osd: Environment3 fehlt"); return res; }
                env3->CreateCoreWebView2CompositionController(g_osdHwnd,
                    Callback<ICoreWebView2CreateCoreWebView2CompositionControllerCompletedHandler>(
                        [](HRESULT r2, ICoreWebView2CompositionController* comp) -> HRESULT {
                            if (FAILED(r2) || !comp || !g_osdHwnd) { bcLogStream("osd: CompositionController-Init " + std::to_string(r2)); return r2; }
                            g_osdComp = comp;
                            comp->QueryInterface(IID_PPV_ARGS(&g_osdCtrl));   // gleiches Objekt als ICoreWebView2Controller
                            if (!g_osdCtrl) return E_NOINTERFACE;
                            g_osdCtrl->get_CoreWebView2(&g_osdWv);
                            if (!g_osdWv) { bcLogStream("osd: get_CoreWebView2 leer"); return E_NOINTERFACE; }   // sonst Nullzeiger bei den folgenden Aufrufen
                            ComPtr<ICoreWebView2Controller2> c2; g_osdCtrl.As(&c2);
                            if (c2) { COREWEBVIEW2_COLOR clr{ 0, 0, 0, 0 }; c2->put_DefaultBackgroundColor(clr); }   // voll transparent (nur mit Composition!)
                            // DirectComposition-Baum: Device -> Target(hwnd) -> Visual(WebView2-Inhalt)
                            if (SUCCEEDED(DCompositionCreateDevice(nullptr, IID_PPV_ARGS(&g_dcompDev))) && g_dcompDev) {
                                g_dcompDev->CreateTargetForHwnd(g_osdHwnd, TRUE, &g_dcompTarget);
                                g_dcompDev->CreateVisual(&g_dcompVisual);
                                if (g_dcompVisual) { g_osdComp->put_RootVisualTarget(g_dcompVisual.Get());
                                    if (g_dcompTarget) g_dcompTarget->SetRoot(g_dcompVisual.Get());
                                    g_dcompDev->Commit(); }
                            } else bcLogStream("osd: DCompositionCreateDevice fehlgeschlagen");
                            RECT rc; GetClientRect(g_osdHwnd, &rc); g_osdCtrl->put_Bounds(rc);
                            g_osdCtrl->put_IsVisible(TRUE);
                            ComPtr<ICoreWebView2_3> wv3; g_osdWv.As(&wv3);
                            if (wv3) wv3->SetVirtualHostNameToFolderMapping(L"app.k-toolz", g_appDir.c_str(), COREWEBVIEW2_HOST_RESOURCE_ACCESS_KIND_ALLOW);
                            std::wstring shim = SHIM_JS; size_t vp = shim.find(L"%SHELL_VERSION%");
                            if (vp != std::wstring::npos) shim.replace(vp, 15, widen(shellVersion()));
                            g_osdWv->AddScriptToExecuteOnDocumentCreated(shim.c_str(), nullptr);
                            // FEHLTE: Nachrichten VOM OSD-WebView (osd-edit-*: Fertig/Theme/Ecke/
                            // Skalierung/Felder) empfangen und an handleChannel leiten - sonst war der
                            // Live-Edit tot ("Fertig" schloss nicht, Design liess sich nicht wechseln).
                            g_osdWv->add_WebMessageReceived(Callback<ICoreWebView2WebMessageReceivedEventHandler>(
                                [](ICoreWebView2*, ICoreWebView2WebMessageReceivedEventArgs* a) -> HRESULT {
                                    LPWSTR j = nullptr;
                                    if (SUCCEEDED(a->get_WebMessageAsJson(&j)) && j) { bcLogStream("osd-wv-msg: " + narrow(j)); onWebMessage(j, g_osdHwnd); CoTaskMemFree(j); }
                                    return S_OK;
                                }).Get(), nullptr);
                            g_osdWv->add_NavigationCompleted(Callback<ICoreWebView2NavigationCompletedEventHandler>(
                                [](ICoreWebView2*, ICoreWebView2NavigationCompletedEventArgs*) -> HRESULT { g_osdLoaded = true; bcLogStream("osd: osd.html geladen"); applyOsdConfig(); osdMakeChildrenClickThrough(); return S_OK; }).Get(), nullptr);
                            // Renderer-Absturz (z. B. nach Grafiktreiber-Reset) wie beim Hauptfenster abfangen und
                            // neu laden - ohne Handler blieb das OSD bis zum App-Neustart leer. NavigationCompleted
                            // spielt danach Config und Click-through wieder ein.
                            g_osdWv->add_ProcessFailed(Callback<ICoreWebView2ProcessFailedEventHandler>(
                                [](ICoreWebView2* wv, ICoreWebView2ProcessFailedEventArgs* a) -> HRESULT {
                                    COREWEBVIEW2_PROCESS_FAILED_KIND kind{};
                                    if (a) a->get_ProcessFailedKind(&kind);
                                    bcLogStream("osd: WebView-Prozess ausgefallen (kind=" + std::to_string((int)kind) + ")");
                                    if (kind == COREWEBVIEW2_PROCESS_FAILED_KIND_RENDER_PROCESS_EXITED
                                     || kind == COREWEBVIEW2_PROCESS_FAILED_KIND_RENDER_PROCESS_UNRESPONSIVE) {
                                        g_osdLoaded = false;
                                        if (wv) wv->Reload();
                                    }
                                    return S_OK;
                                }).Get(), nullptr);
                            g_osdWv->Navigate(L"https://app.k-toolz/osd.html");
                            osdMakeChildrenClickThrough();   // Chromium-Eingabe-Kinder existieren ab jetzt - sofort durchlaessig machen
                            return S_OK;
                        }).Get());
                return S_OK;
            }).Get());
}
// === Analyse-OSD: EIGENSTAENDIGES zweites Overlay (analyze-osd.html) ==================
// Bewusst ein SEPARATES Fenster + eigene HTML-Datei statt eines Feldes im Gaming-OSD
// (User-Vorgabe): eigene Designsprache ("Messinstrument"), laeuft nur waehrend einer
// Mess-Session und darf parallel zum normalen OSD stehen (andere Ecke). Technisch die
// exakt gleiche, hart erkaempfte Kette wie createOsdWindow: Composition-Controller +
// DirectComposition-Visual (per-pixel-transparent), click-through ueber
// WS_EX_LAYERED|WS_EX_TRANSPARENT|NOREDIRECTIONBITMAP + HTTRANSPARENT + das
// Nachziehen der Chromium-Zwischenfenster-Styles (anMakeChildrenClickThrough).
static HWND g_anOsdHwnd = nullptr;
static ComPtr<ICoreWebView2Controller> g_anOsdCtrl;
static ComPtr<ICoreWebView2> g_anOsdWv;
static ComPtr<ICoreWebView2CompositionController> g_anOsdComp;
static ComPtr<IDCompositionDevice> g_anDcompDev;
static ComPtr<IDCompositionTarget> g_anDcompTarget;
static ComPtr<IDCompositionVisual> g_anDcompVisual;
static bool g_anOsdLoaded = false;
static int g_anW = 0, g_anH = 0;
static bool g_anHavePanel = false;
static void sendToAnalyzeOsd(const std::string& channel, const json& payload) {
    if (!g_anOsdHwnd) return;
    json m = { {"channel", channel}, {"payload", payload} };
    auto* w = new std::wstring(widen(m.dump(-1, ' ', false, json::error_handler_t::replace)));
    if (!PostMessageW(g_anOsdHwnd, WM_SHELL_OSDMSG, 0, (LPARAM)w)) delete w;   // Fenster weg: Text nicht verlieren (S6)
}
static void anMakeChildrenClickThrough() {
    if (!g_anOsdHwnd) return;
    EnumChildWindows(g_anOsdHwnd, [](HWND c, LPARAM) -> BOOL {
        LONG_PTR ex = GetWindowLongPtrW(c, GWL_EXSTYLE);
        if (!(ex & WS_EX_TRANSPARENT)) SetWindowLongPtrW(c, GWL_EXSTYLE, ex | WS_EX_TRANSPARENT | WS_EX_LAYERED | WS_EX_NOACTIVATE);
        return TRUE;
    }, 0);
    RECT mine{}; GetWindowRect(g_anOsdHwnd, &mine);
    EnumWindows([](HWND w, LPARAM lp) -> BOOL {
        const RECT* m = (const RECT*)lp;
        wchar_t cls[32] = {}; GetClassNameW(w, cls, 31);
        if (wcscmp(cls, L"Chrome_WidgetWin_1") != 0) return TRUE;
        RECT r{}; GetWindowRect(w, &r);
        if (r.left != m->left || r.top != m->top || r.right != m->right || r.bottom != m->bottom) return TRUE;
        LONG_PTR ex = GetWindowLongPtrW(w, GWL_EXSTYLE);
        if (!(ex & WS_EX_TRANSPARENT)) SetWindowLongPtrW(w, GWL_EXSTYLE, ex | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE);
        return TRUE;
    }, (LPARAM)&mine);
}
static void applyAnalyzeOsdGeometry() {   // Fenster auf die gemeldete Panel-Flaeche + Ecke setzen
    if (!g_anOsdHwnd) return;
    RECT mon = osdMonitorRect();
    int monW = mon.right - mon.left, monH = mon.bottom - mon.top;
    // Auch OHNE gemeldete Panelgroesse positionieren (Schaetzmasse): sonst blieb das Fenster
    // auf den Erzeugungswerten oben LINKS stehen - genau dort sitzt das Gaming-OSD, dessen
    // Anzeige die dunkle Analyse-Karte dann verdeckte ("normales OSD ausgeblendet").
    int wantW = g_anHavePanel && g_anW > 0 ? g_anW : 520;
    int wantH = g_anHavePanel && g_anH > 0 ? g_anH : 300;
    int w = wantW > monW ? monW : wantW, hh = wantH > monH ? monH : wantH;
    std::string corner = jv(loadSettings(), "analyzeOsdCorner", std::string("tr"));   // Default oben RECHTS (Gaming-OSD sitzt links)
    bool right = corner.size() > 1 && corner[1] == 'r';
    bool bottom = !corner.empty() && corner[0] == 'b';
    int x = right ? monW - w : 0, y = bottom ? monH - hh : 0;
    SetWindowPos(g_anOsdHwnd, HWND_TOPMOST, mon.left + x, mon.top + y, w, hh, SWP_NOACTIVATE);
}
static LRESULT CALLBACK anOsdWndProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    switch (m) {
    case WM_NCHITTEST: return HTTRANSPARENT;
    case WM_SETCURSOR: return TRUE;
    case WM_SHELL_OSDMSG: { auto* s = (std::wstring*)l; if (s) { if (g_anOsdWv) g_anOsdWv->PostWebMessageAsJson(s->c_str()); delete s; } return 0; }
    case WM_SIZE: if (g_anOsdCtrl) { RECT rc; GetClientRect(h, &rc); g_anOsdCtrl->put_Bounds(rc); anMakeChildrenClickThrough(); } return 0;
    case WM_DESTROY: return 0;
    }
    return DefWindowProcW(h, m, w, l);
}
// ### GESCHWISTER-FENSTER - Aenderungen hier ueberall nachziehen!
// Gleiches Muster in createDoormanWindow/createOsdWindow/createAnalyzeOsdWindow/
// createOsdEditWindow/createWerkbankWindow + Hauptfenster (wWinMain). Ausfuehrliche Begruendung und die
// real passierten Faelle stehen ueber createDoormanWindow. Wer hier etwas aendert,
// prueft die anderen fuenf.
static void createAnalyzeOsdWindow() {
    if (g_anOsdHwnd) return;
    static bool reg = false;
    if (!reg) { WNDCLASSW wc{}; wc.lpfnWndProc = anOsdWndProc; wc.hInstance = GetModuleHandleW(nullptr); wc.lpszClassName = L"KToolzAnalyzeOsd"; RegisterClassW(&wc); reg = true; }
    RECT mon = osdMonitorRect();
    g_anOsdHwnd = CreateWindowExW(WS_EX_TOPMOST | WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_NOREDIRECTIONBITMAP | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW,
        L"KToolzAnalyzeOsd", L"", WS_POPUP, mon.left, mon.top, 520, 300, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (!g_anOsdHwnd) { bcLogStream("analyze-osd: CreateWindowExW err=" + std::to_string(GetLastError())); return; }
    applyAnalyzeOsdGeometry();   // SOFORT an die gewaehlte Ecke (Default oben rechts) - nie ueber dem Gaming-OSD stehen bleiben
    bcLogStream("analyze-osd: Overlay-Fenster erstellt");
    std::wstring userData = webviewDataDir();
    CreateCoreWebView2EnvironmentWithOptions(nullptr, userData.c_str(), nullptr,
        Callback<ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler>(
            [](HRESULT res, ICoreWebView2Environment* env) -> HRESULT {
                ComPtr<ICoreWebView2Environment3> env3;
                if (FAILED(res) || !env || !g_anOsdHwnd || FAILED(env->QueryInterface(IID_PPV_ARGS(&env3))) || !env3) { bcLogStream("analyze-osd: Environment3 fehlt"); return res; }
                env3->CreateCoreWebView2CompositionController(g_anOsdHwnd,
                    Callback<ICoreWebView2CreateCoreWebView2CompositionControllerCompletedHandler>(
                        [](HRESULT r2, ICoreWebView2CompositionController* comp) -> HRESULT {
                            if (FAILED(r2) || !comp || !g_anOsdHwnd) { bcLogStream("analyze-osd: Controller-Init " + std::to_string(r2)); return r2; }
                            g_anOsdComp = comp;
                            comp->QueryInterface(IID_PPV_ARGS(&g_anOsdCtrl));
                            if (!g_anOsdCtrl) return E_NOINTERFACE;
                            g_anOsdCtrl->get_CoreWebView2(&g_anOsdWv);
                            ComPtr<ICoreWebView2Controller2> c2; g_anOsdCtrl.As(&c2);
                            if (c2) { COREWEBVIEW2_COLOR clr{ 0, 0, 0, 0 }; c2->put_DefaultBackgroundColor(clr); }
                            if (SUCCEEDED(DCompositionCreateDevice(nullptr, IID_PPV_ARGS(&g_anDcompDev))) && g_anDcompDev) {
                                g_anDcompDev->CreateTargetForHwnd(g_anOsdHwnd, TRUE, &g_anDcompTarget);
                                g_anDcompDev->CreateVisual(&g_anDcompVisual);
                                if (g_anDcompVisual) { g_anOsdComp->put_RootVisualTarget(g_anDcompVisual.Get());
                                    if (g_anDcompTarget) g_anDcompTarget->SetRoot(g_anDcompVisual.Get());
                                    g_anDcompDev->Commit(); }
                            }
                            RECT rc; GetClientRect(g_anOsdHwnd, &rc); g_anOsdCtrl->put_Bounds(rc);
                            g_anOsdCtrl->put_IsVisible(TRUE);
                            { json s = loadSettings();
                              double z = (std::max)(0.5, (std::min)(2.5, jv(s, "analyzeOsdScale", 1.0)));
                              g_anOsdCtrl->put_ZoomFactor(z); }
                            ComPtr<ICoreWebView2_3> wv3; g_anOsdWv.As(&wv3);
                            if (wv3) wv3->SetVirtualHostNameToFolderMapping(L"app.k-toolz", g_appDir.c_str(), COREWEBVIEW2_HOST_RESOURCE_ACCESS_KIND_ALLOW);
                            std::wstring shim = SHIM_JS; size_t vp = shim.find(L"%SHELL_VERSION%");
                            if (vp != std::wstring::npos) shim.replace(vp, 15, widen(shellVersion()));
                            g_anOsdWv->AddScriptToExecuteOnDocumentCreated(shim.c_str(), nullptr);
                            g_anOsdWv->add_WebMessageReceived(Callback<ICoreWebView2WebMessageReceivedEventHandler>(
                                [](ICoreWebView2*, ICoreWebView2WebMessageReceivedEventArgs* a) -> HRESULT {
                                    LPWSTR j = nullptr;
                                    if (SUCCEEDED(a->get_WebMessageAsJson(&j)) && j) { onWebMessage(j, g_anOsdHwnd); CoTaskMemFree(j); }
                                    return S_OK;
                                }).Get(), nullptr);
                            g_anOsdWv->add_NavigationCompleted(Callback<ICoreWebView2NavigationCompletedEventHandler>(
                                [](ICoreWebView2*, ICoreWebView2NavigationCompletedEventArgs*) -> HRESULT {
                                    g_anOsdLoaded = true; bcLogStream("analyze-osd: geladen");
                                    // Config JETZT anwenden: beim ersten Vorschau-Oeffnen lief
                                    // applyAnalyzeOsdConfig ins Leere (Visual/Controller existierten
                                    // noch nicht) - Transparenz/Groesse griffen sonst erst spaeter.
                                    applyAnalyzeOsdConfig();
                                    if (g_anPreview.load()) sendToAnalyzeOsd("an-preview", true);   // Demo-Inhalt nachreichen
                                    anMakeChildrenClickThrough(); return S_OK;
                                }).Get(), nullptr);
                            g_anOsdWv->Navigate((L"https://app.k-toolz/analyze-osd.html?lang=" + uiLang()).c_str());   // Sprache mitgeben (Seite hat keine Settings-Anbindung)
                            anMakeChildrenClickThrough();
                            return S_OK;
                        }).Get());
                return S_OK;
            }).Get());
}
static void showAnalyzeOsd(bool on) {
    if (on) {
        createAnalyzeOsdWindow();
        if (!g_anOsdHwnd) return;
        // Fenster ist warm (WebView2 laeuft), aber ERST anzeigen, wenn die echte Panel-
        // Groesse bekannt ist (g_anHavePanel) - exakt wie osdEnsureVisible() beim
        // Gaming-OSD. Grund (2,5h Fehlersuche beim Gaming-OSD, siehe
        // osdMakeChildrenClickThrough): Chromiums rogue Chrome_WidgetWin_1-Top-Level-
        // Fenster faengt Desktop-Klicks, bis anMakeChildrenClickThrough() es per exakter
        // Rect-Gleichheit findet und transparent schaltet. Zeigen wir VOR der echten
        // Groesse (bisher: Schaetzmass 520x300), sitzt das Fenster kurz auf einer
        // GERATENEN Flaeche, auf der das Rect NICHT passt - der Fix greift dann nie,
        // und DWM haelt den einmal falsch aufgebauten Hit-Test-Zustand fuer diesen
        // Bildschirmbereich fest (dieselbe "blieb blockiert" Lehre wie beim Vollbild-
        // OSD). Das an-bounds-Handler holt das Zeigen nach, sobald die echte Groesse da ist.
        if (!g_anHavePanel) return;
        applyAnalyzeOsdGeometry();
        ShowWindow(g_anOsdHwnd, SW_SHOWNOACTIVATE);
        SetWindowPos(g_anOsdHwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        if (g_anOsdCtrl) g_anOsdCtrl->put_IsVisible(TRUE);
        anMakeChildrenClickThrough();
    } else if (g_anOsdHwnd) {
        if (g_anOsdCtrl) g_anOsdCtrl->put_IsVisible(FALSE);   // interne Chromium-Flaeche mit runter (Klick-Blocker-Lehre)
        ShowWindow(g_anOsdHwnd, SW_HIDE);
    }
}
// Groesse (ZoomFactor), Deckkraft (DComp-Visual-Opacity) und Ecke live anwenden -
// gespeist aus den Settings analyzeOsdScale/Opacity/Corner (UI-Regler + Vorschau).
static void applyAnalyzeOsdConfig() {
    json s = loadSettings();
    if (g_anOsdCtrl) {
        double z = (std::max)(0.5, (std::min)(2.5, jv(s, "analyzeOsdScale", 1.0)));
        g_anOsdCtrl->put_ZoomFactor(z);
    }
    {
        // Deckkraft setzt die SEITE selbst (body.opacity): IDCompositionVisual3::SetOpacity
        // scheitert auf unserem v1-DComp-Device mit E_NOINTERFACE (Log-Beweis 0x80004002 -
        // Visual3 braeuchte DCompositionCreateDevice3). Bei per-pixel-transparentem
        // Composition-WebView ist CSS-Opacity optisch identisch und garantiert wirksam.
        double op = (std::max)(0.25, (std::min)(1.0, jv(s, "analyzeOsdOpacity", 1.0)));
        sendToAnalyzeOsd("an-opacity", op);
    }
    applyAnalyzeOsdGeometry();
    anMakeChildrenClickThrough();
}
// Vorschau fuer die Regler: beim Anfassen erscheint das OSD (mit Demo-Inhalt),
// beim Loslassen verschwindet es wieder - ausser eine echte Messung laeuft gerade.
static void analyzeOsdPreview(bool on) {
    g_anPreview = on;
    if (on) {
        showAnalyzeOsd(true);
        sendToAnalyzeOsd("an-preview", true);
        applyAnalyzeOsdConfig();
    } else {
        sendToAnalyzeOsd("an-preview", false);
        if (!g_anMeasuring) showAnalyzeOsd(false);
    }
}

// --- Live-Edit-Fenster: NORMAL gehostetes (windowed) WebView2 mit derselben osd.html ---
// Input (Maus/Pointer/Capture/DPI) macht WebView2 nativ - der einzige hier nachweislich
// zuverlaessige Pfad (Hauptfenster/Tuersteher). Die "Transparenz" liefert ein beim Oeffnen
// aufgenommener Desktop-Schnappschuss als Seitenhintergrund (Standard-Trick der Snipping-
// Tools): sieht aus wie durchsichtig, ist aber ein normales, voll interaktives Fenster.
// Das ECHTE Anzeige-OSD bleibt unveraendert das per-pixel-transparente Composition-Overlay.
// 1) DXGI Desktop Duplication: erfasst auch Hardware-Video-Overlays (MPO, z.B. Vollbild-
//    YouTube) und liefert bei HDR via DuplicateOutput1 eine fertige SDR-Konvertierung -
//    GDI-BitBlt sieht solche Flaechen nur SCHWARZ (real gemessen). "Jede Lebenslage".
static bool captureDesktopPixels(std::vector<uint8_t>& px, int& w, int& h) {
    auto fail = [](const char* step, HRESULT hr) { char b[16]; sprintf_s(b, "%08X", (unsigned)hr); bcLogStream(std::string("osd-edit-capture: ") + step + " hr=0x" + b); return false; };
    ComPtr<ID3D11Device> dev; ComPtr<ID3D11DeviceContext> ctx;
    HRESULT hr0 = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                                    nullptr, 0, D3D11_SDK_VERSION, &dev, nullptr, &ctx);
    if (FAILED(hr0)) return fail("D3D11CreateDevice", hr0);
    ComPtr<IDXGIDevice> dxdev; dev.As(&dxdev); if (!dxdev) return fail("IDXGIDevice", E_NOINTERFACE);
    ComPtr<IDXGIAdapter> adp; dxdev->GetAdapter(&adp); if (!adp) return fail("GetAdapter", E_FAIL);
    ComPtr<IDXGIOutput> out; hr0 = adp->EnumOutputs(0, &out);
    if (FAILED(hr0) || !out) return fail("EnumOutputs", hr0);   // primaerer Monitor
    ComPtr<IDXGIOutputDuplication> dup;
    ComPtr<IDXGIOutput5> out5;
    if (SUCCEEDED(out.As(&out5)) && out5) {   // erzwingt BGRA8 (HDR wird von Windows nach SDR gewandelt)
        DXGI_FORMAT fmts[] = { DXGI_FORMAT_B8G8R8A8_UNORM };
        HRESULT h5 = out5->DuplicateOutput1(dev.Get(), 0, 1, fmts, &dup);
        if (FAILED(h5)) { fail("DuplicateOutput1 (versuche Fallback)", h5); dup = nullptr; }
    }
    if (!dup) { ComPtr<IDXGIOutput1> out1; HRESULT h1 = out.As(&out1);
        if (FAILED(h1) || !out1) return fail("IDXGIOutput1", h1);
        h1 = out1->DuplicateOutput(dev.Get(), &dup);
        if (FAILED(h1) || !dup) return fail("DuplicateOutput", h1); }
    // Gedrehter Monitor: Desktop Duplication liefert das Bild in der Ausrichtung, die
    // DXGI_OUTDUPL_DESC::Rotation beschreibt, hier wurde es aber 1:1 uebernommen (Hintergrund verzerrt/
    // gedreht). Statt eine Drehrichtung nachzubauen -> GDI-Weg, der das Bild immer in Desktop-Ausrichtung liefert.
    { DXGI_OUTDUPL_DESC dd{}; dup->GetDesc(&dd);
      if (dd.Rotation != DXGI_MODE_ROTATION_IDENTITY && dd.Rotation != DXGI_MODE_ROTATION_UNSPECIFIED)
          return fail("Monitor gedreht (Rotation) -> GDI", (HRESULT)dd.Rotation); }
    // Statischer Desktop: AcquireNextFrame meldet nur AENDERUNGEN - ohne Aenderung laeuft alles in
    // Timeouts. Einmal den ganzen Desktop neu zeichnen lassen erzwingt einen Frame (Standard-Trick).
    InvalidateRect(nullptr, nullptr, FALSE);
    HRESULT lastHr = S_OK;
    for (int i = 0; i < 12; ++i) {
        DXGI_OUTDUPL_FRAME_INFO fi{}; ComPtr<IDXGIResource> res;
        HRESULT hr = dup->AcquireNextFrame(250, &fi, &res);
        lastHr = hr;
        if (hr == DXGI_ERROR_WAIT_TIMEOUT) { if (i == 5) InvalidateRect(nullptr, nullptr, FALSE); continue; }
        if (FAILED(hr) || !res) return fail("AcquireNextFrame", hr);
        // Der ALLERERSTE Acquire liefert einen leeren Platzhalter (LastPresentTime==0, komplett
        // schwarz, noch im nativen Format) - GEMESSEN mit captest.exe: Frame[0] mean=0.0, erst
        // Frame[1] traegt das echte Bild (BGRA8, mean=106). Solche Frames ueberspringen!
        if (fi.LastPresentTime.QuadPart == 0) { dup->ReleaseFrame(); continue; }
        ComPtr<ID3D11Texture2D> tex; res.As(&tex);
        if (!tex) { dup->ReleaseFrame(); return fail("ID3D11Texture2D", E_NOINTERFACE); }
        D3D11_TEXTURE2D_DESC d{}; tex->GetDesc(&d);
        bool bgra = (d.Format == DXGI_FORMAT_B8G8R8A8_UNORM);
        bool fp16 = (d.Format == DXGI_FORMAT_R16G16B16A16_FLOAT);   // HDR-Desktop (scRGB)
        if (!bgra && !fp16) { dup->ReleaseFrame(); return fail("unerwartetes Format", (HRESULT)d.Format); }
        D3D11_TEXTURE2D_DESC sd = d; sd.Usage = D3D11_USAGE_STAGING; sd.BindFlags = 0; sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ; sd.MiscFlags = 0;
        ComPtr<ID3D11Texture2D> stg;
        HRESULT hs = dev->CreateTexture2D(&sd, nullptr, &stg);
        if (FAILED(hs) || !stg) { dup->ReleaseFrame(); return fail("CreateTexture2D staging", hs); }
        ctx->CopyResource(stg.Get(), tex.Get());
        dup->ReleaseFrame();
        D3D11_MAPPED_SUBRESOURCE map{};
        hs = ctx->Map(stg.Get(), 0, D3D11_MAP_READ, 0, &map);
        if (FAILED(hs)) return fail("Map", hs);
        w = (int)d.Width; h = (int)d.Height;
        px.resize((size_t)w * h * 4);
        if (bgra) {
            for (int y = 0; y < h; ++y) memcpy(px.data() + (size_t)y * w * 4, (const uint8_t*)map.pData + (size_t)y * map.RowPitch, (size_t)w * 4);
        } else {
            // HDR (scRGB, half-float): 1.0 = SDR-Weiss. Fuer den Hintergrund reicht ein simples
            // Clamp + Gamma (kein Farbmanagement noetig - es ist ein Schnappschuss, kein Mastering).
            auto halfToFloat = [](uint16_t hf) -> float {
                uint32_t s = (uint32_t)(hf & 0x8000) << 16, e = (hf >> 10) & 0x1F, m = hf & 0x3FF, f;
                if (e == 0) f = s;                                    // Denormale ~0 fuer unseren Zweck
                else if (e == 31) f = s | 0x7F800000u | (m << 13);
                else f = s | ((e - 15 + 127) << 23) | (m << 13);
                float r; memcpy(&r, &f, 4); return r;
            };
            for (int y = 0; y < h; ++y) {
                const uint16_t* row = (const uint16_t*)((const uint8_t*)map.pData + (size_t)y * map.RowPitch);
                uint8_t* dstRow = px.data() + (size_t)y * w * 4;
                for (int x = 0; x < w; ++x) {
                    float r = halfToFloat(row[x * 4 + 0]), g = halfToFloat(row[x * 4 + 1]), b = halfToFloat(row[x * 4 + 2]);
                    auto to8 = [](float v) -> uint8_t { v = v < 0 ? 0 : (v > 1 ? 1 : v); return (uint8_t)(powf(v, 1.0f / 2.2f) * 255.0f + 0.5f); };
                    dstRow[x * 4 + 0] = to8(b); dstRow[x * 4 + 1] = to8(g); dstRow[x * 4 + 2] = to8(r); dstRow[x * 4 + 3] = 255;   // BGRA fuer BMP
                }
            }
        }
        ctx->Unmap(stg.Get(), 0);
        return true;
    }
    return fail("AcquireNextFrame nur Timeouts", lastHr);
}
static bool captureDesktopBmp(const std::wstring& path) {
    std::vector<uint8_t> px; int w = 0, h = 0;
    if (!captureDesktopPixels(px, w, h)) {
        // 2) GDI-Fallback (z.B. Duplication in RDP-/Sonder-Sessions nicht verfuegbar)
        bcLogStream("osd-edit: Duplication nicht verfuegbar -> GDI-Fallback");
        RECT mon = osdMonitorRect();
        w = mon.right - mon.left; h = mon.bottom - mon.top;
        HDC sdc = GetDC(nullptr); if (!sdc) return false;
        HDC mdc = CreateCompatibleDC(sdc);
        HBITMAP bmp = CreateCompatibleBitmap(sdc, w, h);
        HGDIOBJ old = SelectObject(mdc, bmp);
        BOOL ok = BitBlt(mdc, 0, 0, w, h, sdc, mon.left, mon.top, SRCCOPY | CAPTUREBLT);
        BITMAPINFOHEADER gih{}; gih.biSize = sizeof(gih); gih.biWidth = w; gih.biHeight = -h; gih.biPlanes = 1; gih.biBitCount = 32; gih.biCompression = BI_RGB;
        px.assign((size_t)w * h * 4, 0);
        if (ok) ok = (GetDIBits(mdc, bmp, 0, h, px.data(), (BITMAPINFO*)&gih, DIB_RGB_COLORS) == h);
        SelectObject(mdc, old); DeleteObject(bmp); DeleteDC(mdc); ReleaseDC(nullptr, sdc);
        if (!ok) return false;
    }
    BITMAPINFOHEADER bih{}; bih.biSize = sizeof(bih); bih.biWidth = w; bih.biHeight = -h; bih.biPlanes = 1; bih.biBitCount = 32; bih.biCompression = BI_RGB;
    BITMAPFILEHEADER bfh{}; bfh.bfType = 0x4D42;
    bfh.bfOffBits = sizeof(BITMAPFILEHEADER) + sizeof(BITMAPINFOHEADER);
    bfh.bfSize = bfh.bfOffBits + (DWORD)px.size();
    FILE* f = nullptr; _wfopen_s(&f, path.c_str(), L"wb");
    if (!f) return false;
    fwrite(&bfh, sizeof(bfh), 1, f); fwrite(&bih, sizeof(bih), 1, f); fwrite(px.data(), 1, px.size(), f);
    fclose(f); return true;
}
static void setOsdEditMode(bool on);
static LRESULT CALLBACK osdEditWndProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    switch (m) {
    case WM_SHELL_OSDMSG: { auto* s = (std::wstring*)l; if (s) { if (g_osdEditWv) g_osdEditWv->PostWebMessageAsJson(s->c_str()); delete s; } return 0; }
    case WM_SIZE: if (g_osdEditCtrl) { RECT rc; GetClientRect(h, &rc); g_osdEditCtrl->put_Bounds(rc); } return 0;
    // Alt+F4 (oder Schliessen aus der Taskleiste): frueher zerstoerte DefWindowProc das Fenster, der
    // Editor-Zustand blieb aber gesetzt -> Overlay blieb versteckt, Daten-Posts an das tote Fenster
    // leckten, der naechste Editor-Hotkey schloss nur. Jetzt regulaer ueber den Editor-Ausstieg.
    case WM_CLOSE: setOsdEditMode(false); return 0;
    case WM_DESTROY:
        drainWStrMsgs(h, WM_SHELL_OSDMSG);   // noch wartende Texte freigeben
        if (g_osdEditHwnd == h) {            // von aussen zerstoert (nicht ueber destroyOsdEditWindow)
            g_osdEditHwnd = nullptr;
            PostMessageW(g_hwnd, WM_SHELL_OSDEDITGONE, 0, 0);
        }
        return 0;
    }
    return DefWindowProcW(h, m, w, l);
}
// ### GESCHWISTER-FENSTER - Aenderungen hier ueberall nachziehen!
// Gleiches Muster in createDoormanWindow/createOsdWindow/createAnalyzeOsdWindow/
// createOsdEditWindow/createWerkbankWindow + Hauptfenster (wWinMain). Ausfuehrliche Begruendung und die
// real passierten Faelle stehen ueber createDoormanWindow. Wer hier etwas aendert,
// prueft die anderen fuenf.
// Desktop-Schnappschuss VOR dem Fenster (sonst ist das Edit-Fenster selbst im Bild). Laeuft in einem
// Worker: captureDesktopPixels wartet bei ruhigem Desktop bis zu 12 x 250 ms auf einen Frame - frueher
// blockierte das den UI-Thread bis 3 s. Fertig -> WM_SHELL_OSDEDITBG -> createOsdEditWindowJetzt().
static bool g_osdEditCapturing = false;
static void createOsdEditWindow() {
    if (g_osdEditHwnd || g_osdEditCapturing) return;
    g_osdEditCapturing = true;
    fadenStart([]() {
        captureDesktopBmp(dataDir() + L"\\osd-edit-bg.bmp");
        PostMessageW(g_hwnd, WM_SHELL_OSDEDITBG, 0, 0);
    }).detach();
}
static void createOsdEditWindowJetzt() {
    g_osdEditCapturing = false;
    if (!g_osdEdit || g_osdEditHwnd) {   // Editor waehrend des Schnappschusses schon wieder beendet
        if (!g_osdEdit) DeleteFileW((dataDir() + L"\\osd-edit-bg.bmp").c_str());
        return;
    }
    static bool reg = false;
    if (!reg) { WNDCLASSW wc{}; wc.lpfnWndProc = osdEditWndProc; wc.hInstance = GetModuleHandleW(nullptr); wc.lpszClassName = L"KToolzOsdEdit"; wc.hbrBackground = (HBRUSH)GetStockObject(BLACK_BRUSH); RegisterClassW(&wc); reg = true; }
    RECT mon = osdMonitorRect();
    g_osdEditHwnd = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW,
        L"KToolzOsdEdit", L"PlainOSD", WS_POPUP | WS_VISIBLE,
        mon.left, mon.top, mon.right - mon.left, mon.bottom - mon.top - 1,
        nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    // Start fehlgeschlagen -> Editor-Zustand per WM_SHELL_OSDEDITGONE beenden. Frueher blieb dann ein
    // schwarzes, topmost Vollbildfenster ohne Inhalt stehen (bzw. ohne Fenster ein verstecktes Overlay).
    if (!g_osdEditHwnd) { bcLogStream("osd-edit: CreateWindowExW fehlgeschlagen err=" + std::to_string(GetLastError())); PostMessageW(g_hwnd, WM_SHELL_OSDEDITGONE, 0, 0); return; }
    SetForegroundWindow(g_osdEditHwnd);   // best effort; Fenster ist topmost + klickbar, erster Klick aktiviert sonst
    std::wstring userData = webviewDataDir();
    HRESULT hrEnv = CreateCoreWebView2EnvironmentWithOptions(nullptr, userData.c_str(), nullptr,
        Callback<ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler>(
            [](HRESULT res, ICoreWebView2Environment* env) -> HRESULT {
                if (FAILED(res) || !env || !g_osdEditHwnd) { bcLogStream("osd-edit: Environment fehlt " + std::to_string(res)); if (g_osdEditHwnd) PostMessageW(g_hwnd, WM_SHELL_OSDEDITGONE, 0, 0); return res; }
                HRESULT hrC = env->CreateCoreWebView2Controller(g_osdEditHwnd,
                    Callback<ICoreWebView2CreateCoreWebView2ControllerCompletedHandler>(
                        [](HRESULT r2, ICoreWebView2Controller* ctrl) -> HRESULT {
                            if (FAILED(r2) || !ctrl || !g_osdEditHwnd) { bcLogStream("osd-edit: Controller-Init " + std::to_string(r2)); if (g_osdEditHwnd) PostMessageW(g_hwnd, WM_SHELL_OSDEDITGONE, 0, 0); return r2; }
                            g_osdEditCtrl = ctrl; g_osdEditCtrl->get_CoreWebView2(&g_osdEditWv);
                            if (!g_osdEditWv) { bcLogStream("osd-edit: get_CoreWebView2 leer"); PostMessageW(g_hwnd, WM_SHELL_OSDEDITGONE, 0, 0); return E_NOINTERFACE; }
                            RECT rc; GetClientRect(g_osdEditHwnd, &rc); g_osdEditCtrl->put_Bounds(rc);
                            { json s = loadSettings();
                              double z = (std::max)(0.4, (std::min)(3.0, jv(s, "osdScale", 1.0)));
                              g_osdEditCtrl->put_ZoomFactor(z); }
                            ComPtr<ICoreWebView2_3> wv3; g_osdEditWv.As(&wv3);
                            if (wv3) {
                                wv3->SetVirtualHostNameToFolderMapping(L"app.k-toolz", g_appDir.c_str(), COREWEBVIEW2_HOST_RESOURCE_ACCESS_KIND_ALLOW);
                                wv3->SetVirtualHostNameToFolderMapping(L"data.k-toolz", dataDir().c_str(), COREWEBVIEW2_HOST_RESOURCE_ACCESS_KIND_ALLOW);   // liefert osd-edit-bg.bmp
                            }
                            std::wstring shim = SHIM_JS; size_t vp = shim.find(L"%SHELL_VERSION%");
                            if (vp != std::wstring::npos) shim.replace(vp, 15, widen(shellVersion()));
                            g_osdEditWv->AddScriptToExecuteOnDocumentCreated(shim.c_str(), nullptr);
                            g_osdEditWv->add_WebMessageReceived(Callback<ICoreWebView2WebMessageReceivedEventHandler>(
                                [](ICoreWebView2*, ICoreWebView2WebMessageReceivedEventArgs* a) -> HRESULT {
                                    LPWSTR j = nullptr;
                                    if (SUCCEEDED(a->get_WebMessageAsJson(&j)) && j) { onWebMessage(j, g_osdEditHwnd); CoTaskMemFree(j); }
                                    return S_OK;
                                }).Get(), nullptr);
                            g_osdEditWv->add_NavigationCompleted(Callback<ICoreWebView2NavigationCompletedEventHandler>(
                                [](ICoreWebView2*, ICoreWebView2NavigationCompletedEventArgs*) -> HRESULT {
                                    bcLogStream("osd-edit: geladen -> Edit-Modus aktivieren");
                                    applyOsdConfig();                       // Theme/Felder/Deckkraft in die frische Instanz
                                    sendToOsdEdit("osd-edit", true);        // NUR das Edit-Fenster in den Edit-Zustand
                                    if (g_osdEditCtrl) g_osdEditCtrl->MoveFocus(COREWEBVIEW2_MOVE_FOCUS_REASON_PROGRAMMATIC);
                                    return S_OK;
                                }).Get(), nullptr);
                            g_osdEditWv->Navigate(L"https://app.k-toolz/osd.html?editbg=1");
                            return S_OK;
                        }).Get());
                if (FAILED(hrC)) { bcLogStream("osd-edit: CreateCoreWebView2Controller " + std::to_string(hrC)); PostMessageW(g_hwnd, WM_SHELL_OSDEDITGONE, 0, 0); }
                return S_OK;
            }).Get());
    if (FAILED(hrEnv)) { bcLogStream("osd-edit: CreateCoreWebView2EnvironmentWithOptions " + std::to_string(hrEnv)); PostMessageW(g_hwnd, WM_SHELL_OSDEDITGONE, 0, 0); }
}
static void destroyOsdEditWindow() {
    if (g_osdEditCtrl) g_osdEditCtrl->Close();
    g_osdEditWv = nullptr; g_osdEditCtrl = nullptr;
    // Global ZUERST loeschen: WM_DESTROY erkennt daran den regulaeren Abbau.
    if (g_osdEditHwnd) { HWND e = g_osdEditHwnd; g_osdEditHwnd = nullptr; DestroyWindow(e); }
    DeleteFileW((dataDir() + L"\\osd-edit-bg.bmp").c_str());   // Schnappschuss nicht liegen lassen
}

// --- Analyse-Werkbank: eigenstaendiges Auswerte-Fenster (ANALYSE-WERKBANK-PLAN.md) --
static HWND g_wbHwnd = nullptr;
static ComPtr<ICoreWebView2Controller> g_wbCtrl;
static ComPtr<ICoreWebView2> g_wbWv;
static void sendToWerkbank(const std::string& channel, const json& payload) {
    if (!g_wbHwnd) return;
    json m = { {"channel", channel}, {"payload", payload} };
    auto* w = new std::wstring(widen(m.dump(-1, ' ', false, json::error_handler_t::replace)));
    if (!PostMessageW(g_wbHwnd, WM_SHELL_OSDMSG, 0, (LPARAM)w)) delete w;   // Fenster weg: Text nicht verlieren (S6)
}
static LRESULT CALLBACK wbWndProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    switch (m) {
    case WM_SHELL_OSDMSG: { auto* s = (std::wstring*)l; if (s) { if (g_wbWv) g_wbWv->PostWebMessageAsJson(s->c_str()); delete s; } return 0; }
    case WM_SIZE:
        if (g_wbCtrl) { RECT rc; GetClientRect(h, &rc); g_wbCtrl->put_Bounds(rc); }
        // Maximieren-Knopf in der Werkbank-Kopfzeile aktuell halten (wie Hauptfenster)
        if (w == SIZE_MAXIMIZED) sendToWerkbank("wb-maximized", nullptr);
        else if (w == SIZE_RESTORED) sendToWerkbank("wb-unmaximized", nullptr);
        return 0;
    case WM_GETMINMAXINFO: {   // Timeline + Spuren + Panels brauchen Platz: 1100x700 DIP
        // DPI-skaliert wie das Hauptfenster - frueher Pixel: bei hoher Skalierung war das Minimum viel zu klein
        // und das wiederhergestellte Fenster 427x267 DIP, die Kopfzeile samt Fensterknoepfen passte nicht.
        // Auf die Arbeitsflaeche begrenzt, sonst laesst sich das Fenster auf kleinen Schirmen nicht platzieren.
        auto* mm = (MINMAXINFO*)l;
        UINT dpi = GetDpiForWindow(h); if (!dpi) dpi = 96;
        LONG mw = MulDiv(1100, dpi, 96), mh = MulDiv(700, dpi, 96);
        MONITORINFO mi{ sizeof(mi) };
        if (GetMonitorInfoW(MonitorFromWindow(h, MONITOR_DEFAULTTONEAREST), &mi)) {
            mw = (std::min)(mw, mi.rcWork.right - mi.rcWork.left); mh = (std::min)(mh, mi.rcWork.bottom - mi.rcWork.top);
        }
        mm->ptMinTrackSize.x = mw; mm->ptMinTrackSize.y = mh; return 0; }
    // Rahmenlos wie das Hauptfenster (Nutzer-Befund: "Standard-UI passt nicht zu Lumora").
    // Gleiche Mechanik: NCCALCSIZE nimmt den Systemrahmen weg, maximiert wird auf die
    // Arbeitsflaeche geschnitten (sonst ragt das Fenster in die Taskleiste, s. Hauptfenster).
    case WM_NCCALCSIZE: {
        auto* pr = (RECT*)l;
        if (IsZoomed(h)) {
            HMONITOR hm = MonitorFromWindow(h, MONITOR_DEFAULTTONEAREST);
            MONITORINFO mi{ sizeof(mi) };
            if (GetMonitorInfoW(hm, &mi)) {
                RECT wa = mi.rcWork;
                if (pr->left   < wa.left)   pr->left   = wa.left;
                if (pr->top    < wa.top)    pr->top    = wa.top;
                if (pr->right  > wa.right)  pr->right  = wa.right;
                if (pr->bottom > wa.bottom) pr->bottom = wa.bottom;
            }
        }
        return 0;
    }
    case WM_NCHITTEST: {   // Resize-Griffe am Rand (Ziehen uebernimmt -webkit-app-region der Kopfzeile)
        LRESULT def = DefWindowProcW(h, m, w, l);
        if (def != HTCLIENT || IsZoomed(h)) return def;
        const int G = 6, GT = 3;
        POINT p{ GET_X_LPARAM(l), GET_Y_LPARAM(l) }; ScreenToClient(h, &p);
        RECT rc; GetClientRect(h, &rc);
        bool L = p.x < G, R = p.x >= rc.right - G, T = p.y < GT, B = p.y >= rc.bottom - G;
        if (T && L) return HTTOPLEFT; if (T && R) return HTTOPRIGHT;
        if (B && L) return HTBOTTOMLEFT; if (B && R) return HTBOTTOMRIGHT;
        if (T) return HTTOP; if (B) return HTBOTTOM; if (L) return HTLEFT; if (R) return HTRIGHT;
        return HTCLIENT;
    }
    case WM_CLOSE: ShowWindow(h, SW_HIDE); return 0;   // verstecken statt zerstoeren: schneller Wiederauf
    case WM_DESTROY: return 0;
    }
    return DefWindowProcW(h, m, w, l);
}
// ### GESCHWISTER-FENSTER - Aenderungen hier ueberall nachziehen!
// Gleiches Muster in createDoormanWindow/createOsdWindow/createAnalyzeOsdWindow/
// createOsdEditWindow/createWerkbankWindow + Hauptfenster (wWinMain). Ausfuehrliche
// Begruendung und die real passierten Faelle stehen ueber createDoormanWindow.
// Wer hier etwas aendert, prueft die anderen fuenf.
// Lauf, den die Werkbank beim Start oeffnen soll: ein zweiter Klick waehrend der Fenster-
// erzeugung ging vorher verloren (wb-open kam vor der Seite an). Die Seite holt ihn beim
// Start per 'analyze-wb-pending' ab.
static std::string g_wbPendingFile;
static void createWerkbankWindow(const std::string& file) {
    if (!file.empty()) g_wbPendingFile = file;
    if (g_wbHwnd) {
        // Fenster lebt schon (WM_CLOSE versteckt nur): zeigen, fokussieren, Lauf pushen.
        ShowWindow(g_wbHwnd, SW_SHOW);
        if (IsIconic(g_wbHwnd)) ShowWindow(g_wbHwnd, SW_RESTORE);
        else if (!IsWindowVisible(g_wbHwnd)) ShowWindow(g_wbHwnd, SW_SHOW);   // versteckt (WM_CLOSE) -> wieder zeigen, Zoom-Zustand bleibt
        SetForegroundWindow(g_wbHwnd);
        if (!file.empty()) sendToWerkbank("wb-open", file);
        return;
    }
    static bool reg = false;
    if (!reg) {
        WNDCLASSW wc{}; wc.lpfnWndProc = wbWndProc; wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"KToolzWerkbank"; wc.hbrBackground = CreateSolidBrush(RGB(8, 9, 14));
        wc.hIcon = LoadIconW(GetModuleHandleW(nullptr), L"IDI_MOD_STUTTER");   // Werkbank gehoert zu StutterHunter
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        RegisterClassW(&wc); reg = true;
    }
    // Mittig auf dem Monitor des Hauptfensters, 1280x800 DIP (Minimum 1100x700 DIP via MINMAXINFO),
    // DPI-skaliert und auf die Arbeitsflaeche begrenzt
    RECT wa{ 0, 0, 1920, 1080 };
    { HMONITOR mon = MonitorFromWindow(g_hwnd, MONITOR_DEFAULTTOPRIMARY);
      MONITORINFO mi{ sizeof(mi) }; if (GetMonitorInfoW(mon, &mi)) wa = mi.rcWork; }
    UINT wbDpi = g_hwnd ? GetDpiForWindow(g_hwnd) : 0; if (!wbDpi) wbDpi = 96;
    int w = (int)(std::min)((LONG)MulDiv(1280, wbDpi, 96), wa.right - wa.left), h = (int)(std::min)((LONG)MulDiv(800, wbDpi, 96), wa.bottom - wa.top);
    g_wbHwnd = CreateWindowExW(0, L"KToolzWerkbank", zs(L"StutterHunter Analyse-Werkbank", L"StutterHunter Analysis Workbench"),
        WS_OVERLAPPEDWINDOW,
        wa.left + (wa.right - wa.left - w) / 2, wa.top + (wa.bottom - wa.top - h) / 2, w, h,
        nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (!g_wbHwnd) { bcLogStream("werkbank: CreateWindowExW fehlgeschlagen err=" + std::to_string(GetLastError())); return; }
    // Runde Ecken + Frame-Neuberechnung (NCCALCSIZE greift sonst erst bei der naechsten
    // Groessenaenderung) - gleiche Behandlung wie Haupt-/Tuersteher-Fenster.
    { DWM_WINDOW_CORNER_PREFERENCE cp = DWMWCP_ROUND;
      DwmSetWindowAttribute(g_wbHwnd, DWMWA_WINDOW_CORNER_PREFERENCE, &cp, sizeof(cp)); }
    SetWindowPos(g_wbHwnd, nullptr, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_FRAMECHANGED);
    // Maximiert oeffnen: die Werkbank ist ein Auswerte-Vollbild, kein Beifenster
    // (Nutzer-Befund: "kleines unbrauchbares Fenster"). Verkleinern bleibt moeglich.
    ShowWindow(g_wbHwnd, SW_MAXIMIZE);
    SetForegroundWindow(g_wbHwnd);
    std::wstring userData = webviewDataDir();
    std::wstring navFile = widen(file);   // per Wert in den Callback (Query-Parameter beim ersten Navigate)
    CreateCoreWebView2EnvironmentWithOptions(nullptr, userData.c_str(), nullptr,
        Callback<ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler>(
            [navFile](HRESULT res, ICoreWebView2Environment* env) -> HRESULT {
                if (FAILED(res) || !env || !g_wbHwnd) { bcLogStream("werkbank: Environment fehlt " + std::to_string(res)); return res; }
                env->CreateCoreWebView2Controller(g_wbHwnd,
                    Callback<ICoreWebView2CreateCoreWebView2ControllerCompletedHandler>(
                        [navFile](HRESULT r2, ICoreWebView2Controller* ctrl) -> HRESULT {
                            if (FAILED(r2) || !ctrl || !g_wbHwnd) { bcLogStream("werkbank: Controller-Init " + std::to_string(r2)); return r2; }
                            g_wbCtrl = ctrl; g_wbCtrl->get_CoreWebView2(&g_wbWv);
                            if (!g_wbWv) return E_NOINTERFACE;
                            RECT rc; GetClientRect(g_wbHwnd, &rc); g_wbCtrl->put_Bounds(rc);
                            // -webkit-app-region:drag der Kopfzeile aktivieren (rahmenloses
                            // Fenster: Ziehen/Doppelklick-Maximieren wie beim Hauptfenster)
                            { ComPtr<ICoreWebView2Settings> s0; g_wbWv->get_Settings(&s0);
                              ComPtr<ICoreWebView2Settings9> s9; if (s0) s0.As(&s9);
                              if (s9) s9->put_IsNonClientRegionSupportEnabled(TRUE); }
                            ComPtr<ICoreWebView2_3> wv3; g_wbWv.As(&wv3);
                            if (wv3) {
                                wv3->SetVirtualHostNameToFolderMapping(L"app.k-toolz", g_appDir.c_str(), COREWEBVIEW2_HOST_RESOURCE_ACCESS_KIND_ALLOW);
                                // Die Werkbank laedt Reports (v2 = Megabytes) DIREKT per fetch statt
                                // ueber den IPC-Umweg - aber nur aus dem Analyse-Ordner, nicht aus dem
                                // ganzen Datenordner samt Einstellungen (Pruefbericht, Niedrig-Liste).
                                wv3->SetVirtualHostNameToFolderMapping(L"analyze.k-toolz", analyzeDirW().c_str(), COREWEBVIEW2_HOST_RESOURCE_ACCESS_KIND_ALLOW);
                            }
                            std::wstring shim = SHIM_JS; size_t vp = shim.find(L"%SHELL_VERSION%");
                            if (vp != std::wstring::npos) shim.replace(vp, 15, widen(shellVersion()));
                            g_wbWv->AddScriptToExecuteOnDocumentCreated(shim.c_str(), nullptr);
                            g_wbWv->add_WebMessageReceived(Callback<ICoreWebView2WebMessageReceivedEventHandler>(
                                [](ICoreWebView2*, ICoreWebView2WebMessageReceivedEventArgs* a) -> HRESULT {
                                    LPWSTR j = nullptr;
                                    if (SUCCEEDED(a->get_WebMessageAsJson(&j)) && j) { onWebMessage(j, g_wbHwnd); CoTaskMemFree(j); }
                                    return S_OK;
                                }).Get(), nullptr);
                            // Sprache mitgeben wie beim Analyse-OSD - nicht nur auf den localStorage der
                            // Hauptseite verlassen (bei "auto" ohne Sprachwechsel nie geschrieben)
                            std::wstring url = L"https://app.k-toolz/analyze-werkbank.html?lang=" + uiLang();
                            if (!navFile.empty()) url += L"&file=" + navFile;   // anSafeName-geprueft: nur report-<Ziffern/->.json
                            g_wbWv->Navigate(url.c_str());
                            return S_OK;
                        }).Get());
                return S_OK;
            }).Get());
}
// Fenster auf die gemeldete Panel-Flaeche setzen und den DComp-Visual passend verschieben.
static void applyOsdWindowGeometry() {
    if (!g_osdHwnd) return;
    RECT mon = osdMonitorRect();
    int monW = mon.right - mon.left, monH = mon.bottom - mon.top;
    if (!g_osdHavePanel || g_osdW < 1 || g_osdH < 1) return;
    int w = g_osdW > monW ? monW : g_osdW;
    int hh = g_osdH > monH ? monH : g_osdH;
    // Das Panel sitzt (per CSS-Rand) oben-links im Fenster; die Bildschirm-Ecke macht allein die
    // Fensterposition. Zentrierte Themes (Leiste/Kacheln) -> horizontal mittig.
    bool right = (g_osdCorner.size() > 1 && g_osdCorner[1] == 'r');
    bool bottom = (!g_osdCorner.empty() && g_osdCorner[0] == 'b');
    int x = g_osdHoriz ? (monW - w) / 2 : (right ? monW - w : 0);
    int y = bottom ? monH - hh : 0;
    SetWindowPos(g_osdHwnd, HWND_TOPMOST, mon.left + x, mon.top + y, w, hh, SWP_NOACTIVATE);
}
// Zeigt das OSD - aber erst, wenn die Panel-Groesse bekannt ist (sonst waere es kurz
// Vollbild). Ohne bekannte Groesse holt der 'osd-bounds'-Handler das Zeigen nach.
// Weiches Ein-/Ausblenden ueber die DirectComposition-Visual-Opacity: GPU-getrieben und von der
// Shell gesteuert -> OHNE Web-Message-/Compositor-Aufwach-Latenz, startet sofort auf die Eingabe.
static void osdFadeVisual(bool in) {
    // War als DComp-Visual3-Opacity gedacht (GPU-getrieben, ohne Web-Message-Latenz) - schlug
    // aber wie die Deckkraft beim Analyse-OSD mit E_NOINTERFACE fehl (unser DComp-Device ist v1,
    // IDCompositionVisual3 braeuchte DCompositionCreateDevice3). Lief seither still ins Leere:
    // kein Fade, hartes Erscheinen/Verschwinden. Gleicher Fix wie beim Analyse-OSD: CSS-Opacity
    // im WebView selbst (per-pixel-transparentes Composition-Overlay macht das optisch identisch).
    // Einblenden weich (0.26s, gefaellt), AUSblenden deutlich schneller (0.11s): sonst bleibt das
    // OSD nach dem Schliessen die erste ~0.1s noch klar sichtbar und wirkt "verzoegert" gegenueber
    // dem sofortigen Erscheinen. Kurzer Fade = knackiges Schliessen, aber nicht hart abgeschnitten.
    sendToOsd("osd-fade", in);
}
// Zeigt das OSD (SW_SHOW ist "blitzschnell") und blendet per DComp sanft ein - wenn das OSD
// aktiviert ist ODER gerade die Regler-Vorschau laeuft. Ohne bekannte Panel-Groesse holt der
// 'osd-bounds'-Handler das nach.
static void osdEnsureVisible() {
    if (g_osdEdit) return;   // im Edit-Modus zeigt das eigene Edit-Fenster - Overlay bleibt versteckt
    // g_osdPreview MUSS hier mit rein: syncOsdVisibility() entscheidet zwar korrekt anhand
    // (osdEnabled || g_osdPreview) und ruft showOsd(), aber showOsd() endet in genau dieser
    // Funktion - die vorher NUR osdEnabled pruefte und bei ausgeschaltetem OSD sofort
    // zurueckkehrte. Die Vorschau lief damit vollstaendig durch und wurde erst hier
    // verworfen: sichtbar passierte nichts (User-Befund "da passiert leider nichts").
    bool en = jv(loadSettings(), "osdEnabled", false) || g_osdPreview;
    if (!g_osdHwnd || !en || !g_osdHavePanel) return;
    KillTimer(g_hwnd, TIMER_OSDHIDE);   // ein evtl. laufendes Ausblenden abbrechen (schnelles aus->an)
    applyOsdWindowGeometry();
    ShowWindow(g_osdHwnd, SW_SHOWNOACTIVATE);
    SetWindowPos(g_osdHwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    osdFadeVisual(true);   // sanft einblenden (DComp, sofort)
}
static void showOsd() {
    createOsdWindow();                 // idempotent; per TIMER_OSDPRELOAD schon beim Start vorgewaermt -> hier sofort da
    if (g_osdLoaded) applyOsdConfig();
    osdEnsureVisible();                // ZUERST zeigen (Fenster ist warm) - kein Warten auf die Daten-Quellen
    SetTimer(g_hwnd, TIMER_OSDDATA, 200, nullptr); SetTimer(g_hwnd, TIMER_OSDFPS, 33, nullptr);
    sensorsInit();
    // Die einmalige Einrichtung NUR beim echten Einschalten anstossen, nicht bei der
    // Regler-Vorschau: ensureOsdSetup() kann einen Erklaer-Dialog samt Administrator-
    // Abfrage oeffnen - das darf ein blosser Regler-Zug bei ausgeschaltetem OSD nicht
    // ausloesen. brokersEnsure() ist dagegen dialogfrei und liefert echte Werte.
    { json s0 = loadSettings(); if (jv(s0, "osdEnabled", false) && moduleActive(s0, "osd")) ensureOsdSetup(); }
    brokersEnsure();
}
static void hideOsd() {
    // Datenquellen nur stoppen, wenn weder Reiter-Vorschau noch Live-Editor sie brauchen (gleiche Regel
    // wie osdPreviewData). Vorher fror die Reiter-Vorschau ein, sobald das OSD ausgeschaltet wurde.
    if (!g_osdPrevData && !g_osdEdit) {
        KillTimer(g_hwnd, TIMER_OSDDATA); KillTimer(g_hwnd, TIMER_OSDFPS);
        shmWriteApp(g_fpsShm, 0); shmWriteApp(g_senseShm, 0);
    }
    if (g_osdHwnd && IsWindowVisible(g_osdHwnd)) {
        osdFadeVisual(false);                            // schnell ausblenden (DComp, 0.11s)
        SetTimer(g_hwnd, TIMER_OSDHIDE, 130, nullptr);   // Fenster kurz NACH dem schnellen Fade verstecken
    }
}
// Modul PlainOSD aus = kein Overlay, egal was osdEnabled sagt (Einstellung bleibt erhalten).
static void syncOsdVisibility() { json s = loadSettings(); if (!moduleActive(s, "osd")) { hideOsd(); return; } if (jv(s, "osdEnabled", false) || g_osdPreview) showOsd(); else hideOsd(); }
// Vorschau beim Ziehen der Overlay-Regler (Groesse/Deckkraft/Ecke): das OSD wird
// kurz gezeigt, auch wenn es aus ist - beim Loslassen wieder versteckt, ausser es
// war ohnehin eingeschaltet (dann bleibt es stehen).
// PlainOSD-Reiter offen/zu: Messwerte (Sensoren 5 Hz, FPS 30 Hz) auch ans Hauptfenster fuer das
// Vorschau-Overlay. Einschalten startet die Datenquellen dialogfrei (wie die Regler-Vorschau);
// Ausschalten stoppt sie nur, wenn weder Overlay noch Edit-Fenster noch Regler-Vorschau sie brauchen.
static void osdPreviewData(bool on) {
    if (g_osdPrevData == on) return;
    g_osdPrevData = on;
    if (on) { SetTimer(g_hwnd, TIMER_OSDDATA, 200, nullptr); SetTimer(g_hwnd, TIMER_OSDFPS, 33, nullptr); sensorsInit(); brokersEnsure(); return; }
    json s = loadSettings();
    if (!(moduleActive(s, "osd") && jv(s, "osdEnabled", false)) && !g_osdPreview && !g_osdEdit) {
        KillTimer(g_hwnd, TIMER_OSDDATA); KillTimer(g_hwnd, TIMER_OSDFPS);
        shmWriteApp(g_fpsShm, 0); shmWriteApp(g_senseShm, 0);
    }
}
static void osdPreviewMode(bool on) {
    g_osdPreview = on;
    // Watchdog: jedes 'an' verlaengert, 'aus' beendet. Laeuft er ab, nimmt die Shell die Vorschau
    // selbst zurueck (Befund 1.11.: OSD blieb nach Menue-/Farbwaehler-Hover bei 'aus' sichtbar).
    if (on) SetTimer(g_hwnd, TIMER_OSDPREVIEWWD, 15000, nullptr); else KillTimer(g_hwnd, TIMER_OSDPREVIEWWD);
    syncOsdVisibility();
    if (on) applyOsdConfig();
}
static void opOverlayKurzZeigen() {
    json st = loadSettings();
    if (!moduleActive(st, "osd") || jv(st, "osdEnabled", false) || g_osdEdit) return;
    osdPreviewMode(true);
    SetTimer(g_hwnd, TIMER_OSDPROFZEIGEN, 2500, nullptr);
}
// Live-Edit-Modus (Alt+Shift+O): laeuft in einem EIGENEN windowed WebView2-Fenster mit
// Desktop-Schnappschuss als Hintergrund (createOsdEditWindow) - Klick/Drag/Rad nativ.
// Das Anzeige-Overlay wird waehrenddessen versteckt und bleibt selbst IMMER click-through.
static void setOsdEditMode(bool on) {
    if (on) {
        if (g_osdEditHwnd) return;   // laeuft bereits
        { std::lock_guard<std::recursive_mutex> srmw(g_settingsRmwMx);   // Lesen-Aendern-Schreiben serialisieren
          json s = loadSettings();
          if (!jv(s, "osdEnabled", false)) { s["osdEnabled"] = true; writeFile(settingsPath(), s.dump(2)); sendToUi("osd-config", nullptr); } }
        g_osdEdit = true;
        // Anzeige-Overlay SOFORT verstecken (VOR dem Desktop-Schnappschuss - sonst ist das
        // Overlay selbst im Hintergrundbild), Datenquellen weiterlaufen lassen.
        KillTimer(g_hwnd, TIMER_OSDHIDE);
        if (g_osdHwnd) ShowWindow(g_osdHwnd, SW_HIDE);
        SetTimer(g_hwnd, TIMER_OSDDATA, 200, nullptr); SetTimer(g_hwnd, TIMER_OSDFPS, 33, nullptr);
        sensorsInit(); ensureOsdSetup(); brokersEnsure();
        createOsdEditWindow();
    } else {
        g_osdEdit = false;
        destroyOsdEditWindow();
        syncOsdVisibility();   // Anzeige-Overlay gemaess Setting wieder zeigen (neue Ecke/Groesse)
        // Das Overlay war waehrend des Edits versteckt (requestAnimationFrame pausiert) und meldet
        // bei unveraenderter Panel-Groesse nichts nach -> einmal frisch messen lassen.
        sendToOsd("osd-remeasure", nullptr);
    }
}
static void toggleOsdSetting() {   // wie Electrons toggleOverlay (Hotkey/Gamepad/Kanal)
    // Jeder Druck schaltet SOFORT um - genau wie das Hauptfenster. Das ist moeglich, weil der
    // Sicht-Pfad (showOsd/hideOsd) jetzt nur noch die BILLIGE Arbeit macht (Fenster zeigen/verstecken
    // + DComp-Fade); die teure Einrichtung (ensureOsdSetup mit PowerShell-Checks) laeuft im
    // Hintergrund und nur einmal. Keine Buendelung mehr noetig -> reagiert unmittelbar auf die Eingabe.
    // Laeuft KEIN Spiel, darf das Einschalten per Hotkey/Gamepad die abgebrochene Einrichtung erneut
    // anbieten (wie der Schalter im Reiter). Im Spiel bleibt es still - ein Dialog wuerde es verdecken.
    // "Spiel" = erkannte Spielsitzung (Bibliothek, eigener oder Fremdstart) ODER eine Vollbild-Anwendung
    // laut Windows (QUNS_BUSY / exklusives D3D-Vollbild / Praesentationsmodus) - so zaehlen auch Spiele
    // ausserhalb der Bibliothek. Vor der Einstellungs-Sperre ermittelt (istSpielAktiv nimmt g_launchMx).
    bool imSpiel = istSpielAktiv();
    if (!imSpiel) {
        QUERY_USER_NOTIFICATION_STATE quns = (QUERY_USER_NOTIFICATION_STATE)0;
        if (SUCCEEDED(SHQueryUserNotificationState(&quns)))
            imSpiel = quns == QUNS_BUSY || quns == QUNS_RUNNING_D3D_FULL_SCREEN || quns == QUNS_PRESENTATION_MODE;
    }
    std::lock_guard<std::recursive_mutex> srmw(g_settingsRmwMx);   // Lesen-Aendern-Schreiben serialisieren
    json s = loadSettings(); bool newOn = !jv(s, "osdEnabled", false); s["osdEnabled"] = newOn;
    if (newOn && !imSpiel && jv(s, "osdSetupDeclined", false)) { s["osdSetupDeclined"] = false; bcLogStream("osd-setup: per Hotkey eingeschaltet, kein Spiel - Einrichtung wird erneut angeboten"); }
    writeFile(settingsPath(), s.dump(2));
    sendToUi("osd-config", nullptr);   // UI-Checkbox darf sofort nachziehen (liest Settings neu)
    syncOsdVisibility();
}
// Poll-Hotkey-Liste aus den Settings bauen (1:1 aus main.js rebuildHotkeys). Wird
// von registerHotkeys aufgerufen (Start + nach jeder Hotkey-Aenderung).
static void rebuildKbHotkeys() {
    json s = loadSettings();
    std::vector<KbHotkey> list;
    auto add = [&](const std::string& accel, std::function<void()> action) {
        if (accel.empty()) return;
        UINT mods = 0, vk = 0;
        if (!parseAccelerator(accel, mods, vk)) return;
        list.push_back({ vk, (mods & MOD_ALT) != 0, (mods & MOD_CONTROL) != 0, (mods & MOD_SHIFT) != 0, action, false });
    };
    // Aktionen POSTEN nur an den UI-Thread (der Poll laeuft im eigenen Thread) - die eigentliche
    // (teure) Arbeit passiert dann in WndProc/WM_HOTKEY_CMD auf dem UI-Thread. Fuer den Stream-Hotkey
    // wird das Vordergrundfenster JETZT (zum Druckzeitpunkt) gelesen und mitgegeben.
    add(jv(s, "toggleHotkey", "Alt+L"), []() { PostMessageW(g_hwnd, WM_HOTKEY_CMD, HKC_MAIN, 0); });
    add(jv(s, "osdHotkey", "Alt+O"), []() { PostMessageW(g_hwnd, WM_HOTKEY_CMD, HKC_OSD, 0); });
    add(jv(s, "osdEditHotkey", "Alt+Shift+O"), []() { PostMessageW(g_hwnd, WM_HOTKEY_CMD, HKC_OSDEDIT, 0); });
    add(jv(s, "osdAbHotkey", "Alt+B"), []() { PostMessageW(g_hwnd, WM_HOTKEY_CMD, HKC_AB, 0); });
    add(jv(s, "streamHotkey", ""), []() { PostMessageW(g_hwnd, WM_HOTKEY_CMD, HKC_STREAM, (LPARAM)GetForegroundWindow()); });
    add(jv(s, "streamMicHotkey", ""), []() { PostMessageW(g_hwnd, WM_HOTKEY_CMD, HKC_MIC, 0); });   // Mikrofon stumm/offen
    add(jv(s, "analyzeHotkey", "Alt+A"), []() { PostMessageW(g_hwnd, WM_HOTKEY_CMD, HKC_ANALYZE, 0); });   // Ruckler-Messung an/aus
    add(jv(s, "osdProfHotkey", "Alt+P"), []() { PostMessageW(g_hwnd, WM_HOTKEY_CMD, HKC_PROF, 0); });       // naechstes PlainOSD-Profil
    std::lock_guard<std::mutex> lk(g_kbMx);
    {   // Das Analyse-OSD nennt genau den Hotkey, der wirklich registriert ist (Pruefbericht M14)
        std::string acc = jv(s, "analyzeHotkey", "Alt+A");
        UINT m = 0, v = 0;
        g_anHotkeyTxt = (!acc.empty() && parseAccelerator(acc, m, v)) ? acc : std::string();
    }
    g_kbHotkeys = std::move(list);
}
// Stream-Hotkey-Rumpf (laeuft auf dem UI-Thread via WM_HOTKEY_CMD; fg = Vordergrundfenster zum
// Druckzeitpunkt). Das gerade gespielte SPIEL wird die Stream-Quelle (1:1 Electron-Verhalten).
static void doStreamHotkey(HWND fg) {
    if (!fg || fg == g_hwnd || fg == g_osdHwnd) fg = g_prevGameHwnd;
    fadenStart([fg]() {
        bool wasActive = bcActive();
        if (!wasActive && obsQuelle(loadSettings())) {   // gestartet wird in OBS; die Quelle hier nicht still auf das Spiel umstellen
            hinweis(HW_WARNUNG, L"Quelle ist OBS", L"Source is OBS", L"In OBS auf „Stream starten“ klicken", L"Click “Start Streaming” in OBS"); return;
        }
        if (wasActive) { bcSetCopyPending(""); stopBroadcast(); }
        else {
            if (fg && IsWindow(fg)) {
                settingsAendern([&](json& s2) { s2["streamSource"] = "window:" + std::to_string((long long)(intptr_t)fg); });   // ohne g_bcMx
                sendToUi("stream-source-changed", json::object());   // UI zieht die Quellen-Anzeige nach
            }
            bcSetCopyPending("hotkey"); startBroadcast();   // Link nach Router-Phase in die Zwischenablage + Tray-Balloon (Nutzer ist im Spiel)
        }
        sendToUi("stream-toggle-sound", { {"on", !wasActive} });   // akustische Rueckmeldung - man sieht die UI nicht
    }).detach();
}

// --- Auto-Update, zwei Kanaele ---
// 1) KOMPONENTEN (update_components.h): einzelne Dateien per Manifest, atomar
//    (Stage -> SHA-256 + Signatur-Verify -> Swap mit Rollback). Das ersetzt die
//    alte Regel "niemals Datei-Update" ([[file-updater-bug]], Fleet-Desaster der
//    Electron-Zeit): deren Fehlerbild - halb getauschte Bestaende - ist durch das
//    Alles-oder-nichts-Design konstruktiv ausgeschlossen.
// 2) VOLLER INSTALLER (Fallback + grosse Sprnge): JSON-Feed {version,url,notes},
//    Download + /S-Start des Installers. Bleibt fuer Faelle, die Komponenten nicht
//    abdecken (neue Installer-Logik, Migrationsschritte).
// Setting updateChannel: "auto" (Standard: Komponenten + Installer-Fallback),
// "installer" (nur voller Installer), "store"/"off" (kein Selbst-Update, fuer
// eine MS-Store-Distribution - dort aktualisiert der Store).
static const char* UPDATE_FEED_DEFAULT = "https://k-toolz.de/updates/native-update.json";
static std::atomic<bool> g_updBusy{ false };
static std::string g_updUrl, g_updFile;
static int cmpVer(const std::string& a, const std::string& b) {
    int x[3] = { 0,0,0 }, y[3] = { 0,0,0 };
    sscanf_s(a.c_str(), "%d.%d.%d", &x[0], &x[1], &x[2]); sscanf_s(b.c_str(), "%d.%d.%d", &y[0], &y[1], &y[2]);
    for (int i = 0; i < 3; ++i) if (x[i] != y[i]) return x[i] < y[i] ? -1 : 1;
    return 0;
}
// Effektiver Versionsstand = max(EXE-Version, per Komponenten-Update erreichte Version).
// Ohne das wuerde nach einem Komponenten-Update (laufende Exe meldet noch die alte
// Dateiversion) faelschlich zusaetzlich der volle Installer angeboten.
static std::string effectiveVersion() {
    std::string v = shellVersion();
    std::string cv = jv(loadSettings(), "componentsVersion", "");
    return (!cv.empty() && cmpVer(v, cv) < 0) ? cv : v;
}
static void checkForUpdates(bool manual) {
    fadenStart([manual]() {
        std::string feed = jv(loadSettings(), "updateFeed", std::string(UPDATE_FEED_DEFAULT));
        luart::HttpResp r = luart::httpGet(feed);
        if (r.status != 200) { if (manual) sendToUi("update-error", { {"message", zs("Update-Server nicht erreichbar", "Update server not reachable")} }); return; }
        json j = json::parse(r.body, nullptr, false);
        std::string ver = j.is_object() ? jv(j, "version", "") : "";
        if (ver.empty()) { if (manual) sendToUi("update-none", nullptr); return; }
        if (cmpVer(effectiveVersion(), ver) < 0) {
            g_updUrl = jv(j, "url", "");
            json payload = { {"version", ver}, {"notes", jv(j, "notes", "")}, {"notesEn", jv(j, "notesEn", "")} };
            sendToUi("update-available", payload);
            bool hidden = g_hwnd && (!IsWindowVisible(g_hwnd) || IsIconic(g_hwnd));
            bcLogStream("update: " + ver + " verfuegbar (installiert " + effectiveVersion() + "), Fenster " + (hidden ? "versteckt -> Tray-Balloon" : "sichtbar -> Dialog direkt"));
            // Fenster versteckt (Autostart-minimiert)? -> der Dialog ist unsichtbar. Update merken +
            // Tray-Balloon anstossen; der Klick liefert die Meldung frisch aus (WebView dann sicher bereit).
            if (hidden) { g_pendingUpdate = payload; g_pendingUpdateChannel = "update-available"; g_updBalloonVer = widen(ver); g_updBalloonRestart = false; PostMessageW(g_hwnd, WM_SHELL_UPDATEBALLOON, 0, 0); }
        } else if (manual) sendToUi("update-none", nullptr);
    }).detach();
}
// Installationsverzeichnis fuer den Updater: IMMER das Exe-Verzeichnis.
// NICHT g_appDir - das ist das Startzeit-CWD (bei lumora://-Protokollstart z.B.
// system32, im Dev-Betrieb der Projektroot) und hat den Updater im Test prompt
// ins Repo schreiben lassen.
static std::wstring exeDir() {
    wchar_t p[MAX_PATH] = {}; GetModuleFileNameW(nullptr, p, MAX_PATH);
    std::wstring s = p; size_t sl = s.find_last_of(L'\\');
    return sl == std::wstring::npos ? s : s.substr(0, sl);
}
// ---- Angekommene Updates zaehlen ---------------------------------------------------
// Der erste Start nach einem Update haengt an die ohnehin faellige Update-Abfrage: neue Version, eingeschaltete Werkzeuge,
// vorherige Version, Oberflaechensprache, Windows 10/11 und ob es ueber den Installer kam. Keine Kennung, genau einmal.
// Merker in app-settings.json: updateCountPending = "<version>@<kennzeichen>|<zusatz>", updateCounted = "<version>@<kennzeichen>".
static std::string g_updOffen;   // wie updateCountPending; gilt auch, wenn das Speichern scheiterte. Nur Update-Thread
// Speichern mit Nachpruefung: ist die Datei beim Start kurz gesperrt (beobachtet: Fehler 32), waere der Merker sonst weg.
template<class F, class P> static bool settingsSicher(F&& aendern, P&& steht) {
    for (int i = 0; i < 20; ++i) { if (i) Sleep(250); settingsAendern(aendern); if (steht(loadSettings())) return true; }
    return false;
}
static int windowsGeneration() {   // 10 oder 11, 0 = unbekannt
    RTL_OSVERSIONINFOW vi{ sizeof(vi) };
    auto f = (LONG(WINAPI*)(RTL_OSVERSIONINFOW*))GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlGetVersion");
    return f && f(&vi) == 0 && vi.dwMajorVersion == 10 ? (vi.dwBuildNumber >= 22000 ? 11 : 10) : 0;
}
static std::string updateAbfrage(const json& s, const std::string& offen) {
    const size_t p = offen.find('|');
    if (p == std::string::npos || offen.compare(0, shellVersion().size() + 1, shellVersion() + "@") != 0) return "";
    const int win = windowsGeneration();
    return "m=1&v=" + shellVersion() + "&t=" + updateTools(s) + offen.substr(p + 1) + "&l=" + narrow(uiLang()) + (win ? "&w=" + std::to_string(win) : "");
}
static void updateGezaehlt() {
    const std::string k = g_updOffen.substr(0, g_updOffen.find('|')); g_updOffen.clear();
    settingsSicher([&](json& x) { x["updateCounted"] = k; x.erase("updateCountPending"); },
                   [&](const json& x) { return jv(x, "updateCounted", "") == k && !x.contains("updateCountPending"); });
}
// Beim Start, VOR cleanupOldFiles: kam diese Version gerade durch ein Update? Zwei Belege: der Installer hinterlegt beim
// Update aus der App die vorherige Version (HKCU\Software\K-Toolz\UpdateVon), der Komponenten-Tausch die Datei k-toolz.exe.old.
static void updateErkennen(const std::wstring& dir) {
    json s = loadSettings();
    g_updOffen = jv(s, "updateCountPending", "");
    wchar_t von[64] = {}; DWORD cb = sizeof(von); std::string neu;
    const bool inst = RegGetValueW(HKEY_CURRENT_USER, L"Software\\K-Toolz", L"UpdateVon", RRF_RT_REG_SZ, nullptr, von, &cb) == ERROR_SUCCESS;
    if (inst) neu = shellVersion() + "@i" + std::to_string(GetTickCount64()) + "-" + std::to_string(time(nullptr)) + "|&i=1&a=" + narrow(von);
    else {
        const std::string k = luupd::freshSwap(dir, shellVersion(), jv(s, "componentsVersion", ""));
        if (!k.empty() && jv(s, "updateCounted", "") != k) neu = k + "|&a=" + luupd::fileVersion3(dir + L"\\k-toolz.exe.old");
    }
    if (neu.empty()) return;
    g_updOffen = neu;
    settingsSicher([&](json& x) { x["updateCountPending"] = neu; }, [&](const json& x) { return jv(x, "updateCountPending", "") == neu; });
    if (inst) RegDeleteKeyValueW(HKEY_CURRENT_USER, L"Software\\K-Toolz", L"UpdateVon");
}
// Ein Komponenten-Durchlauf (blockierend, im Update-Thread aufrufen)
static void componentUpdateOnce() {
    luupd::Deps d;
    d.loadSettings = []() { return loadSettings(); };
    d.httpGetBody = [](const std::string& url) {
        luart::HttpResp r = luart::httpGet(url, L"", 120000);
        return r.status == 200 ? r.body : std::string();
    };
    d.log = [](const std::string& m) { lulaunch::playLog(dataDir(), m); };
    d.notify = [](const std::string& ch, const json& v) { sendToUi(ch, v); };
    d.firstQuery = updateAbfrage(loadSettings(), g_updOffen);   // leer, wenn nichts zu zaehlen ist
    d.counted = []() { updateGezaehlt(); };
    bool restartRequired = false;
    std::string applied = luupd::runOnce(d, exeDir(), effectiveVersion(), &restartRequired);
    if (!applied.empty()) {
        std::lock_guard<std::recursive_mutex> srmw(g_settingsRmwMx);   // Lesen-Aendern-Schreiben serialisieren
        json s = loadSettings(); s["componentsVersion"] = applied;
        writeFile(settingsPath(), s.dump(2));
        // Wurde die Shell selbst getauscht, laeuft dieser Prozess noch die alte Version.
        // Meldung an die UI: Neustart anbieten (Zustimmung -> restart-app). Helfer/UI-Updates
        // wirken ohne Neustart und loesen die Meldung NICHT aus.
        if (restartRequired) {
            g_pendingRestart = true; lulaunch::playLog(dataDir(), "comp-update: Shell getauscht -> Neustart angeboten");
            json payload = { {"version", applied} };
            sendToUi("update-restart", payload);
            // Fenster versteckt (Autostart-minimiert)? Dann verpufft der Neustart-Toast in der
            // unsichtbaren UI (real passiert: 3.0.2 minimiert -> "kein Update angeboten"). Meldung
            // MERKEN + Tray-Balloon: Klick ODER das naechste Fenster-Oeffnen stellt sie sichtbar zu.
            bool hidden = g_hwnd && (!IsWindowVisible(g_hwnd) || IsIconic(g_hwnd));
            if (hidden) {
                g_pendingUpdate = payload; g_pendingUpdateChannel = "update-restart";
                g_updBalloonVer = widen(applied); g_updBalloonRestart = true;
                PostMessageW(g_hwnd, WM_SHELL_UPDATEBALLOON, 0, 0);
            }
        }
    }
}
static void setupAutoUpdate() {
    fadenStart([]() {
        updateErkennen(exeDir());
        luupd::cleanupOldFiles(exeDir());   // .old-Reste des letzten Swaps (jetzt entsperrbar)
        if (luupd::syncUninstallVersion(exeDir(), widen(shellVersion())))
            lulaunch::playLog(dataDir(), "comp-update: Version in Windows auf " + shellVersion() + " gesetzt");
        // Reinstallations-/Downgrade-Erkennung: componentsVersion behauptet einen Stand, den die
        // EXE auf der Platte nicht traegt (z.B. aeltere Version zum Testen DRUEBER installiert).
        // Dann zaehlt die Platte - sonst ist der Updater blind (effectiveVersion zu hoch; real
        // passiert: 3.0.2 ueber 3.0.3 installiert -> "kein Update angeboten"). Nach jedem echten
        // Komponenten-Update stimmen EXE-Version und componentsVersion ueberein (die Shell wird
        // bei jedem Release mit neuer Versionsressource gebaut) - Ungleichheit = veralteter Rest.
        {
            std::lock_guard<std::recursive_mutex> srmw(g_settingsRmwMx);   // Lesen-Aendern-Schreiben serialisieren
            json s = loadSettings();
            std::string cv = jv(s, "componentsVersion", "");
            if (!cv.empty() && cmpVer(shellVersion(), cv) != 0) {
                lulaunch::playLog(dataDir(), "comp-update: componentsVersion " + cv + " passt nicht zur exe " + shellVersion() + " (Neuinstallation?) -> zurueckgesetzt");
                s["componentsVersion"] = shellVersion(); writeFile(settingsPath(), s.dump(2));
            }
        }
        Sleep(4000);
        for (;;) {
            std::string ch = jv(loadSettings(), "updateChannel", "auto");
            if (ch == "store" || ch == "off") return;         // Store/abgeschaltet: kein Selbst-Update
            if (ch != "installer") componentUpdateOnce();      // 1) Komponenten (atomar)
            else {   // ohne Komponenten-Abfrage: ein angekommenes Update einmal eigens melden
                const std::string q = updateAbfrage(loadSettings(), g_updOffen);
                const std::string url = q.empty() ? "" : luupd::firstQueryUrl(jv(loadSettings(), "componentFeed", "https://k-toolz.de/updates/k-toolz-components.json"), q);
                if (!url.empty() && luart::httpGet(url, L"", 15000).status == 200) updateGezaehlt();
            }
            checkForUpdates(false);                            // 2) voller Installer (Fallback/Sprung)
            Sleep(6 * 3600 * 1000);                            // alle 6h erneut (nicht nur beim Start)
        }
    }).detach();
}

// ---- "Was ist neu" nach einem Update ---------------------------------------------
// Einmalige Uebersicht beim ersten Start einer neuen Version: Niemand soll eine neue Version
// "untergejubelt" bekommen, ohne zu sehen, was sich geaendert hat - egal ob ueber das
// Auto-Update, den Komponenten-Tausch oder den Installer von der Webseite.
// Quelle: whatsnew.json im App-Ordner (vom Build aus _testlab\release-notes erzeugt), Format
//   {"versions":[{"version":"4.1.1","de":"...","en":"..."}, ...]}
// Gemerkt wird lastSeenVersion in app-settings.json. Erstinstallation -> keine Uebersicht.
// Sprung ueber mehrere Versionen -> alle Eintraege dazwischen (neueste zuerst).
namespace whatsnew {
// a > b nach Zahlenteilen ("4.1.10" > "4.1.9"); fehlende Teile = 0.
static bool neuer(const std::string& a, const std::string& b) {
    auto teile = [](const std::string& v) { std::vector<long> t; size_t i = 0;
        while (i < v.size()) { size_t j = v.find('.', i); if (j == std::string::npos) j = v.size();
            t.push_back(atol(v.substr(i, j - i).c_str())); i = j + 1; } return t; };
    auto x = teile(a), y = teile(b); size_t n = (std::max)(x.size(), y.size());
    for (size_t i = 0; i < n; ++i) { long p = i < x.size() ? x[i] : 0, q = i < y.size() ? y[i] : 0; if (p != q) return p > q; }
    return false;
}
// Eintraege, die zu zeigen sind: Version > letzte gesehene und <= aktuelle. Ohne gemerkte
// Version (Update von einem Stand VOR dieser Funktion) nur die aktuelle Version.
static json auswahl(const json& doc, const std::string& zuletzt, const std::string& aktuell) {
    json out = json::array();
    if (!doc.is_object() || !doc.contains("versions") || !doc["versions"].is_array()) return out;
    for (auto& e : doc["versions"]) {
        if (!e.is_object() || !e.contains("version") || !e["version"].is_string()) continue;
        std::string v = e["version"].get<std::string>();
        bool passt = zuletzt.empty() ? !neuer(v, aktuell) && !neuer(aktuell, v)
                                     : neuer(v, zuletzt) && !neuer(v, aktuell);
        if (!passt) continue;
        out.push_back({ {"version", v}, {"de", jv(e, "de", "")}, {"en", jv(e, "en", "")} });
    }
    std::sort(out.begin(), out.end(), [](const json& a, const json& b) { return neuer(a["version"].get<std::string>(), b["version"].get<std::string>()); });
    return out;
}
}
// Zustand fuer die UI: {show, version, entries}. Gibt es nichts zu zeigen, wird die aktuelle
// Version sofort als gesehen gemerkt (sonst kaeme die Frage bei jedem Start erneut).
static json whatsNewState() {
    std::string aktuell = shellVersion();
    json s = loadSettings();
    std::string zuletzt = (s.contains("lastSeenVersion") && s["lastSeenVersion"].is_string()) ? s["lastSeenVersion"].get<std::string>() : "";
    if (zuletzt == aktuell) return { {"show", false} };
    json entries = json::array();
    if (!g_ohneEinstellungenGestartet) {
        json doc = json::parse(readFile(g_appDir + L"\\whatsnew.json"), nullptr, false);
        entries = whatsnew::auswahl(doc, zuletzt, aktuell);
    }
    if (entries.empty()) {   // Erstinstallation, Rueckstufung oder keine Notizen: still merken
        settingsAendern([&](json& x) { x["lastSeenVersion"] = aktuell; });
        return { {"show", false} };
    }
    return { {"show", true}, {"version", aktuell}, {"entries", entries} };
}

// Zentraler Kanal-Dispatcher (Phase-2-Checkliste: capture-cpp/lumora-shell/IPC-INVENTAR.md).
// Unbekannte Kanaele -> null (Promise loest auf, UI haengt nicht).
static json handleChannel(const std::string& channel, const json& args) {
    if (channel == "whats-new") return whatsNewState();
    if (channel == "whats-new-seen") { std::string v = shellVersion(); settingsAendern([&](json& x) { x["lastSeenVersion"] = v; }); return true; }
    if (channel == "check-for-updates") { checkForUpdates(true); return true; }
    if (channel == "download-update") {
        if (g_updBusy.load() || g_updUrl.empty()) return false;
        g_updBusy = true;
        fadenStart([]() {
            luart::HttpResp r = luart::httpGet(g_updUrl, L"", 180000);   // Installer ist klein (~13 MB)
            if (r.status != 200 || r.body.empty()) { sendToUi("update-error", { {"message", zs("Download fehlgeschlagen", "Download failed")} }); g_updBusy = false; return; }
            wchar_t tmp[MAX_PATH] = {}; GetTempPathW(MAX_PATH, tmp);
            const std::wstring ziel = std::wstring(tmp) + L"K-Toolz-Update.exe";
            HANDLE f = CreateFileW(ziel.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
            bool ok = false;
            if (f != INVALID_HANDLE_VALUE) { DWORD w = 0; ok = WriteFile(f, r.body.data(), (DWORD)r.body.size(), &w, nullptr) && w == r.body.size(); CloseHandle(f); }
            // Abgebrochener Download oder gesperrte Datei: die Signatur passt dann nicht -> nicht anbieten
            if (!ok || !luupd::verifySignature(ziel)) {
                bcLogStream("update: Installer unvollstaendig oder Signatur ungueltig - nicht angeboten");
                sendToUi("update-error", { {"message", zs("Download fehlgeschlagen", "Download failed")} }); g_updBusy = false; return;
            }
            g_updFile = narrow(ziel);
            sendToUi("update-progress", { {"percent", 100} });
            sendToUi("update-ready", { {"version", ""} });
            g_updBusy = false;
        }).detach();
        return true;
    }
    if (channel == "install-update") {
        if (g_updFile.empty()) return false;
        // /S = Silent-Update: Installer erkennt die Installation selbst (.onInit-UPDATE-Pfad),
        // installiert ohne Fragen drueber und startet die App danach wieder (installer.nsi).
        if ((INT_PTR)ShellExecuteW(nullptr, L"open", widen(g_updFile).c_str(), L"/S", nullptr, SW_SHOWNORMAL) <= 32) {
            sendToUi("update-error", { {"message", zs("Installer konnte nicht gestartet werden", "The installer could not be started")} }); return false;   // App laeuft weiter
        }
        g_quitting = true; PostMessageW(g_hwnd, WM_CLOSE, 0, 0);   // App beenden, Installer laeuft
        return true;
    }
    // Neustart in die per Komponenten-Update getauschte Shell (Nutzer hat zugestimmt).
    // Der laufende Prozess ist noch die alte Version (aus der .old-Abbildung); die neue
    // liegt bereits am normalen Pfad. -> neue Exe starten, dann selbst beenden.
    // Waehrend eines laufenden Streams NICHT neu starten (Zuschauer wuerden abbrechen).
    if (channel == "restart-app") {
        if (bcActive()) return json{ {"ok", false}, {"streaming", true} };
        std::wstring exe = exeDir() + L"\\k-toolz.exe";
        // Der Nachfolger MUSS auf unser Prozessende warten: sonst laeuft er in die
        // Einzelinstanz-Sperre (CreateMutexW unten in wWinMain), findet uns noch am Leben,
        // reicht brav seine Kommandozeile durch und beendet sich SOFORT wieder - waehrend
        // wir selbst gerade herunterfahren. Ergebnis: gar nichts laeuft mehr (User-Befund
        // "hat sich beendet, aber nicht neu gestartet"). Unser Herunterfahren dauert
        // spuerbar (Fensterzustand, Tray, Broker, WebView2-Abbau), das Rennen verlieren
        // wir also zuverlaessig.
        std::wstring args = L"--restart-wait " + std::to_wstring(GetCurrentProcessId());
        HINSTANCE rc = ShellExecuteW(nullptr, L"open", exe.c_str(), args.c_str(), exeDir().c_str(), SW_SHOWNORMAL);
        // Nur beenden, wenn der Start wirklich angestossen wurde - sonst stuende der Nutzer
        // ohne laufende App da (>32 = Erfolg, ShellExecute-Konvention).
        if ((INT_PTR)rc <= 32) {
            bcLogStream("restart-app: Start der neuen Instanz fehlgeschlagen, rc=" + std::to_string((INT_PTR)rc) + " - App bleibt offen");
            return json{ {"ok", false}, {"spawnFailed", true} };
        }
        g_quitting = true; PostMessageW(g_hwnd, WM_CLOSE, 0, 0);
        return json{ {"ok", true} };
    }
    // HDR-Anzeige in der Titelleiste ist zugleich Schalter. Bewusst OHNE g_hdrByLauncher
    // anzufassen: dieses Flag bedeutet "der Launcher hat HDR fuer ein Spiel eingeschaltet
    // und muss es am Spielende zuruecknehmen". Eine Handschaltung des Nutzers darf diese
    // Buchhaltung nicht verfaelschen - sonst bliebe HDR nach dem Spiel faelschlich an
    // (oder wuerde ungefragt ausgeschaltet).
    if (channel == "hdr-state") {
        auto st = lulaunch::hdrState();
        return json{ {"capable", st.capable}, {"enabled", st.enabled} };
    }
    if (channel == "hdr-toggle") {
        auto st = lulaunch::hdrState();
        if (!st.capable) return json{ {"capable", false}, {"enabled", false} };
        lulaunch::setHDR(!st.enabled);
        auto now = lulaunch::hdrState();   // Ist-Zustand zurueckmelden, nicht den erhofften
        sendToUi("hdr-status", now.enabled);
        return json{ {"capable", now.capable}, {"enabled", now.enabled} };
    }
    if (channel == "get-app-identity") return appIdentityJson();   // Anzeigename-Regel fuer Titelleiste/Ueber-Dialog
    if (channel == "get-app-settings") return loadSettings();
    if (channel == "set-app-settings") {                      // Merge wie Object.assign in main.js
        if (args.size() >= 1 && args[0].is_object()) {
            json upd = args[0];   // veraenderbare Kopie (osdProfilBasis wird entfernt, ggf. veraltete Profilschluessel)
            // Profil-Basis: Der PlainOSD-Reiter schickt mit, fuer welches Profil seine osd*-Werte gelten.
            // Hat die Automatik inzwischen ein anderes Profil aktiviert, sind diese Werte veraltet - sie
            // wuerden sonst ueber opSync ins NEUE Profil gespiegelt. Dann nur die Profilschluessel verwerfen.
            if (upd.contains("osdProfilBasis")) {
                json basis = upd["osdProfilBasis"]; upd.erase("osdProfilBasis");
                std::string aktiv = osdprof::str(opLaden(), "aktiv");
                if (basis.is_string() && !aktiv.empty() && basis.get<std::string>() != aktiv) {
                    std::vector<std::string> weg;
                    for (auto& [k, v] : upd.items()) if (osdprof::istProfilSchluessel(k)) weg.push_back(k);
                    for (auto& k : weg) upd.erase(k);
                    if (!weg.empty()) bcLogStream("osdprof: " + std::to_string(weg.size()) + " veraltete Reiter-Werte (Profil " + basis.get<std::string>() + ", aktiv " + aktiv + ") verworfen");
                }
            }
            // Schalter "Overlay anzeigen" im Reiter eingeschaltet (osdEnabled kommt nur bei echter Bedienung
            // mit): eine fruehere Ablehnung der Einrichtung gilt dann nicht mehr - showOsd() bietet sie erneut
            // an. Hotkey/Gamepad (toggleOsdSetting) fragen nur, wenn kein Spiel laeuft.
            if (jv(upd, "osdEnabled", false) == true) upd["osdSetupDeclined"] = false;
            std::lock_guard<std::recursive_mutex> srmw(g_settingsRmwMx);   // Lesen-Aendern-Schreiben serialisieren
            json s = loadSettings(); s.update(upd);
            writeFile(settingsPath(), s.dump(2));
            // Stream-Einstellung geaendert, waehrend gestreamt wird: Encoder-Parameter live
            // nachziehen (bcApplyCfg = nahtlose Bitrate/Quelle; Vollneustart nur fps/scaleH).
            // AUSGENOMMEN die Nicht-Encoder-Keys (Audit-Lehre: TURN/IPv6 rissen den Stream grundlos ab).
            static const std::set<std::string> noRestart = { "streamBufferMs", "streamAdaptive", "streamTurnEnabled",
                "streamTurnUrl", "streamTurnUser", "streamTurnPass", "streamTurnForce", "streamForceIPv6",
                "streamLastHosts", "streamHotkey", "streamFastRestart", "streamDoorman", "streamHttps", "streamLeFail", "streamObsToken" };
            bool touch = false;
            for (auto& [k, v] : upd.items()) if (k.rfind("stream", 0) == 0 && k.rfind("streamMic", 0) != 0 && !noRestart.count(k)) touch = true;
            // Mikrofon: wirkt ueber die eigene Steuerdatei sofort, nie mit Neustart der Aufnahme
            for (auto& [k, v] : upd.items()) if (k.rfind("streamMic", 0) == 0) {
                if (upd.contains("streamMic")) g_micStumm = false;
                if (!micSchreibe()) bcLogStream("mic: Steuerdatei nicht schreibbar");
                micMelden(); break;
            }
            if (jv(upd, "streamAdaptive", true) == false && g_adaptLevel > 0 && bcActive()) {
                g_adaptLevel = 0; g_adaptUpAt = 0; g_adaptUpHold = 0; touch = true;   // zurueck zur vollen Bitrate
                if (g_bcObs) { obsBasisFrei(); obsBitrate(0); bcSet("adaptKbit", 0); bcPushState(); }
            }
            if (touch && bcActive()) SetTimer(g_hwnd, TIMER_BCAPPLY, 500, nullptr);   // debounced
            if (upd.contains("streamSource") || upd.contains("activeModules") || upd.contains("useLegacyRelay")) fadenStart([]() { obsEingangAbgleich(); }).detach();
            // Verschluesselung waehrend eines laufenden Streams umgeschaltet: sofort anwenden (Hintergrund)
            if (upd.contains("streamHttps") && bcActive()) {
                const unsigned gen = g_bcGen.load();
                fadenStart([gen]() {
                    json st = bcSnapshot(); std::string ip4, ip6;
                    { BC_LOCK; ip4 = g_bcLastRawV4; ip6 = g_bcLastRawV6; }
                    if (jv(loadSettings(), "streamForceIPv6", false)) ip4.clear();
                    bcTlsAnwenden(gen, ip4, jv(st, "reachV4", false), ip6, jv(st, "reachV6", false));
                }).detach();
            }
            // Systemseitige Einstellungen sofort anwenden (wie der Electron-Handler)
            if (upd.contains("autostart") || upd.contains("startMinimized")) applyAutostart();
            if (upd.contains("minimizeToTray")) { if (jv(upd, "minimizeToTray", false)) createTray(); else destroyTray(); }
            if (upd.contains("activeModules")) {   // Name/Icon folgen der Modulwahl; abgeschaltete Module sofort stilllegen
                applyIdentity(); syncOsdVisibility();
                if (!moduleActive(s, "stutter")) analyzeStop();
                if (!moduleActive(s, "wheel")) { bridgeAutoSet(""); lubridge::stop("modul-aus"); }
                sendToUi("app-identity", appIdentityJson());
            }
            // OSD-Einstellung dabei? Overlay-Sichtbarkeit + Konfiguration live nachziehen (wie Electron)
            for (auto& [k, v] : upd.items()) if (k.rfind("osd", 0) == 0) { syncOsdVisibility(); applyOsdConfig(); break; }
            // Darstellung geaendert -> ins aktive PlainOSD-Profil zurueckspiegeln
            for (auto& [k, v] : upd.items()) if (osdprof::istProfilSchluessel(k)) { opSync(); break; }
            // Netzwerk-Statistik frisch eingeschaltet: Messdienst ggf. einmalig einrichten
            if (jv(upd, "netStats", false)) netEnsureTask();
            // Analyse-Einstellungen live nachziehen: Regler wirken sofort (auch in der Vorschau)
            for (auto& [k, v] : upd.items()) if (k.rfind("analyze", 0) == 0) {
                g_anSense = jv(loadSettings(), "analyzeSense", 1);
                applyAnalyzeOsdConfig();
                break;
            }
        }
        return true;
    }
    // --- PlainOSD-Profile --------------------------------------------------------------
    if (channel == "osd-profiles-get") return opFuerUi(opLaden());
    if (channel == "osd-profile-activate" && args.size() >= 1 && args[0].is_string()) { opWechsel(args[0].get<std::string>(), true, true, false); return true; }
    if (channel == "osd-edit-profile" && args.size() >= 1 && args[0].is_number()) { opNaechstes(args[0].get<double>() < 0 ? -1 : 1, false); return true; }   // Live-Editor
    if (channel == "osd-profile-create" && args.size() >= 1 && args[0].is_object()) {
        // {name, werte?}: ohne werte = Kopie des aktuellen Stands (Duplizieren), mit werte = Vorlage
        json p = opLaden(); json st = loadSettings();
        std::string alt = osdprof::str(p, "aktiv");
        p["profile"][alt]["werte"] = osdprof::werteAus(st);
        std::string id = osdprof::neueId(p, GetTickCount64());
        json w = args[0].contains("werte") && args[0]["werte"].is_object() ? osdprof::werteAus(args[0]["werte"]) : osdprof::werteAus(st);
        std::string name = args[0].contains("name") && args[0]["name"].is_string() ? args[0]["name"].get<std::string>() : std::string();
        if (name.empty()) name = "Profil";
        p["profile"][id] = { {"name", name}, {"werte", w} };
        json r = json::array(); for (auto& x : p["reihe"]) { r.push_back(x); if (x == alt) r.push_back(id); }   // direkt hinter dem aktiven
        p["reihe"] = r;
        opSpeichern(p);
        opWechsel(id, true, false, false);
        return id;
    }
    if (channel == "osd-profile-rename" && args.size() >= 2 && args[0].is_string() && args[1].is_string()) {
        json p = opLaden(); std::string id = args[0].get<std::string>(), n = args[1].get<std::string>();
        if (!osdprof::hat(p, id) || n.empty()) return false;
        p["profile"][id]["name"] = n; opSpeichern(p); opMelden(p); applyOsdConfig();
        return true;
    }
    if (channel == "osd-profile-delete" && args.size() >= 1 && args[0].is_string()) {
        json p = opLaden(); std::string vorher = osdprof::str(p, "aktiv");
        if (!osdprof::loeschen(p, args[0].get<std::string>(), loadSettings())) return false;
        opSpeichern(p);
        if (vorher == args[0].get<std::string>()) opWechsel(osdprof::str(p, "aktiv"), false, false, false);   // Arbeitskopie gehoerte dem geloeschten
        else opMelden(p);
        return true;
    }
    if (channel == "osd-profile-windows") {   // laufende Programme mit Fenster: {label, icon, exe} (Fensterliste wie die Stream-Quellen)
        json out = json::array(); std::set<std::string> gesehen;
        for (auto& q : enumSources()) {
            if (jv(q, "kind", "") != "window") continue;
            std::string v = jv(q, "value", ""); if (v.rfind("window:", 0) != 0) continue;
            DWORD pid = 0; GetWindowThreadProcessId((HWND)(intptr_t)_strtoi64(v.c_str() + 7, nullptr, 10), &pid);
            std::string exe = osdprof::exeNorm(pid ? luetw::pidExeName(pid) : ""); if (exe.empty()) continue;
            if (exe == "explorer.exe" || exe == "applicationframehost.exe" || exe == "textinputhost.exe") continue;   // Windows-Huellen, keine Programme
            out.push_back({ {"label", jv(q, "label", "")}, {"icon", jv(q, "icon", "")}, {"exe", exe} });
        }
        return out;
    }
    if (channel == "osd-profile-exe-of" && args.size() >= 1 && args[0].is_string())   // Pfad (exe/lnk) -> Programmname
        return osdprof::exeNorm(narrow(lulaunch::resolveProcessName(widen(args[0].get<std::string>()))));
    if (channel == "osd-profile-library") {   // Bibliothek: {name, exe} - nur Eintraege mit aufloesbarer exe
        json out = json::array();
        for (auto& g : readLibraryGames()) {
            std::string p = jv(g, "path", ""); std::string pl = p; for (auto& c : pl) c = (char)tolower((unsigned char)c);
            bool ok = pl.size() > 4 && (pl.rfind(".exe") == pl.size() - 4 || pl.rfind(".lnk") == pl.size() - 4);
            std::string exe = ok ? osdprof::exeNorm(narrow(lulaunch::resolveProcessName(widen(p)))) : "";
            if (!exe.empty()) out.push_back({ {"name", jv(g, "name", "")}, {"exe", exe}, {"icon", jv(g, "icon", "")} });
        }
        return out;
    }
    if (channel == "osd-profile-program" && args.size() >= 2 && args[0].is_string()) {
        // (exe, id|null): Programm mit Profil verknuepfen bzw. Verknuepfung loesen
        json p = opLaden(); std::string exe = osdprof::exeNorm(args[0].get<std::string>());
        if (exe.empty()) return false;
        const bool verknuepft = args[1].is_string() && osdprof::hat(p, args[1].get<std::string>());
        if (verknuepft) p["programme"][exe] = args[1]; else p["programme"].erase(exe);
        opSpeichern(p); opMelden(p);
        if (verknuepft) {
            // Laeuft das Programm bereits, soll sein Profil JETZT gelten ("Laufendes Programm waehlen").
            // Die Automatik wertet nur neu erschienene Programme - also als "noch nicht gesehen"
            // vormerken; der naechste Takt (max. 2 s) schaltet dann um (Pruefbericht 09.12., P2).
            std::lock_guard<std::mutex> lk(g_launchMx);
            g_opVorher.erase(exe);
            if (g_opAuto == "exe:" + exe) g_opAuto.clear();   // anderes Profil fuer den laufenden Ausloeser
        }
        return exe;
    }
    if (channel == "set-hotkey") {   // (accelerator, which) wie Electron; Rueckgabe {ok}
        std::string acc = args.size() >= 1 && args[0].is_string() ? args[0].get<std::string>() : "";
        std::string which = args.size() >= 2 && args[1].is_string() ? args[1].get<std::string>() : "";
        std::string key = which == "osd" ? "osdHotkey" : which == "osdEdit" ? "osdEditHotkey" : which == "osdAb" ? "osdAbHotkey" : which == "osdProf" ? "osdProfHotkey" : which == "stream" ? "streamHotkey" : which == "mic" ? "streamMicHotkey" : which == "analyze" ? "analyzeHotkey" : "toggleHotkey";
        settingsAendern([&](json& s) { s[key] = acc; });
        return { {"ok", registerHotkeys()} };
    }
    if (channel == "save-games" && args.size() >= 1 && args[0].is_string()) {   // UI liefert fertigen JSON-String
        // Schrumpft die Bibliothek stark (z.B. UI startete wegen eines Leseaussetzers mit
        // leerer Liste und speichert dann), vorher den alten Stand sichern - Loeschen
        // bleibt erlaubt, aber der letzte volle Stand ist wiederherstellbar.
        return saveLibraryFile(dataDir(), args[0].get<std::string>(), readLibraryGames());
    }
    if (channel == "pending-play-sessions") {   // einmalig: Spielzeit aus der letzten, nicht abgeschlossenen Sitzung
        std::lock_guard<std::mutex> lk(g_pendingCreditMx);
        json r = g_pendingCredit; g_pendingCredit = json::array(); return r;
    }
    if (channel == "save-prefs" && args.size() >= 1 && args[0].is_string()) {
        writeFile(dataDir() + L"\\prefs.json", args[0].get<std::string>()); return true;
    }
    if (channel == "launch-game" && args.size() >= 1 && args[0].is_string()) return launchGame(args);
    if (channel == "open-game-folder" && args.size() >= 1 && args[0].is_string()) {
        std::wstring p = widen(args[0].get<std::string>());
        std::wstring param = L"/select,\"" + p + L"\"";
        ShellExecuteW(nullptr, L"open", L"explorer.exe", param.c_str(), nullptr, SW_SHOWNORMAL);
        return true;
    }
    if (channel == "scan-games") return lushell::scanGames(args.size() >= 1 ? args[0] : json::array());   // Steam+Xbox+Ordner (weitere Stores folgen)
    // ---- Streaming (nativer Weg; V1 = LAN-Phase, Router-Phase folgt) ----
    if (channel == "start-broadcast") {
        // {copyLink:true} vom Start-Klick der UI: Link nach der Router-Phase automatisch in
        // die Zwischenablage (1:1 Electron-Verhalten; die UI zeigt Toast + gruenes Blinken).
        bool copy = args.size() >= 1 && args[0].is_object() && args[0].contains("copyLink") && args[0]["copyLink"] == true;
        bcSetCopyPending(copy ? "ui" : "");
        return startBroadcast();
    }
    if (channel == "stop-broadcast") { bcSetCopyPending(""); return stopBroadcast(); }
    if (channel == "queue-copy-link") {   // Kopier-Klick waehrend der Router-Phase: vormerken (s. bcMaybeCopyLink)
        if (!bcActive()) return { {"ok", false} };
        bcSetCopyPending("ui");
        if (!bcBool("opening", true)) bcMaybeCopyLink();   // Link schon final (Race mit dem Klick) -> sofort
        return { {"ok", true} };
    }
    if (channel == "broadcast-status") return bcSnapshot();
    if (channel == "list-viewers") {
        // since = erster Sichtzeitpunkt der Relay-Session (stabil, vorher bei jeder Abfrage "jetzt");
        // name dekodiert + UTF-8-sicher gekuerzt (vorher rohes %-kodiertes Query-Stueck), vid fuer die Sperre.
        json out = json::array();
        json readers = bcMtxReaders();
        std::map<std::string, long long> since; { BC_LOCK; since = g_viewerSince; }
        long long nowMs = (long long)time(nullptr) * 1000;
        for (auto& s : readers) {
            if (!s.is_object()) continue;
            auto sv = [&](const char* k) { auto it = s.find(k); return (it != s.end() && it->is_string()) ? it->get<std::string>() : std::string(); };
            std::string id = sv("id"), ip = bcExtractIp(sv("remoteCandidate")), q = sv("query");
            std::string name = utf8Kuerzen(urlDecode(queryRaw(q, "name")), 24);
            std::string vid = urlDecode(queryRaw(q, "vid")); if (!vidGueltig(vid)) vid.clear();
            auto it = since.find(id);
            long long bytes = (s.contains("bytesSent") && s["bytesSent"].is_number()) ? s["bytesSent"].get<long long>() : 0;
            out.push_back({ {"id", id}, {"ip", ip.empty() ? "(verbindet\xE2\x80\xA6)" : ip}, {"ua", bcUaShort(sv("userAgent"))},
                            {"since", it != since.end() ? it->second : nowMs}, {"bytes", bytes}, {"name", name}, {"vid", vid} });
        }
        return out;
    }
    if (channel == "kick-viewer" && args.size() >= 1 && args[0].is_string()) {
        // (id, ip, block): bei block IP UND Zuschauer-Kennung fuer diese Sitzung sperren - ueber die
        // Vermittlung kommen alle Zuschauer mit der Server-Adresse, dort greift nur die vid.
        std::string id = args[0].get<std::string>();
        bool block = args.size() >= 3 && args[2].is_boolean() && args[2].get<bool>();
        if (block) {
            std::string ip = (args.size() >= 2 && args[1].is_string()) ? args[1].get<std::string>() : "";
            std::string vid;
            for (auto& s : bcMtxReaders())
                if (s.is_object() && s.contains("id") && s["id"] == id && s.contains("query") && s["query"].is_string()) { vid = urlDecode(queryRaw(s["query"].get<std::string>(), "vid")); break; }
            BC_LOCK;
            if (!ip.empty() && ip.find("verbindet") == std::string::npos && g_blockedIps.size() < 1024) g_blockedIps.insert(ip);
            if (vidGueltig(vid) && g_blockedVids.size() < 1024) g_blockedVids.insert(vid);
            if (!ip.empty()) g_grantedIps.erase(ip);
        }
        std::string sid; for (unsigned char c : id) if (isalnum(c) || c == '-') sid.push_back((char)c);   // Pfadsegment: nur UUID-Zeichen
        if (sid.empty()) return { {"ok", false} };
        auto r = lusrv::proxyLocal(MTX_API_PORT, "POST", "/v3/webrtcsessions/kick/" + sid, "application/json", "", "{}");
        return { {"ok", r.status >= 200 && r.status < 300} };
    }
    // ---- Tuersteher-Verwaltung (1:1) ----
    if (channel == "doorman-decide" && args.size() >= 2 && args[0].is_string() && args[1].is_string()) {
        std::string vid = args[0].get<std::string>(), mode = args[1].get<std::string>();
        if (!vidGueltig(vid)) return false;
        std::string nm = "Gast";
        long long gewartet = -1;   // ms von der ersten Anfrage bis zu dieser Entscheidung (-1 = keine offene Anfrage)
        // Sperrreihenfolge: g_doorMx nur fuer den Klopf-Eintrag, die Einstellungen danach OHNE g_doorMx
        // (vorher Einstellungs-Sperre unter g_doorMx genommen).
        { std::lock_guard<std::mutex> lk(g_doorMx);
          auto it = g_knocks.find(vid);
          if (it != g_knocks.end() && !it->second.name.empty()) nm = it->second.name;
          if (it != g_knocks.end()) {
              if (it->second.status == "pending") gewartet = (long long)(GetTickCount64() - it->second.at);
              if (mode == "allow" || mode == "always") { it->second.status = "granted"; it->second.klickAt = GetTickCount64(); }
              else if (mode == "deny" || mode == "ban") { it->second.status = "denied"; it->second.deniedAt = GetTickCount64(); }
          }
        }
        bcLogStream(std::string("tuer: Entscheidung \"") + (mode == "allow" ? "Zulassen" : mode == "always" ? "Immer zulassen" : mode == "deny" ? "Ablehnen" : mode == "ban" ? "Sperren" : "unbekannt")
            + "\" (" + bcVidKurz(vid) + (gewartet >= 0 ? ", " + std::to_string(gewartet) + " ms nach der Anfrage" : ", ohne offene Anfrage") + ")");
        nm = utf8Kuerzen(nm, 24);
        if (mode == "always" || mode == "ban") {
            long long now = (long long)time(nullptr) * 1000;
            settingsAendern([&](json& s) {
                const char* add = mode == "always" ? "streamRegulars" : "streamBanned";
                const char* del = mode == "always" ? "streamBanned" : "streamRegulars";
                if (!s.contains(add) || !s[add].is_object()) s[add] = json::object();
                s[add][vid] = { {"name", nm}, {"since", now} };
                if (s.contains(del) && s[del].is_object()) s[del].erase(vid);
            });
        }
        bcSyncDoorman();
        return true;
    }
    if (channel == "doorman-lists") {
        json s = loadSettings();
        auto toArr = [](const json& o) { json a = json::array();
            if (o.is_object()) for (auto& [vid, v] : o.items()) {
                if (!v.is_object()) continue;
                std::string nm = (v.contains("name") && v["name"].is_string()) ? utf8Kuerzen(v["name"].get<std::string>(), 24) : std::string();
                long long since = (v.contains("since") && v["since"].is_number()) ? v["since"].get<long long>() : 0;
                a.push_back({ {"vid", vid}, {"name", nm.empty() ? std::string("Gast") : nm}, {"since", since} });   // leer -> "Gast" wie bisher
            }
            return a; };
        return { {"regulars", toArr(s.contains("streamRegulars") ? s["streamRegulars"] : json::object())}, {"banned", toArr(s.contains("streamBanned") ? s["streamBanned"] : json::object())} };
    }
    if (channel == "doorman-remove" && args.size() >= 2 && args[0].is_string() && args[1].is_string()) {
        std::string kind = args[0].get<std::string>(), vid = args[1].get<std::string>();
        settingsAendern([&](json& s) {
            const char* k = kind == "regular" ? "streamRegulars" : (kind == "banned" ? "streamBanned" : nullptr);
            if (k && s.contains(k) && s[k].is_object()) s[k].erase(vid);
        });
        return true;
    }
    if (channel == "preview-frame") {
        // Lokale Vorschau als JPEG-Standbild vom Capture-Helfer (struct PreviewSnap in
        // lumora-capture/main.cpp) - ersetzt die frueheren preview-whep-Kanaele: WebView2
        // dekodierte den kompletten 4K60-Stream in Hardware, auf einer iGPU 59-60 % der
        // Video-Engine (gemessen 2026-10-27), so viel wie der Encoder selbst. Jede Abfrage
        // ist zugleich das Lebenszeichen fuer den Helfer (want-Datei, hoechstens 1x/s neu
        // geschrieben); bleiben die Abfragen aus, stellt er die Standbilder nach 3 s ein.
        static ULONGLONG lastWant = 0; ULONGLONG now = GetTickCount64();
        if (lastWant == 0 || now - lastWant >= 1000) { lastWant = now; writeFile(tempPath(L"k-toolz-preview-want.txt"), std::to_string(now)); }
        std::string jpg = readFile(tempPath(L"k-toolz-preview.jpg"));   // ~30-60 KB, atomar vom Helfer ersetzt
        if (jpg.size() < 4) return { {"ok", false} };
        return { {"ok", true}, {"jpg", b64encode((const uint8_t*)jpg.data(), jpg.size())} };
    }
    if (channel == "set-hdr-tonemap") {
        if (args.size() >= 1 && args[0].is_object()) {
            std::lock_guard<std::recursive_mutex> srmw(g_settingsRmwMx);   // Lesen-Aendern-Schreiben serialisieren
            json s = loadSettings(); json u;
            if (args[0].contains("mode")) u["streamHdrMode"] = (std::max)(0, (std::min)(3, jv(args[0], "mode", 0)));
            if (args[0].contains("exposure")) u["streamHdrExposure"] = (std::max)(0.05, (std::min)(3.0, jv(args[0], "exposure", 0.3937)));
            s.update(u); writeFile(settingsPath(), s.dump(2));
            bcWriteHdrControl();
        }
        json s2 = loadSettings();
        return { {"mode", jv(s2, "streamHdrMode", 0)}, {"exposure", jv(s2, "streamHdrExposure", 0.3937)} };
    }
    if (channel == "list-sources") return enumSources();
    if (channel == "obs-status") { if (obsQuelle(loadSettings())) obsEingangAbgleich(); return obsStatus(); }   // Port inzwischen frei? Dann oeffnet der Abgleich
    if (channel == "obs-einrichten") {   // args: { schliessen, neu }
        const json a = !args.empty() && args[0].is_object() ? args[0] : json::object();
        const std::string e = obsEinrichten(jv(a, "schliessen", false), jv(a, "neu", false)); obsMelden(); return json{ {"ergebnis", e} };
    }
    if (channel == "obs-new-token") { obsToken(true); bcLogStream("obs: neuer Schluessel erzeugt"); return obsStatus(); }
    if (channel == "mic-list") return micListe();
    if (channel == "mic-status") return micStatus();
    if (channel == "mic-mute") { micStummUm(false); return micStatus(); }
    if (channel == "mic-test") { if (args.size() >= 1 && args[0] == true) return micTestStart(); micTestStopp(); return true; }
    if (channel == "mic-privacy") { ShellExecuteW(nullptr, L"open", L"ms-settings:privacy-microphone", nullptr, nullptr, SW_SHOWNORMAL); return true; }
    if (channel == "r-log") { if (args.size() >= 1 && args[0].is_string()) bcLogStream("ui: " + args[0].get<std::string>()); return nullptr; }
    if (channel == "test-connectivity") return runConnectivityTest();
    // ---- Gruppe (gruppe.php-Vermittlung) ----
    if (channel == "group-start") return groupStart();
    if (channel == "group-join" && args.size() >= 1 && args[0].is_string()) {
        if (groupIsActive()) return { {"active", false}, {"error", "already-in-group"} };
        std::string orig = args[0].get<std::string>();
        if (orig.size() > 2048) return { {"active", false}, {"error", "bad-code"} };
        std::string code = groupCodeAusEingabe(orig);
        if (code.empty()) return { {"active", false}, {"error", "bad-code"} };
        // Link von einem ANDEREN Vermittlungsserver: dessen Server uebernehmen - aber erst nach
        // Bestaetigung in der UI (zweiter Aufruf mit {acceptServer:true}); vorher lief der Beitritt
        // still gegen den eigenen Server und endete in no-room.
        std::string linkRelay, oldRelay; bool relayGewechselt = false;
        std::string lerr = groupLinkServer(orig, linkRelay);
        if (!lerr.empty()) return { {"active", false}, {"error", lerr} };
        if (!linkRelay.empty()) {
            bool accept = args.size() >= 2 && args[1].is_object() && args[1].contains("acceptServer") && args[1]["acceptServer"] == true;
            if (!accept) return { {"active", false}, {"error", "server-confirm"}, {"server", linkRelay}, {"code", code} };
            settingsAendern([&](json& s) { if (s.contains("groupRelayUrl") && s["groupRelayUrl"].is_string()) oldRelay = s["groupRelayUrl"].get<std::string>(); s["groupRelayUrl"] = linkRelay; });
            relayGewechselt = true;
            bcLogStream("gruppe: Vermittlung aus dem Link uebernommen: " + linkRelay);
        }
        if (linkRelay.empty() && eigenerEinzelcode(code)) {   // eigener Stream-Link im Beitrittsfeld -> richtige Gruppe gruenden
            bcLogStream("gruppe: eigener Stream-Link eingegeben -> neue Gruppe");
            json st = groupStart();
            if (jv(st, "active", false)) st["created"] = true;   // die UI meldet "erstellt" und kopiert den Einladungslink
            return st;
        }
        auto zurueck = [&]() { if (relayGewechselt) settingsAendern([&](json& s) { if (oldRelay.empty()) s.erase("groupRelayUrl"); else s["groupRelayUrl"] = oldRelay; }); };
        if (!bcActive()) {
            startBroadcast();
            if (!bcActive()) { zurueck(); return { {"active", false}, {"error", "stream-start-failed"} }; }
        }
        for (int i = 0; i < 40 && bcActive() && bcBool("opening", true); ++i) Sleep(500);
        if (!bcActive()) { zurueck(); return { {"active", false}, {"error", "abgebrochen"} }; }   // waehrend der Einrichtung gestoppt
        json st = groupJoinCode(code);
        if (!(st.is_object() && st.contains("active") && st["active"] == true)) zurueck();   // fehlgeschlagen -> alter Server
        return st;
    }
    if (channel == "group-leave") return groupLeave(false, 0);
    if (channel == "group-status") return groupPublicState();
    // ---- Artwork/Netz (laufen im Worker-Thread, s. onWebMessage) ----
    // Nichts gefunden UND dabei voruebergehende Netzfehler (offline, 429, 5xx)? -> {retry:true}:
    // die UI versucht es spaeter erneut, statt das Spiel dauerhaft als "ohne Cover" zu merken.
    auto artErgebnis = [](json r) -> json { return (r.is_null() && luart::g_httpTransient > 0) ? json{ {"retry", true} } : r; };
    if (channel == "fetch-cover") {
        std::string name = args.size() >= 1 && args[0].is_string() ? args[0].get<std::string>() : "";
        std::string appId = args.size() >= 2 && args[1].is_string() ? args[1].get<std::string>() : "";
        luart::g_httpTransient = 0;
        json steam = luart::fetchCoverSteam(name, appId);
        if (steam.is_string()) return steam;
        return artErgebnis(appId.empty() ? luart::fetchCoverMSStore(name) : json(nullptr));   // wie main.js: MS Store nur ohne feste appId
    }
    if (channel == "fetch-hero") {
        std::string name = args.size() >= 1 && args[0].is_string() ? args[0].get<std::string>() : "";
        std::string appId = args.size() >= 2 && args[1].is_string() ? args[1].get<std::string>() : "";
        luart::g_httpTransient = 0;
        return artErgebnis(luart::fetchSteamHero(name, appId));
    }
    if (channel == "fetch-game-info") {
        std::string name = args.size() >= 1 && args[0].is_string() ? args[0].get<std::string>() : "";
        std::string appId = args.size() >= 2 && args[1].is_string() ? args[1].get<std::string>() : "";
        bool en = args.size() >= 3 && args[2].is_string() && args[2].get<std::string>() == "en";
        luart::g_httpTransient = 0;
        return artErgebnis(luart::fetchGameInfo(name, appId, en));
    }
    if (channel == "fetch-image-url")
        return luart::fetchImageUrl(args.size() >= 1 && args[0].is_string() ? args[0].get<std::string>() : "");
    if (channel == "search-steam")
        return luart::searchSteamArt(args.size() >= 1 && args[0].is_string() ? args[0].get<std::string>() : "",
                                     args.size() >= 2 && args[1].is_string() && args[1] == "hero");
    if (channel == "search-msstore") {
        if (args.size() >= 2 && args[1].is_string() && args[1] == "hero") return json::array();   // MS Store hat keine Hero-Banner
        return luart::searchMsArt(args.size() >= 1 && args[0].is_string() ? args[0].get<std::string>() : "");
    }
    if (channel == "search-sgdb") {
        std::string key = jv(loadSettings(), "steamGridDbKey", "");
        if (key.empty()) return json::array();
        return luart::sgdbArtwork(args.size() >= 1 && args[0].is_string() ? args[0].get<std::string>() : "",
                                  (args.size() >= 2 && args[1].is_string() && args[1] == "hero") ? "hero" : "cover", key);
    }
    if (channel == "store-media" && args.size() >= 1 && args[0].is_object()) {
        // {id, kind, dataUrl:"data:image/x;base64,..."} -> Datei im media-Ordner, alte Varianten weg,
        // eindeutiger Stempel-Name gegen Browser-Cache (wie main.js). Rueckgabe: absoluter Pfad.
        std::string id = jv(args[0], "id", ""), kind = jv(args[0], "kind", ""), durl = jv(args[0], "dataUrl", "");
        size_t c = durl.find(";base64,");
        if (id.empty() || kind.empty() || durl.rfind("data:image/", 0) != 0 || c == std::string::npos) return nullptr;
        std::string ext = durl.substr(11, c - 11);
        if (ext == "jpeg") ext = "jpg"; else if (ext == "x-icon") ext = "ico"; else if (ext == "svg+xml") ext = "svg";
        // id/kind/Endung landen im Dateinamen: nur erwartete Werte (kein "..", kein Trenner, kein *).
        // Abgelehnt -> null; die UI behaelt das Bild dann eingebettet (persistMedia-Rueckfall).
        if (!mediaIdOk(id) || (kind != "icon" && kind != "cover" && kind != "hero")) return nullptr;
        if (ext != "png" && ext != "jpg" && ext != "gif" && ext != "webp" && ext != "ico" && ext != "bmp" && ext != "svg") return nullptr;
        std::string b64 = durl.substr(c + 8);
        // Base64 -> Bytes
        static const auto dec = []() { std::array<int8_t, 256> t; t.fill(-1); const char* a = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/"; for (int i = 0; i < 64; ++i) t[(uint8_t)a[i]] = (int8_t)i; return t; }();
        std::string bytes; bytes.reserve(b64.size() * 3 / 4); uint32_t acc = 0; int bits = 0;
        for (char ch : b64) { int8_t v = dec[(uint8_t)ch]; if (v < 0) continue; acc = (acc << 6) | v; bits += 6; if (bits >= 8) { bits -= 8; bytes.push_back((char)((acc >> bits) & 0xFF)); } }
        std::wstring mdir = dataDir() + L"\\media";
        CreateDirectoryW(mdir.c_str(), nullptr);
        std::wstring wid = widen(id), wkind = widen(kind);
        WIN32_FIND_DATAW fd{}; HANDLE h = FindFirstFileW((mdir + L"\\" + wid + L"-" + wkind + L"*").c_str(), &fd);   // alte Varianten desselben Typs entfernen
        if (h != INVALID_HANDLE_VALUE) { do { std::wstring fn = fd.cFileName; if (fn.rfind(wid + L"-" + wkind + L".", 0) == 0 || fn.rfind(wid + L"-" + wkind + L"-", 0) == 0) DeleteFileW((mdir + L"\\" + fn).c_str()); } while (FindNextFileW(h, &fd)); FindClose(h); }
        wchar_t stamp[32]; _ui64tow_s(GetTickCount64(), stamp, 32, 36);
        std::wstring file = mdir + L"\\" + wid + L"-" + wkind + L"-" + stamp + L"." + widen(ext);
        if (!writeFile(file, bytes)) return nullptr;
        return narrow(file);
    }
    if (channel == "delete-media" && args.size() >= 1 && args[0].is_string()) {
        if (!mediaIdOk(args[0].get<std::string>())) return false;   // "*" o. ae. loeschte sonst ALLE Medien
        std::wstring mdir = dataDir() + L"\\media", wid = widen(args[0].get<std::string>());
        WIN32_FIND_DATAW fd{}; HANDLE h = FindFirstFileW((mdir + L"\\" + wid + L"-*").c_str(), &fd);
        if (h != INVALID_HANDLE_VALUE) { do { DeleteFileW((mdir + L"\\" + fd.cFileName).c_str()); } while (FindNextFileW(h, &fd)); FindClose(h); }
        return true;
    }
    if (channel == "browse-game")        return pickPathDialog(zs(L"Spiel auswählen", L"Choose a game"), false, zs(L"Spiele", L"Games"), L"*.exe;*.lnk");
    if (channel == "browse-icon") {
        // Liefert das BILD (data:image/png), nicht den Pfad: die WebView kann Pfade ausserhalb
        // des Medienordners nicht anzeigen (mediaSrc -> ''), und g.icon = Pfad liess das Symbol
        // dauerhaft leer. Gleicher Weg wie das automatische Exe-Symbol (get-file-icon, Schritt 3).
        json p = pickPathDialog(zs(L"Icon auswählen (.exe oder .ico)", L"Choose an icon (.exe or .ico)"), false, zs(L"Icon-Dateien", L"Icon files"), L"*.ico;*.exe");
        if (!p.is_string() || p.get<std::string>().empty()) return nullptr;
        json d = fileIconDataUrl(widen(p.get<std::string>()));
        return d.is_string() ? d : json(nullptr);
    }
    if (channel == "browse-scan-folder") return pickPathDialog(zs(L"Ordner scannen", L"Scan folder"), true, nullptr, nullptr);
    if (channel == "get-file-icon" && args.size() >= 1 && args[0].is_string()) {
        std::wstring p = widen(args[0].get<std::string>());
        std::wstring plow = p; for (auto& c : plow) c = towlower(c);
        // 1) Steam-Spiel: echtes Store-Icon aus dem librarycache (kleinste 40-Hex-JPG, wie main.js)
        if (plow.find(L"steamapps") != std::wstring::npos) {
            std::string appId = lulaunch::steamAppIdForExe(p);
            if (!appId.empty()) {
                wchar_t sp[MAX_PATH] = {}; DWORD sz = sizeof(sp);
                if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\Valve\\Steam", L"SteamPath", RRF_RT_REG_SZ, nullptr, sp, &sz) == ERROR_SUCCESS) {
                    std::wstring dir = std::wstring(sp) + L"\\appcache\\librarycache\\" + widen(appId);
                    std::error_code ec; uintmax_t best = UINT64_MAX; std::filesystem::path bestP;
                    static const std::wregex hexjpg(LR"(^[0-9a-f]{40}\.jpg$)", std::regex::icase);
                    for (auto& e : std::filesystem::directory_iterator(dir, ec)) {
                        if (!std::regex_match(e.path().filename().wstring(), hexjpg)) continue;
                        uintmax_t s2 = e.file_size(ec); if (ec) { ec.clear(); continue; }
                        if (s2 < best) { best = s2; bestP = e.path(); }
                    }
                    if (!bestP.empty()) {
                        std::string jpg = readFile(bestP.wstring());
                        if (!jpg.empty()) return "data:image/jpeg;base64," + b64encode((const uint8_t*)jpg.data(), jpg.size());
                    }
                }
            }
        }
        // 2) Xbox-/Microsoft-Store-Titel: das Icon steckt NICHT in der Exe, sondern liegt
        // als PNG im Spielordner (MSIX/UWP-Paketlogos). SHGetFileInfo liefert dort nur das
        // generische Windows-Symbol - deshalb blieben diese Titel ohne Bild. Massgeblich
        // ist appxmanifest.xml (Square150x150Logo/Square44x44Logo); die Standardnamen
        // dienen als Rueckfall, falls ein Titel abweichend benennt.
        // Groessere Variante bevorzugt: das 44px-SmallLogo sieht in der Liste matschig aus.
        {
            size_t sl = p.find_last_of(L'\\');
            std::wstring dir = sl == std::wstring::npos ? L"" : p.substr(0, sl);
            auto tryPng = [](const std::wstring& f) -> std::string {
                if (f.empty() || GetFileAttributesW(f.c_str()) == INVALID_FILE_ATTRIBUTES) return "";
                std::string png = readFile(f);
                if (png.size() < 8) return "";
                return "data:image/png;base64," + b64encode((const uint8_t*)png.data(), png.size());
            };
            if (!dir.empty() && GetFileAttributesW((dir + L"\\appxmanifest.xml").c_str()) != INVALID_FILE_ATTRIBUTES) {
                std::vector<std::wstring> kandidaten;
                std::string mf = readFile(dir + L"\\appxmanifest.xml");
                for (const char* attr : { "Square150x150Logo", "Square44x44Logo", "Logo" }) {
                    std::smatch m;
                    if (std::regex_search(mf, m, std::regex(std::string(attr) + "=\"([^\"]+)\"")))
                        kandidaten.push_back(widen(m[1].str()));
                }
                // Standardnamen als Rueckfall, groesser zuerst
                for (const wchar_t* n : { L"SmallLogo.targetsize-96_altform-unplated.png",
                                          L"Logo.png", L"MediumLogo.png", L"StoreLogo.png", L"SmallLogo.png" })
                    kandidaten.push_back(n);
                for (auto& k : kandidaten) {
                    std::wstring f = k;
                    for (auto& c : f) if (c == L'/') c = L'\\';   // Manifest darf Unterordner angeben
                    std::string url = tryPng(dir + L"\\" + f);
                    if (!url.empty()) return url;
                }
            }
        }
        // 3) Exe-/Datei-Icon
        return fileIconDataUrl(p);
    }
    // ---- Ruckler-Blackbox (Analyse-Reiter + Analyse-OSD) ----
    // Das Analyse-OSD meldet seine Panelgroesse wie osd.html -> Fenster darauf verkleinern
    // (nur so kann es NIE Klicks ausserhalb des Panels blockieren).
    if (channel == "an-bounds" && args.size() >= 1 && args[0].is_object()) {
        int w = (int)jv(args[0], "w", 0.0), h = (int)jv(args[0], "h", 0.0);
        if (w > 0 && h > 0 && (w != g_anW || h != g_anH || !g_anHavePanel)) {
            bool firstReal = !g_anHavePanel;
            g_anW = w; g_anH = h; g_anHavePanel = true;
            applyAnalyzeOsdGeometry();
            anMakeChildrenClickThrough();
            // Erstes Zeigen nachholen, falls showAnalyzeOsd(true) mangels bekannter
            // Groesse noch nichts angezeigt hat (gleiches Muster wie osdEnsureVisible()
            // im osd-bounds-Handler).
            if (firstReal && (g_anMeasuring || g_anPreview.load())) showAnalyzeOsd(true);
        }
        return true;
    }
    if (channel == "analyze-toggle") { PostMessageW(g_hwnd, WM_HOTKEY_CMD, HKC_ANALYZE, 0); return true; }
    if (channel == "analyze-stop") { analyzeStop(); return true; }
    if (channel == "analyze-status") { analyzeEnsureReadyCheck(); analyzePushStatus(); return true; }
    if (channel == "analyze-osd-preview" && args.size() >= 1 && args[0].is_boolean()) { analyzeOsdPreview(args[0].get<bool>()); return true; }
    if (channel == "osd-preview" && args.size() >= 1 && args[0].is_boolean()) { osdPreviewMode(args[0].get<bool>()); return true; }
    if (channel == "osd-preview-data" && args.size() >= 1 && args[0].is_boolean()) { osdPreviewData(args[0].get<bool>()); return true; }   // PlainOSD-Reiter offen/zu
    if (channel == "analyze-list") {   // Verlauf: alle Berichte mit Kopf-Metadaten (neueste zuerst)
        analyzeRescueFindings();   // liegengebliebene Blackbox zuerst als Bericht sichern (M2)
        // Eigene Sperre nur fuer den Meta-Cache - NICHT g_anFileMx: das Einlesen vieler Berichte darf den
        // Messstart im UI-Thread (analyzeRescueFindings) nicht blockieren. Eine gerade geschriebene Datei
        // parst hoechstens einmal nicht und wird beim naechsten Aufruf nachgeholt (kein Cache-Eintrag).
        static std::mutex metaMx;
        std::lock_guard<std::mutex> lkM(metaMx);
        // Meta-Cache je Datei (Groesse+Schreibzeit als Schluessel): v2-Reports sind
        // 1-2 MB gross - ohne Cache parste jede Verlaufs-Anzeige alle Dateien komplett
        // (bei 20 Laeufen spuerbar, bei 100 sekundenlang). Der erste Aufruf nach dem
        // App-Start zahlt einmal, danach kostet die Liste nichts mehr. Notiz-/Teil-
        // Aenderungen schreiben die Datei -> Schreibzeit aendert sich -> Neuparse.
        static std::map<std::wstring, std::pair<uint64_t, json>> metaCache;
        json out = json::array();
        WIN32_FIND_DATAW fd{};
        HANDLE h = FindFirstFileW((analyzeDirW() + L"\\report-*.json").c_str(), &fd);
        if (h != INVALID_HANDLE_VALUE) {
            std::vector<std::pair<std::wstring, uint64_t>> files;
            do {
                // Nur Namen, die auch anSafeName/Werkbank akzeptieren: der Reiter setzt den Namen
                // in onclick="...('<name>')" ein - eine von aussen abgelegte Datei mit ' im Namen
                // waere sonst Code (Pruefbericht, Niedrig-Liste "Apostroph").
                { std::wstring n = fd.cFileName; bool gut = n.size() >= 13 && n.size() <= 64 && n.rfind(L"report-", 0) == 0 && n.substr(n.size() - 5) == L".json";
                  for (size_t i = 7; gut && i < n.size() - 5; ++i) gut = (n[i] >= L'0' && n[i] <= L'9') || n[i] == L'-';
                  if (!gut) continue; }
                uint64_t stempel = ((uint64_t)fd.ftLastWriteTime.dwHighDateTime << 32 | fd.ftLastWriteTime.dwLowDateTime)
                                 ^ ((uint64_t)fd.nFileSizeHigh << 32 | fd.nFileSizeLow);
                files.push_back({ fd.cFileName, stempel });
            } while (FindNextFileW(h, &fd));
            FindClose(h);
            std::sort(files.rbegin(), files.rend());   // Dateiname traegt den Zeitstempel
            // Keine 100er-Kappe mehr: aeltere Berichte waren weder sichtbar noch loeschbar
            // (Pruefbericht, Niedrig-Liste). Der Meta-Cache haelt das bezahlbar; Eintraege
            // geloeschter Dateien fliegen raus.
            { std::set<std::wstring> da; for (auto& f : files) da.insert(f.first);
              for (auto it = metaCache.begin(); it != metaCache.end();) it = da.count(it->first) ? std::next(it) : metaCache.erase(it); }
            for (auto& [fn, stempel] : files) {
                auto it = metaCache.find(fn);
                if (it != metaCache.end() && it->second.first == stempel) { out.push_back(it->second.second); continue; }
                json j = json::parse(readFile(analyzeDirW() + L"\\" + fn), nullptr, false);
                if (!j.is_object()) continue;
                json m = { {"file", narrow(fn)}, {"wall", jv(j, "wall", "")}, {"game", jv(j, "game", "")},
                           {"durS", jv(j, "durS", 0.0)}, {"spikes", jv(j, "spikes", 0)},
                           {"avgFps", jv(j, "avgFps", 0.0)}, {"p1LowFps", jv(j, "p1LowFps", 0.0)},
                           {"spikesPerMin", jv(j, "spikesPerMin", 0.0)},
                           {"verdictKey", jv(j, "verdictKey", "")}, {"verdictName", jv(j, "verdictName", "")},
                           {"note", jv(j, "note", "")}, {"incomplete", jv(j, "incomplete", false)},
                           // Teil-Angaben mitgeben, damit der Verlauf "geteilt" zeigen
                           // und den Link/die Ruecknahme anbieten kann.
                           {"share", j.contains("share") ? j["share"] : json(nullptr)} };
                metaCache[fn] = { stempel, m };
                out.push_back(std::move(m));
            }
        }
        return out;
    }
    // Dateiname-Absicherung fuer get/delete/note/werkbank: genau report-<Ziffern/Bindestriche>.json
    // wie die Werkbank prueft. Vorher waren nur / und \\ gesperrt - ':' (alternative Datenstroeme),
    // '&', '#', '%' und ' gingen durch (Pruefbericht, Niedrig-Liste).
    auto anSafeName = [](const json& a) -> std::wstring {
        if (a.empty() || !a[0].is_string()) return L"";
        std::string f = a[0];
        if (f.rfind("report-", 0) != 0 || f.size() < 13 || f.size() > 64 || f.substr(f.size() - 5) != ".json") return L"";
        for (size_t i = 7; i < f.size() - 5; ++i) if (!((f[i] >= '0' && f[i] <= '9') || f[i] == '-')) return L"";
        return widen(f);
    };
    if (channel == "analyze-get") {
        std::wstring fn = anSafeName(args); if (fn.empty()) return nullptr;
        std::lock_guard<std::mutex> lkF(g_anFileMx);
        json j = json::parse(readFile(analyzeDirW() + L"\\" + fn), nullptr, false);
        return j.is_object() ? j : json(nullptr);
    }
    if (channel == "analyze-delete") {
        std::wstring fn = anSafeName(args); if (fn.empty()) return false;
        std::lock_guard<std::mutex> lkF(g_anFileMx);
        return DeleteFileW((analyzeDirW() + L"\\" + fn).c_str()) != 0;
    }
    // Analyse-Werkbank oeffnen (leeres Argument = ohne vorgewaehlten Lauf). Der
    // Dateiname laeuft durch anSafeName - er landet als Query-Parameter in einer
    // Navigate-URL und im wb-open-Push, beides darf nur report-*.json sein.
    // Kein Slow-Channel -> Handler laeuft auf dem UI-Thread, Fenster direkt erzeugen.
    if (channel == "analyze-wb-pending") { std::string f = g_wbPendingFile; g_wbPendingFile.clear(); return f; }
    if (channel == "analyze-werkbank") {
        std::string f;
        if (!args.empty() && args[0].is_string()) {
            std::wstring fn = anSafeName(args);
            if (fn.empty() && !std::string(args[0]).empty()) return false;   // uebergeben, aber ungueltig
            f = narrow(fn);
        }
        createWerkbankWindow(f);
        return true;
    }
    if (channel == "analyze-note" && args.size() >= 2 && args[1].is_string()) {
        std::wstring fn = anSafeName(args); if (fn.empty()) return false;
        std::lock_guard<std::mutex> lkF(g_anFileMx);
        json j = json::parse(readFile(analyzeDirW() + L"\\" + fn), nullptr, false);
        if (!j.is_object()) return false;
        j["note"] = args[1];
        return writeFile(analyzeDirW() + L"\\" + fn, j.dump());
    }
    // --- Bericht teilen -----------------------------------------------------------
    // Die Shell laedt NUR hoch, was die UI ihr uebergibt: gereinigt und vom Nutzer im
    // Vorschau-Dialog gesehen. Hier wird bewusst NICHT nochmal aus der Datei gelesen -
    // sonst koennte ungeprueftes Material das Haus verlassen.
    if (channel == "analyze-share" && args.size() >= 1 && args[0].is_object()) {
        std::string body = args[0].dump();
        if (body.size() > 250000) return json{ {"ok", false}, {"error", "zu-gross"} };
        luart::HttpResp r = luart::httpPost("https://k-toolz.de/bericht.php", body, 20000);
        json a = json::parse(r.body, nullptr, false);
        if (r.status == 0) return json{ {"ok", false}, {"error", "kein-netz"} };
        if (!a.is_object()) return json{ {"ok", false}, {"error", "antwort-unlesbar"} };
        return a;
    }
    // Teil-Angaben beim Lauf vermerken (Link + Ruecknahme-Schluessel) - rein lokal.
    if (channel == "analyze-note-share" && args.size() >= 2 && args[1].is_object()) {
        std::wstring fn = anSafeName(args); if (fn.empty()) return false;
        std::lock_guard<std::mutex> lkF(g_anFileMx);   // wie analyze-note: Lesen-Aendern-Schreiben derselben Datei
        json j = json::parse(readFile(analyzeDirW() + L"\\" + fn), nullptr, false);
        if (!j.is_object()) return false;
        j["share"] = args[1];
        return writeFile(analyzeDirW() + L"\\" + fn, j.dump());
    }
    if (channel == "analyze-unshare" && args.size() >= 1) {
        std::wstring fn = anSafeName(args); if (fn.empty()) return false;
        std::wstring pfad = analyzeDirW() + L"\\" + fn;
        std::string id, tok;
        {   std::lock_guard<std::mutex> lkF(g_anFileMx);
            json j = json::parse(readFile(pfad), nullptr, false);
            if (!j.is_object() || !j.contains("share")) return false;
            id = jv(j["share"], "id", ""); tok = jv(j["share"], "token", ""); }
        if (!id.empty() && !tok.empty()) {     // Netz ausserhalb der Dateisperre
            luart::HttpResp r = luart::httpGet("https://k-toolz.de/bericht.php?a=del&id=" + id + "&token=" + tok, L"", 15000);
            // Nur bei einer eindeutigen Antwort des Servers lokal vergessen: 200 = geloescht, 403/404 =
            // dort nicht (mehr) vorhanden. Ohne Antwort (kein Netz, 5xx, 429) Link und Ruecknahme-
            // Schluessel BEHALTEN - frueher wurden sie trotzdem geloescht, der Bericht blieb online
            // und liess sich nie mehr zurueckziehen (Pruefbericht 09.12., S3).
            if (r.status != 200 && r.status != 403 && r.status != 404)
                return json{ {"ok", false}, {"error", r.status == 0 ? "kein-netz" : "server"} };
        }
        {   std::lock_guard<std::mutex> lkF(g_anFileMx);   // frisch lesen: eine Notiz von eben bleibt erhalten
            json j = json::parse(readFile(pfad), nullptr, false);
            if (j.is_object()) { j.erase("share"); writeFile(pfad, j.dump()); } }
        return json{ {"ok", true} };
    }
    if (channel == "list-gpus") {   // auslesbare GPUs (NVML + ADL), Format {id,label} wie listGpus
        nvmlInitOnce(); luadl::setup();
        json out = json::array();
        for (size_t i = 0; i < g_nvml.devices.size(); ++i) out.push_back({ {"id", "nvml:" + std::to_string(i)}, {"label", g_nvml.devices[i].second} });
        for (auto& a : luadl::adapters()) {
            std::string nm = cleanAmdName(a.name);
            json weitere = json::array(); for (int w : a.weitere) weitere.push_back("adl:" + std::to_string(w));
            out.push_back({ {"id", "adl:" + std::to_string(a.idx)}, {"label", nm + (a.dedicated ? "" : " (Onboard)")}, {"weitere", weitere} });
        }
        return out;
    }
    // ---- OSD (Overlay steht; Live-Justierung schreibt Settings + zieht sie sofort nach) ----
    // "Fertig" kommt OHNE Argument (osd.html: invoke('osd-edit-done')) -> MUSS vor den
    // args>=1-Guard, sonst wird es verschluckt und der Live-Edit laesst sich nicht
    // schliessen (genau der User-Befund: "Fertig hat keine Wirkung").
    // osd.html meldet die Panel-Flaeche (physische px, Monitor-relativ) -> Fenster darauf
    // verkleinern. Damit kann das Overlay nie den ganzen Desktop abdecken.
    if (channel == "osd-bounds" && args.size() >= 1 && args[0].is_object()) {
        auto& r = args[0];
        int w = (int)jv(r, "w", 0.0), h = (int)jv(r, "h", 0.0);
        if (w > 0 && h > 0) {
            g_osdW = w; g_osdH = h;
            g_osdCorner = jv(r, "corner", std::string("tl"));
            g_osdHoriz = jv(r, "horiz", false);
            g_osdHavePanel = true;
            if (!g_osdEdit) applyOsdWindowGeometry();
            osdEnsureVisible();   // erstes Zeigen nachholen, falls beim showOsd die Groesse noch fehlte
        }
        return true;
    }
    if (channel == "osd-edit-done") { setOsdEditMode(false); return true; }
    if (channel.rfind("osd-edit-", 0) == 0 && args.size() >= 1) {
        std::lock_guard<std::recursive_mutex> srmw(g_settingsRmwMx);   // Lesen-Aendern-Schreiben serialisieren
        json s = loadSettings();
        if (channel == "osd-edit-corner" && args[0].is_string()) s["osdCorner"] = args[0];
        else if (channel == "osd-edit-opacity" && args[0].is_number()) s["osdOpacity"] = args[0];
        else if (channel == "osd-edit-scale" && args[0].is_number()) {   // osd.html sendet ein DELTA (+1/-1), nicht den Wert
            double z = jv(s, "osdScale", 1.0) + (args[0].get<double>() > 0 ? 0.05 : -0.05);
            z = (std::max)(0.5, (std::min)(2.0, (double)(int)(z * 100 + 0.5) / 100.0));   // klemmen + auf 2 Dezimalen runden
            s["osdScale"] = z;
        }
        else if (channel == "osd-edit-theme" && args[0].is_string()) s["osdTheme"] = args[0];
        else if (channel == "osd-edit-fields") s["osdFields"] = args[0];
        // Gruppen-Reihenfolge auch aus dem Live-Editor: bisher liess sie sich nur in
        // den Einstellungen aendern, der Editor zeigte sogar stets die Standardfolge.
        else if (channel == "osd-edit-order" && args[0].is_array()) s["osdOrder"] = args[0];
        // Form + Darstellungsschalter (Beschriftungen/Einheiten/Symbole/Trenner/Leuchtrahmen/Dicht):
        // dieselben Optionen wie Karte 1 im Einstellungsreiter, jetzt auch aus dem Live-Editor.
        else if (channel == "osd-edit-layout" && args[0].is_object()) s["osdLayout"] = args[0];
        else if (channel == "osd-edit-font" && args[0].is_string()) s["osdFont"] = args[0];   // Schriftart aus dem Live-Editor
        // Klick-Farbmodus im Live-Editor: eigene Farben je Rolle ({palette:'eigen', colors:{nv,amd,fpc,netc,val,main,lbl,unit}})
        else if (channel == "osd-edit-colors" && args[0].is_object()) { s["osdPalette"] = jv(args[0], "palette", "eigen"); if (args[0].contains("colors") && args[0]["colors"].is_object()) s["osdColors"] = args[0]["colors"]; }
        else if (channel == "osd-edit-palette" && args[0].is_string()) s["osdPalette"] = args[0];   // Paletten-Chip im Live-Editor (eigene Farben bleiben gespeichert)
        writeFile(settingsPath(), s.dump(2));
        applyOsdConfig();
        opSync();   // Live-Edit gehoert zum aktiven PlainOSD-Profil
        // Einstellungsreiter nachziehen: der hielt sonst den Stand von VOR dem Live-Edit und
        // schickte ihn beim naechsten Klick komplett zurueck (Befund: Design sprang nach
        // 'Dicht' auf das zuvor in der App gewaehlte Tacho-Design). index.html laedt daraufhin
        // get-app-settings neu, falls der PlainOSD-Reiter offen ist.
        sendToUi("osd-settings-changed", nullptr);
        return true;
    }
    // Installierte Schriftfamilien fuer die Schriftauswahl des Overlays (GDI-Aufzaehlung, ohne die
    // vertikalen '@'-Varianten, sortiert, ohne Dubletten). Nur Namen - nichts wird geladen oder kopiert.
    if (channel == "list-fonts") {
        std::set<std::wstring> names;
        HDC hdc = GetDC(nullptr);
        LOGFONTW lf{}; lf.lfCharSet = DEFAULT_CHARSET;
        EnumFontFamiliesExW(hdc, &lf, [](const LOGFONTW* f, const TEXTMETRICW*, DWORD, LPARAM p) -> int {
            if (f->lfFaceName[0] && f->lfFaceName[0] != L'@') ((std::set<std::wstring>*)p)->insert(f->lfFaceName);
            return 1; }, (LPARAM)&names, 0);
        ReleaseDC(nullptr, hdc);
        json out = json::array(); for (auto& n : names) out.push_back(narrow(n));
        return out;
    }
    // Hover-Vorschau aus dem Einstellungsreiter (Design-/Paletten-Menue): Teil-Config nur ANZEIGEN,
    // nichts speichern. null = gespeicherten Stand wiederherstellen. Sichtbarkeit regelt der Reiter
    // wie bisher ueber 'osd-preview'.
    if (channel == "osd-preview-cfg") {
        if (args.size() >= 1 && args[0].is_object()) sendToOsd("osd-config", args[0]);
        else applyOsdConfig();
        return true;
    }
    if (channel == "setup-osd") {   // Einstellungen -> Overlay -> "OSD einrichten": Dialog+UAC sofort anbieten
        json s = settingsAendern([&](json& x) { x["osdSetupDeclined"] = false; });
        g_osdSetupChecked = false;   // ausdruecklicher Wunsch: in jedem Fall neu pruefen und anbieten
        ensureOsdSetup();   // zeigt nur, was wirklich fehlt (FPS-Task/PawnIO/Sensor-Task)
        return s;
    }
    if (channel == "osd-sources") {   // welche Quelle liefert GPU/CPU/FPS (1:1 aus main.js)
        nvmlInitOnce(); luadl::setup();
        json m = readMahm();
        bool mGpu = !m.is_null() && m.contains("gpuTemp");
        bool mCpu = !m.is_null() && m.contains("cpuTemp");
        json s = loadSettings();
        bool declined = jv(s, "osdSetupDeclined", false);
        std::string gpu = g_nvml.ok ? zs("NVIDIA-Treiber (NVML)", "NVIDIA driver (NVML)")
            : luadl::available() ? zs("AMD-Treiber (ADL)", "AMD driver (ADL)")
            : mGpu ? "MSI Afterburner" : zs("keine erkannt", "none detected");
        std::string cpu = mCpu ? "MSI Afterburner"
            : senseBrokerAlive() ? zs("PawnIO-Treiber", "PawnIO driver")
            : (lubroker::cpuSensorModule() && pawnioInstalled() && schtaskPresentUi(L"K-Toolz-Sensors")) ? zs("PawnIO-Treiber (startet mit dem OSD)", "PawnIO driver (starts with the OSD)")
            : declined ? zs("nicht eingerichtet (nur Last/RAM/Takt)", "not set up (load/RAM/clock only)")
            : zs("Einrichtung folgt beim OSD-Start (bis dahin Last/RAM/Takt)", "will be set up when the OSD starts (load/RAM/clock until then)");
        std::string src = jv(s, "osdFpsSource", std::string("auto"));
        bool useRtss = (src == "rtss") ? true : (src == "presentmon") ? false : lurtss::readFps().ok;   // wie readFps: "auto" nur bei echten RTSS-Daten
        std::string fps = useRtss ? "RTSS/Afterburner"
            : schtaskPresentUi(L"K-Toolz-FPS") ? zs("K-Toolz FPS-Dienst (ETW)", "K-Toolz FPS service (ETW)")
            : declined ? zs("nicht eingerichtet", "not set up")
            : zs("K-Toolz FPS-Dienst (Einrichtung folgt beim OSD-Start)", "K-Toolz FPS service (will be set up when the OSD starts)");
        return { {"gpu", gpu}, {"cpu", cpu}, {"fps", fps} };
    }
    // ---- Eingabe-Bruecke (HID -> virtuelles Xbox-Pad; input_bridge.h) ----
    if (channel == "input-bridge-list-devices") return lubridge::listDevices();
    if (channel == "input-bridge-get-profiles") return loadInputProfiles();
    if (channel == "input-bridge-save-profiles" && args.size() >= 1 && args[0].is_object()) {
        // UI liefert das komplette Objekt (wie save-games). Ergebnis ehrlich melden - vorher
        // kam immer true, auch wenn das Schreiben scheiterte.
        return writeFile(inputProfilesPath(), args[0].dump(2));
    }
    if (channel == "input-bridge-start") {   // slow channel: kann Setup-Dialog + Download anstossen
        if (!lubridge::busInstalled()) {
            settingsAendern([&](json& s) { s["inputBridgeSetupDeclined"] = false; });
            // Profil merken + Merker setzen: nach dem Setup startet ensureVigemSetup die Bruecke
            // automatisch, damit der EINE "Aktivieren"-Klick reicht (kein zweiter noetig).
            {
                std::lock_guard<std::mutex> lk(g_bridgePendingMx);
                g_bridgePendingProfile = args.size() >= 1 && args[0].is_object() ? args[0] : json::object();
                g_bridgePendingId = args.size() >= 2 && args[1].is_string() ? args[1].get<std::string>() : "";
            }
            g_bridgeStartAfterSetup = true;
            ensureVigemSetup();                        // Einwilligung + Download + EIN UAC (detached)
            return { {"ok", false}, {"setup", true} }; // UI: Setup laeuft, danach automatischer Start
        }
        json prof = args.size() >= 1 && args[0].is_object() ? args[0] : json::object();
        std::string id = args.size() >= 2 && args[1].is_string() ? args[1].get<std::string>() : "";
        bridgeAutoSet("");                      // manueller Start gehoert dem Nutzer, nicht der Automatik
        return { {"ok", lubridge::start(prof, "manuell", false, id)} };
    }
    if (channel == "input-bridge-stop") { bridgeAutoSet(""); lubridge::stop("manuell"); return true; }
    if (channel == "input-bridge-set-profile" && args.size() >= 1 && args[0].is_object()) {
        // Regler-Aenderung live nachziehen - aber nur fuers AKTIVE Profil (args[1] = Profil-ID),
        // sonst bliebe das laufende Pad unangetastet (s. lubridge::setProfile).
        return lubridge::setProfile(args[0], args.size() >= 2 && args[1].is_string() ? args[1].get<std::string>() : "");
    }
    if (channel == "input-bridge-monitor") { lubridge::setMonitor(args.size() >= 1 && args[0].is_boolean() && args[0].get<bool>()); return true; }
    if (channel == "input-bridge-capture") { lubridge::setCapture(args.size() >= 1 && args[0].is_boolean() && args[0].get<bool>()); return true; }
    if (channel == "input-bridge-status") return lubridge::status();
    // Netzwerk-Statistik: Live-Werte der laufenden Zaehlung (UI pollt 1x/s in der Detailansicht)
    if (channel == "net-stat-read") return netStatSnapshot();
    // Startabfrage der UI: laeuft gerade ein Spiel? (Push "game-running" kommt nur bei
    // AENDERUNG - eine frisch geladene UI wuerde einen schon laufenden Zustand verpassen.)
    if (channel == "game-running-read") return istSpielAktiv();
    // Zaehler loeschen. Die gespeicherten Summen liegen bei den Spielen (UI-Seite);
    // hier faellt nur die LAUFENDE Sitzung an - ohne neuen Nullpunkt wuerde sie beim
    // Spielende trotzdem noch gebucht. args[0]: {gamePath} oder {alle:true}.
    if (channel == "net-stat-reset") {
        const bool alle = args.size() >= 1 && args[0].is_object() && jv(args[0], "alle", false);
        const std::string ziel = (args.size() >= 1 && args[0].is_object()) ? jv(args[0], "gamePath", "") : "";
        const bool trifftLauf = alle || (!g_netGamePath.empty() && g_netGamePath == ziel);
        if (trifftLauf) {
            uint64_t in = 0, out = 0; bool an = false;
            if (netRawRead(in, out, an)) { g_netNullIn = in; g_netNullOut = out; }
        }
        return { {"ok", true}, {"laufendeZaehlungZurueckgesetzt", trifftLauf} };
    }
    if (channel == "input-bridge-selftest") {
        // Geschlossener Kreis ohne Fremdtools: das virtuelle Pad ueber XInput
        // zuruecklesen - beweist Treiber + Mapping-Ausgabe in einem Rutsch.
        LONG slot = lubridge::g_vigemSlot.load();
        XINPUT_STATE st{};
        if (slot < 0 || XInputGetState((DWORD)slot, &st) != ERROR_SUCCESS) return { {"ok", false} };
        return { {"ok", true}, {"slot", slot}, {"buttons", st.Gamepad.wButtons},
                 {"lx", st.Gamepad.sThumbLX}, {"ly", st.Gamepad.sThumbLY},
                 {"rx", st.Gamepad.sThumbRX}, {"ry", st.Gamepad.sThumbRY},
                 {"lt", st.Gamepad.bLeftTrigger}, {"rt", st.Gamepad.bRightTrigger} };
    }
    if (channel == "toggle-window") { toggleMainWindow(); return true; }
    if (channel == "toggle-osd") { toggleOsdSetting(); return true; }
    if (channel == "minimize-window") { ShowWindow(g_hwnd, SW_MINIMIZE); return true; }
    if (channel == "toggle-maximize") { ShowWindow(g_hwnd, IsZoomed(g_hwnd) ? SW_RESTORE : SW_MAXIMIZE); return true; }
    if (channel == "close-window")    { PostMessageW(g_hwnd, WM_CLOSE, 0, 0); return true; }
    // Fensterknoepfe der (rahmenlosen) Werkbank - eigenes Ziel, die drei Kanaele oben
    // wirken fest auf das Hauptfenster.
    if (channel == "wb-ctl" && args.size() >= 1 && args[0].is_string() && g_wbHwnd) {
        const std::string was = args[0].get<std::string>();
        if (was == "min") ShowWindow(g_wbHwnd, SW_MINIMIZE);
        else if (was == "max") ShowWindow(g_wbHwnd, IsZoomed(g_wbHwnd) ? SW_RESTORE : SW_MAXIMIZE);
        else if (was == "close") PostMessageW(g_wbHwnd, WM_CLOSE, 0, 0);
        return true;
    }
    if (channel == "shell-open-external") {
        if (args.size() >= 1 && args[0].is_string()) {
            std::wstring u = widen(args[0].get<std::string>());
            if (u.rfind(L"http", 0) == 0) ShellExecuteW(nullptr, L"open", u.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        }
        return true;
    }
    return nullptr;
}

// Netz-/Scan-Kanaele blockieren den UI-Thread nicht (in Electron waren sie async):
// sie laufen in einem Worker-Thread; die Antwort kommt per WM_SHELL_REPLY zurueck.
static bool isSlowChannel(const std::string& c) {
    return c == "scan-games" || c == "fetch-cover" || c == "fetch-hero" || c == "fetch-game-info" ||
           c == "fetch-image-url" || c == "search-steam" || c == "search-msstore" || c == "search-sgdb" ||
           c == "launch-game" ||   // HDR-Wartezeit (3s) + AUMID-Suche
           c == "start-broadcast" || c == "stop-broadcast" || c == "queue-copy-link" || c == "list-sources" || c == "obs-status" || c == "obs-new-token" || c == "obs-einrichten" || c == "mic-list" || c == "mic-test" ||   // Relay-Ready/Helfer-Lauf
           c == "list-viewers" || c == "kick-viewer" ||
           c == "group-start" || c == "group-join" || c == "group-leave" || c == "group-status" ||
           c == "test-connectivity" ||   // STUN+UPnP-Proben ~10s   // Vermittlungs-Netz
           c == "analyze-share" || c == "analyze-unshare" ||   // HTTP zum Berichts-Endpunkt
           // Berichte sind je 1-2 MB (Mehrstunden-Laeufe mehr): Liste/Laden/Notiz parsen sie -
           // im UI-Thread hing die Oberflaeche sekundenlang (Pruefbericht M10)
           c == "analyze-list" || c == "analyze-get" || c == "analyze-note" || c == "analyze-delete" ||
           c == "input-bridge-start" || c == "input-bridge-list-devices" ||   // ViGEm-Connect / HID-Handles
           // PlainOSD-Profile: Fensterliste (enumSources wie list-sources) bzw. Verknuepfungen aufloesen
           // (ShellLink je Bibliothekseintrag) - blockierte sonst den UI-Thread.
           c == "osd-profile-windows" || c == "osd-profile-library" || c == "osd-profile-exe-of";
}
static void onWebMessage(const std::wstring& raw, HWND replyWnd) {
    json msg = json::parse(narrow(raw), nullptr, false);
    if (!msg.is_object()) return;
    long long id = jv(msg, "id", 0ll);
    std::string channel = jv(msg, "channel", "");
    json args = msg.contains("args") && msg["args"].is_array() ? msg["args"] : json::array();
    // Panel-Masse NUR vom Anzeige-Overlay annehmen. Das Edit-Fenster meldete beim Laden (vor
    // 'osd-edit' und vor der Config) die Masse des Standard-Designs - nach 'Fertig' wurde das
    // Anzeige-Fenster darauf gesetzt und schnitt das echte Design ab (gemessen: Fenstergroesse
    // = Balken-Standardmass x DPI x Zoom, waehrend das Overlay zuletzt das Tacho-Mass gemeldet hatte).
    if (channel == "osd-bounds" && replyWnd == g_osdEditHwnd) channel = "osd-bounds-editfenster-ignoriert";
    // Antwort ans QUELL-Fenster (Haupt-UI / Doorman / OSD / Werkbank) ueber dessen
    // Marshalling-Message. Werkbank + Analyse-OSD fehlten hier: ihre invoke-Antworten
    // gingen als WM_SHELL_REPLY an ein Fenster, dessen wndProc die Message gar nicht
    // kennt - die Antwort verpuffte (geleakter std::wstring), das Promise im WebView
    // hing ewig. Sichtbares Symptom: die Laufliste der Werkbank blieb LEER, waehrend
    // der per fetch geladene Lauf selbst normal erschien.
    UINT replyMsg = (replyWnd == g_doorHwnd) ? WM_SHELL_DOORMSG
                  : (replyWnd == g_osdHwnd || replyWnd == g_osdEditHwnd
                     || replyWnd == g_wbHwnd || replyWnd == g_anOsdHwnd) ? WM_SHELL_OSDMSG : WM_SHELL_REPLY;
    if (isSlowChannel(channel)) {
        fadenStart([id, channel, args, replyWnd, replyMsg]() {
            CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);   // ShellLink/AppsFolder im Worker
            json result = nullptr;
            try { result = handleChannel(channel, args); } catch (...) {}
            json resp = { {"id", id}, {"result", result} };
            postWStr(replyWnd, replyMsg, jdump(resp));
            CoUninitialize();
        }).detach();
        return;
    }
    json result = nullptr;
    try { result = handleChannel(channel, args); } catch (...) {}
    if (id > 0) {
        json resp = { {"id", id}, {"result", result} };
        postWStr(replyWnd, replyMsg, jdump(resp));   // Fenster evtl. schon zu (Editor schliesst sich per invoke)
    }
}

// ---- Rahmenloses Fenster (wie Electrons frame:false, Titlebar/Knoepfe kommen aus dem UI) ----
// Drag laeuft ueber -webkit-app-region:drag (styles.css) via WebView2-NonClientRegionSupport;
// Resize ueber einen schmalen Host-Randstreifen (WebView2-Bounds leicht eingerueckt, Farbe =
// App-Hintergrund #0f0f0f -> unsichtbar). window-state.json wie in Electron persistiert.
// Groesse aendern: links/rechts/unten ueber den UNSICHTBAREN Windows-Groessenrand (bleibt in WM_NCCALCSIZE
// Nicht-Client-Flaeche, DPI-gerecht, ausserhalb des sichtbaren Fensters). Frueher lag dort ein sichtbarer
// 6-px-Streifen in #0f0f0f, der neben der Seitenleiste (#141414) als Luecke links/unten auffiel (4K-Befund).
// Nur oben bleibt ein schmaler Host-Streifen fuer das Ziehen nach oben, in Titelleistenfarbe -> unsichtbar.
static const int GRIP_TOP = 3;

static std::wstring windowStatePath() { return dataDir() + L"\\window-state.json"; }
// In DIP-Koordinaten speichern (wie Electron) - sonst laufen die Werte bei DPI-Skalierung
// zwischen Shell und Electron-App auseinander (gleiche Datei, Parallelbetrieb).
// grund: Ausloeser fuer die Log-Zeile. Der Vollbild-Zustand ging ERNEUT verloren, und
// window-state.json war tagelang unangetastet - ob die Speicherpfade ueberhaupt laufen,
// war aus dem Log nicht zu beantworten. Jede Speicherung hinterlaesst jetzt eine Spur.
static void saveWindowState(HWND h, const char* grund) {
    // Nie gezeigtes Fenster = nichts zu speichern. Eine Tray-only-Sitzung (Autostart
    // --minimized, Fenster nie geoeffnet) meldet showCmd=SW_SHOWNORMAL - ihr Speichern
    // beim Herunterfahren ueberschrieb das gute max=1 der Vorsitzung mit max=0. Genau
    // so ging der Vollbild-Zustand ueber Nacht verloren (Log 12.08: 21:56 geladen max=1,
    // 01:25 queryendsession max=0 sichtbar=0, 08:27 geladen max=0).
    if (!g_mainShownOnce) { bcLogStream(std::string("fensterzustand NICHT gespeichert (") + grund + "): Fenster in dieser Sitzung nie gezeigt"); return; }
    WINDOWPLACEMENT wp{ sizeof(wp) };
    if (!GetWindowPlacement(h, &wp)) return;
    RECT& r = wp.rcNormalPosition;
    UINT dpi = GetDpiForWindow(h); if (!dpi) dpi = 96;
    // Maximiert-Zustand auch dann erkennen, wenn das Fenster gerade MINIMIERT ist:
    // GetWindowPlacement liefert dann showCmd == SW_SHOWMINIMIZED, NICHT SW_SHOWMAXIMIZED -
    // ein maximiert-und-dann-minimiert abgelegtes Fenster wurde deshalb als "nicht maximiert"
    // gespeichert und kam nach dem Neustart als normales Fenster hoch (User-Befund).
    // Windows haelt die Wiederherstellungs-Absicht dafuer in WPF_RESTORETOMAXIMIZED bereit.
    // (Verstecktes Fenster ist UNKRITISCH: gemessen behaelt es showCmd=SW_SHOWMAXIMIZED
    // und IsZoomed - s. Selbsttest --test-fensterzustand.)
    bool maximized = wp.showCmd == SW_SHOWMAXIMIZED
                  || (wp.showCmd == SW_SHOWMINIMIZED && (wp.flags & WPF_RESTORETOMAXIMIZED) != 0);
    json s = { {"x", MulDiv(r.left, 96, dpi)}, {"y", MulDiv(r.top, 96, dpi)},
               {"width", MulDiv(r.right - r.left, 96, dpi)}, {"height", MulDiv(r.bottom - r.top, 96, dpi)},
               {"maximized", maximized} };
    bool ok = writeFile(windowStatePath(), s.dump(2));
    bcLogStream(std::string("fensterzustand gespeichert (") + grund + "): max=" + (maximized ? "1" : "0")
        + " showCmd=" + std::to_string(wp.showCmd) + " sichtbar=" + (IsWindowVisible(h) ? "1" : "0")
        + (ok ? "" : " SCHREIBFEHLER"));
}
// Speichern bei jeder ZUSTANDSAENDERUNG (entprellt), nicht erst beim Beenden. Der alte
// Ansatz hing komplett an WM_CLOSE/WM_ENDSESSION - lief keiner dieser Pfade (App nur im
// Tray versteckt, Prozess beim Ausschalten ohne Meldung beendet), blieb die Datei auf
// einem tagealten Stand und der Vollbild-Zustand ging beim naechsten Start verloren.
// So wie Electron es hielt: die Datei traegt immer den letzten wirklichen Zustand.
#define TIMER_WINSTATE 121
#define TIMER_FIRSTSETUP 122   // one-shot nach dem Start: Ersteinrichtung des Einzelprodukts (Mess-Dienst)
static void queueWindowStateSave() { SetTimer(g_hwnd, TIMER_WINSTATE, 800, nullptr); }
static void placeWebView(HWND h) {
    if (!g_controller) return;
    RECT rc; GetClientRect(h, &rc);
    if (!IsZoomed(h)) rc.top += GRIP_TOP;   // links/rechts/unten: unsichtbarer Windows-Rand ausserhalb der Client-Flaeche
    g_controller->put_Bounds(rc);
}

static LRESULT CALLBACK wndProcKern(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (g_wmTaskbarCreated && m == g_wmTaskbarCreated) {   // Explorer neu gestartet: Symbol neu anlegen
        bcLogStream(std::string("tray: TaskbarCreated - Symbol ") + (g_trayWanted ? "wird neu angelegt" : "nicht gewuenscht"));
        if (g_trayWanted) { g_trayOn = false; g_trayRetries = 0; createTray(); }
        return 0;
    }
    switch (m) {
    case WM_SHELL_OSDEDITBG: createOsdEditWindowJetzt(); return 0;
    case WM_SHELL_OSDEDITGONE:
        if (g_osdEdit) { bcLogStream("osd-edit: Fenster von aussen zerstoert -> Editor-Zustand beendet"); setOsdEditMode(false); }
        return 0;
    case WM_DISPLAYCHANGE:
        // Aufloesung/Hauptmonitor gewechselt: OSD-Fenster neu an der Ecke des (neuen) Hauptmonitors
        // ausrichten. Vorher blieb es an der alten Position/Groesse stehen, bis sich das Panel aenderte.
        if (g_osdEdit && g_osdEditHwnd) {
            RECT mon = osdMonitorRect();
            SetWindowPos(g_osdEditHwnd, HWND_TOPMOST, mon.left, mon.top, mon.right - mon.left, mon.bottom - mon.top - 1, SWP_NOACTIVATE);
        } else applyOsdWindowGeometry();
        return DefWindowProcW(h, m, w, l);
    case WM_SHELL_LAUNCHWAKE:
        // Spielprozess ist beendet (Exit-Wait): sofort pruefen statt aufs Polling-Raster
        // zu warten - HDR/Session-Ende folgen dadurch in ~1-3s statt ~6-12s.
        launchTick(); extWatchTick(); spielAktivPush();
        return 0;
    case WM_DEVICECHANGE:
        // Geraeteaenderung (Controller ein-/ausgeschaltet, Dongle-Ereignis): Probe-Durchlaeufe
        // fuer leere XInput-Plaetze vormerken - erster nach 750 ms ab der ERSTEN Meldung des
        // Schubs (Folge-Meldungen verlaengern die Frist NICHT mehr; frueher schob jede neue
        // Meldung +2 s -> Lumora reagierte erst mehrere Sekunden nach dem Einschalten). Findet
        // der erste Durchlauf nichts (Handshake lief noch), folgt in padPoll genau EIN
        // Nachversuch 2 s spaeter. Ausserhalb dessen bleiben leere Plaetze KOMPLETT
        // unangetastet (zyklisches Antasten war der Reconnect-Killer-Kontext).
        if (g_padProbesLeft.load() <= 0) { g_padProbeAt = GetTickCount64() + 400; g_padProbesLeft = 2; }
        break;   // weiter zu DefWindowProc (Broadcast normal behandeln lassen)
    case WM_NCCALCSIZE: {   // BEIDE wParam-Faelle behandeln: beim initialen Fensteraufbau kommt
        auto* pr = (RECT*)l;   // FALSE - unbehandelt blieb da die System-Titelleiste stehen (Start im Fenster-Modus)
        if (!IsZoomed(h)) {
            // Fenster-Modus: Windows den Standardrahmen berechnen lassen (unsichtbarer Groessenrand links/rechts/
            // unten bleibt Nicht-Client, Windows macht dort Hit-Test und Cursor selbst), dann die Titelleiste
            // entfernen, indem die Oberkante zurueckgesetzt wird. rgrc[0] bzw. der RECT liegen in beiden
            // wParam-Faellen am Anfang von l.
            LONG oben = pr->top;
            DefWindowProcW(h, m, w, l);
            pr->top = oben;
            return 0;
        }
        if (IsZoomed(h)) {
            // Maximiert schlaegt Windows das Fenster inklusive unsichtbarem Rahmen vor -
            // es ragt auf allen Seiten ueber die Arbeitsflaeche hinaus, unten also in die
            // Taskleiste. Frueher wurde hier pauschal SM_CXFRAME abgezogen; das sind
            // System-DPI-Werte und passen auf einem hochaufloesenden Monitor nicht genau,
            // weshalb ein Rest stehenblieb (gemessen: 18 px unter der Arbeitsflaeche).
            // Statt zu rechnen wird jetzt direkt auf die Arbeitsflaeche GESCHNITTEN -
            // das stimmt unabhaengig von Rahmenbreite, DPI und Taskleisten-Position.
            HMONITOR hm = MonitorFromWindow(h, MONITOR_DEFAULTTONEAREST);
            MONITORINFO mi{ sizeof(mi) };
            if (GetMonitorInfoW(hm, &mi)) {
                RECT wa = mi.rcWork;
                // Automatisch ausgeblendete Taskleiste verkleinert die Arbeitsflaeche
                // NICHT. Deckt ein Fenster ihre Kante vollstaendig ab, laesst sie sich
                // nicht mehr hervorholen - darum dort einen Pixel frei lassen.
                APPBARDATA ab{ sizeof(ab) };
                if ((SHAppBarMessage(ABM_GETSTATE, &ab) & ABS_AUTOHIDE) != 0) {
                    const UINT kanten[4] = { ABE_BOTTOM, ABE_TOP, ABE_LEFT, ABE_RIGHT };
                    for (UINT kante : kanten) {
                        APPBARDATA f{ sizeof(f) }; f.uEdge = kante; f.rc = mi.rcMonitor;
                        if (!SHAppBarMessage(ABM_GETAUTOHIDEBAREX, &f)) continue;
                        if (kante == ABE_BOTTOM) wa.bottom -= 1;
                        else if (kante == ABE_TOP) wa.top += 1;
                        else if (kante == ABE_LEFT) wa.left += 1;
                        else wa.right -= 1;
                    }
                }
                if (pr->left   < wa.left)   pr->left   = wa.left;
                if (pr->top    < wa.top)    pr->top    = wa.top;
                if (pr->right  > wa.right)  pr->right  = wa.right;
                if (pr->bottom > wa.bottom) pr->bottom = wa.bottom;
            }
        }
        return 0;
    }
    case WM_NCHITTEST: {   // Resize-Griffe auf dem Host-Randstreifen (der Rest gehoert dem WebView2)
        LRESULT def = DefWindowProcW(h, m, w, l);
        if (def != HTCLIENT || IsZoomed(h)) return def;
        // Links/rechts/unten liefert DefWindowProc schon HTLEFT/HTRIGHT/HTBOTTOM... (Nicht-Client-Rand).
        // Hier landet nur noch der obere Host-Streifen: Ecken so breit wie der Windows-Rand.
        POINT p{ GET_X_LPARAM(l), GET_Y_LPARAM(l) }; ScreenToClient(h, &p);
        RECT rc; GetClientRect(h, &rc);
        if (p.y >= GRIP_TOP) return HTCLIENT;
        UINT dpi = GetDpiForWindow(h); if (!dpi) dpi = 96;
        int ecke = GetSystemMetricsForDpi(SM_CXSIZEFRAME, dpi) + GetSystemMetricsForDpi(SM_CXPADDEDBORDER, dpi);
        if (p.x < ecke) return HTTOPLEFT;
        if (p.x >= rc.right - ecke) return HTTOPRIGHT;
        return HTTOP;
    }
    case WM_GETMINMAXINFO: {   // wie Electron: minWidth 700 / minHeight 500 (DPI-skaliert)
        auto* mmi = (MINMAXINFO*)l;
        UINT dpi = GetDpiForWindow(h); if (!dpi) dpi = 96;
        mmi->ptMinTrackSize.x = MulDiv(700, dpi, 96);
        mmi->ptMinTrackSize.y = MulDiv(500, dpi, 96);
        // Die maximierte Groesse wird NICHT hier begrenzt: Windows legt den unsichtbaren
        // Rahmen um die Vorgabe herum, das Fenster ragt dann trotzdem hinaus (gemessen).
        // Zugeschnitten wird darum in WM_NCCALCSIZE, wo die Client-Flaeche entsteht.
        return 0;
    }
    case WM_SIZE:
        placeWebView(h);
        if (g_webview) {   // UI wechselt damit das Maximieren-/Wiederherstellen-Icon
            if (w == SIZE_MAXIMIZED) sendToUi("window-maximized", nullptr);
            else if (w == SIZE_RESTORED) sendToUi("window-unmaximized", nullptr);
        }
        // Maximieren/Wiederherstellen sofort (entprellt) festhalten - nur bei sichtbarem
        // Fenster: das programmatische SW_HIDE/SW_SHOW des Tray-Wegs soll keine
        // Schreibvorgaenge ausloesen, eine echte Zustandsaenderung ist das nicht.
        if ((w == SIZE_MAXIMIZED || w == SIZE_RESTORED) && IsWindowVisible(h)) queueWindowStateSave();
        return 0;
    case WM_EXITSIZEMOVE:
        // Ende von Ziehen/Groessenaendern per Maus: neue Lage/Groesse festhalten.
        queueWindowStateSave();
        return 0;
    case WM_SETFOCUS:
        // Fenster-Fokus IMMER ins WebView2 weiterreichen: Chromium liefert Gamepad-Input
        // nur bei Dokument-Fokus. Deckt App-Start + spaeter eingeschaltete Controller ab
        // (der Hotkey-Pfad macht es zusaetzlich selbst in showMainWindow).
        if (g_controller) g_controller->MoveFocus(COREWEBVIEW2_MOVE_FOCUS_REASON_PROGRAMMATIC);
        return 0;
    case WM_SHELL_STREAMTIMER:   // Worker-Wunsch: Stream-/Gruppen-Timer setzen (lParam ms) bzw. loeschen (0) - nur hier auf dem UI-Thread
        if (w == TIMER_GROUP || w == TIMER_WATCH || w == TIMER_IPWATCH || w == TIMER_VIEWER || w == TIMER_ADAPT) {
            if (l > 0) SetTimer(h, (UINT_PTR)w, (UINT)l, nullptr); else KillTimer(h, (UINT_PTR)w);
        }
        return 0;
    case WM_SHELL_HINWEIS: { std::unique_ptr<Hinweis> hw((Hinweis*)l); if (hw) hinweisZeigen(*hw); return 0; }
    case WM_SHELL_DOORSYNC:
        createDoormanWindow();
        bcSyncDoorman();
        return 0;
    case WM_SHELL_REPLY: {   // fertige Worker-Antwort im UI-Thread an das WebView2 posten
        auto* s = (std::wstring*)l;
        if (s) { if (g_webview) g_webview->PostWebMessageAsJson(s->c_str()); delete s; }
        return 0;
    }
    case WM_TIMER:
        if (w == TIMER_WINSTATE) { KillTimer(h, TIMER_WINSTATE); saveWindowState(h, "aenderung"); return 0; }
        if (w == TIMER_TRAYRETRY) { KillTimer(h, TIMER_TRAYRETRY); if (g_trayWanted && !g_trayOn) createTray(); return 0; }
        if (w == TIMER_LAUNCH) { launchTick(); spielAktivPush(); return 0; }
        if (w == TIMER_EXTWATCH) { extWatchTick(); spielAktivPush(); return 0; }
        if (w == TIMER_NETSTAT) { netStatTick(); return 0; }
        if (w == TIMER_VIEWER) { bcViewerTick(); return 0; }
        if (w == TIMER_ADAPT) { bcAdaptTick(); return 0; }
        if (w == TIMER_IPWATCH) { bcIpWatchTick(); return 0; }
        if (w == TIMER_COLDLINK) { KillTimer(h, TIMER_COLDLINK); if (!g_coldDeepLink.empty()) { handleDeepLink(g_coldDeepLink); g_coldDeepLink.clear(); } return 0; }
        if (w == TIMER_OSDPRELOAD) { KillTimer(h, TIMER_OSDPRELOAD); if (moduleActive(loadSettings(), "osd")) { createOsdWindow(); sensorsInit(); } return 0; }
        if (w == TIMER_OSDPROFZEIGEN) {   // Profil-Hotkey-Einblendung vorbei
            KillTimer(h, TIMER_OSDPROFZEIGEN);
            if (g_osdPreview) { g_osdPreview = false; KillTimer(h, TIMER_OSDPREVIEWWD); syncOsdVisibility(); }
            return 0;
        }
        if (w == TIMER_OSDPREVIEWWD) {   // Vorschau haengt (Reiter hat das Ende nie geschickt) -> selbst beenden
            KillTimer(h, TIMER_OSDPREVIEWWD);
            if (g_osdPreview) { bcLogStream("osd-preview: Watchdog - Vorschau nach 15 s ohne Ende zurueckgenommen"); g_osdPreview = false; syncOsdVisibility(); }
            return 0;
        }
        if (w == TIMER_FIRSTSETUP) {   // StutterHunter-Erstinstallation: Mess-Dienst jetzt einrichten (Dialog + eine UAC-Abfrage)
            KillTimer(h, TIMER_FIRSTSETUP);
            std::lock_guard<std::recursive_mutex> srmw(g_settingsRmwMx);   // Lesen-Aendern-Schreiben serialisieren
            json s = loadSettings();
            if (jv(s, "analyzeSetupPending", false)) { s.erase("analyzeSetupPending"); writeFile(settingsPath(), s.dump(2)); if (moduleActive(s, "stutter")) ensureAnalyzeSetup(); }
            return 0;
        }   // WebView2 + PDH-Sensoren vorwaermen (Fenster bleibt versteckt) -> erster OSD-Show ist sofort
        if (w == TIMER_OSDHIDE) { KillTimer(h, TIMER_OSDHIDE); if (g_osdHwnd) ShowWindow(g_osdHwnd, SW_HIDE); return 0; }   // nach dem DComp-Ausblenden verstecken
        if (w == TIMER_SRCWATCH) { srcWatchTick(); return 0; }
        if (w == TIMER_ZERT) {
            SetTimer(h, TIMER_ZERT, 3600000, nullptr);
            std::string v4; if (bcActive()) { BC_LOCK; v4 = g_bcLastRawV4; }
            bcZertAufraeumenStart(v4); return 0;
        }
        if (w == TIMER_ANALYZE) { analyzeTick(); return 0; }   // Ruckler-Blackbox: Heartbeat/Tail/Status
        if (w == TIMER_BCAPPLY) {   // Einstellungen live uebernehmen - im Worker (Helfer-Neustart blockierte sonst das Fenster)
            KillTimer(h, TIMER_BCAPPLY);
            if (bcActive()) {
                unsigned gen = g_bcGen.load();
                fadenStart([gen]() {
                    try {
                        std::lock_guard<std::recursive_mutex> life(g_bcLifeRMx);   // nie parallel zu Start/Stopp
                        if (g_bcGen.load() != gen || !bcActive()) return;
                        // Wechsel zu/von OBS geht nicht im laufenden Stream (anderer Eingang, andere Bedienung): beenden.
                        if (obsQuelle(loadSettings()) != g_bcObs) { bcLogStream("bcapply: Quelle zu/von OBS gewechselt -> Stream beendet"); bcSetCopyPending(""); bcStopCore(false); return; }
                        // Encoder aus den Einstellungen neu bestimmen (vorher blieb der beim Start gewaehlte
                        // stehen - ein Encoder-Wechsel wirkte erst beim naechsten Stream)
                        std::string enc = g_bcObs ? "obs" : bcShellEncoder();
                        if (!bcSetIfGen(gen, { {"encoder", enc} })) return;
                        bcApplyCfg(bcStreamCfg(enc));
                    } catch (...) { bcLogStream("bcapply: Ausnahme abgefangen"); }
                }).detach();
            }
            return 0;
        }
        // (TIMER_XINPUT entfaellt: der Hotkey-Poll laeuft jetzt im eigenen Thread, siehe startHotkeyPollThread)
        if (w == TIMER_REFOCUS) {   // Fokus nach dem asynchronen Vordergrund-Wechsel nochmal ins WebView (Gamepad ohne Mausklick)
            KillTimer(h, TIMER_REFOCUS);
            if (g_controller && IsWindowVisible(g_hwnd) && !IsIconic(g_hwnd)) {
                if (GetForegroundWindow() != g_hwnd) forceForeground(g_hwnd);
                g_controller->MoveFocus(COREWEBVIEW2_MOVE_FOCUS_REASON_PROGRAMMATIC);
            }
            return 0;
        }
        if (w == TIMER_LANPUSH) {   // im LAN entdeckte Gruppen an die UI (veraltete raus)
            json arr = json::array();
            for (auto& [code, name] : lulan::groups()) arr.push_back({ {"code", code}, {"name", name} });
            sendToUi("lan-groups", arr);
            return 0;
        }
        if (w == TIMER_OSDDATA) { osdDataTick(); return 0; }
        if (w == TIMER_OSDFPS) { osdFpsTick(); return 0; }
        if (w == TIMER_GROUP) { groupTickGuarded(); return 0; }   // Heartbeat im Worker (Netz, 8s-Timeout) - nie doppelt
        if (w == TIMER_WATCH) {   // Einzelstream-Registrierung auffrischen (nie doppelt)
            static std::atomic<bool> busy{ false };
            if (bcHasWatchCode() && !busy.exchange(true))
                fadenStart([]() { try { bcRoomSyncSelf(); } catch (...) {} busy = false; }).detach();
            return 0;
        }
        break;
    case WM_SHELL_UPDATEBALLOON: notifyUpdateAvailable(); return 0;   // vom Update-Thread angestossen (UI-Thread)
    case WM_HOTKEY_CMD:   // vom Hotkey-Poll-Thread gepostet -> die (teure) Aktion laeuft hier auf dem UI-Thread
        switch (w) {
            case HKC_MAIN:    toggleMainWindow(); break;
            // OSD-Hotkeys nur mit aktivem PlainOSD-Modul (wie HKC_PROF) - sonst oeffnete z. B. ein reiner
            // StreamToFriend-Nutzer per Alt+Shift+O den Editor samt Einrichtungsdialog mit UAC-Abfrage.
            // Ein offener Editor laesst sich immer schliessen.
            case HKC_OSD:     if (moduleActive(loadSettings(), "osd")) toggleOsdSetting(); break;
            case HKC_OSDEDIT: if (g_osdEdit || moduleActive(loadSettings(), "osd")) setOsdEditMode(!g_osdEdit); break;
            case HKC_AB:      if (moduleActive(loadSettings(), "osd")) lurtss::toggleAbOsd(); break;
            case HKC_STREAM:  doStreamHotkey((HWND)l); break;
            case HKC_MIC:     micStummUm(true); break;   // ohne laufenden Stream wirkungslos
            case HKC_PROF:    if (moduleActive(loadSettings(), "osd")) opNaechstes(1, true); break;   // Modul aus = wirkungslos
            case HKC_ANALYZE: if (moduleActive(loadSettings(), "stutter")) analyzeToggle(); break;   // Modul aus = Hotkey wirkungslos
        }
        return 0;
    case WM_SHELL_TRAY:
        if (LOWORD(l) == NIN_BALLOONUSERCLICK) {
            showMainWindow();
            // Update-Balloon geklickt -> Fenster ist jetzt sichtbar und die WebView bereit: die
            // Update-Meldung FRISCH ausliefern (der Erst-Versand beim Check kann verpufft sein, wenn
            // der Renderer da noch lud). Sonst: Portfreigabe-Balloon -> Anleitung oeffnen.
            if (g_updateBalloonPending) {
                g_updateBalloonPending = false;
                deliverPendingUpdate();   // Installer-Dialog ODER Neustart-Angebot - je nach gemerktem Kanal
            } else sendToUi("show-forward-help", nullptr);
            return 0;
        }
        if (LOWORD(l) == WM_LBUTTONUP) { toggleMainWindow(); return 0; }
        if (LOWORD(l) == WM_RBUTTONUP) {
            HMENU menu = CreatePopupMenu();
            AppendMenuW(menu, MF_STRING, 1, zs(L"Öffnen", L"Open"));
            AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
            AppendMenuW(menu, MF_STRING, 2, zs(L"Beenden", L"Quit"));
            POINT pt; GetCursorPos(&pt);
            SetForegroundWindow(h);   // Pflicht, sonst schliesst das Menue nicht (MS-Doku)
            int cmd = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_NONOTIFY, pt.x, pt.y, 0, h, nullptr);
            DestroyMenu(menu);
            if (cmd == 1) showMainWindow();
            else if (cmd == 2) { g_quitting = true; PostMessageW(h, WM_CLOSE, 0, 0); }
            return 0;
        }
        return 0;
    case WM_HOTKEY:
        if (w == HK_TOGGLE) { toggleMainWindow(); return 0; }
        if (w == HK_OSD) { if (moduleActive(loadSettings(), "osd")) toggleOsdSetting(); return 0; }   // nur mit PlainOSD-Modul (s. WM_HOTKEY_CMD)
        if (w == HK_OSDEDIT) { if (g_osdEdit || moduleActive(loadSettings(), "osd")) setOsdEditMode(!g_osdEdit); return 0; }
        if (w == HK_OSDAB) { if (moduleActive(loadSettings(), "osd")) lurtss::toggleAbOsd(); return 0; }   // Alt+B: Afterburner-OSD (RTSS) toggeln
        break;
    case WM_COPYDATA: {   // Zweitinstanz reicht ihre Kommandozeile durch (Deep-Link/Fokus)
        auto* cds = (COPYDATASTRUCT*)l;
        std::string arg = cds && cds->lpData ? std::string((const char*)cds->lpData, cds->cbData) : "";
        size_t dl = arg.find("ktoolz://"); if (dl == std::string::npos) dl = arg.find("lumora://");   // lumora:// = bereits verschickte Einladungen
        if (dl != std::string::npos) handleDeepLink(arg.substr(dl));
        else {
            size_t mp = arg.find("--mode=");   // Startmenue-Eintrag eines Werkzeugs bei laufender App
            if (mp != std::string::npos) { std::string m = arg.substr(mp + 7); m = m.substr(0, m.find(' ')); if (moduleDef(m)) sendToUi("start-mode", m); }
            if (arg.find("--minimized") == std::string::npos) showMainWindow();   // wie Electron: --minimized-Zweitstart holt NICHT nach vorne
        }
        return TRUE;
    }
    case WM_QUERYENDSESSION:
        // Windows-Neustart/Abmelden/Herunterfahren: WM_CLOSE kommt hier NICHT zuverlaessig -
        // der Prozess kann nach kurzer Frist zwangsbeendet werden, ohne den normalen
        // Schliessen-Pfad zu durchlaufen. Genau das liess die Fenstergroesse/-position nach
        // einem echten Neustart verloren gehen (saveWindowState() hing bisher AUSSCHLIESSLICH
        // an WM_CLOSE). Hier sofort sichern, bevor Windows den Prozess beendet.
        saveWindowState(h, "queryendsession");
        { std::lock_guard<std::mutex> lk(g_launchMx); persistRunningSessions(true); }   // laufende Spielzeit sichern
        return TRUE;   // Beenden zulassen
    case WM_ENDSESSION:
        // Zur Sicherheit erneut sichern (falls die Sitzung erst hier tatsaechlich endet) -
        // schreibt nur dieselbe Datei neu, kein Risiko.
        if (w) saveWindowState(h, "endsession");
        return 0;
    case WM_CLOSE:
        if (jv(loadSettings(), "minimizeToTray", false) && !g_quitting) { osdPreviewData(false); ShowWindow(h, SW_HIDE); return 0; }   // in den Infobereich statt beenden; Reiter-Vorschau braucht keine Daten mehr
        // App-Ende: Stream stoppen (Router-Abbau + Abmeldung der Teilen-URL synchron mit kurzem
        // Zeitlimit - der abgekoppelte Thread wurde vorher vom Prozessende abgeschnitten) und die
        // Gruppe verlassen (ebenso, hoechstens 2 s - vorher bis zu 8 s Einfrieren ODER gar nicht).
        micTestStopp();
        if (bcActive()) stopBroadcast(true);
        if (groupIsActive()) groupLeave(true, 2000);
        destroyTray();
        // Werkbank-Fenster mit abraeumen (WM_CLOSE dort versteckt nur)
        if (g_wbCtrl) g_wbCtrl->Close();
        g_wbWv = nullptr; g_wbCtrl = nullptr;
        if (g_wbHwnd) { DestroyWindow(g_wbHwnd); g_wbHwnd = nullptr; }
        { std::lock_guard<std::mutex> lk(g_launchMx); persistRunningSessions(true); }   // laufende Spielzeit fuer den naechsten Start sichern
        saveWindowState(h, "beenden"); DestroyWindow(h); return 0;
    case WM_DESTROY: PostQuitMessage(0); return 0;
    }
    return DefWindowProcW(h, m, w, l);
}
// Fangnetz: die Fensterprozedur laeuft ohne umgebendes try/catch; eine C++-Ausnahme aus einem
// Timer oder einer Nachricht beendete frueher die ganze App (Pruefbericht 09.12., L1). Jetzt wird
// sie protokolliert und nur diese eine Nachricht verworfen.
static LRESULT CALLBACK wndProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    try { return wndProcKern(h, m, w, l); }
    catch (const std::exception& ex) { bcLogStream("wndProc: Ausnahme abgefangen (msg=" + std::to_string(m) + ", w=" + std::to_string((unsigned long long)w) + "): " + ex.what()); }
    catch (...) { bcLogStream("wndProc: unbekannte Ausnahme abgefangen (msg=" + std::to_string(m) + ")"); }
    return 0;
}

int WINAPI wWinMain(HINSTANCE hInst, HINSTANCE, LPWSTR, int nShow) {
    // BROKER-MODI (elevated, via geplante Aufgabe, KEIN Fenster): PresentMon-FPS bzw.
    // PawnIO-Sensoren sammeln und ins Shared Memory schreiben (wie Electrons Lumora.exe
    // --fps-broker/--sensor-broker). Muss VOR jeder Fenster-/COM-Init laufen.
    {
        int ac = 0; LPWSTR* av = CommandLineToArgvW(GetCommandLineW(), &ac);
        wchar_t exe[MAX_PATH] = {}; GetModuleFileNameW(nullptr, exe, MAX_PATH);
        std::wstring bd = exe; bd = bd.substr(0, bd.find_last_of(L'\\')) + L"\\bin";
        if (GetFileAttributesW((bd + L"\\PresentMon.exe").c_str()) == INVALID_FILE_ATTRIBUTES) bd = bd.substr(0, bd.find_last_of(L'\\'));   // Dev: exe-Ordner
        // Geschuetzte Broker-Kopie (broker_copy.h): DLLs nur aus System32 (eine fremde DLL im
        // exe-Ordner wurde sonst mit Adminrechten geladen) und Selbstaktualisierung aus der
        // installierten exe (--quelle), nur bei gleicher gueltiger Signatur.
        for (int i = 1; i < ac; ++i) if (wcscmp(av[i], L"--fps-broker") == 0 || wcscmp(av[i], L"--sensor-broker") == 0 || wcscmp(av[i], L"--analyze-broker") == 0) {
            SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_SYSTEM32);
            std::wstring quelle;
            for (int k = 1; k + 1 < ac; ++k) if (wcscmp(av[k], L"--quelle") == 0) quelle = av[k + 1];
            std::string log;
            bool neuGestartet = lucopy::selfUpdate(quelle, log);
            if (!log.empty() && lucopy::inProtectedRoot(exe)) {   // Protokoll im geschuetzten Ordner (klein gehalten)
                std::wstring lp = std::wstring(exe).substr(0, std::wstring(exe).find_last_of(L'\\')) + L"\\broker.log";
                WIN32_FILE_ATTRIBUTE_DATA fa{};
                bool gross = GetFileAttributesExW(lp.c_str(), GetFileExInfoStandard, &fa) && fa.nFileSizeLow > 65536;
                FILE* lf = nullptr; _wfopen_s(&lf, lp.c_str(), gross ? L"w" : L"a");
                if (lf) { SYSTEMTIME t; GetLocalTime(&t); fprintf(lf, "%04d-%02d-%02d %02d:%02d:%02d %ls: %s\n", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond, av[i], log.c_str()); fclose(lf); }
            }
            if (neuGestartet) { LocalFree(av); return 0; }
            break;
        }
        for (int i = 1; i < ac; ++i) {
            if (wcscmp(av[i], L"--fps-broker") == 0) { WSADATA w; WSAStartup(MAKEWORD(2, 2), &w); return lubroker::runFpsBroker(bd); }
            if (wcscmp(av[i], L"--sensor-broker") == 0) return lubroker::runSensorBroker(bd);   // PawnIO CPU-Temp/-Power
            // Prototyp-/Diagnosemodus der Ruckler-Blackbox: 5 s Kernel-ETW mitschneiden und
            // Aggregate ausgeben (Konsole + %TEMP%\lumora-analyze-dump.txt). Elevated noetig.
            if (wcscmp(av[i], L"--analyze-dump") == 0) return lubroker::runAnalyzeDump();
            // Mess-Broker der Ruckler-Blackbox (geplante Aufgabe K-Toolz-Analyze, elevated)
            if (wcscmp(av[i], L"--analyze-broker") == 0) return lubroker::runAnalyzeBroker();
        }
    }
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    // Explizite App-Identitaet (Electron tat das per app.setAppUserModelId('com.lumora.app')).
    // Ohne sie leitet Windows die Identitaet aus dem Prozess ab: Taskleisten-Gruppierung,
    // Anheften und die Zuordnung der Infobereich-/Toast-Meldungen zu "Lumora" sind dann
    // unzuverlaessig. Gleiche ID wie die Electron-Version, damit ein angehefteter Eintrag
    // beim Umstieg erhalten bleibt.
    SetCurrentProcessExplicitAppUserModelID(L"com.lumora.app");
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);   // COM (FileDialogs, WebView2) - GUI-Thread = STA
    Gdiplus::GdiplusStartupInput gsi; ULONG_PTR gtok = 0; Gdiplus::GdiplusStartup(&gtok, &gsi, nullptr);   // Datei-Icons (PNG)
    { WSADATA wsa; WSAStartup(MAKEWORD(2, 2), &wsa); }   // Sockets frueh (bcLanIp/mtx-Probe/SSDP laufen VOR dem HTTP-Server)
    // Neustart nach Komponenten-Update (--restart-wait <pid>): ERST auf das Ende der
    // Vorgaengerinstanz warten, DANN die Einzelinstanz-Pruefung. Ohne das verliert der
    // Nachfolger das Rennen gegen das (langsame) Herunterfahren des Vorgaengers, sieht die
    // Sperre noch belegt und beendet sich sofort - danach laeuft gar nichts mehr.
    // Muss VOR CreateMutexW stehen; eigenes CommandLineToArgvW, weil argv erst weiter
    // unten geparst wird.
    {
        int rac = 0; LPWSTR* rav = CommandLineToArgvW(GetCommandLineW(), &rac);
        if (rav) {
            for (int i = 1; i + 1 < rac; ++i) {
                if (wcscmp(rav[i], L"--restart-wait") != 0) continue;
                DWORD pid = (DWORD)_wtoi(rav[i + 1]);
                if (!pid) break;
                HANDLE prev = OpenProcess(SYNCHRONIZE, FALSE, pid);
                if (prev) { WaitForSingleObject(prev, 15000); CloseHandle(prev); }   // Deckel gegen einen haengenden Vorgaenger
                break;
            }
            LocalFree(rav);
        }
    }
    // Single-Instance (wie Electron requestSingleInstanceLock): Zweitstart reicht seine
    // Kommandozeile per WM_COPYDATA an die erste Instanz durch (Deep-Link/Fokus) und endet.
    // AUSNAHME --test-*: Selbsttests duerfen nie an eine laufende Instanz weiterleiten -
    // sonst "besteht" der Test scheinbar (Exit 0), ohne je gelaufen zu sein (real passiert:
    // --test-runcapture lief bei offenem Lumora ins Leere, keine Ergebnisdatei).
    bool isTestRun = false;
    { int tac = 0; LPWSTR* tav = CommandLineToArgvW(GetCommandLineW(), &tac);
      if (tav) { for (int i = 1; i < tac; ++i) if (wcsncmp(tav[i], L"--test-", 7) == 0) { isTestRun = true; break; } LocalFree(tav); } }
    HANDLE mutex = isTestRun ? nullptr : CreateMutexW(nullptr, TRUE, L"Local\\KToolzSingleton");
    if (!isTestRun && GetLastError() == ERROR_ALREADY_EXISTS) {
        HWND other = FindWindowW(L"KToolzShell", nullptr);
        if (other) {
            std::string cmd; int ac = 0; LPWSTR* av = CommandLineToArgvW(GetCommandLineW(), &ac);
            for (int i = 1; i < ac; ++i) { if (i > 1) cmd += " "; int n = WideCharToMultiByte(CP_UTF8, 0, av[i], -1, nullptr, 0, nullptr, nullptr); std::string a(n ? n - 1 : 0, 0); WideCharToMultiByte(CP_UTF8, 0, av[i], -1, &a[0], n, nullptr, nullptr); cmd += a; }
            COPYDATASTRUCT cds{ 1, (DWORD)cmd.size(), (void*)cmd.data() };
            SendMessageW(other, WM_COPYDATA, 0, (LPARAM)&cds);
        }
        return 0;
    }
    if (!isTestRun) migrateDataDir();   // einmalig %APPDATA%\lumora -> %APPDATA%\K-Toolz (vor jedem Lesen der Einstellungen)
    // Erstinstallation erkennen, BEVOR irgendetwas Einstellungen schreibt: dann gibt es keine
    // "Was ist neu"-Uebersicht (siehe whatsNewState), nur nach einem echten Update.
    if (!isTestRun) g_ohneEinstellungenGestartet = GetFileAttributesW(settingsPath().c_str()) == INVALID_FILE_ATTRIBUTES;
    // App-Ordner (index.html) finden: --appdir > aktuelles Verzeichnis > exe-Ordner >
    // von dort aufwaerts (Doppelklick aus build/Release im Quellbaum). Im spaeteren
    // Installer liegt das UI direkt neben der exe - dann greift Stufe 3 sofort.
    int argc = 0; LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    // Selbsttest ohne UI: Settings laden + Merge IN-MEMORY (echte Datei bleibt unberuehrt),
    // Ergebnis nach %TEMP%\lumora-shell-test.txt - automatisierte Verifikation des Dispatchers.
    for (int i = 1; i < argc; ++i) if (wcscmp(argv[i], L"--test-sensors") == 0) {
        // Sensor-Teil 1 am echten System: 2 Samples (Delta-Zaehler), dann Werte.
        sensorsInit(); shmOpen(g_fpsShm, "Local\\KToolzOSDFps"); shmOpen(g_senseShm, "Local\\KToolzOSDSense"); brokersEnsure();
        PdhCollectQueryData(g_pdhQ); Sleep(1100);
        for (int w = 0; w < 8; ++w) { shmWriteApp(g_fpsShm, 1); shmWriteApp(g_senseShm, 1); Sleep(1000); }   // Broker hochkommen lassen
        PdhCollectQueryData(g_pdhQ);   // FRISCHES Sample direkt vor dem Lesen (wie osdDataTick)
        json cpu = readCpuNative(), gpu = readGpuNative();
        json fps = readBrokerFps(), sense = readSenseCpu();
        for (int w = 0; w < 12 && fps.is_null(); ++w) { Sleep(1000); shmWriteApp(g_fpsShm, 1); shmWriteApp(g_senseShm, 1); fps = readBrokerFps(); if (sense.is_null()) sense = readSenseCpu(); }
        FpsShmFull rawF{}; bool rOk = shmRead(g_fpsShm, rawF);
        std::string s = "cpu=" + cpu.dump() + "\ngpu=" + gpu.dump() + "\nfps=" + fps.dump() + " sense=" + sense.dump() +
            "\nshm: h=" + std::to_string(g_fpsShm.h != nullptr) + " read=" + std::to_string(rOk) + " gle=" + std::to_string(GetLastError()) +
            " magic=" + std::to_string(rawF.magic) + " brokerTick=" + std::to_string(rawF.brokerTick) + " fps=" + std::to_string(rawF.fps) + " tick=" + std::to_string(GetTickCount()) + "\n";
        wchar_t tmp[MAX_PATH] = {}; GetEnvironmentVariableW(L"TEMP", tmp, MAX_PATH);
        writeFile(std::wstring(tmp) + L"\\k-toolz-test.txt", s);
        return 0;
    }
    for (int i = 1; i < argc; ++i) if (wcscmp(argv[i], L"--test-conn") == 0) {
        // Verbindungstest am ECHTEN Anschluss (STUN + UPnP-Proben + IPv6-Pinhole).
        json r = runConnectivityTest();
        std::string s = "verdict=" + jv(r, "verdict", "?") + " ip=" + jv(r, "publicIp", "?") + "\n";
        for (auto& st : jv(r, "steps", json::array()))
            s += "  [" + jv(st, "state", "?") + "] " + jv(st, "label", "?") + ": " + jv(st, "detail", "").substr(0, 90) + "\n";
        wchar_t tmp[MAX_PATH] = {}; GetEnvironmentVariableW(L"TEMP", tmp, MAX_PATH);
        writeFile(std::wstring(tmp) + L"\\k-toolz-test.txt", s);
        return 0;
    }
    for (int i = 1; i < argc; ++i) if (wcscmp(argv[i], L"--test-doorman") == 0) {
        // HMAC gegen den bekannten RFC-Testvektor + Gate-Logik pruefen. Einzigartige vid je
        // Lauf; der ban-Eintrag wird am Ende wieder aus den ECHTEN Settings entfernt.
        std::string testVid = "testvid" + std::to_string(GetTickCount64());   // nur [a-zA-Z0-9] (Schnittstelle vid)
        std::string mac = hmacSha256Hex("key", "The quick brown fox jumps over the lazy dog");
        bool macOk = mac == "f7bc83f430538424b13298e6aa6fb143ef4d59a14946175997479dbc2d1a3cd8";
        std::string a1, a2, a2b, a3, a3b, a4;                // Art je Schritt (Grundlage der Protokollzeilen)
        std::string g1 = bcApproveGate(testVid, "", &a1);        // ohne Name -> pending, KEIN Eintrag
        std::string g2 = bcApproveGate(testVid, "Testgast", &a2); // mit Name -> pending + Anfrage
        bcApproveGate(testVid, "Testgast", &a2b);                 // Wiederholung derselben Anfrage
        json dec = handleChannel("doorman-decide", json::array({ testVid, "allow" }));
        std::string g3 = bcApproveGate(testVid, "Testgast", &a3); // nach allow -> granted
        bcApproveGate(testVid, "Testgast", &a3b);                 // spaetere Verbindung desselben Zuschauers
        json dec2 = handleChannel("doorman-decide", json::array({ testVid, "ban" }));
        std::string g4 = bcApproveGate(testVid, "Testgast", &a4); // nach ban -> banned
        for (const std::string& a : { a1, a1, a2, a2b, a3, a3b, a4, a4 }) bcTuerLog(testVid, a);   // Zeilen landen im Stream-Protokoll (Wiederholungen nur einmal)
        bool artOk = a1 == "wartet-ohne-namen" && a2 == "wartet-neu" && a2b == "wartet" && a3.rfind("freigegeben:", 0) == 0 && a3b == "schon-freigegeben" && a4 == "gesperrt";
        handleChannel("doorman-remove", json::array({ "banned", testVid }));   // Settings sauber hinterlassen
        // Signatur v2 mit eigenem Schluessel (ohne laufenden Stream: g_accessKey direkt setzen)
        { BC_LOCK; g_accessKey = "0123456789abcdef0123456789abcdef"; }
        std::string ts = std::to_string((long long)time(nullptr) + (g_srvTimeKnown ? g_srvTimeOffset.load() : 0));
        std::string nm = "G\xC3\xA4st+1", sdp = "v=0";
        std::string sig2 = hmacSha256Hex("0123456789abcdef0123456789abcdef", sdp + "|" + ts + "|abc123|" + nm);
        bool sOk = bcVerifyDoormanSig(sdp, sig2, ts, "abc123", nm);
        bool sVidX = !bcVerifyDoormanSig(sdp, sig2, ts, "abc124", nm);      // vid getauscht -> ungueltig
        bool sNameX = !bcVerifyDoormanSig(sdp, sig2, ts, "abc123", "Gast"); // Name getauscht -> ungueltig
        bool sAlt = !bcVerifyDoormanSig(sdp, sig2, std::to_string(atoll(ts.c_str()) - 600), "abc123", nm);   // veraltet
        // Zutritt je Nachweis: Gruppenschluessel -> ohne Einzelfreigabe, Einzelstream-Schluessel -> Einzelfreigabe
        std::string gk = "fedcba9876543210fedcba9876543210", zg; bool zGrp = false;
        auto sigMit = [&](const std::string& key, const std::string& v, const std::string& n) { return hmacSha256Hex(key, sdp + "|" + ts + "|" + v + "|" + n); };
        std::string vidZ = testVid + "z";
        bool zOhneGruppe = bcZutrittPruefen(sdp, sigMit(gk, "", ""), ts, "", "", zg, zGrp) == 401 && !zGrp;   // keine Gruppe aktiv -> Gruppenschluessel gilt nicht
        { GROUP_LOCK; g_group = { {"code", "ABCDEF"}, {"members", json::array()}, {"relayFails", 0} }; }
        { BC_LOCK; g_groupKey = gk; }
        bool zGruppe = bcZutrittPruefen(sdp, sigMit(gk, "", ""), ts, "", "", zg, zGrp) == 0 && zGrp;           // Gruppenraum, ohne Kennung und Namen
        bool zGruppeVid = bcZutrittPruefen(sdp, sigMit(gk, vidZ, "Gast"), ts, vidZ, "Gast", zg, zGrp) == 0 && zGrp;
        bool zEinzel = bcZutrittPruefen(sdp, sigMit("0123456789abcdef0123456789abcdef", vidZ, ""), ts, vidZ, "", zg, zGrp) == 403 && zg == "pending" && !zGrp;   // Einzellink bleibt bei der Einzelfreigabe
        bool zFremd = bcZutrittPruefen(sdp, sigMit("00000000000000000000000000000000", vidZ, "Gast"), ts, vidZ, "Gast", zg, zGrp) == 401 && zg == "unauthorized";
        bool zTausch = bcZutrittPruefen(sdp, sigMit(gk, vidZ, "Gast"), ts, vidZ + "x", "Gast", zg, zGrp) == 401;   // Kennung nach dem Signieren getauscht
        handleChannel("doorman-decide", json::array({ vidZ, "ban" }));
        bool zGesperrt = bcZutrittPruefen(sdp, sigMit(gk, vidZ, "Gast"), ts, vidZ, "Gast", zg, zGrp) == 403 && zg == "banned";   // dauerhaft gesperrt -> auch ueber die Gruppe draussen
        handleChannel("doorman-remove", json::array({ "banned", vidZ }));
        { GROUP_LOCK; g_group = nullptr; }
        bool zEintrag = groupSelfEntry(true).value("vk", "") == gk && groupSelfEntry(false).value("vk", "") == "0123456789abcdef0123456789abcdef";   // je Raum der eigene Schluessel
        groupKeyWeg();
        bool zNachEnde = bcZutrittPruefen(sdp, sigMit(gk, "", ""), ts, "", "", zg, zGrp) == 401;
        { BC_LOCK; g_accessKey.clear(); }
        bool dec1 = urlDecode("G%C3%A4st+1") == nm;                          // '+' bleibt '+'
        bool vidOk = vidGueltig("abc123") && !vidGueltig("a-b") && !vidGueltig("") && !vidGueltig(std::string(33, 'a'));
        std::string lang(30, 'x'); lang += "\xC3\xA4";
        bool k1 = utf8Kuerzen(std::string(23, 'x') + "\xC3\xA4\xC3\xB6", 24) == std::string(23, 'x') + "\xC3\xA4";   // Umlaut an der Grenze bleibt ganz
        bool k2 = utf8Kuerzen("a\xC3", 24) == "a" && utf8Kuerzen("a\nb", 24) == "ab" && utf8Kuerzen(lang, 24).size() == 24;
        bool jd = !jdump(json(std::string("\xFF"))).empty();                 // ungueltiges UTF-8 wirft nicht mehr
        std::string lr, lr2, lr3;
        std::string le = groupLinkServer("https://example.org/gruppe.php?code=ABCDEF", lr);
        groupLinkServer("ABCDEF", lr2);
        std::string le3 = groupLinkServer("http://example.org/gruppe.php?code=ABCDEF", lr3);
        bool linkOk = le.empty() && lr == "https://example.org/gruppe.php" && lr2.empty() && le3 == "bad-server";
        // Raumcode: 10 Zeichen (neu) und 6 Zeichen (aeltere Apps) gueltig, alles andere nicht
        bool codeOk = lulan::validCode("TG7KP2MX4Q") && lulan::validCode("TG7KP2") && !lulan::validCode("TG7KP2M") && !lulan::validCode("TG7KP2MX4") &&
                      !lulan::validCode("TG7KP2MX4QA") && !lulan::validCode("TG7KP2MX40") && !lulan::validCode("tg7kp2mx4q") && !lulan::validCode("");
        bool eingabeOk = groupCodeAusEingabe("tg7kp2mx4q") == "TG7KP2MX4Q" && groupCodeAusEingabe(" TG7KP 2MX4Q ") == "TG7KP2MX4Q" && groupCodeAusEingabe("TG7KP-2MX4Q") == "TG7KP2MX4Q" &&
                         groupCodeAusEingabe("TG7KP2") == "TG7KP2" &&
                         groupCodeAusEingabe("https://k-toolz.de/gruppe.php?code=TG7KP2MX4Q") == "TG7KP2MX4Q" && groupCodeAusEingabe("https://k-toolz.de/stream.php?s=tg7kp2mx4q") == "TG7KP2MX4Q" &&
                         groupCodeAusEingabe("https://k-toolz.de/gruppe.php?code=TG7KP2") == "TG7KP2" && groupCodeAusEingabe("https://k-toolz.de/gruppe.php?x=1&code=TG7KP2MX4Q&y=2") == "TG7KP2MX4Q";
        bool eingabeFalsch = groupCodeAusEingabe("TG7KP2M").empty() && groupCodeAusEingabe("TG7KP2MX4QA").empty() && groupCodeAusEingabe("TG7KP2MX40").empty() && groupCodeAusEingabe("").empty() &&
                             groupCodeAusEingabe("https://k-toolz.de/gruppe.php?code=TG7KP2MX4QA").empty() && groupCodeAusEingabe("https://k-toolz.de/gruppe.php?code=TG7KP2M").empty() &&
                             groupCodeAusEingabe(std::string(2048, 'A')).empty();
        json joinR = handleChannel("group-join", json::array({ "TG7KP2M" }));   // ungueltig -> Ablehnung vor jeder Netz- oder Stream-Aktion
        bool joinFalsch = jv(joinR, "error", "") == "bad-code";
        auto ok = [](bool b) { return std::string(b ? "OK" : "FALSCH"); };
        std::string s = std::string("hmac=") + (macOk ? "OK" : ("FALSCH:" + mac)) +
            " gate:" + g1 + "/" + g2 + "/" + g3 + "/" + g4 + " (erwartet pending/pending/granted/banned)\n" +
            "sig2=" + ok(sOk) + " vidTausch=" + ok(sVidX) + " nameTausch=" + ok(sNameX) + " veraltet=" + ok(sAlt) +
            " urlDecode=" + ok(dec1) + " vid=" + ok(vidOk) + " utf8=" + ok(k1 && k2) + " jdump=" + ok(jd) + " linkServer=" + ok(linkOk) + " codeFormat=" + ok(codeOk) + " codeEingabe=" + ok(eingabeOk && eingabeFalsch) + " beitrittAbgelehnt=" + ok(joinFalsch) + "\n" +
            "zutritt: ohneGruppe=" + ok(zOhneGruppe) + " gruppe=" + ok(zGruppe) + " gruppeMitKennung=" + ok(zGruppeVid) + " einzellink=" + ok(zEinzel) +
            " fremderSchluessel=" + ok(zFremd) + " kennungGetauscht=" + ok(zTausch) + " gesperrt=" + ok(zGesperrt) + " jeRaumEigenerSchluessel=" + ok(zEintrag) +
            " nachGruppenende=" + ok(zNachEnde) + " protokollArt=" + ok(artOk) + "\n";
        wchar_t tmp[MAX_PATH] = {}; GetEnvironmentVariableW(L"TEMP", tmp, MAX_PATH);
        writeFile(std::wstring(tmp) + L"\\k-toolz-test.txt", s);
        return 0;
    }
    for (int i = 1; i + 1 < argc; ++i) if (wcscmp(argv[i], L"--test-gruppe") == 0) {
        // Gruppenablauf gegen eine LOKALE Vermittlung (Adresse als Argument, php -S). Der Stream wird nur
        // als Zustand vorgegeben - keine Aufnahme, kein Relay, keine Portfreigabe, keine LAN-Ankuendigung.
        g_lanAnkuendigen = false;
        std::string url = narrow(argv[i + 1]), s; int fehl = 0;
        settingsAendern([&](json& e) { e["groupRelayUrl"] = url; });
        auto pruef = [&](const char* name, bool b) { if (!b) ++fehl; s += std::string(b ? "OK   " : "FEHL ") + name + "\n"; };
        auto stream = [&](bool an, bool opening) { BC_LOCK; ++g_bcGen; g_bcState = an
            ? json{ {"active", true}, {"opening", opening}, {"link", ""}, {"linkV4", "http://203.0.113.7:8787/"}, {"linkV6", ""} } : json{ {"active", false} }; };
        auto mitglied = [&](const std::string& code) { json l = groupRelay("list", { {"code", code} }, nullptr); return relayOk(l) && jv(l, "members", json::array()).size() == 1; };
        auto link = [&]() { return bcStr("link"); };
        stream(true, false); bcRegisterWatchLink();
        std::string einzel = bcWatchCode();
        pruef("Einzelstream registriert, Link zeigt darauf", einzel.size() == 10 && link().find("stream.php?s=" + einzel) != std::string::npos);
        // eigener Link im Beitrittsfeld
        json st = handleChannel("group-join", json::array({ link() }));
        std::string gr = groupCode();
        pruef("eigener Stream-Link -> neue Gruppe mit eigenem Code", jv(st, "active", false) && jv(st, "created", false) && gr.size() == 10 && gr != einzel);
        pruef("Link ist jetzt der Einladungslink", link().find("gruppe.php?code=" + gr) != std::string::npos && jv(st, "link", "") == link());
        pruef("Einzelstream-Raum bleibt fuer laufende Zuschauer", mitglied(einzel) && mitglied(gr));
        pruef("zweiter Beitritt abgelehnt", jv(handleChannel("group-join", json::array({ gr })), "error", "") == "already-in-group");
        // Stream-Stopp: Gruppe bleibt, Einzelraum weg
        bcUnregisterWatchLink(true); stream(false, false); groupTickOnce();
        pruef("Stream-Stopp: Gruppe bleibt, Einzelraum ist weg", groupIsActive() && mitglied(gr) && !mitglied(einzel));
        // Neustart in der Gruppe: Einladungslink bleibt der Link
        stream(true, false); bcRegisterWatchLink();
        pruef("Neustart in der Gruppe: Link bleibt der Einladungslink", bcHasWatchCode() && link().find("gruppe.php?code=" + gr) != std::string::npos);
        groupLeave(true, 3000);
        pruef("Verlassen: Link ist wieder der Stream-Link", !groupIsActive() && link().find("stream.php?s=" + bcWatchCode()) != std::string::npos && !mitglied(gr));
        // Knopf "Gruppe starten" / "Zur Gruppe machen" bei laufendem Stream
        json g2 = handleChannel("group-start", json::array());
        std::string c2 = groupCode();
        pruef("Gruppe starten am laufenden Stream", jv(g2, "active", false) && c2 != bcWatchCode() && mitglied(c2));
        groupLeave(true, 3000);
        // Abbruch waehrend der Einrichtung
        for (bool beitritt : { false, true }) {
            stream(true, true);
            std::thread t = fadenStart([&]() { Sleep(700); stream(false, false); });
            json a = beitritt ? handleChannel("group-join", json::array({ "ZZZZZZZZZZ" })) : handleChannel("group-start", json::array());
            t.join();
            pruef(beitritt ? "Beitritt waehrend der Einrichtung gestoppt" : "Gruenden waehrend der Einrichtung gestoppt", jv(a, "error", "") == "abgebrochen" && !groupIsActive());
        }
        // fremder Code weiterhin Beitritt
        stream(true, false);
        json leer = json::object(), c = groupRelay("create", { {"len", "10"} }, &leer);
        json b = handleChannel("group-join", json::array({ jv(c, "code", "") }));
        pruef("fremder Code: normaler Beitritt", jv(b, "active", false) && !jv(b, "created", false) && groupCode() == jv(c, "code", "?"));
        groupLeave(true, 3000); bcUnregisterWatchLink(true); stream(false, false);
        s += "Fehler: " + std::to_string(fehl) + "\n";
        wchar_t tmp[MAX_PATH] = {}; GetEnvironmentVariableW(L"TEMP", tmp, MAX_PATH);
        writeFile(std::wstring(tmp) + L"\\k-toolz-test.txt", s);
        return fehl ? 1 : 0;
    }
    for (int i = 1; i < argc; ++i) if (wcscmp(argv[i], L"--test-upnp") == 0) {
        WSADATA wsa; WSAStartup(MAKEWORD(2, 2), &wsa);
        std::string s;
        ULONGLONG t0 = GetTickCount64();
        auto locs = luupnp::discover(3000);
        s += "discover: " + std::to_string(locs.size()) + " IGDs in " + std::to_string(GetTickCount64() - t0) + "ms";
        for (auto& l : locs) s += " [" + l + "]";
        s += "\n";
        std::string ip = luupnp::getExternalIp();
        s += "externalIp: " + (ip.empty() ? "FEHLT" : ip) + "\n";
        std::string v6 = luupnp::publicIPv6();
        s += "publicIPv6: " + (v6.empty() ? "FEHLT" : v6) + "\n";
        bool m = luupnp::mapPort(48787, "TCP", "StreamToFriend UPnP-Test");
        s += "mapPort(48787): " + std::to_string(m) + "\n";
        if (m) { luupnp::unmapPort(48787, "TCP"); s += "unmap: ok\n"; }
        wchar_t tmp[MAX_PATH] = {}; GetEnvironmentVariableW(L"TEMP", tmp, MAX_PATH);
        writeFile(std::wstring(tmp) + L"\\k-toolz-test.txt", s);
        return 0;
    }
    for (int i = 1; i < argc; ++i) if (wcscmp(argv[i], L"--test-broadcast") == 0) {
        // E2E-Selbsttest: ECHTER Stream-Start (Relay + nativer Helfer) -> mediamtx-API
        // muss den Pfad mit H264+Opus 'ready' melden -> sauber stoppen.
        wchar_t cwd[MAX_PATH] = {}; GetCurrentDirectoryW(MAX_PATH, cwd); g_appDir = cwd;
        json st = startBroadcast();
        Sleep(9000);   // Router-Phase (SSDP 3s + SOAP) abwarten
        std::string s = "start: active=" + std::to_string(jv(st, "active", false)) + " enc=" + jv(st, "encoder", "?") + " link=" + jv(st, "lanLink", "?") + "\n";
        Sleep(5000);
        auto r = luart::httpGet("http://127.0.0.1:" + std::to_string(MTX_API_PORT) + "/v3/paths/get/" + MTX_PATH);
        json j = json::parse(r.body, nullptr, false);
        s += "paths/get: status=" + std::to_string(r.status) + " ready=" + (j.is_object() ? std::to_string(jv(j, "ready", false)) : "?") +
             " tracks=" + (j.is_object() && j.contains("tracks") ? j["tracks"].dump() : "?") + "\n";
        auto ply = luart::httpGet("http://127.0.0.1:8787/");
        s += "player: " + std::to_string(ply.status) + " " + std::to_string(ply.body.size()) + "B\n";
        stopBroadcast();
        s += "stop: ok\n";
        wchar_t tmp[MAX_PATH] = {}; GetEnvironmentVariableW(L"TEMP", tmp, MAX_PATH);
        writeFile(std::wstring(tmp) + L"\\k-toolz-test.txt", s);
        return 0;
    }
    for (int i = 1; i < argc; ++i) if (wcscmp(argv[i], L"--test-http") == 0) {
        // Selbsttest: Streaming-Server auf 8787 starten + per Selbstabfrage verifizieren.
        wchar_t cwd[MAX_PATH] = {}; GetCurrentDirectoryW(MAX_PATH, cwd); g_appDir = cwd;   // player.html im Projektroot
        std::string s;
        if (g_streamSrv.start(BROADCAST_PORT, handleStreamHttp)) {
            auto inst = luart::httpGet("http://127.0.0.1:8787/instanz");
            auto cfg = luart::httpGet("http://127.0.0.1:8787/cfg");
            auto ply = luart::httpGet("http://127.0.0.1:8787/");
            auto nf = luart::httpGet("http://127.0.0.1:8787/gibtsnicht");
            // Herkunftspruefung: fremder Origin und DNS-Rebinding (fremder Host von Loopback) -> 403;
            // gleicher Ursprung (eigener Player) -> 200
            auto oFremd = luart::httpGet("http://127.0.0.1:8787/instanz", L"Origin: http://example.org\r\n");
            auto hFremd = luart::httpGet("http://127.0.0.1:8787/instanz", L"Host: example.org:8787\r\n");
            auto oEigen = luart::httpGet("http://127.0.0.1:8787/instanz", L"Origin: http://127.0.0.1:8787\r\n");
            auto cFremd = luart::httpGet("http://127.0.0.1:8787/cfg", L"Origin: http://example.org\r\n");
            s = "instanz=" + std::to_string(inst.status) + ":" + inst.body +
                "\ncfg=" + std::to_string(cfg.status) + ":" + cfg.body.substr(0, 120) +
                "\nplayer=" + std::to_string(ply.status) + " " + std::to_string(ply.body.size()) + "B" +
                "\n404=" + std::to_string(nf.status) +
                "\norigin-fremd=" + std::to_string(oFremd.status) + " (erwartet 403) host-fremd=" + std::to_string(hFremd.status) +
                " (erwartet 403) origin-eigen=" + std::to_string(oEigen.status) + " (erwartet 200) cfg-fremd=" + std::to_string(cFremd.status) + " (erwartet 403)\n";
            g_streamSrv.stop();
        } else s = "SERVER-START FEHLGESCHLAGEN (Port belegt? Eine aeltere Version streamt gerade?)\n";
        wchar_t tmp[MAX_PATH] = {}; GetEnvironmentVariableW(L"TEMP", tmp, MAX_PATH);
        writeFile(std::wstring(tmp) + L"\\k-toolz-test.txt", s);
        return 0;
    }
    for (int i = 1; i < argc; ++i) if (wcscmp(argv[i], L"--test-launch") == 0) {
        // Selbsttest der Spielstart-Bausteine. Echte Pfade kommen als Argumente (nichts davon im Code):
        //   --test-launch [<Steam-Spiel-exe> [<Xbox-Spiel-exe> [<Steam-AppId>]]]
        // Ohne Argumente laufen neutrale Beispielpfade (Ergebnis dann erwartungsgemaess FEHLT).
        std::wstring steamExe = L"C:\\Program Files (x86)\\Steam\\steamapps\\common\\Beispielspiel\\beispielspiel.exe";
        std::wstring xboxExe = L"C:\\XboxGames\\Beispielspiel\\Content\\beispielspiel.exe";
        std::string appIdTest = "0";
        if (i + 1 < argc && argv[i + 1][0] != L'-') steamExe = argv[i + 1];
        if (i + 2 < argc && argv[i + 2][0] != L'-') xboxExe = argv[i + 2];
        if (i + 3 < argc && argv[i + 3][0] != L'-') appIdTest = narrow(argv[i + 3]);
        std::string aid = lulaunch::steamAppIdForExe(steamExe);
        std::wstring aumid = lulaunch::xboxAumidForGame(xboxExe);
        bool pn = lulaunch::processByName(L"explorer.exe");
        bool pf = lulaunch::anyProcessInFolder(L"C:\\Windows");
        int sr = lulaunch::steamAppRunning(appIdTest);
        std::string s = "steamAppId=" + (aid.empty() ? "FEHLT" : aid) +
            " aumid=" + (aumid.empty() ? "FEHLT" : narrow(aumid)) +
            " procByName(explorer)=" + (pn ? "1" : "0") + " procInFolder(Windows)=" + (pf ? "1" : "0") +
            " steamRunning=" + std::to_string(sr) + "\n";
        wchar_t tmp[MAX_PATH] = {}; GetEnvironmentVariableW(L"TEMP", tmp, MAX_PATH);
        writeFile(std::wstring(tmp) + L"\\k-toolz-test.txt", s);
        return 0;
    }
    for (int i = 1; i < argc; ++i) if (wcscmp(argv[i], L"--test-art") == 0) {
        // Selbsttest: echte Netz-Kette (Steam-Suche -> AppId -> GetItems -> Cover-Download).
        // Spielname als Argument: --test-art "<Spielname>" (Standard: neutrales Beispiel).
        std::string spiel = "Portal 2";
        if (i + 1 < argc && argv[i + 1][0] != L'-') spiel = narrow(argv[i + 1]);
        std::string id = luart::resolveSteamAppId(spiel);
        json cover = luart::fetchCoverSteam(spiel, "");
        json info = luart::fetchGameInfo(spiel, "");
        std::string s = "appId=" + (id.empty() ? "FEHLT" : id) +
            " cover=" + (cover.is_string() ? std::to_string(cover.get<std::string>().size()) + "B" : "FEHLT") +
            " info=" + (info.is_object() ? jv(info, "releaseYear", "?") + "/" + jv(info, "developer", "?") : "FEHLT") + "\n";
        wchar_t tmp[MAX_PATH] = {}; GetEnvironmentVariableW(L"TEMP", tmp, MAX_PATH);
        writeFile(std::wstring(tmp) + L"\\k-toolz-test.txt", s);
        return 0;
    }
    for (int i = 1; i < argc; ++i) if (wcscmp(argv[i], L"--test-scan") == 0) {
        // Selbsttest: echten Steam+Xbox-Scan laufen lassen, Anzahl + Beispiele in die Testdatei.
        json r = lushell::scanGames(json::array());
        std::string per = "steam=" + std::to_string(lushell::scanSteam().size()) + " epic=" + std::to_string(lushell::scanEpic().size()) +
            " gog=" + std::to_string(lushell::scanGOG().size()) + " ubi=" + std::to_string(lushell::scanUbisoft().size()) +
            " xbox=" + std::to_string(lushell::scanXbox().size()) + " ea=" + std::to_string(lushell::scanEA().size()) +
            " rock=" + std::to_string(lushell::scanRockstar().size()) + " bnet=" + std::to_string(lushell::scanBattleNet().size()) +
            " amzn=" + std::to_string(lushell::scanAmazon().size()) + " riot=" + std::to_string(lushell::scanRiot().size()) + "\n";
        std::string s = per + "gefunden=" + std::to_string(r.size()) + "\n";
        for (size_t k = 0; k < r.size() && k < 40; ++k) s += "  " + jv(r[k], "source", "?") + ": " + jv(r[k], "name", "?") + " -> " + jv(r[k], "path", "?") + "\n";
        wchar_t tmp[MAX_PATH] = {}; GetEnvironmentVariableW(L"TEMP", tmp, MAX_PATH);
        writeFile(std::wstring(tmp) + L"\\k-toolz-test.txt", s);
        return 0;
    }
    // Selbsttest der HDR-Abfrage (Gegenstueck zum neuen Titelleisten-Schalter): meldet, ob
    // ein HDR-faehiges Display erkannt wird und ob HDR gerade an ist - ohne die Oberflaeche.
    // Dauerhaft nuetzlich, weil sich HDR-Zustaende sonst nur visuell pruefen lassen.
    for (int i = 1; i < argc; ++i) if (wcscmp(argv[i], L"--test-icon") == 0 && i + 1 < argc) {
        // Icon-Aufloesung fuer einen konkreten Spielpfad pruefen (Xbox/Steam/Exe).
        // Aufruf: k-toolz.exe --test-icon "C:\XboxGames\...\spiel.exe"
        wchar_t tmp[MAX_PATH] = {}; GetEnvironmentVariableW(L"TEMP", tmp, MAX_PATH);
        json r = handleChannel("get-file-icon", json::array({ narrow(argv[i + 1]) }));
        std::string url = r.is_string() ? r.get<std::string>() : "";
        std::string art = url.rfind("data:image/png", 0) == 0 ? "PNG (Paketlogo)"
                        : url.rfind("data:image/jpeg", 0) == 0 ? "JPEG (Steam-Store)"
                        : url.empty() ? "KEINS" : "Exe-Icon";
        writeFile(std::wstring(tmp) + L"\\k-toolz-test.txt",
            "pfad=" + narrow(argv[i + 1]) + "\nquelle=" + art +
            "\nbytes(base64)=" + std::to_string(url.size()) + "\n");
        return 0;
    }
    // Maximiertes Fenster gegen die Arbeitsflaeche pruefen: erzeugt ein echtes Fenster
    // derselben Klasse, maximiert es und misst nach. Der Fehler war von aussen nur zu
    // sehen, wenn die Taskleiste eingeblendet ist - genau darum wird hier gemessen und
    // nicht geschaut.
    // Fakten zum Fensterzustands-Speichern: was liefert GetWindowPlacement fuer ein
    // maximiertes Fenster in den Zustaenden sichtbar / versteckt (Tray!) / minimiert?
    // Anlass: window-state.json blieb tagelang unangetastet und der Vollbild-Zustand
    // ging nach einem PC-Neustart verloren - bevor hier irgendetwas "gefixt" wird,
    // muss das Verhalten der API einmal schwarz auf weiss vorliegen.
    for (int i = 1; i < argc; ++i) if (wcscmp(argv[i], L"--test-fensterzustand") == 0) {
        wchar_t tmp[MAX_PATH] = {}; GetEnvironmentVariableW(L"TEMP", tmp, MAX_PATH);
        SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
        std::string res;
        WNDCLASSW wc{}; wc.lpfnWndProc = DefWindowProcW; wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"KToolzZustandTest";
        RegisterClassW(&wc);
        HWND h = CreateWindowExW(0, L"KToolzZustandTest", L"Zustand", WS_OVERLAPPEDWINDOW,
                                 100, 100, 900, 600, nullptr, nullptr, wc.hInstance, nullptr);
        auto zeile = [&](const char* zustand) {
            WINDOWPLACEMENT wp{ sizeof(wp) }; GetWindowPlacement(h, &wp);
            char b[240];
            sprintf_s(b, "%-28s showCmd=%u flags=0x%X zoomed=%d iconic=%d sichtbar=%d normalRect=%ld,%ld %ldx%ld\n",
                      zustand, wp.showCmd, wp.flags, IsZoomed(h) ? 1 : 0, IsIconic(h) ? 1 : 0,
                      IsWindowVisible(h) ? 1 : 0, wp.rcNormalPosition.left, wp.rcNormalPosition.top,
                      wp.rcNormalPosition.right - wp.rcNormalPosition.left, wp.rcNormalPosition.bottom - wp.rcNormalPosition.top);
            res += b;
        };
        auto pumpe = [&]() { MSG m; for (int n = 0; n < 50 && PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE); ++n) DispatchMessageW(&m); };
        ShowWindow(h, SW_SHOWNOACTIVATE); pumpe(); zeile("normal sichtbar");
        ShowWindow(h, SW_MAXIMIZE); pumpe(); zeile("maximiert sichtbar");
        ShowWindow(h, SW_HIDE); pumpe(); zeile("maximiert -> VERSTECKT");
        ShowWindow(h, SW_SHOW); pumpe(); zeile("wieder gezeigt");
        ShowWindow(h, SW_MINIMIZE); pumpe(); zeile("maximiert -> minimiert");
        ShowWindow(h, SW_RESTORE); pumpe();
        ShowWindow(h, SW_MINIMIZE); pumpe(); ShowWindow(h, SW_HIDE); pumpe(); zeile("minimiert -> VERSTECKT");
        DestroyWindow(h);
        res = "fensterzustand-Messung:\n(SW_SHOWNORMAL=1 SW_SHOWMINIMIZED=2 SW_SHOWMAXIMIZED=3 / WPF_RESTORETOMAXIMIZED=0x2)\n" + res;
        writeFile(std::wstring(tmp) + L"\\k-toolz-test.txt", res);
        return 0;
    }
    for (int i = 1; i < argc; ++i) if (wcscmp(argv[i], L"--test-fenster") == 0) {
        wchar_t tmp[MAX_PATH] = {}; GetEnvironmentVariableW(L"TEMP", tmp, MAX_PATH);
        SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
        std::string res; int fehler = 0;
        auto pruef = [&](const char* was, bool ok) {
            res += std::string(ok ? "OK   " : "FEHL ") + was + "\n"; if (!ok) ++fehler;
        };
        WNDCLASSW wc{}; wc.lpfnWndProc = wndProc; wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"KToolzShellTest"; wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        RegisterClassW(&wc);
        HWND h = CreateWindowExW(0, L"KToolzShellTest", L"K-Toolz Test", WS_OVERLAPPEDWINDOW,
                                 100, 100, 900, 600, nullptr, nullptr, wc.hInstance, nullptr);
        if (!h) { res += "FEHL Testfenster liess sich nicht anlegen\n"; ++fehler; }
        else {
            ShowWindow(h, SW_SHOWNOACTIVATE);
            ShowWindow(h, SW_MAXIMIZE);
            MSG msg; for (int n = 0; n < 50 && PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE); ++n) DispatchMessageW(&msg);
            // GEMESSEN WIRD DIE CLIENT-FLAECHE, nicht das Fensterrechteck: der
            // unsichtbare Rahmen darf ueberstehen, gezeichnet wird nur der Client.
            RECT fr{}; GetClientRect(h, &fr);
            MapWindowPoints(h, nullptr, (POINT*)&fr, 2);
            MONITORINFO mi{ sizeof(mi) }; GetMonitorInfoW(MonitorFromWindow(h, MONITOR_DEFAULTTONEAREST), &mi);
            char b[256];
            sprintf_s(b, "Sichtbar : %ld,%ld - %ld,%ld\nArbeit   : %ld,%ld - %ld,%ld\nMonitor  : %ld,%ld - %ld,%ld\n",
                      fr.left, fr.top, fr.right, fr.bottom,
                      mi.rcWork.left, mi.rcWork.top, mi.rcWork.right, mi.rcWork.bottom,
                      mi.rcMonitor.left, mi.rcMonitor.top, mi.rcMonitor.right, mi.rcMonitor.bottom);
            res += b;
            const bool taskleisteVerkleinert =
                mi.rcWork.bottom != mi.rcMonitor.bottom || mi.rcWork.top != mi.rcMonitor.top ||
                mi.rcWork.left != mi.rcMonitor.left || mi.rcWork.right != mi.rcMonitor.right;
            res += std::string("Taskleiste belegt Platz: ") + (taskleisteVerkleinert ? "ja" : "nein (ausgeblendet)") + "\n";
            pruef("maximiert nicht ueber die Arbeitsflaeche hinaus",
                  fr.left >= mi.rcWork.left && fr.top >= mi.rcWork.top &&
                  fr.right <= mi.rcWork.right && fr.bottom <= mi.rcWork.bottom);
            // Kein Rand: das Fenster soll die Arbeitsflaeche AUSFUELLEN, nicht nur
            // hineinpassen (sonst waere der Fehler gegen einen Streifen getauscht).
            pruef("maximiert fuellt die Arbeitsflaeche aus",
                  (fr.right - fr.left) >= (mi.rcWork.right - mi.rcWork.left) - 2 &&
                  (fr.bottom - fr.top) >= (mi.rcWork.bottom - mi.rcWork.top) - 2);
            pruef("unterer Rand nicht unter der Taskleiste", fr.bottom <= mi.rcWork.bottom);
            DestroyWindow(h);
        }
        res = "fenster-Selbsttest: " + std::string(fehler ? "FEHLER" : "ok") + "\n" + res;
        writeFile(std::wstring(tmp) + L"\\k-toolz-test.txt", res);
        return fehler ? 1 : 0;
    }
    // Netzwerk-Statistik Ende-zu-Ende: eigene ETW-Netz-Session starten, sich selbst
    // ueber eine ECHTE TCP-Verbindung (Loopback) ~1 MB schicken und pruefen, dass die
    // Zaehlung fuer die eigene PID beides sieht (senden UND empfangen). Braucht
    // Adminrechte (System-Logger) - ohne wird das ehrlich gemeldet, nicht als Fehler.
    // Belegt, dass die DirectInput-Gegenprobe des Mitschnitts wirklich sieht, was die
    // Bruecke sendet. Ohne diesen Nachweis waere eine leere di[]-Spalte im Mitschnitt
    // mehrdeutig: verliert das Spiel die Taste, oder misst die Sonde nur nicht?
    for (int i = 1; i < argc; ++i) if (wcscmp(argv[i], L"--test-netstat") == 0) {
        wchar_t tmp[MAX_PATH] = {}; GetEnvironmentVariableW(L"TEMP", tmp, MAX_PATH);
        std::string res; int fehler = 0;
        auto pruef = [&](const char* was, bool ok) {
            res += std::string(ok ? "OK   " : "FEHL ") + was + "\n"; if (!ok) ++fehler;
        };
        luetw::NetTrace net;
        if (!net.start()) {
            writeFile(std::wstring(tmp) + L"\\k-toolz-test.txt",
                      "netstat-Selbsttest: NICHT MOEGLICH\n"
                      "ETW-System-Logger liess sich nicht starten - der Test braucht\n"
                      "Administratorrechte (im Betrieb laeuft die Zaehlung im elevated\n"
                      "Broker K-Toolz-FPS, dort ist das gegeben).\n");
            return 2;
        }
        net.setTarget(GetCurrentProcessId());
        // Loopback-Uebertragung: ~1 MB in 4-KB-Stuecken
        WSADATA wd; WSAStartup(MAKEWORD(2, 2), &wd);
        SOCKET srv = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        sockaddr_in a{}; a.sin_family = AF_INET; a.sin_addr.s_addr = htonl(INADDR_LOOPBACK); a.sin_port = 0;
        bind(srv, (sockaddr*)&a, sizeof(a)); listen(srv, 1);
        int alen = sizeof(a); getsockname(srv, (sockaddr*)&a, &alen);
        SOCKET cli = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        connect(cli, (sockaddr*)&a, sizeof(a));
        SOCKET acc = accept(srv, nullptr, nullptr);
        const size_t STUECK = 4096, GESAMT = 1024 * 1024;
        std::vector<char> buf(STUECK, 'L');
        std::thread rx([&]() {   // Empfaenger leert die Leitung, sonst blockt der Sender
            std::vector<char> r(STUECK); size_t got = 0;
            while (got < GESAMT) { int n = recv(acc, r.data(), (int)r.size(), 0); if (n <= 0) break; got += n; }
        });
        for (size_t sent = 0; sent < GESAMT;) { int n = send(cli, buf.data(), (int)STUECK, 0); if (n <= 0) break; sent += n; }
        rx.join();
        Sleep(600);   // ETW-Puffer leeren lassen (Realtime-Delivery ist gepuffert)
        uint64_t in = 0, out = 0;
        net.bytesFam(in, out);
        char b[160]; sprintf_s(b, "eigene PID: gesendet=%llu empfangen=%llu (erwartet je >= %zu)\n",
                               (unsigned long long)out, (unsigned long long)in, GESAMT);
        res += b;
        pruef("Senden wird gezaehlt (>= 1 MB)", out >= GESAMT);
        pruef("Empfangen wird gezaehlt (>= 1 MB)", in >= GESAMT);
        net.setTarget(GetCurrentProcessId()); net.bytesFam(in, out);
        pruef("setTarget() beginnt eine frische Zaehlung", in == 0 && out == 0);
        closesocket(cli); closesocket(acc); closesocket(srv); WSACleanup();
        net.stop();
        res = "netstat-Selbsttest: " + std::string(fehler ? "FEHLER" : "ok") + "\n" + res;
        writeFile(std::wstring(tmp) + L"\\k-toolz-test.txt", res);
        return fehler ? 1 : 0;
    }
    // Loeschen der Netz-Zaehler: der Broker kennt kein Ruecksetzen und zaehlt je
    // Spielsitzung stur weiter. Geprueft wird deshalb der Nullpunkt-Abzug - inklusive
    // des Falls, dass zwischen Loeschen und Spielende NOCH etwas uebertragen wird.
    // Ohne diesen Test faellt so ein Rechenfehler erst beim Anwender auf, und zwar als
    // "geloeschte Menge ist nach dem Spiel wieder da".
    // Hotkey-Ausschluss per Vordergrund-Programm (Einstellung "hotkeyPauseExes"):
    // prueft die Textabgleich-Logik (Gross/Klein, Leerzeichen, mit/ohne .exe, mehrere
    // Eintraege) UND den echten WinAPI-Pfad (foregroundExeNameLow gegen das eigene,
    // gerade erzeugte Testfenster - dessen Prozess ist diese exe selbst, der erwartete
    // Name also bekannt).
    // PlainOSD-Profile: reine Logik ohne Datei (osdprof::). Prueft die Uebernahme des heutigen
    // Satzes, das Anwenden (fehlende Schluessel = Werkseinstellung), Grund-/Aktivprofil-Regeln,
    // Loeschen mit Verknuepfungen und die Reparatur kaputter Dateien.
    // "Was ist neu": Versionsvergleich und Auswahl der zu zeigenden Eintraege (ohne Datei).
    for (int i = 1; i < argc; ++i) if (wcscmp(argv[i], L"--test-whatsnew") == 0) {
        wchar_t tmp[MAX_PATH] = {}; GetEnvironmentVariableW(L"TEMP", tmp, MAX_PATH);
        std::string res; int fehler = 0;
        auto pruef = [&](const char* was, bool ok) { res += std::string(ok ? "OK   " : "FEHL ") + was + "\n"; if (!ok) ++fehler; };
        json doc = { {"versions", json::array({ { {"version","4.1.2"},{"de","c"},{"en","C"} }, { {"version","4.1.10"},{"de","d"} },
                                               { {"version","4.1.1"},{"de","b"},{"en","B"} }, { {"version","4.1.0"},{"de","a"} }, 42 })} };
        auto vers = [](const json& a) { std::string s; for (auto& e : a) s += e["version"].get<std::string>() + ","; return s; };
        pruef("Zahlenvergleich 4.1.10 > 4.1.9", whatsnew::neuer("4.1.10", "4.1.9") && !whatsnew::neuer("4.1.9", "4.1.10"));
        pruef("gleiche Version ist nicht neuer, fehlender Teil = 0", !whatsnew::neuer("4.1.0", "4.1") && !whatsnew::neuer("4.1", "4.1.0"));
        pruef("Sprung 4.1.0 -> 4.1.2: zwei Eintraege, neueste zuerst", vers(whatsnew::auswahl(doc, "4.1.0", "4.1.2")) == "4.1.2,4.1.1,");
        pruef("ohne gemerkte Version: nur die aktuelle", vers(whatsnew::auswahl(doc, "", "4.1.1")) == "4.1.1,");
        pruef("keine Eintraege ueber der aktuellen Version", vers(whatsnew::auswahl(doc, "4.1.1", "4.1.2")) == "4.1.2,");
        pruef("gleiche Version: nichts", whatsnew::auswahl(doc, "4.1.2", "4.1.2").empty());
        pruef("Rueckstufung: nichts", whatsnew::auswahl(doc, "4.1.10", "4.1.2").empty());
        pruef("kaputtes Dokument: nichts, kein Absturz", whatsnew::auswahl(json("x"), "4.1.0", "4.1.2").empty() && whatsnew::auswahl(json::object(), "", "4.1.2").empty());
        pruef("fehlendes en wird leer geliefert", jv(whatsnew::auswahl(doc, "4.1.2", "4.1.10")[0], "en", "?") == "");
        res += fehler ? ("FEHLER: " + std::to_string(fehler) + "\n") : "ALLE OK\n";
        writeFile(std::wstring(tmp) + L"\\k-toolz-test.txt", res);
        return fehler ? 1 : 0;
    }
    // WheelToPad: Profil-Parser (kaputte Typen), Geraetezuordnung (Pedale), Achse->Knopf mit
    // Richtung, Knopf->Stick in beide Richtungen, Vorzeichen kleiner Achsen, aktives Profil.
    for (int i = 1; i < argc; ++i) if (wcscmp(argv[i], L"--test-launcher") == 0) {
        // Selbsttest Launcher-Fixes (Scan robust, Speichersicherungen, Icon als Bild). Arbeitet
        // nur in einem eigenen Temp-Ordner - der echte Datenordner wird nicht angefasst.
        wchar_t tmp[MAX_PATH] = {}; GetEnvironmentVariableW(L"TEMP", tmp, MAX_PATH);
        std::string res; int fehler = 0;
        auto pruef = [&](const char* was, bool ok) { res += std::string(ok ? "OK   " : "FEHL ") + was + "\n"; if (!ok) ++fehler; };
        namespace fs = std::filesystem; std::error_code ec;
        fs::path root = fs::path(tmp) / (L"kt-launcher-test-" + std::to_wstring(GetCurrentProcessId()));
        fs::remove_all(root, ec); fs::create_directories(root / L"scan" / L"Mein Spiel" / L"bin", ec);
        fs::create_directories(root / L"scan" / L"Ohne Exe", ec); fs::create_directories(root / L"daten", ec);
        writeFile((root / L"scan" / L"Mein Spiel" / L"MeinSpiel.exe").wstring(), std::string(2048, 'x'));
        writeFile((root / L"scan" / L"Mein Spiel" / L"bin" / L"tool.exe").wstring(), std::string(16, 'x'));
        // 1) Scan mit Zusatzordnern aller Art (Zahl, leer, fehlender Ordner, echter Ordner)
        json r; bool warf = false;
        try { r = lushell::scanGames(json::array({ 42, "", narrow((root / L"fehlt").wstring()), narrow((root / L"scan").wstring()), nullptr })); } catch (...) { warf = true; }
        pruef("Scan mit kaputten Zusatzordnern wirft nicht und liefert eine Liste", !warf && r.is_array());
        bool gefunden = false;
        if (r.is_array()) for (auto& g : r) if (g.is_object() && jv(g, "source", "") == "Ordner" && jv(g, "name", "") == "Mein Spiel"
            && jv(g, "path", "").find("MeinSpiel.exe") != std::string::npos) gefunden = true;
        pruef("Ordner-Scan findet das Spiel (groesste Exe)", gefunden);
        // 2) Ein werfender Eintrag kostet nicht die uebrigen
        int besucht = 0, erster = 1;
        lushell::forEachEntry(root / L"scan", [&](const fs::directory_entry&) { ++besucht; if (erster) { erster = 0; throw std::runtime_error("x"); } });
        pruef("forEachEntry laeuft nach einer Ausnahme weiter", besucht == 2);
        // 3) Groessengrenze beim Lesen
        writeFile((root / L"gross.txt").wstring(), std::string(5 * 1024 * 1024, 'a'));
        pruef("readTextFile begrenzt grosse Dateien", lushell::readTextFile(root / L"gross.txt").size() <= 4u * 1024 * 1024 + 8192);
        // 4) Speichern: beschaedigte Datei wird gesichert
        std::wstring d = (root / L"daten").wstring();
        writeFile(d + L"\\games.json", "{kaputt");
        bool ok1 = saveLibraryFile(d, "[]", json::array());
        int defekt = 0; std::string defInhalt;
        for (auto& e : fs::directory_iterator(d, ec)) if (e.path().filename().wstring().rfind(L"games.json.defekt-", 0) == 0) { ++defekt; defInhalt = readFile(e.path().wstring()); }
        pruef("beschaedigte games.json wird vor dem Ueberschreiben gesichert", ok1 && defekt == 1 && defInhalt == "{kaputt" && readFile(d + L"\\games.json") == "[]");
        // 5) Kleine Bibliothek: 2 -> 0 sichert, 2 -> 1 nicht
        json zwei = json::parse(R"([{"name":"A","path":"a.exe"},{"name":"B","path":"b.exe"}])");
        writeFile(d + L"\\games.json", zwei.dump());
        saveLibraryFile(d, "[]", zwei);
        json vorher = json::parse(readFile(d + L"\\games.json.vorher"), nullptr, false);
        pruef("leer gewordene kleine Bibliothek wird gesichert (games.json.vorher)", vorher.is_array() && vorher.size() == 2);
        fs::remove(d + L"\\games.json.vorher", ec);
        saveLibraryFile(d, R"([{"name":"A","path":"a.exe"}])", zwei);
        pruef("normales Loeschen eines Spiels legt keine Sicherung an", !fs::exists(d + L"\\games.json.vorher", ec));
        // 6) Kein Array -> nicht speichern
        std::string vorAlt = readFile(d + L"\\games.json");
        pruef("Nicht-Array wird abgelehnt und nichts ueberschrieben", !saveLibraryFile(d, "{}", zwei) && readFile(d + L"\\games.json") == vorAlt);
        // 7) Icon aus einer Exe ist ein Bild (data:image/png), kein Pfad
        wchar_t self[MAX_PATH] = {}; GetModuleFileNameW(nullptr, self, MAX_PATH);
        json ic = fileIconDataUrl(self);
        pruef("Exe-Symbol wird als data:image/png geliefert", ic.is_string() && ic.get<std::string>().rfind("data:image/png;base64,", 0) == 0);
        // 7b) Exe-Auswahl: grosser Deinstallierer/Crash-Handler verliert gegen das Spiel; "Crash..."-Spiel bleibt
        fs::create_directories(root / L"scan2" / L"Beispiel", ec);
        writeFile((root / L"scan2" / L"Beispiel" / L"Spiel.exe").wstring(), std::string(1000, 'x'));
        writeFile((root / L"scan2" / L"Beispiel" / L"unins000.exe").wstring(), std::string(9000, 'x'));
        writeFile((root / L"scan2" / L"Beispiel" / L"UnityCrashHandler64.exe").wstring(), std::string(9000, 'x'));
        std::wstring mainExe = lushell::findMainExe(root / L"scan2" / L"Beispiel", L"Beispiel");
        pruef("Deinstallierer/Crash-Handler werden nicht als Spiel gewaehlt", mainExe.size() >= 9 && mainExe.substr(mainExe.size() - 9) == L"Spiel.exe");
        pruef("Spiel mit 'Crash' im Namen bleibt waehlbar", !std::regex_match(std::string("Crashday.exe"), lushell::SKIP_HELPER_RE));
        // 7c) Sonderzeichen: nur TM/(R)/(C) entfernen, Umlaute und Akzente bleiben
        std::string nm = luart::cleanGameName("Caf\xC3\xA9 \xC3\x84rger \xE2\x80\x93 Spiel\xE2\x84\xA2 \xC2\xAE");
        pruef("cleanGameName laesst Umlaute/Akzente/Gedankenstrich heil", nm == "Caf\xC3\xA9 \xC3\x84rger \xE2\x80\x93 Spiel");
        // 7d) Medien-IDs (Dateiname/Suchmuster)
        pruef("Medien-ID: normale ID ok, *, .. und Trenner abgelehnt", mediaIdOk("mxbid5g6q4gacm") && !mediaIdOk("*") && !mediaIdOk("..\\x") && !mediaIdOk("a/b") && !mediaIdOk(""));
        // 8) Laeuft-Erkennung: Sammelordner und Exe-Name+Ordner
        pruef("Sammelordner werden erkannt (Laufwerk, common, Program Files)", lulaunch::isGenericFolder(L"D:\\") && lulaunch::isGenericFolder(L"D:\\SteamLibrary\\steamapps\\common")
            && lulaunch::isGenericFolder(L"C:\\Program Files (x86)\\") && lulaunch::isGenericFolder(L"E:\\Spiele"));
        pruef("echter Spielordner ist kein Sammelordner", !lulaunch::isGenericFolder(L"D:\\SteamLibrary\\steamapps\\common\\Beispielspiel") && !lulaunch::isGenericFolder(L"C:\\Games\\Beispiel\\bin"));
        std::wstring selbst = self; size_t selbstSl = selbst.find_last_of(L'\\');
        std::wstring selbstName = selbst.substr(selbstSl + 1), selbstDir = selbst.substr(0, selbstSl);
        pruef("Prozess mit Name UND Ordner wird gefunden", lulaunch::processFromFolder(selbstName, selbstDir));
        pruef("gleicher Name aus fremdem Ordner zaehlt nicht", !lulaunch::processFromFolder(selbstName, root.wstring()));
        fs::remove_all(root, ec);
        res = "fehler=" + std::to_string(fehler) + "\n" + res;
        writeFile(std::wstring(tmp) + L"\\k-toolz-test.txt", res);
        return 0;
    }
    for (int i = 1; i < argc; ++i) if (wcscmp(argv[i], L"--test-wheel") == 0) {
        wchar_t tmp[MAX_PATH] = {}; GetEnvironmentVariableW(L"TEMP", tmp, MAX_PATH);
        std::string res; int fehler = 0;
        auto pruef = [&](const char* was, bool ok) { res += std::string(ok ? "OK   " : "FEHL ") + was + "\n"; if (!ok) ++fehler; };
        using namespace lubridge;
        bool warf = false;
        try {
            parseProfile(json::parse(R"({"device":{"vid":null,"pid":5},"axes":[{"usage":"48","target":"LX","deadzone":"0.1","vid":null},7,null],
                "buttons":"x","axisToButton":[{"usage":49,"target":"A","threshold":"hoch"}],"buttonToAxis":[{"usage":1,"target":"LY","value":null}]})"));
            parseProfile(json("kein Objekt")); parseProfile(json::array());
        } catch (...) { warf = true; }
        pruef("kaputte Typen in input-profiles.json werfen nicht", !warf);
        Profile p = parseProfile(json::parse(R"({"device":{"vid":"AAAA","pid":"0001"},
            "axes":[{"usagePage":1,"usage":48,"target":"LX","vid":"AAAA","pid":"0001"},{"usagePage":1,"usage":49,"target":"RT","vid":"BBBB","pid":"0002"}],
            "axisToButton":[{"usagePage":1,"usage":50,"target":"A","threshold":0.25,"below":true},{"usagePage":1,"usage":51,"target":"B","threshold":0.75}],
            "buttonToAxis":[{"usage":3,"target":"LY","value":1,"yOben":true},{"usage":4,"target":"LY","value":-1,"yOben":true},{"usage":6,"target":"LY","value":-1},{"usage":5,"target":"LX","value":-1}]})"));
        pruef("Geraete-Tags gesammelt (Lenkrad + Pedale)", p.devs.count("AAAA:0001") && p.devs.count("BBBB:0002") && p.devs.size() == 2);
        DevCache rad; rad.vid = "AAAA"; rad.pid = "0001";
        DevCache pedal; pedal.vid = "BBBB"; pedal.pid = "0002";
        DevCache fremd; fremd.vid = "CCCC"; fremd.pid = "0003";
        pruef("gebundenes Lenkrad passt", deviceMatches(rad, p));
        pruef("zugewiesene Pedale passen auch bei geschlossenem Reiter", deviceMatches(pedal, p));
        pruef("fremdes Geraet passt nicht", !deviceMatches(fremd, p));
        Profile alle; pruef("Profil ohne Bindung: jedes Geraet", deviceMatches(fremd, alle));
        pruef("Vorzeichen 8 Bit: 0x81 bei -127..127 = -127", hidSigned(0x81, 8, -127, 127) == -127);
        pruef("Vorzeichen 8 Bit: 0x7F bleibt 127", hidSigned(0x7F, 8, -127, 127) == 127);
        pruef("Vorzeichen 12 Bit: 0x801 bei -2047..2047 = -2047", hidSigned(0x801, 12, -2047, 2047) == -2047);
        pruef("Vorzeichen 16 Bit wie bisher", hidSigned(0x8001, 16, -32767, 32767) == -32767);
        pruef("ohne Vorzeichen unveraendert", hidSigned(200, 8, 0, 255) == 200);
        {
            std::lock_guard<std::mutex> lk(g_mx);
            g_profile = p; g_vals.clear(); g_btns.clear();
            auto key = [](const char* v, const char* i, USHORT u) { return AxisKey{ v, i, (1u << 16) | u }; };
            g_vals[key("AAAA", "0001", 50)] = 0.1;   // unter 0.25 -> A
            g_vals[key("AAAA", "0001", 51)] = 0.5;   // nicht ueber 0.75 -> kein B
            g_btns.insert(BtnKey{ "AAAA", "0001", 3 });  // LY +1 = oben
            rebuildReport();
            pruef("Achse->Knopf 'unter Schwelle' loest aus", (g_report.wButtons & XUSB_GAMEPAD_A) != 0);
            pruef("Achse->Knopf 'ab Schwelle' loest bei Ruhe nicht aus", (g_report.wButtons & XUSB_GAMEPAD_B) == 0);
            pruef("Knopf->Stick Y +1 drueckt nach OBEN", g_report.sThumbLY > 30000);
            g_btns.clear(); g_btns.insert(BtnKey{ "AAAA", "0001", 4 }); g_btns.insert(BtnKey{ "AAAA", "0001", 5 });
            rebuildReport();
            pruef("Knopf->Stick Y -1 drueckt nach UNTEN", g_report.sThumbLY < -30000);
            pruef("Knopf->Stick X -1 drueckt nach LINKS", g_report.sThumbLX < -30000);
            g_btns.clear(); g_btns.insert(BtnKey{ "AAAA", "0001", 6 }); rebuildReport();
            pruef("alter Eintrag ohne Kennzeichen: Y -1 bleibt OBEN wie in 4.1.0", g_report.sThumbLY > 30000);
            {
                const DWORD hatPu = (1u << 16) | 0x39;
                g_vals[AxisKey{ "045E", "028E", hatPu }] = 0.0; g_vals[AxisKey{ "AAAA", "0001", hatPu }] = -1;
                const bool vorher = g_feeding.exchange(true);
                const double* h = findHatVal(1, 0x39);
                pruef("Steuerkreuz: eigenes virtuelles Pad haelt keine Richtung fest", h && *h < 0);
                g_feeding = false; h = findHatVal(1, 0x39);
                pruef("Steuerkreuz: echtes Xbox-Pad zaehlt ohne laufendes virtuelles Pad", h && *h >= 0);
                g_feeding = vorher;
                g_vals.erase(AxisKey{ "045E", "028E", hatPu }); g_vals.erase(AxisKey{ "AAAA", "0001", hatPu });
            }
            g_vals[key("AAAA", "0001", 50)] = -1;   // Hat-neutral-Marke: nie als "unter Schwelle" werten
            g_btns.clear(); rebuildReport();
            pruef("neutraler Wert (-1) loest 'unter' nicht aus", (g_report.wButtons & XUSB_GAMEPAD_A) == 0);
            g_profile = Profile{}; g_vals.clear(); g_btns.clear(); g_report = XUSB_REPORT{};
        }
        g_feeding = true;
        { std::lock_guard<std::mutex> lk(g_mx); g_activeId = "pA"; }
        json pj = json::parse(R"({"axes":[{"usage":48,"target":"RX"}]})");
        pruef("laufendes Pad: anderes Profil wird NICHT uebernommen", !setProfile(pj, "pB"));
        pruef("laufendes Pad: aktives Profil wird uebernommen", setProfile(pj, "pA"));
        g_feeding = false;
        pruef("ohne laufendes Pad: jedes Profil (Live-Vorschau)", setProfile(pj, "pB"));
        {   // Hat ohne festes Geraet: der nicht neutrale gewinnt, egal welches Geraet zuerst sortiert (W3)
            std::lock_guard<std::mutex> lk(g_mx);
            const DWORD hat = (1u << 16) | 0x39;
            g_vals.clear();
            g_vals[AxisKey{ "044F", "0001", hat }] = -1.0;    // erstes Geraet: Hat neutral
            g_vals[AxisKey{ "046D", "0002", hat }] = 0.25;    // zweites Geraet: Hat nach rechts
            const double* hv = findHatVal(1, 0x39);
            pruef("Hat bei zwei Geraeten: der betaetigte zaehlt, nicht der erste", hv && *hv == 0.25);
            g_vals[AxisKey{ "046D", "0002", hat }] = -1.0;
            hv = findHatVal(1, 0x39);
            pruef("Hat bei zwei Geraeten: beide neutral -> neutral", hv && *hv < 0);
            g_vals.clear();
            pruef("Hat ohne Geraet -> kein Wert", findHatVal(1, 0x39) == nullptr);
        }
        { std::lock_guard<std::mutex> lk(g_mx); g_activeId.clear(); g_profile = Profile{}; }
        res += fehler ? ("FEHLER: " + std::to_string(fehler) + "\n") : "ALLE OK\n";
        writeFile(std::wstring(tmp) + L"\\k-toolz-test.txt", res);
        return fehler ? 1 : 0;
    }
    // AMD-Kartenliste (je Karte EIN Eintrag) und Versionsnummer in Windows. Schreibt nur in einen eigenen Test-Schluessel.
    for (int i = 1; i < argc; ++i) if (wcscmp(argv[i], L"--test-mikrofon") == 0) {   // Steuerzeile + Hinweisbilder (als PNG nach %TEMP%), oeffnet kein Mikrofon
        wchar_t tmp[MAX_PATH] = {}; GetEnvironmentVariableW(L"TEMP", tmp, MAX_PATH);
        std::string res; int fehler = 0;
        auto pruef = [&](const char* was, bool ok) { res += std::string(ok ? "OK   " : "FEHL ") + was + "\n"; if (!ok) ++fehler; };
        pruef("Standard: aus, 100 %, Filter an", micZeileFuer(json::object(), false) == "0 0 100 1 ");
        pruef("alles gesetzt", micZeileFuer({ {"streamMic", true}, {"streamMicVolume", 150}, {"streamMicFilter", false}, {"streamMicDevice", "{0.0.1}.{ab}"} }, true) == "1 1 150 0 {0.0.1}.{ab}");
        pruef("Grenzen und falsche Typen", micZeileFuer({ {"streamMic", "ja"}, {"streamMicVolume", 999}, {"streamMicDevice", "a\nb"} }, false) == "0 0 200 1 a b");
        pruef("Pegelzeile wird verbraucht, Zustand nicht", micZeile("MICP 40", true) && !micZeile("MIC: zustand=weg hr=0x88890004", true) && g_micZustand == "weg");
        pruef("kein Ton / Ton da", !micZeile("MIC: still", true) && g_micStill && !micZeile("MIC: ton", true) && !g_micStill);
        micZuruecksetzen(); pruef("Zuruecksetzen", g_micZustand.empty() && !g_micStumm);
        Gdiplus::GdiplusStartupInput gi; ULONG_PTR gt = 0; Gdiplus::GdiplusStartup(&gt, &gi, nullptr);
        {
            CLSID png; CLSIDFromString(L"{557CF406-1A04-11D3-9A73-0000F81EF32E}", &png);
            const Hinweis hs[] = { { HW_LIVE, L"Stream läuft", L"Mikrofon an", HW_MIKRO }, { HW_LIVE, L"Stream läuft", L"Mikrofon aus", HW_LIVE }, { HW_STUMM, L"Mikrofon stumm", L"", HW_STUMM }, { HW_MIKRO, L"Mikrofon an", L"", HW_MIKRO }, { HW_WARNUNG, L"Mikrofon nicht verbunden", L"Der Stream läuft weiter", HW_WARNUNG } };
            int nr = 0; for (auto& h : hs) { auto b = hinweisBild(h, 2.0f); pruef("Hinweisbild", b && b->Save((std::wstring(tmp) + L"\\ktoolz-hinweis-" + std::to_wstring(nr++) + L".png").c_str(), &png, nullptr) == Gdiplus::Ok); }
        }
        Gdiplus::GdiplusShutdown(gt);
        res += fehler ? "FEHLER: " + std::to_string(fehler) + "\n" : "ALLES OK\n";
        writeFile(std::wstring(tmp) + L"\\ktoolz-test-mikrofon.txt", res);
        return fehler ? 1 : 0;
    }
    for (int i = 1; i < argc; ++i) if (wcscmp(argv[i], L"--test-karten") == 0) {
        wchar_t tmp[MAX_PATH] = {}; GetEnvironmentVariableW(L"TEMP", tmp, MAX_PATH);
        std::string res; int fehler = 0;
        auto pruef = [&](const char* was, bool ok) { res += std::string(ok ? "OK   " : "FEHL ") + was + "\n"; if (!ok) ++fehler; };
        std::vector<luadl::Adapter> l;
        for (int k = 0; k < 5; ++k) luadl::addAdapter(l, { k, "Karte A", true, k == 0, 3, 0, 0, {} });
        pruef("fuenf Ausgaenge einer Karte = ein Eintrag, erster Index bleibt", l.size() == 1 && l[0].idx == 0 && l[0].weitere.size() == 4);
        luadl::addAdapter(l, { 7, "Karte A", true, true, 9, 0, 0, {} });
        pruef("zweite baugleiche Karte (anderer Steckplatz) bleibt eigener Eintrag", l.size() == 2);
        luadl::addAdapter(l, { 8, "Onboard", true, false, 18, 0, 0, {} });
        pruef("Onboard-Grafik bleibt eigener Eintrag", l.size() == 3 && !l[2].dedicated);
        luadl::addAdapter(l, { 9, "Ohne PCI", true, true, 0, 0, 0, {} }); luadl::addAdapter(l, { 10, "Ohne PCI", true, true, 0, 0, 0, {} });
        luadl::addAdapter(l, { 11, "Ohne PCI", true, true, -1, -1, -1, {} });
        pruef("ohne gueltige PCI-Adresse wird nichts zusammengefasst", l.size() == 6);
        const luadl::Adapter* a = luadl::cardOf(l, 3);
        pruef("alte Auswahl eines weiteren Ausgangs findet die Karte", a && a->idx == 0);
        pruef("unbekannter Index findet nichts", luadl::cardOf(l, 99) == nullptr);

        pruef("Werkzeuge fuer die Zaehlung in fester Reihenfolge", updateTools({ {"activeModules", {"stream", "osd"}} }) == "osd-stream");
        {
            const std::string q = updateAbfrage({ {"activeModules", {"stream", "osd"}}, {"language", "en"} }, shellVersion() + "@123|&i=1&a=4.1.1");
            pruef("Abfrage nennt Version, Werkzeuge, Vorversion und Weg", q.rfind("m=1&v=" + shellVersion() + "&t=osd-stream&i=1&a=4.1.1&l=", 0) == 0);
            pruef("Merker einer anderen Version wird nicht gemeldet", updateAbfrage(json::object(), "0.0.1@123|&a=0.0.0").empty() && updateAbfrage(json::object(), "").empty());
        }
        pruef("ohne Auswahl gelten alle Werkzeuge", updateTools(json::object()) == "osd-stream-stutter-wheel-launcher");
        pruef("erste Abfrage nach dem Update liegt neben dem Manifest", luupd::firstQueryUrl("https://x.test/updates/k-toolz-components.json", "m=1") == "https://x.test/update-datei.php?m=1");
        pruef("fremder Feed: keine erste Abfrage", luupd::firstQueryUrl("https://x.test/anderes.json", "m=1").empty() && luupd::firstQueryUrl("https://x.test/updates/k-toolz-components.json", "").empty());
        {
            const std::wstring td = std::wstring(tmp) + L"\\ktoolz-test-tausch"; CreateDirectoryW(td.c_str(), nullptr);
            DeleteFileW((td + L"\\k-toolz.exe.old").c_str()); writeFile(td + L"\\k-toolz.exe", "x");
            pruef("ohne Sicherung kein frischer Tausch", luupd::freshSwap(td, "4.1.2", "4.1.2").empty());
            writeFile(td + L"\\k-toolz.exe.old", "x");
            pruef("Tausch erkannt, Kennzeichen beginnt mit der Version", luupd::freshSwap(td, "4.1.2", "4.1.2").rfind("4.1.2@", 0) == 0);
            pruef("anderer Komponentenstand (Installer/Downgrade) zaehlt nicht", luupd::freshSwap(td, "4.1.2", "4.1.1").empty() && luupd::freshSwap(td, "4.1.2", "").empty());
        }

        const wchar_t* K = L"Software\\K-Toolz-Selbsttest-Eintrag";
        auto setz = [&](const wchar_t* n, const std::wstring& v) { RegSetKeyValueW(HKEY_CURRENT_USER, K, n, REG_SZ, v.c_str(), (DWORD)((v.size() + 1) * 2)); };
        auto ist = [&]() { wchar_t b[64] = {}; DWORD cb = sizeof(b); RegGetValueW(HKEY_CURRENT_USER, K, L"DisplayVersion", RRF_RT_REG_SZ, nullptr, b, &cb); return std::wstring(b); };
        RegDeleteTreeW(HKEY_CURRENT_USER, K);
        pruef("ohne Eintrag wird keiner angelegt", !luupd::syncUninstallVersion(L"C:\\Test\\App", L"4.1.2", K) && ist().empty());
        setz(L"InstallLocation", L"C:\\Test\\App\\"); setz(L"DisplayVersion", L"4.1.0");
        pruef("fremder Ordner aendert nichts", !luupd::syncUninstallVersion(L"C:\\Test\\App2", L"4.1.2", K) && ist() == L"4.1.0");
        pruef("eigener Ordner (Gross/Klein, Schraegstrich egal) setzt die Version", luupd::syncUninstallVersion(L"c:\\test\\app", L"4.1.2", K) && ist() == L"4.1.2");
        pruef("zweiter Start schreibt nicht erneut", !luupd::syncUninstallVersion(L"C:\\Test\\App", L"4.1.2", K));
        setz(L"DisplayVersion", L"4.1.2.11");
        pruef("vierteilige Testbuild-Nummer bleibt stehen", !luupd::syncUninstallVersion(L"C:\\Test\\App", L"4.1.2", K) && ist() == L"4.1.2.11");
        setz(L"DisplayVersion", L"4.1.20");
        pruef("4.1.20 gilt nicht als 4.1.2", luupd::syncUninstallVersion(L"C:\\Test\\App", L"4.1.2", K) && ist() == L"4.1.2");
        pruef("unlesbare eigene Version (0.0.0) schreibt nichts", !luupd::syncUninstallVersion(L"C:\\Test\\App", L"0.0.0", K) && ist() == L"4.1.2");
        RegDeleteTreeW(HKEY_CURRENT_USER, K);

        nvmlInitOnce(); luadl::setup();   // echte Hardware: nur Anzahlen, keine Namen
        size_t aus = 0; for (auto& x : luadl::adapters()) aus += 1 + x.weitere.size();
        res += "Hardware: " + std::to_string(luadl::adapters().size()) + " AMD-Karte(n) aus " + std::to_string(aus) + " Treiber-Eintraegen\n";
        res += fehler ? "FEHLER: " + std::to_string(fehler) + "\n" : "ALLES OK\n";
        writeFile(std::wstring(tmp) + L"\\ktoolz-test-karten.txt", res);
        return fehler ? 1 : 0;
    }
    for (int i = 1; i < argc; ++i) if (wcscmp(argv[i], L"--test-osdprofile") == 0) {
        wchar_t tmp[MAX_PATH] = {}; GetEnvironmentVariableW(L"TEMP", tmp, MAX_PATH);
        std::string res; int fehler = 0;
        auto pruef = [&](const char* was, bool ok) { res += std::string(ok ? "OK   " : "FEHL ") + was + "\n"; if (!ok) ++fehler; };
        json s = { {"osdTheme", "neon"}, {"osdScale", 1.2}, {"osdEnabled", true}, {"osdHotkey", "Alt+O"}, {"osdColors", nullptr} };
        json p = json::object();
        pruef("Erststart: Datei wird angelegt", osdprof::normalisiere(p, s));
        pruef("Erststart: Profil Standard aus dem heutigen Satz", osdprof::hat(p, "standard") && jv(p["profile"]["standard"]["werte"], "osdTheme", "") == "neon" && jv(p["profile"]["standard"]["werte"], "osdScale", 0.0) == 1.2);
        pruef("Erststart: globale Schluessel (an/aus, Hotkey) nicht im Profil", !p["profile"]["standard"]["werte"].contains("osdEnabled") && !p["profile"]["standard"]["werte"].contains("osdHotkey"));
        pruef("Erststart: null-Werte werden nicht uebernommen", !p["profile"]["standard"]["werte"].contains("osdColors"));
        pruef("Erststart: Standard ist aktiv und Grundprofil", osdprof::str(p, "aktiv") == "standard" && osdprof::str(p, "grund") == "standard");
        pruef("zweiter Durchlauf aendert nichts", !osdprof::normalisiere(p, s));

        json a = { {"osdTheme", "neon"}, {"osdCorner", "br"}, {"osdEnabled", true}, {"anderes", 7} };
        osdprof::werteAnwenden(a, json{ {"osdTheme", "min"}, {"osdScale", 0.9} });
        pruef("Anwenden setzt Profilwerte", jv(a, "osdTheme", "") == "min" && jv(a, "osdScale", 0.0) == 0.9);
        pruef("Anwenden entfernt im Profil fehlende Schluessel (Werkseinstellung)", !a.contains("osdCorner"));
        pruef("Anwenden laesst globale/fremde Schluessel stehen", jv(a, "osdEnabled", false) && jv(a, "anderes", 0) == 7);

        p["profile"]["p1"] = { {"name", "Nur FPS"}, {"werte", json::object()} };
        p["profile"]["p2"] = { {"name", "Benchmark"}, {"werte", json::object()} };
        osdprof::normalisiere(p, s);
        pruef("neue Profile landen in der Reihenfolge", p["reihe"].size() == 3);
        pruef("Schritt vorwaerts", osdprof::schritt(p, "standard", 1) != "standard");
        pruef("Schritt rueckwaerts vom ersten springt ans Ende", osdprof::schritt(p, p["reihe"][0].get<std::string>(), -1) == p["reihe"][2].get<std::string>());
        pruef("Schritt vom letzten springt zum Anfang", osdprof::schritt(p, p["reihe"][2].get<std::string>(), 1) == p["reihe"][0].get<std::string>());
        osdprof::manuell(p, "p1", false);
        pruef("Wahl ausserhalb eines Spiels wird auch Grundprofil", osdprof::str(p, "aktiv") == "p1" && osdprof::str(p, "grund") == "p1");
        osdprof::manuell(p, "p2", true);
        pruef("Wahl waehrend Automatik aendert das Grundprofil nicht", osdprof::str(p, "aktiv") == "p2" && osdprof::str(p, "grund") == "p1");
        pruef("Wahl eines unbekannten Profils wird abgelehnt", !osdprof::manuell(p, "gibtsnicht", false) && osdprof::str(p, "aktiv") == "p2");

        p["programme"]["spiel.exe"] = "p2"; p["programme"]["alt.exe"] = "p1";
        pruef("Programm-Verknuepfung wird gefunden", osdprof::programmProfil(p, "spiel.exe") == "p2");
        pruef("unbekanntes Programm liefert nichts", osdprof::programmProfil(p, "notepad.exe").empty());
        pruef("Loeschen des aktiven Profils klappt", osdprof::loeschen(p, "p2", s));
        pruef("nach dem Loeschen: aktiv faellt aufs Grundprofil", osdprof::str(p, "aktiv") == "p1");
        pruef("nach dem Loeschen: Programm-Verknuepfung entfernt", !p["programme"].contains("spiel.exe") && p["programme"].contains("alt.exe"));
        pruef("nach dem Loeschen: Reihenfolge ohne das Profil", p["reihe"].size() == 2);
        pruef("Loeschen des Grundprofils klappt", osdprof::loeschen(p, "p1", s));
        pruef("Grundprofil faellt auf Standard zurueck", osdprof::str(p, "grund") == "standard" && osdprof::str(p, "aktiv") == "standard");
        pruef("das letzte Profil laesst sich nicht loeschen", !osdprof::loeschen(p, "standard", s) && osdprof::hat(p, "standard"));

        {   // Automatik ueber laufende Prozesse
            json q = p; q["profile"]["p9"] = { {"name", "Neun"}, {"werte", json::object()} }; osdprof::normalisiere(q, s);
            q["programme"]["a.exe"] = "standard"; q["programme"]["b.exe"] = "p9";
            using S = std::set<std::string>;
            pruef("Automatik: nichts verknuepft laeuft -> nichts tun", osdprof::automatik(q, S{ "x.exe" }, S{}, "").is_null());
            json e1 = osdprof::automatik(q, S{ "x.exe", "a.exe" }, S{ "x.exe" }, "");
            pruef("Automatik: verknuepftes Programm erscheint -> sein Profil", e1.is_object() && e1["exe"] == "a.exe" && e1["id"] == "standard");
            pruef("Automatik: laeuft weiter -> nichts tun", osdprof::automatik(q, S{ "a.exe" }, S{ "a.exe" }, "a.exe").is_null());
            json e2 = osdprof::automatik(q, S{ "a.exe", "b.exe" }, S{ "a.exe" }, "a.exe");
            pruef("Automatik: zweites erscheint -> zuletzt gestartetes gewinnt", e2.is_object() && e2["exe"] == "b.exe" && e2["id"] == "p9");
            json e3 = osdprof::automatik(q, S{ "a.exe" }, S{ "a.exe", "b.exe" }, "b.exe");
            pruef("Automatik: ausloesendes endet, anderes laeuft -> dessen Profil", e3.is_object() && e3["exe"] == "a.exe" && e3["id"] == "standard");
            json e4 = osdprof::automatik(q, S{ "x.exe" }, S{ "a.exe" }, "a.exe");
            pruef("Automatik: letztes endet -> Grundprofil", e4.is_object() && e4["exe"] == "" && e4["id"] == "");
            pruef("Automatik: Erststart mit schon laufendem Spiel -> Profil", osdprof::automatik(q, S{ "b.exe" }, S{}, "").is_object());
            q["programme"].erase("a.exe");
            json e5 = osdprof::automatik(q, S{ "a.exe" }, S{ "a.exe" }, "a.exe");
            pruef("Automatik: Verknuepfung waehrend des Laufs geloest -> Grundprofil", e5.is_object() && e5["exe"] == "");
        }

        pruef("Programmname: Pfad, Gross-/Kleinschreibung, Leerzeichen", osdprof::exeNorm("  C:\\Games\\Foo.EXE ") == "foo.exe");
        pruef("Programmname: .exe wird ergaenzt", osdprof::exeNorm("bar") == "bar.exe");
        pruef("Programmname: leer bleibt leer", osdprof::exeNorm("   ").empty());

        json kaputt = { {"profile", { {"x", 5}, {"y", { {"name", "Y"}, {"werte", { {"osdTheme", "hud"} } } } } } }, {"reihe", json::array({ "gibtsnicht", "y", "y" })}, {"grund", "weg"}, {"aktiv", 3}, {"programme", { {"q.exe", "weg"} } } };
        pruef("kaputte Datei wird repariert", osdprof::normalisiere(kaputt, s));
        pruef("Reparatur: Eintrag ohne Objekt wird leeres Profil mit Namen", jv(kaputt["profile"]["x"], "name", "") == "x" && kaputt["profile"]["x"]["werte"].is_object());
        pruef("Reparatur: Reihenfolge ohne Doppelte und Unbekannte", kaputt["reihe"].size() == 2);
        pruef("Reparatur: Grund- und Aktivprofil gueltig", osdprof::hat(kaputt, osdprof::str(kaputt, "grund")) && osdprof::hat(kaputt, osdprof::str(kaputt, "aktiv")));
        pruef("Reparatur: Verknuepfung auf fehlendes Profil entfernt", kaputt["programme"].empty());
        pruef("neue id kollidiert nie", osdprof::neueId(kaputt, 0) != "x" && !osdprof::hat(kaputt, osdprof::neueId(kaputt, 0)));
        pruef("istProfilSchluessel trennt Darstellung von Global", osdprof::istProfilSchluessel("osdTheme") && !osdprof::istProfilSchluessel("osdEnabled"));

        res = "osdprofile-Selbsttest: " + std::string(fehler ? "FEHLER" : "ok") + "\n" + res;
        writeFile(std::wstring(tmp) + L"\\k-toolz-test.txt", res);
        return fehler ? 1 : 0;
    }
    // Selbsttest Absturzklasse (Pruefbericht 09.12., L1/S7/P10/T9): beschaedigte Daten duerfen
    // weder beim Lesen werfen noch - falls doch etwas wirft - einen Thread und damit die App beenden.
    // Selbsttest Stream-Verschluesselung: TLS-Server NUR auf 127.0.0.1 (kein Lauschen nach aussen, keine
    // Portfreigabe, kein Let's Encrypt). Prueft Handshake, grosse Antworten, Upload, SSE ueber TLS, Klartext-
    // Umleitung, Zertifikatsablage (DPAPI speichern/laden) und die Link-Umschreibung.
    for (int i = 1; i < argc; ++i) if (wcscmp(argv[i], L"--test-tls") == 0) {
        wchar_t tmp[MAX_PATH] = {}; GetEnvironmentVariableW(L"TEMP", tmp, MAX_PATH);
        std::string res; int fehler = 0;
        auto pruef = [&](const std::string& was, bool ok) { res += std::string(ok ? "OK   " : "FEHL ") + was + "\n"; if (!ok) ++fehler; };
        // Ablage in einem eigenen Testordner (nicht im Datenordner der App)
        std::wstring tdir = std::wstring(tmp) + L"\\k-toolz-tls-test";
        CreateDirectoryW(tdir.c_str(), nullptr);
        lucert::init(tdir, [&](const std::string& m) { res += "     log: " + m + "\n"; });
        // Zertifikatsabruf: Let's Encrypt liefert direkt nach dem Abschluss gelegentlich noch 404
        {
            auto probe = [&](std::vector<int> antworten, int& abrufe, int& gewartet) {
                abrufe = 0; gewartet = 0;
                return lucert::Acme::zertifikatHolen([&]() { lucert::HttpResp r; r.status = antworten[(std::min)((size_t)abrufe, antworten.size() - 1)]; ++abrufe; return r; },
                                                     [&](int ms) { gewartet += ms; }).status;
            };
            int n = 0, w = 0, st = probe({ 200 }, n, w);
            pruef("Zertifikatsabruf: sofort da = ein Abruf ohne Wartezeit", st == 200 && n == 1 && w == 0);
            st = probe({ 404, 404, 200 }, n, w);
            pruef("Zertifikatsabruf: zweimal 404, dann da", st == 200 && n == 3 && w == 3000);
            st = probe({ 0, 503, 200 }, n, w);
            pruef("Zertifikatsabruf: Netz- und Serverfehler werden wiederholt", st == 200 && n == 3);
            st = probe({ 403 }, n, w);
            pruef("Zertifikatsabruf: endgueltige Ablehnung wird nicht wiederholt", st == 403 && n == 1);
            st = probe({ 404 }, n, w);
            pruef("Zertifikatsabruf: dauerhaft 404 endet nach 30 s", st == 404 && n == 8 && w == 30000);
        }
        // Selbstsigniertes Testzertifikat fuer 127.0.0.1 (nur fuer diesen Test)
        std::string err;
        std::wstring keyName = L"K-Toolz-TLS-selbsttest-" + lucert::widen(lucert::randomToken(6));
        NCRYPT_KEY_HANDLE key = lucert::createKey(keyName, NCRYPT_RSA_ALGORITHM, &err);
        PCCERT_CONTEXT cert = nullptr;
        if (key) {
            BYTE subj[256]; DWORD subjLen = sizeof(subj);
            CertStrToNameW(X509_ASN_ENCODING, L"CN=K-Toolz Selbsttest", CERT_X500_NAME_STR, nullptr, subj, &subjLen, nullptr);
            CERT_NAME_BLOB sb{ subjLen, subj };
            std::vector<BYTE> san; lucert::sanExtension("127.0.0.1", san);
            CERT_EXTENSION ext[1] = { { (LPSTR)szOID_SUBJECT_ALT_NAME2, FALSE, { (DWORD)san.size(), san.data() } } };
            CERT_EXTENSIONS exts{ 1, ext };
            CRYPT_KEY_PROV_INFO kpi{}; kpi.pwszContainerName = (LPWSTR)keyName.c_str(); kpi.pwszProvName = (LPWSTR)MS_KEY_STORAGE_PROVIDER;
            CRYPT_ALGORITHM_IDENTIFIER alg{ (LPSTR)szOID_RSA_SHA256RSA, { 0, nullptr } };
            SYSTEMTIME s0, s1; GetSystemTime(&s0); s1 = s0; s1.wYear += 1;
            cert = CertCreateSelfSignCertificate((HCRYPTPROV_OR_NCRYPT_KEY_HANDLE)key, &sb, 0, &kpi, &alg, &s0, &s1, &exts);
        }
        pruef("Testzertifikat erzeugt" + (err.empty() ? std::string() : " (" + err + ")"), cert != nullptr);
        // Ablage: speichern (DPAPI) und wieder laden - derselbe Weg wie ein Let's-Encrypt-Zertifikat
        lucert::Info geladen;
        if (cert && key) {
            std::string se; bool gesichert = lucert::save("letsencrypt", "127.0.0.1", key, cert, {}, &se);
            pruef("Zertifikat verschluesselt abgelegt" + (se.empty() ? std::string() : " (" + se + ")"), gesichert);
            geladen = lucert::findCached("127.0.0.1", "letsencrypt", 3600);
            pruef("Zertifikat aus der Ablage geladen (mit privatem Schluessel)", geladen.ctx != nullptr && lucert::hasPrivateKey(geladen.ctx));
            pruef("Ablage: andere IP findet nichts", lucert::findCached("127.0.0.2", "letsencrypt", 3600).ctx == nullptr);
            pruef("Ablage: zu kurze Restlaufzeit findet nichts", lucert::findCached("127.0.0.1", "letsencrypt", 2LL * 366 * 86400).ctx == nullptr);
        }
        // Widerruf: Wann gehoert eine Adresse nicht mehr zum PC?
        {
            const std::vector<std::string> v6 = { "2001:db8::1", "2001:db8::2" };
            pruef("Adresse: Router meldet dieselbe -> behalten", bcZertAdresseWeg("198.51.100.7", "198.51.100.7", "203.0.113.9", v6) == 0);   // auch mit VPN
            pruef("Adresse: Internet sieht dieselbe -> behalten", bcZertAdresseWeg("198.51.100.7", "", "198.51.100.7", v6) == 0);
            pruef("Adresse: Router meldet eine andere -> widerrufen", bcZertAdresseWeg("198.51.100.7", "203.0.113.9", "", v6) == 1);
            pruef("Adresse: Router ohne Antwort, Internet sieht eine andere -> abwarten", bcZertAdresseWeg("198.51.100.7", "", "203.0.113.9", v6) == 2);
            pruef("Adresse: Router offline (0.0.0.0) -> behalten", bcZertAdresseWeg("198.51.100.7", "0.0.0.0", "", v6) == 0);
            pruef("Adresse: Router hinter Router oder Carrier-NAT ist kein Beleg", bcZertAdresseWeg("198.51.100.7", "192.168.178.2", "", v6) == 0 && bcZertAdresseWeg("198.51.100.7", "100.64.1.1", "", v6) == 0);
            pruef("Adresse: IPv6 noch am PC -> behalten", bcZertAdresseWeg("2001:db8::2", "", "", v6) == 0);
            pruef("Adresse: IPv6 nicht mehr am PC -> widerrufen", bcZertAdresseWeg("2001:db8::3", "", "", v6) == 1);
            pruef("Adresse: gerade kein IPv6 -> behalten", bcZertAdresseWeg("2001:db8::3", "", "", {}) == 0);
        }
        // Widerruf gegen einen nachgebauten Let's-Encrypt-Server (nur 127.0.0.1)
        if (cert && key) {
            const int ap = 48788; const std::string b = "http://127.0.0.1:" + std::to_string(ap);
            lusrv::HttpServer le; std::mutex mx; int modus = 0, routerFragen = 0; json konto, wid, kopf; std::string nonceIn; int zaehl = 0;
            auto teil = [](const std::string& body, const char* k) { json j = json::parse(body, nullptr, false); auto v = lucert::unb64(j.is_object() ? j.value(k, "") : ""); return json::parse(std::string(v.begin(), v.end()), nullptr, false); };
            bool auf = le.start(ap, [&](const lusrv::Request& rq) {
                std::lock_guard<std::mutex> g(mx); lusrv::Response r; r.headers["Replay-Nonce"] = "n" + std::to_string(++zaehl);
                if (rq.path == "/dir") { r.status = modus == 1 ? 503 : 200; r.body = json{ {"newNonce", b + "/nonce"}, {"newAccount", b + "/konto"}, {"revokeCert", b + "/weg"} }.dump(); }
                else if (rq.path == "/nonce") r.status = 200;
                else if (rq.path == "/konto") { konto = teil(rq.body, "payload"); r.status = 200; r.headers["Location"] = b + "/konto/1"; r.body = "{}"; }
                else if (rq.path == "/weg") {
                    wid = teil(rq.body, "payload"); kopf = teil(rq.body, "protected"); r.status = modus == 0 ? 200 : 400;
                    if (modus == 2) { r.status = 403; r.body = "{\"type\":\"urn:ietf:params:acme:error:unauthorized\",\"detail\":\"nein\"}"; }
                    if (modus == 3) r.body = "{\"type\":\"urn:ietf:params:acme:error:alreadyRevoked\",\"detail\":\"schon\"}";
                }
                return r; }, true);
            pruef("Widerruf: nachgebauter Dienst gestartet", auf);
            auto lauf = [&](int m, const std::string& router, const std::string& stun, const std::vector<std::string>& v6, int64_t t) { { std::lock_guard<std::mutex> g(mx); modus = m; wid = json(); }
                return bcZertAufraeumen(b + "/dir", [&]() { ++routerFragen; return router; }, stun, v6, t); };
            auto ablage = [&]() { return lucert::leAkten().size(); };
            auto neu = [&](const std::string& ip) { std::string se; return lucert::save("letsencrypt", ip, key, cert, {}, &se); };
            const std::string der((const char*)cert->pbCertEncoded, cert->cbCertEncoded); const int64_t t0 = lucert::unixNow();
            if (auf) {
                neu("198.51.100.7"); neu("2001:db8::9"); const size_t alle = ablage();   // dazu das Zertifikat fuer 127.0.0.1
                pruef("Widerruf: Ablage gelesen", alle == 3);
                pruef("Widerruf: Adressen noch da -> kein Aufruf", lauf(0, "198.51.100.7", "127.0.0.1", { "2001:db8::9" }, t0) == 0 && wid.is_null() && ablage() == 3);
                neu("127.0.0.1");
                pruef("Widerruf: Dienst nicht erreichbar -> Zertifikat bleibt fuer den naechsten Versuch", lauf(1, "", "127.0.0.1", { "2001:db8::1" }, t0) == 0 && ablage() == 3);
                pruef("Widerruf: alte IPv6-Adresse widerrufen und geloescht", lauf(0, "", "127.0.0.1", { "2001:db8::1" }, t0) == 1 && ablage() == 2);
                pruef("Widerruf: richtiges Zertifikat, Grund 5", wid.is_object() && wid.value("reason", 0) == 5 && wid.value("certificate", "") == lucert::b64(der, true));
                pruef("Widerruf: mit bestehendem Konto unterschrieben, keins angelegt", konto.is_object() && konto.value("onlyReturnExisting", false) && kopf.is_object() && kopf.value("kid", "") == b + "/konto/1" && kopf.value("url", "") == b + "/weg");
                pruef("Widerruf: ohne Router erst abwarten", lauf(0, "", "127.0.0.1", {}, t0 + 600) == 0 && ablage() == 2);
                pruef("Widerruf: nach einer Stunde doch", lauf(0, "", "127.0.0.1", {}, t0 + 4300) == 1 && ablage() == 1);
                neu("198.51.100.8"); pruef("Widerruf: schon widerrufen gilt als erledigt", lauf(3, "", "127.0.0.1", {}, t0) == 0 && lauf(3, "", "127.0.0.1", {}, t0 + 3700) == 1 && ablage() == 1);
                neu("2001:db8::8"); pruef("Widerruf: endgueltig abgelehnt -> Schluessel trotzdem geloescht", lauf(2, "", "127.0.0.1", { "2001:db8::1" }, t0) == 0 && ablage() == 1);
                le.stop();
            }
        }
        if (key) NCryptFreeObject(key);
        auto cred = std::make_shared<lutls::TlsCred>();
        bool credOk = geladen.ctx && cred->init(geladen.ctx, &err);
        pruef("TLS-Anmeldeinformation aus dem geladenen Zertifikat", credOk);
        // Server nur auf 127.0.0.1
        const int port = 48787;
        lusrv::HttpServer srv;
        std::string gross(300000, 'x'); for (size_t k = 0; k < gross.size(); ++k) gross[k] = (char)('a' + k % 26);
        bool up = srv.start(port, [&](const lusrv::Request& rq) {
            lusrv::Response r;
            if (rq.path == "/x") { r.status = 200; r.body = "hallo"; }
            else if (rq.path == "/gross") { r.status = 200; r.body = gross; }
            else if (rq.path == "/echo") { r.status = 200; r.body = std::to_string(rq.body.size()) + ":" + (rq.body.size() >= 3 ? rq.body.substr(rq.body.size() - 3) : ""); }
            else if (rq.path == "/sse") { r.status = 200; r.takeoverSse = true; }
            else if (rq.path == "/herkunft") { r.status = bcHerkunftOk(rq, false) ? 200 : 403; }   // dieselbe Pruefung wie /whep
            return r;
        }, true);
        pruef("Testserver auf 127.0.0.1 gestartet", up);
        struct TR { int status = 0; std::string body, location; };
        auto hole = [&](bool https, const wchar_t* method, const std::wstring& path, const std::string& body, const std::wstring& kopf = L"") {
            TR r;
            HINTERNET ses = WinHttpOpen(L"K-Toolz-Selbsttest", WINHTTP_ACCESS_TYPE_NO_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
            if (!ses) return r;
            WinHttpSetTimeouts(ses, 5000, 5000, 5000, 5000);
            HINTERNET con = WinHttpConnect(ses, L"127.0.0.1", (INTERNET_PORT)port, 0);
            HINTERNET req = con ? WinHttpOpenRequest(con, method, path.c_str(), nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, https ? WINHTTP_FLAG_SECURE : 0) : nullptr;
            if (req) {
                DWORD fl = SECURITY_FLAG_IGNORE_UNKNOWN_CA | SECURITY_FLAG_IGNORE_CERT_CN_INVALID | SECURITY_FLAG_IGNORE_CERT_DATE_INVALID | SECURITY_FLAG_IGNORE_CERT_WRONG_USAGE;
                if (https) WinHttpSetOption(req, WINHTTP_OPTION_SECURITY_FLAGS, &fl, sizeof(fl));
                DWORD nr = WINHTTP_DISABLE_REDIRECTS; WinHttpSetOption(req, WINHTTP_OPTION_DISABLE_FEATURE, &nr, sizeof(nr));
                if (WinHttpSendRequest(req, kopf.empty() ? WINHTTP_NO_ADDITIONAL_HEADERS : kopf.c_str(), kopf.empty() ? 0 : (DWORD)-1, body.empty() ? WINHTTP_NO_REQUEST_DATA : (LPVOID)body.data(), (DWORD)body.size(), (DWORD)body.size(), 0)
                    && WinHttpReceiveResponse(req, nullptr)) {
                    DWORD st = 0, sz = sizeof(st);
                    WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &st, &sz, WINHTTP_NO_HEADER_INDEX);
                    r.status = (int)st;
                    wchar_t lb[1024] = {}; DWORD lsz = sizeof(lb);
                    if (WinHttpQueryHeaders(req, WINHTTP_QUERY_LOCATION, WINHTTP_HEADER_NAME_BY_INDEX, lb, &lsz, WINHTTP_NO_HEADER_INDEX)) r.location = narrow(lb);
                    for (;;) { DWORD av = 0; if (!WinHttpQueryDataAvailable(req, &av) || !av) break; size_t o = r.body.size(); r.body.resize(o + av); DWORD got = 0;
                        if (!WinHttpReadData(req, &r.body[o], av, &got)) { r.body.resize(o); break; } r.body.resize(o + got); if (!got) break; }
                }
            }
            if (req) WinHttpCloseHandle(req); if (con) WinHttpCloseHandle(con); WinHttpCloseHandle(ses);
            return r;
        };
        if (up) {
            // ohne Zertifikat: wie bisher Klartext
            TR p0 = hole(false, L"GET", L"/x", "");
            pruef("ohne Verschluesselung: Klartext wie bisher", p0.status == 200 && p0.body == "hallo");
            TR t0 = hole(true, L"GET", L"/x", "");
            pruef("ohne Verschluesselung: TLS-Anfrage wird abgewiesen", t0.status == 0);
            if (credOk) {
                srv.setTls(cred, cred);
                TR t1 = hole(true, L"GET", L"/x", "");
                pruef("TLS: Anfrage beantwortet", t1.status == 200 && t1.body == "hallo");
                TR t2 = hole(true, L"GET", L"/gross", "");
                pruef("TLS: 300-KB-Antwort vollstaendig und unverfaelscht", t2.status == 200 && t2.body == gross);
                std::string up100(100000, 'u'); up100 += "end";
                TR t3 = hole(true, L"POST", L"/echo", up100);
                pruef("TLS: 100-KB-Upload vollstaendig angekommen", t3.status == 200 && t3.body == std::to_string(up100.size()) + ":end");
                TR p1 = hole(false, L"GET", L"/x", "");
                pruef("TLS aktiv: Klartext aus dem eigenen Netz bleibt erlaubt (App-Vorschau)", p1.status == 200 && p1.body == "hallo");
                const std::wstring eigen = L"://127.0.0.1:" + std::to_wstring(port);
                pruef("TLS: Browser-Ursprung https://<Host> wird angenommen (Player-Verbindung)", hole(true, L"POST", L"/herkunft", "x", L"Origin: https" + eigen).status == 200);
                pruef("TLS: Ursprung http://<Host> wird abgelehnt", hole(true, L"POST", L"/herkunft", "x", L"Origin: http" + eigen).status == 403);
                pruef("TLS: fremder Ursprung wird abgelehnt", hole(true, L"POST", L"/herkunft", "x", L"Origin: https://example.org").status == 403);
                pruef("Klartext: Ursprung http://<Host> wird angenommen", hole(false, L"POST", L"/herkunft", "x", L"Origin: http" + eigen).status == 200);
                srv.testAlleExtern(true);
                TR p2 = hole(false, L"GET", L"/x?a=1", "");
                pruef("TLS aktiv: Klartext von aussen -> 301 auf https mit Pfad", p2.status == 301 && p2.location == "https://127.0.0.1:" + std::to_string(port) + "/x?a=1" && p2.body.empty());
                TR t4 = hole(true, L"GET", L"/x", "");
                pruef("TLS aktiv: von aussen per TLS bedient", t4.status == 200 && t4.body == "hallo");
                srv.testAlleExtern(false);
                auto sseProbe = [&](bool https, std::string& a, std::string& b, DWORD& fehler2) {
                    HINTERNET ses = WinHttpOpen(L"K-Toolz-Selbsttest", WINHTTP_ACCESS_TYPE_NO_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
                    WinHttpSetTimeouts(ses, 5000, 5000, 5000, 5000);
                    HINTERNET con = WinHttpConnect(ses, L"127.0.0.1", (INTERNET_PORT)port, 0);
                    HINTERNET req = WinHttpOpenRequest(con, L"GET", L"/sse", nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, https ? WINHTTP_FLAG_SECURE : 0);
                    DWORD fl = SECURITY_FLAG_IGNORE_UNKNOWN_CA | SECURITY_FLAG_IGNORE_CERT_CN_INVALID | SECURITY_FLAG_IGNORE_CERT_DATE_INVALID | SECURITY_FLAG_IGNORE_CERT_WRONG_USAGE;
                    WinHttpSetOption(req, WINHTTP_OPTION_SECURITY_FLAGS, &fl, sizeof(fl));
                    // Erst warten, bis Daten da sind, dann genau so viel lesen: ohne Laengenangabe wartet
                    // WinHttpReadData sonst, bis der Puffer voll ist (Messung 15.12.: Rundsendung "fehlte").
                    auto lies = [&](std::string& z) { DWORD av = 0; if (!WinHttpQueryDataAvailable(req, &av)) { fehler2 = GetLastError(); return; }
                        z.resize(av); DWORD got = 0; if (av && WinHttpReadData(req, &z[0], av, &got)) z.resize(got); else { z.clear(); fehler2 = GetLastError(); } };
                    if (WinHttpSendRequest(req, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) && WinHttpReceiveResponse(req, nullptr)) {
                        lies(a);
                        Sleep(300);   // der Server-Thread uebergibt die Verbindung erst NACH dem Senden der Begruessung an den Hub
                        srv.sse.broadcast("data: probe\n\n");
                        lies(b);
                    }
                    WinHttpCloseHandle(req); WinHttpCloseHandle(con); WinHttpCloseHandle(ses);
                };
                {
                    std::string a, b; DWORD fe = 0;
                    srv.setTls(nullptr, nullptr); sseProbe(false, a, b, fe);
                    res += "     sse klartext: a=" + std::to_string(a.size()) + " b=" + std::to_string(b.size()) + " fehler=" + std::to_string(fe) + "\n";
                    srv.setTls(cred, cred);
                    std::string a2, b2; DWORD fe2 = 0; sseProbe(true, a2, b2, fe2);
                    res += "     sse tls: a=" + std::to_string(a2.size()) + " b=" + std::to_string(b2.size()) + " fehler=" + std::to_string(fe2) + "\n";
                    pruef("Klartext: SSE-Rundsendung kommt an (Vergleich)", b.find("data: probe") != std::string::npos);
                    pruef("TLS: SSE-Begruessung kommt an", a2.find(":ok") != std::string::npos);
                    pruef("TLS: SSE-Rundsendung kommt an", b2.find("data: probe") != std::string::npos);
                }
            }
            srv.stop();
        }
        // Adress-Einordnung fuer die Klartext-Regel
        pruef("lokal: 127.0.0.1", lusrv::istLokaleAdresse("127.0.0.1"));
        pruef("lokal: ::1", lusrv::istLokaleAdresse("::1"));
        pruef("lokal: 192.168.1.5", lusrv::istLokaleAdresse("192.168.1.5"));
        pruef("lokal: 10.1.2.3", lusrv::istLokaleAdresse("10.1.2.3"));
        pruef("lokal: 172.20.0.1", lusrv::istLokaleAdresse("172.20.0.1"));
        pruef("lokal: fe80::1", lusrv::istLokaleAdresse("fe80::1"));
        pruef("lokal: fd12::1", lusrv::istLokaleAdresse("fd12::1"));
        pruef("extern: 172.32.0.1", !lusrv::istLokaleAdresse("172.32.0.1"));
        pruef("extern: 8.8.8.8", !lusrv::istLokaleAdresse("8.8.8.8"));
        pruef("extern: 2001:db8::1", !lusrv::istLokaleAdresse("2001:db8::1"));
        pruef("extern: 100.64.1.1 (Carrier-NAT)", !lusrv::istLokaleAdresse("100.64.1.1"));
        // Link-Umschreibung
        pruef("Link IPv4 -> https", bcLinkSchema("http://198.51.100.7:8787/", "198.51.100.7", true) == "https://198.51.100.7:8787/");
        pruef("Link IPv6 -> https", bcLinkSchema("http://[2001:db8::5]:8787/", "[2001:db8::5]", true) == "https://[2001:db8::5]:8787/");
        pruef("Link andere Adresse bleibt", bcLinkSchema("http://198.51.100.8:8787/", "198.51.100.7", true) == "http://198.51.100.8:8787/");
        pruef("Link Teilen-URL bleibt", bcLinkSchema("https://k-toolz.de/gruppe.php?s=ABC", "198.51.100.7", true) == "https://k-toolz.de/gruppe.php?s=ABC");
        pruef("Link zurueck auf http", bcLinkSchema("https://[2001:db8::5]:8787/", "[2001:db8::5]", false) == "http://[2001:db8::5]:8787/");
        pruef("Link Praefix-Falle (198.51.100.70)", bcLinkSchema("http://198.51.100.70:8787/", "198.51.100.7", true) == "http://198.51.100.70:8787/");
        // Aufraeumen: Schluessel aus dem Windows-Speicher, Testzertifikat, Testordner
        cred.reset();
        lucert::release(geladen);
        if (cert) CertFreeCertificateContext(cert);
        lucert::deleteKey(keyName);
        pruef("Schluessel wieder aus dem Windows-Speicher entfernt", lucert::openKey(keyName) == 0);
        { WIN32_FIND_DATAW fd; std::wstring zd = tdir + L"\\Zertifikate"; HANDLE h = FindFirstFileW((zd + L"\\*").c_str(), &fd);
          if (h != INVALID_HANDLE_VALUE) { do { if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) DeleteFileW((zd + L"\\" + fd.cFileName).c_str()); } while (FindNextFileW(h, &fd)); FindClose(h); }
          RemoveDirectoryW(zd.c_str()); RemoveDirectoryW(tdir.c_str()); }
        writeFile(std::wstring(tmp) + L"\\k-toolz-test.txt", res);
        return fehler ? 1 : 0;
    }
    for (int i = 1; i < argc; ++i) if (wcscmp(argv[i], L"--test-obs") == 0) {   // OBS-Einrichtung an nachgebauten Ordnern unter %TEMP%; beruehrt kein echtes OBS
        wchar_t tmp[MAX_PATH] = {}; GetEnvironmentVariableW(L"TEMP", tmp, MAX_PATH); std::string res; int fehler = 0;
        auto pruef = [&](const std::string& was, bool ok) { res += (ok ? "OK   " : "FEHL ") + was + "\n"; if (!ok) ++fehler; };
        const std::wstring w = std::wstring(tmp) + L"\\obs-nachbau-" + std::to_wstring(GetTickCount64()); std::error_code ec;
        auto ort = [&](const wchar_t* n, int v) { ObsOrt o; o.exe = L"x"; o.version = v; o.konfig = w + L"\\" + n + L"\\obs-studio"; o.profile = o.konfig + L"\\basic\\profiles"; std::filesystem::create_directories(o.profile, ec); return o; };
        auto lies = [&](const ObsOrt& o) { return ObsIni(readFile(obsProfilOrdner(o) + L"\\basic.ini")); };
        {   // bisheriges Profil: einfacher Modus, 1440p-Leinwand, HDR, Surround, Konto
            ObsOrt o = ort(L"a", 33); const std::wstring alt = o.profile + L"\\Unbenannt"; std::filesystem::create_directories(alt, ec);
            const std::string ini = "\xEF\xBB\xBF[General]\r\nName=Unbenannt\r\n\r\n[Output]\r\nMode=Simple\r\n\r\n[SimpleOutput]\r\nFilePath=D:\\\\Videos\r\nRecFormat2=mkv\r\n\r\n[Auth]\r\nType=Twitch\r\n\r\n[Twitch]\r\nToken=geheim\r\n\r\n[Video]\r\nBaseCX=2560\r\nBaseCY=1440\r\nOutputCX=1280\r\nOutputCY=720\r\nFPSCommon=30\r\nColorFormat=P010\r\nColorSpace=2100PQ\r\n\r\n[Audio]\r\nSampleRate=44100\r\nChannelSetup=7.1\r\n\r\n[Hotkeys]\r\nX={\"bindings\":[{\"key\":\"OBS_KEY_F9\"}]}\r\n";
            const std::string nutzer = "\xEF\xBB\xBF[General]\r\nFirstRun=true\r\n\r\n[Basic]\r\nProfile=Unbenannt\r\nProfileDir=Unbenannt\r\n";
            writeFile(alt + L"\\basic.ini", ini); writeFile(alt + L"\\service.json", "{\"type\":\"rtmp_common\"}"); writeFile(o.konfig + L"\\user.ini", nutzer);
            pruef("vorher: nicht eingerichtet", !obsProfilPasst(obsProfilOrdner(o))); pruef("Profil geschrieben", obsProfilSchreiben(o, false));
            const std::wstring p = obsProfilOrdner(o); ObsIni n = lies(o); const std::string t = n.text();
            pruef("Ordner heisst wie in OBS", std::filesystem::path(p).filename() == L"KToolz"); pruef("Name im Profil", n.wert("General", "Name") == "K-Toolz"); pruef("sendet an K-Toolz", obsProfilPasst(p));
            pruef("bisheriges Profil unveraendert", readFile(alt + L"\\basic.ini") == ini && readFile(alt + L"\\service.json") == "{\"type\":\"rtmp_common\"}"); pruef("Benutzerdatei von OBS unveraendert", readFile(o.konfig + L"\\user.ini") == nutzer);
            pruef("Leinwand bleibt, Ausgabe 1080p60", n.wert("Video", "BaseCX") == "2560" && n.wert("Video", "OutputCX") == "1920" && n.wert("Video", "OutputCY") == "1080" && n.wert("Video", "FPSCommon") == "60" && n.wert("Video", "FPSType") == "0");
            pruef("kein HDR, kein Surround", n.wert("Video", "ColorFormat") == "NV12" && n.wert("Video", "ColorSpace") == "709" && n.wert("Audio", "ChannelSetup") == "Stereo" && n.wert("Audio", "SampleRate") == "48000");
            pruef("erweiterter Modus, Opus", n.wert("Output", "Mode") == "Advanced" && n.wert("AdvOut", "AudioEncoder") == "ffmpeg_opus"); pruef("Aufnahmeordner uebernommen", n.wert("AdvOut", "RecFilePath") == "D:\\Videos");
            pruef("Tastenkuerzel uebernommen", n.roh("Hotkeys", "X") == "{\"bindings\":[{\"key\":\"OBS_KEY_F9\"}]}"); pruef("Zugangsdaten anderer Dienste nicht kopiert", t.find("geheim") == std::string::npos && t.find("[Auth]") == std::string::npos);
            const json e = json::parse(readFile(p + L"\\streamEncoder.json"), nullptr, false); pruef("Encoder-Werte", jv(e, "bitrate", 0) == 8000 && jv(e, "keyint_sec", 0) == 1 && jv(e, "rate_control", std::string()) == "CBR");
            ObsIni g = lies(o); g.setzeRoh("Video", "OutputCY", "720"); writeFile(p + L"\\basic.ini", g.text()); obsToken(true);
            pruef("neuer Schluessel: Einrichtung noetig", !obsProfilPasst(p)); pruef("nachziehen laesst eigene Aenderungen stehen", obsProfilSchreiben(o, false) && obsProfilPasst(p) && lies(o).wert("Video", "OutputCY") == "720");
            pruef("neu einrichten setzt alles zurueck", obsProfilSchreiben(o, true) && lies(o).wert("Video", "OutputCY") == "1080"); int anzahl = 0; for (auto& d : std::filesystem::directory_iterator(o.profile, ec)) { (void)d; ++anzahl; } pruef("kein zweites K-Toolz-Profil", anzahl == 2);
        }
        {   ObsOrt o = ort(L"b", 33); pruef("OBS nie geoeffnet: Profil geschrieben", obsProfilSchreiben(o, false)); ObsIni n = lies(o); pruef("OBS nie geoeffnet: Bildgroesse gesetzt", atoi(n.wert("Video", "BaseCX").c_str()) >= 32 && atoi(n.wert("Video", "OutputCY").c_str()) >= 32); pruef("OBS nie geoeffnet: kein Einrichtungsassistent", ObsIni(readFile(o.konfig + L"\\user.ini")).wert("General", "FirstRun") == "true"); }
        {   ObsOrt o = ort(L"c", 33); std::filesystem::create_directories(o.profile + L"\\KToolz", ec); writeFile(o.profile + L"\\KToolz\\basic.ini", "[General]\r\nName=KToolz\r\n"); writeFile(o.konfig + L"\\global.ini", "[Basic]\r\nProfileDir=KToolz\r\n");
            pruef("fremdes Profil im Ordner KToolz bleibt", obsProfilSchreiben(o, false) && readFile(o.profile + L"\\KToolz\\basic.ini") == "[General]\r\nName=KToolz\r\n" && obsProfilPasst(o.profile + L"\\KToolz2")); pruef("Update von OBS 30: global.ini gilt, user.ini entsteht nicht", !obsDa(o.konfig + L"\\user.ini")); }
        pruef("Encodernamen", obsEncoderName("h264_nvenc", 33) == "obs_nvenc_h264_tex" && obsEncoderName("h264_nvenc", 30) == "jim_nvenc" && obsEncoderName("h264_amf", 33) == "h264_texture_amf" && obsEncoderName("h264_qsv", 33) == "obs_qsv11_v2" && obsEncoderName("x264", 33) == "obs_x264");
        std::filesystem::remove_all(w, ec); res += fehler ? std::to_string(fehler) + " FEHLER\n" : "ALLES OK\n";
        writeFile(std::wstring(tmp) + L"\\test-obs.txt", res); return fehler ? 1 : 0;
    }
    for (int i = 1; i < argc; ++i) if (wcscmp(argv[i], L"--test-robust") == 0) {
        wchar_t tmp[MAX_PATH] = {}; GetEnvironmentVariableW(L"TEMP", tmp, MAX_PATH);
        std::string res; int fehler = 0;
        auto pruef = [&](const char* was, bool ok) {
            res += std::string(ok ? "OK   " : "FEHL ") + was + "\n"; if (!ok) ++fehler;
        };
        json kaputt = json::parse(R"({"path": 5, "name": ["x"], "hdr": "ja", "zahl": "viel", "ok": "text", "n": 7})");
        pruef("Zeichenkette erwartet, Zahl vorhanden -> Vorgabe", jv(kaputt, "path", "") == "");
        pruef("Zeichenkette erwartet, Liste vorhanden -> Vorgabe", jv(kaputt, "name", std::string("v")) == "v");
        pruef("Wahrheitswert erwartet, Text vorhanden -> Vorgabe", jv(kaputt, "hdr", false) == false);
        pruef("Zahl erwartet, Text vorhanden -> Vorgabe", jv(kaputt, "zahl", 3) == 3);
        pruef("passender Typ wird gelesen (Text)", jv(kaputt, "ok", "") == "text");
        pruef("passender Typ wird gelesen (Zahl)", jv(kaputt, "n", 0) == 7);
        pruef("fehlender Schluessel -> Vorgabe", jv(kaputt, "fehlt", 1.5) == 1.5);
        pruef("kein Objekt (Zahl) -> Vorgabe", jv(json(42), "path", "x") == "x");
        pruef("kein Objekt (Liste) -> Vorgabe", jv(json::array({1, 2}), "hdr", true) == true);
        pruef("kein Objekt (null) -> Vorgabe", jv(json(nullptr), "name", "") == "");
        pruef("verworfener Parse -> Vorgabe", jv(json::parse("{kaputt", nullptr, false), "a", 9) == 9);
        {   // Bibliothekseintraege wie im Fremdstart-Takt lesen: Nicht-Objekte und falsche Typen
            json lib = json::parse(R"([7, "text", null, {"path": 1, "name": 2, "hdr": 3}, {"path": "a.exe", "name": "A", "hdr": true}])");
            int gut = 0; bool warf = false;
            try { for (auto& g : lib) { std::string p = jv(g, "path", ""); std::string n = jv(g, "name", ""); bool h = jv(g, "hdr", false); if (!p.empty() && n == "A" && h) ++gut; } }
            catch (...) { warf = true; }
            pruef("Bibliothek mit fehlerhaften Eintraegen: keine Ausnahme", !warf);
            pruef("Bibliothek mit fehlerhaften Eintraegen: der gute Eintrag bleibt lesbar", gut == 1);
        }
        pruef("Hotkey-Pause: Einstellung mit falschem Typ pausiert nicht und wirft nicht", !hotkeysPausedFor("spiel.exe", json{ {"hotkeyPauseExes", 5} }));
        pruef("Hotkey-Pause: Einstellungen sind kein Objekt", !hotkeysPausedFor("spiel.exe", json::array()));
        {   // Thread-Fangnetz: eine entweichende Ausnahme beendet nur den Thread
            std::atomic<int> lief{ 0 };
            fadenStart([&]() { lief += 1; throw std::runtime_error("Test"); }).join();
            fadenStart([&]() { lief += 1; throw 7; }).join();
            pruef("Thread-Fangnetz: Ausnahmen aus zwei Threads ueberlebt", lief.load() == 2);
        }
        res = "robust-Selbsttest: " + std::string(fehler ? "FEHLER" : "ok") + "\n" + res;
        writeFile(std::wstring(tmp) + L"\\k-toolz-test.txt", res);
        return fehler ? 1 : 0;
    }
    for (int i = 1; i < argc; ++i) if (wcscmp(argv[i], L"--test-regelung") == 0) {
        // Verlustregelung mit nachgestellter Uhr: Meldungen alle 5 s, Regeltakt alle 5 s in jeder Phasenlage.
        wchar_t tmp[MAX_PATH] = {}; GetEnvironmentVariableW(L"TEMP", tmp, MAX_PATH);
        std::string res; int fehler = 0;
        auto pruef = [&](const char* was, bool ok) {
            res += std::string(ok ? "OK   " : "FEHL ") + was + "\n"; if (!ok) ++fehler;
        };
        struct F { long long lost, ges; };
        struct Erg { int notAb = -1; double verlust = 0; int schlecht = -1; };   // Sekunden/Millisekunden ab der ersten Meldung, -1 = nie
        auto lauf = [](const std::vector<std::vector<F>>& zuschauer, int phase) {
            std::map<std::string, QosEntry> m; Erg r; const ULONGLONG t0 = 1000000;
            size_t n = 0; for (auto& z : zuschauer) n = (std::max)(n, z.size());
            for (int ms = 0; ms < (int)n * 5000 + 20000; ms += 100) {
                if (ms % 5000 == 0) for (size_t z = 0; z < zuschauer.size(); ++z) {
                    size_t k = ms / 5000; if (k >= zuschauer[z].size()) continue;
                    std::string key = std::to_string(z); auto p = m.find(key);
                    F f = zuschauer[z][k];
                    QosEntry e = qosFenster(p != m.end() ? &p->second : nullptr, t0 + ms, f.ges - f.lost, f.lost, 0, 0, "x");
                    m[key] = e;
                }
                if (ms % 5000 == phase) {
                    bool bad; double w; qosBewerten(m, t0 + ms, bad, w);
                    if (bad && r.schlecht < 0) r.schlecht = ms;
                    if (w >= QOS_SCHWER && r.notAb < 0) { r.notAb = ms; r.verlust = w; }
                }
            }
            return r;
        };
        // Alle Phasenlagen: fruehester und spaetester Notabstieg (-1 = in mindestens einer Lage keiner)
        auto alle = [&](const std::vector<std::vector<F>>& z, int& frueh, int& spaet, bool& jemals, bool& jemalsSchlecht) {
            frueh = 1 << 30; spaet = 0; jemals = false; jemalsSchlecht = false; bool immer = true;
            for (int ph = 100; ph < 5000; ph += 100) {
                Erg r = lauf(z, ph); if (r.schlecht >= 0) jemalsSchlecht = true;
                if (r.notAb < 0) { immer = false; continue; }
                jemals = true; frueh = (std::min)(frueh, r.notAb); spaet = (std::max)(spaet, r.notAb);
            }
            if (!immer) spaet = -1;
        };
        int fr, sp; bool je, js;
        const F ok{ 0, 12000 };
        alle({ { { 2259, 13882 }, { 2430, 13120 }, { 822, 12220 }, { 4812, 15916 } } }, fr, sp, je, js);
        pruef("Starker Verlust ab Beitritt: Senkung nach dem zweiten Fenster, hoechstens 10 s nach der ersten Meldung", je && fr >= 5000 && sp > 0 && sp < 10000);
        pruef("Starker Verlust ab Beitritt: gemeldeter Verlust = letztes Fenster", lauf({ { { 2259, 13882 }, { 2430, 13120 } } }, 1000).verlust > 0.18 && lauf({ { { 2259, 13882 }, { 2430, 13120 } } }, 1000).verlust < 0.19);
        alle({ { { 2400, 12000 }, ok, ok, ok, ok } }, fr, sp, je, js);
        pruef("Ein schlechtes Startfenster (20 %), danach sauber: keine Senkung", !je && !js);
        alle({ { { 5000, 12000 }, ok, ok, ok, ok } }, fr, sp, je, js);
        pruef("Ein sehr schlechtes Startfenster (42 %), danach sauber: keine Senkung", !je && !js);
        alle({ { { 2400, 12000 }, ok, { 2400, 12000 }, ok, ok } }, fr, sp, je, js);
        pruef("Schwere Fenster mit sauberem dazwischen: keine Senkung", !je && !js);
        alle({ { { 1158, 11139 }, { 1568, 12749 }, { 46, 11409 }, ok, ok } }, fr, sp, je, js);
        pruef("Nur eines der beiden Startfenster ueber 12 %: keine Senkung", !je && !js);
        alle({ { { 100, 499 }, { 100, 499 }, ok, ok } }, fr, sp, je, js);
        pruef("Zwei schwere Fenster mit zu wenigen Paketen: keine Senkung", !je);
        alle({ { { 600, 12000 }, { 600, 12000 }, ok, ok, ok } }, fr, sp, je, js);
        pruef("Maessiger Verlust (5 %) nur in der Schonfrist: keine Senkung", !je && !js);
        alle({ { ok, ok, ok, ok, { 600, 12000 }, { 600, 12000 }, { 600, 12000 } } }, fr, sp, je, js);
        pruef("Maessiger Verlust nach der Schonfrist: normale Stufe, kein Notabstieg", !je && js);
        alle({ { ok, ok, ok, ok, { 600, 12000 }, { 2400, 12000 }, ok } }, fr, sp, je, js);
        pruef("Nach der Schonfrist wie bisher: maessig, dann schwer -> Notabstieg", je && fr >= 25000 && sp > 0 && sp < 30000);
        alle({ { ok, ok, ok, ok, { 3600, 12000 }, ok, ok } }, fr, sp, je, js);
        pruef("Nach der Schonfrist wie bisher: ein einzelnes schweres Fenster senkt nicht", !je && !js);
        alle({ { ok, ok, ok, ok }, { { 2400, 12000 }, { 2400, 12000 }, ok, ok } }, fr, sp, je, js);
        pruef("Zwei Zuschauer: der gestoerte loest aus, der saubere verdeckt ihn nicht", je && sp > 0 && sp < 10000);
        alle({ { { 2400, 12000 }, ok, ok, ok }, { ok, { 2400, 12000 }, ok, ok } }, fr, sp, je, js);
        pruef("Zwei Zuschauer mit je einem schweren Fenster: wird nicht zusammengezaehlt", !je && !js);
        {
            std::map<std::string, QosEntry> m; bool bad; double w;
            QosEntry a = qosFenster(nullptr, 1000, 9600, 2400, 0, 0, "x"); m["a"] = qosFenster(&a, 6000, 9600, 2400, 0, 0, "x");
            qosBewerten(m, 14001, bad, w); pruef("Meldung aelter als 8 s loest keinen Notabstieg aus", w == 0);
            qosBewerten(m, 21001, bad, w); pruef("Meldung aelter als 15 s faellt heraus", m.empty() && !bad);
            QosEntry leer = qosFenster(nullptr, 1000, 0, 0, 0, 5, "x"); pruef("Leeres Fenster zaehlt nicht als Verlust", !leer.bad && leer.lossRate == 0 && leer.schwerStreak == 0);
        }
        {   // Empfangsberichte an das Relay: Takte zu 2 s, je {verloren, gesendet}; Rueckgabe = Takt der Bestaetigung (0 = nie)
            auto rr = [](std::vector<std::pair<int, int>> f, double* q = nullptr, uint32_t start = 1000) {
                RrStand r; long long p; uint32_t h = start; long long v = 5; r.hoch = h; r.verl = v;
                for (size_t i = 0; i < f.size(); ++i) { h += f[i].second; v += f[i].first; const double x = rrTakt(r, h, v, p); if (x > 0) { if (q) *q = x; return (int)i + 1; } }
                return 0;
            };
            double q = 0; const std::pair<int, int> gut{ 0, 5000 }, weg{ 3800, 5000 }, halb{ 2000, 5000 }, mittel{ 1000, 5000 };
            pruef("Empfangsbericht: 76 % Verlust -> nach 2 Takten (4 s)", rr({ weg, weg, weg, weg }, &q) == 2 && q > 0.75 && q < 0.77);
            pruef("Empfangsbericht: 40 % Verlust -> nach 3 Takten (6 s)", rr({ halb, halb, halb, halb }, &q) == 3 && q > 0.39 && q < 0.41);
            pruef("Empfangsbericht: 20 % Verlust -> nach 5 Takten (10 s)", rr({ mittel, mittel, mittel, mittel, mittel, mittel }, &q) == 5 && q > 0.19 && q < 0.21);
            pruef("Empfangsbericht: 4 s schwerer Anlauf, danach sauber -> nichts", rr({ halb, halb, gut, gut, halb, halb, gut, weg, gut, weg, gut }) == 0);
            pruef("Empfangsbericht: maessiger Verlust (5 %) -> nichts", rr({ { 250, 5000 }, { 250, 5000 }, { 250, 5000 }, { 250, 5000 }, { 250, 5000 }, { 250, 5000 } }) == 0);
            pruef("Empfangsbericht: zu wenige Pakete oder kein neuer Bericht -> nichts", rr({ { 100, 200 }, { 100, 200 }, { 100, 200 }, { 0, 0 }, { 0, 0 }, { 0, 0 } }) == 0);
            pruef("Empfangsbericht: nachgelieferte Pakete zaehlen nicht als Verlust", rr({ { -400, 5000 }, { -400, 5000 }, { -400, 5000 }, gut, gut }) == 0);
            pruef("Empfangsbericht: Umlauf der Folgenummer stoert nicht", rr({ gut, gut, gut, gut, gut }, nullptr, 0xFFFFF000u) == 0 && rr({ weg, weg, weg }, nullptr, 0xFFFFF000u) == 2);
            pruef("Notabstieg: 2 bis 5 Stufen je nach Verlust", notStufen(0.9) == 5 && notStufen(0.2) == 2 && notStufen(0.4) == 3 && notStufen(0.76) == 4);
            AdaptMerk m; m.kbit = 12600; m.basis = 25200; m.obs = true; m.t = 1000;
            pruef("Neustart: gleiche Quelle beginnt mit der zuletzt noetigen Stufe", merkStufe(m, true, 25200, 31000) == 2);
            pruef("Neustart: Bitrate inzwischen selbst gesenkt -> volle Bitrate", merkStufe(m, true, 12000, 31000) == 0);
            pruef("Neustart: nach 10 min oder mit anderer Quelle -> volle Bitrate", merkStufe(m, true, 25200, 602000) == 0 && merkStufe(m, false, 25200, 31000) == 0);
            pruef("Neustart ohne vorherige Absenkung -> volle Bitrate", merkStufe(AdaptMerk{}, true, 25200, 1000) == 0);
        }
        res = "regelung-Selbsttest: " + std::string(fehler ? "FEHLER" : "ok") + "\n" + res;
        writeFile(std::wstring(tmp) + L"\\k-toolz-test.txt", res);
        return fehler ? 1 : 0;
    }
    for (int i = 1; i < argc; ++i) if (wcscmp(argv[i], L"--test-hotkeypause") == 0) {
        wchar_t tmp[MAX_PATH] = {}; GetEnvironmentVariableW(L"TEMP", tmp, MAX_PATH);
        std::string res; int fehler = 0;
        auto pruef = [&](const char* was, bool ok) {
            res += std::string(ok ? "OK   " : "FEHL ") + was + "\n"; if (!ok) ++fehler;
        };
        auto liste = [](std::string l) { return json{ {"hotkeyPauseExes", l} }; };
        pruef("leere Liste pausiert nie", !hotkeysPausedFor("vpinballx64.exe", liste("")));
        pruef("exakter Treffer (mit .exe)", hotkeysPausedFor("vpinballx64.exe", liste("VPinballX64.exe")));
        pruef("Treffer ohne .exe in der Einstellung", hotkeysPausedFor("vpinballx64.exe", liste("vpinballx64")));
        pruef("Gross-/Kleinschreibung egal", hotkeysPausedFor("VPinballX64.EXE", liste("vpinballx64.exe")));
        pruef("mehrere Eintraege, Leerzeichen nach Komma", hotkeysPausedFor("vpinballx.exe", liste("VPinballX64.exe, VPinballX.exe")));
        pruef("kein Treffer bei anderem Programm", !hotkeysPausedFor("notepad.exe", liste("VPinballX64.exe, VPinballX.exe")));
        pruef("leerer Vordergrundname pausiert nie", !hotkeysPausedFor("", liste("VPinballX64.exe")));
        pruef("Teilstring loest NICHT aus (kein 'vpinballx' matcht 'vpinballx64')", !hotkeysPausedFor("vpinballx.exe", liste("vpinballx64.exe")));

        WNDCLASSW wc{}; wc.lpfnWndProc = DefWindowProcW; wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"KToolzHkPauseTest"; RegisterClassW(&wc);
        HWND h = CreateWindowExW(0, L"KToolzHkPauseTest", L"Test", WS_OVERLAPPEDWINDOW, 0, 0, 200, 100, nullptr, nullptr, wc.hInstance, nullptr);
        std::string echterName = foregroundExeNameLow(h);
        wchar_t selbstW[MAX_PATH]; GetModuleFileNameW(nullptr, selbstW, MAX_PATH);
        std::string erwartet = narrow(selbstW);
        size_t p = erwartet.find_last_of("\\/"); if (p != std::string::npos) erwartet = erwartet.substr(p + 1);
        for (auto& c : erwartet) c = (char)tolower((unsigned char)c);
        pruef("foregroundExeNameLow erkennt die eigene exe", echterName == erwartet);
        res += "  erkannt: " + echterName + " | erwartet: " + erwartet + "\n";
        pruef("echte exe wird von der eigenen Liste pausiert", hotkeysPausedFor(echterName, liste(erwartet)));
        DestroyWindow(h);
        pruef("leeres Fenster (kein Vordergrund) pausiert nie", !hotkeysPausedFor(foregroundExeNameLow(nullptr), liste("k-toolz")));

        res = "hotkeypause-Selbsttest: " + std::string(fehler ? "FEHLER" : "ok") + "\n" + res;
        writeFile(std::wstring(tmp) + L"\\k-toolz-test.txt", res);
        return fehler ? 1 : 0;
    }
    for (int i = 1; i < argc; ++i) if (wcscmp(argv[i], L"--test-netreset") == 0) {
        wchar_t tmp[MAX_PATH] = {}; GetEnvironmentVariableW(L"TEMP", tmp, MAX_PATH);
        std::string res; int fehler = 0;
        auto pruef = [&](const char* was, bool ok) {
            res += std::string(ok ? "OK   " : "FEHL ") + was + "\n"; if (!ok) ++fehler;
        };
        if (fpsBrokerAlive()) {
            writeFile(std::wstring(tmp) + L"\\k-toolz-test.txt",
                      "netreset-Selbsttest: NICHT MOEGLICH\n"
                      "Der FPS-Broker laeuft gerade und ueberschreibt den gemeinsamen\n"
                      "Speicher im Sekundentakt - der Test wuerde seine echten Zaehler\n"
                      "verfaelschen. K-Toolz beenden und erneut ausfuehren.\n");
            return 2;
        }
        if (!shmOpen(g_fpsShm, "Local\\KToolzOSDFps")) {
            writeFile(std::wstring(tmp) + L"\\k-toolz-test.txt", "netreset-Selbsttest: FEHLER\nFEHL gemeinsamer Speicher liess sich nicht anlegen\n");
            return 1;
        }
        // Bewusst ueber 4 GB: der Zaehler steckt in ZWEI 32-bit-Woertern, ein
        // vergessenes oberes Wort faellt unterhalb von 4 GB gar nicht auf.
        const uint64_t IN1 = 5ull * 1024 * 1024 * 1024, OUT1 = 2ull * 1024 * 1024 * 1024;
        auto roh = [&](uint64_t in, uint64_t out) {
            shmPoke(g_fpsShm, 9, (uint32_t)(in & 0xFFFFFFFF)); shmPoke(g_fpsShm, 10, (uint32_t)(in >> 32));
            shmPoke(g_fpsShm, 11, (uint32_t)(out & 0xFFFFFFFF)); shmPoke(g_fpsShm, 12, (uint32_t)(out >> 32));
            shmPoke(g_fpsShm, 13, 4711);
        };
        auto jetzt = [&](const char* feld) { json s = netStatSnapshot(); return s.is_null() ? -1.0 : jv(s, feld, -1.0); };
        g_netGamePath = "C:\\Spiele\\probe.exe";
        g_netNullIn = g_netNullOut = 0;
        roh(IN1, OUT1);
        pruef("Zaehler wird vor dem Loeschen voll angezeigt (auch ueber 4 GB)",
              jetzt("inBytes") == (double)IN1 && jetzt("outBytes") == (double)OUT1);

        json r1 = handleChannel("net-stat-reset", json::array({ json{{"gamePath", "C:\\Spiele\\anderes.exe"}} }));
        pruef("fremdes Spiel laesst die laufende Zaehlung in Ruhe",
              jv(r1, "laufendeZaehlungZurueckgesetzt", true) == false
              && jetzt("inBytes") == (double)IN1);

        json r2 = handleChannel("net-stat-reset", json::array({ json{{"gamePath", "C:\\Spiele\\probe.exe"}} }));
        pruef("Loeschen des laufenden Spiels greift", jv(r2, "laufendeZaehlungZurueckgesetzt", false));
        pruef("direkt danach steht der Zaehler auf 0", jetzt("inBytes") == 0.0 && jetzt("outBytes") == 0.0);

        roh(IN1 + 300 * 1024 * 1024, OUT1 + 100 * 1024 * 1024);
        pruef("weiter uebertragene Daten zaehlen ab dem Nullpunkt",
              jetzt("inBytes") == (double)(300 * 1024 * 1024) && jetzt("outBytes") == (double)(100 * 1024 * 1024));

        g_netNullIn = g_netNullOut = 0;
        roh(IN1, OUT1);
        json r3 = handleChannel("net-stat-reset", json::array({ json{{"alle", true}} }));
        pruef("\"alle loeschen\" trifft die laufende Zaehlung immer",
              jv(r3, "laufendeZaehlungZurueckgesetzt", false) && jetzt("inBytes") == 0.0);

        // Neue Spielsitzung: der Broker faengt bei 0 an - bleibt der alte Nullpunkt
        // stehen, zaehlte das naechste Spiel erst ab 5 GB. Genau das prueft dieser Fall.
        g_netGamePath.clear();
        roh(64 * 1024 * 1024, 8 * 1024 * 1024);
        g_netNullIn = g_netNullOut = 0;   // wie netStatTick beim Spielwechsel
        g_netGamePath = "C:\\Spiele\\naechstes.exe";
        pruef("neues Spiel zaehlt wieder ab 0",
              jetzt("inBytes") == (double)(64 * 1024 * 1024) && jetzt("outBytes") == (double)(8 * 1024 * 1024));

        shmPoke(g_fpsShm, 13, 0);
        res = "netreset-Selbsttest: " + std::string(fehler ? "FEHLER" : "ok") + "\n" + res;
        writeFile(std::wstring(tmp) + L"\\k-toolz-test.txt", res);
        return fehler ? 1 : 0;
    }
    for (int i = 1; i < argc; ++i) if (wcscmp(argv[i], L"--test-datadir") == 0) {
        // Belegt, dass Lumora seinen Datenordner selbst anlegt. Ohne das schlug seit dem
        // nativen Umbau JEDER Schrieb fehl, sobald %APPDATA%\lumora nicht schon von der
        // Electron-Version existierte (Anwender-Befund: Einstellungen weg, Spielsuche
        // bei jedem Start). Der Test loescht NICHTS - er schreibt nur eine Probe.
        wchar_t tmp[MAX_PATH] = {}; GetEnvironmentVariableW(L"TEMP", tmp, MAX_PATH);
        std::wstring d = dataDir();
        auto exists = [](const std::wstring& p) {
            DWORD a = GetFileAttributesW(p.c_str());
            return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
        };
        std::string res = "dataDir=" + narrow(d) + "\n";
        res += "vorher vorhanden : " + std::string(exists(d) ? "ja" : "NEIN") + "\n";
        bool ok = writeFile(d + L"\\datadir-probe.tmp", "probe");
        bool rb = ok && readFile(d + L"\\datadir-probe.tmp") == "probe";
        DeleteFileW((d + L"\\datadir-probe.tmp").c_str());
        res += "schreiben        : " + std::string(ok ? "ok" : "FEHLER") + "\n";
        res += "ruecklesen       : " + std::string(rb ? "ok" : "FEHLER") + "\n";
        res += "danach vorhanden : " + std::string(exists(d) ? "ja" : "NEIN") + "\n";
        res += "media-Unterordner: " + std::string(exists(d + L"\\media") ? "ja" : "nein (erst beim ersten Cover)") + "\n";
        writeFile(std::wstring(tmp) + L"\\k-toolz-test.txt", res);
        return 0;
    }
    for (int i = 1; i < argc; ++i) if (wcscmp(argv[i], L"--test-analyze") == 0) {
        // Unelevated Analyzer-Check: selfCheck (Spike+Taeter mit synthetischen Daten) +
        // live() (Ring-basierte Livewerte - muss ohne die Report-Vektoren auskommen).
        wchar_t tmp[MAX_PATH] = {}; GetEnvironmentVariableW(L"TEMP", tmp, MAX_PATH);
        std::string msg; bool ok = luana::StutterAnalyzer::selfCheck(msg);
        std::string res = std::string("selfCheck: ") + (ok ? "ok" : "FEHLER") + " (" + msg + ")\n";
        {   // live(): 300 synthetische 60-fps-Frames -> Median ~16.7ms, ~60 fps.
            // HEAP statt Stapel: der Analyzer traegt ~650KB feste Ringe - zusammen mit der
            // selfCheck-Instanz oben sprengen zwei Exemplare den 1-MB-Standardstapel
            // (real passiert: 0xC00000FD beim ersten Lauf dieses Tests).
            auto ap = std::make_unique<luana::StutterAnalyzer>();
            auto& a = *ap;
            a.setTargetPid(42);   // ohne Ziel wertet der Analyzer bewusst nichts aus (Pruefbericht M3)
            for (int i2 = 0; i2 < 300; ++i2) a.pushFrame(42, 1.0 + i2 * (1.0 / 60.0));
            auto lv = a.live();
            bool lvOk = lv.medianFtMs > 16.0 && lv.medianFtMs < 17.5 && lv.avgFps > 58 && lv.avgFps < 62;
            char b[96]; sprintf_s(b, "live: median=%.2fms fps=%.1f %s\n", lv.medianFtMs, lv.avgFps, lvOk ? "ok" : "FEHLER");
            res += b;
        }
        {   // Prozessname mit Nicht-ASCII-Zeichen muss gueltiges UTF-8 ergeben (Niedrig-Liste).
            // Kopie eines Systemprogramms unter "pruefé"-Namen, ANGEHALTEN starten, Namen lesen, beenden.
            const std::wstring src = L"C:\\Windows\\System32\\timeout.exe";
            const std::wstring dst = std::wstring(tmp) + L"\\pr\u00FCf\u00E9.exe";
            std::string erwartet = "pr\xC3\xBC" "f\xC3\xA9.exe";   // getrennte Literale, sonst frisst die Hex-Folge das f
            std::string got = "(kein Start)";
            if (CopyFileW(src.c_str(), dst.c_str(), FALSE)) {
                STARTUPINFOW si{ sizeof(si) }; PROCESS_INFORMATION pi{};
                std::wstring cmd = L"\"" + dst + L"\"";
                if (CreateProcessW(dst.c_str(), &cmd[0], nullptr, nullptr, FALSE, CREATE_SUSPENDED | CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
                    luetw::pidExeNameFrisch(pi.dwProcessId);
                    got = luetw::pidExeName(pi.dwProcessId);
                    TerminateProcess(pi.hProcess, 0); WaitForSingleObject(pi.hProcess, 2000);
                    CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
                }
                DeleteFileW(dst.c_str());
            }
            const bool okU = got == erwartet && MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, got.c_str(), -1, nullptr, 0) > 0;
            res += std::string("prozessname utf8: ") + (okU ? "ok" : "FEHLER (" + std::to_string(got.size()) + " Bytes)") + "\n";
        }
        {   // Treibertabelle: ohne Rechte liefert Windows meist Basis 0 - dann darf nichts einem
            // Treiber zugeschlagen werden (vorher: alles dem zuletzt sortierten).
            luetw::DriverTable dt; dt.build();
            const bool okD = dt.size() > 0 || dt.indexOf(0xFFFFF80000001000ull) == -1;   // leere Tabelle: nichts zuordnen
            // Zuordnungslogik mit bekannten Werten: Modul A 0x1000-0x2000 (Groesse bekannt), Modul B ab 0x5000 (Groesse unbekannt)
            luetw::DriverTable tt; tt.testFuellen({ 0x1000, 0x5000 }, { 0x2000, 0 });
            const bool okL = tt.indexOf(0x800) == -1 && tt.indexOf(0x1500) == 0 && tt.indexOf(0x1FFF) == 0 && tt.indexOf(0x2000) == -1
                          && tt.indexOf(0x4FFF) == -1 && tt.indexOf(0x5000) == 1 && tt.indexOf(0x9000) == 1;
            char b[200]; sprintf_s(b, "treibertabelle: %zu Eintraege, %zu mit Groesse, leere Tabelle %s, Zuordnung/Modulende %s\n", dt.size(), dt.mitGroesse(), okD ? "ok" : "FEHLER", okL ? "ok" : "FEHLER");
            res += b;
        }
        writeFile(std::wstring(tmp) + L"\\k-toolz-test.txt", res);
        return 0;
    }
    for (int i = 1; i < argc; ++i) if (wcscmp(argv[i], L"--test-analyze-proto") == 0) {
        // Sitzungs-Protokoll Shell <-> Analyse-Broker mit dem ECHTEN Broker-Code (unelevated
        // gestartet). Belegt: (A) wanted=0 -> Broker endet sofort, uebernimmt nichts;
        // (B) aktiver Broker (state 1, frischer Tick) -> Zweitstart endet; (C) Vorgaenger eben
        // REGULAER beendet (state 0, frischer Tick) -> neuer Broker laeuft trotzdem an und meldet
        // sein Ergebnis mit DIESER Sitzungsnummer (ohne Adminrechte: Messquelle scheitert, Code 100;
        // mit Rechten: echter Kurzbericht, der danach wieder geloescht wird).
        wchar_t tmp[MAX_PATH] = {}; GetEnvironmentVariableW(L"TEMP", tmp, MAX_PATH);
        std::string res; int fehler = 0;
        auto pruef = [&](const std::string& n, bool ok, const std::string& info) { res += (ok ? "OK   " : "FEHL ") + n + (info.empty() ? "" : "  -> " + info) + "\n"; if (!ok) ++fehler; };
        uint32_t* m = nullptr;
        if (anShmOpen()) m = (uint32_t*)MapViewOfFile(g_anShm, FILE_MAP_ALL_ACCESS, 0, 0, 0);
        if (!m) { writeFile(std::wstring(tmp) + L"\\k-toolz-test.txt", "FEHL SHM nicht offen\n"); return 1; }
        if (m[0] == 0x4C4F5341 && m[1] && (uint32_t)(GetTickCount() - m[1]) < 3000 && (m[2] == 1 || m[2] == 3)) {
            writeFile(std::wstring(tmp) + L"\\k-toolz-test.txt", "ABBRUCH: es laeuft gerade eine echte Messung\n"); return 1;
        }
        wchar_t exe[MAX_PATH]; GetModuleFileNameW(nullptr, exe, MAX_PATH);
        auto broker = [&](DWORD warteMs, std::function<void()> tick) -> DWORD {   // Laufzeit in ms, 99999 = haengt
            std::wstring cmd = L"\"" + std::wstring(exe) + L"\" --analyze-broker";
            STARTUPINFOW si{ sizeof(si) }; PROCESS_INFORMATION pi{};
            if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) return 99998;
            ULONGLONG t0 = GetTickCount64(); DWORD r = WAIT_TIMEOUT;
            while (GetTickCount64() - t0 < warteMs) { if (tick) tick(); r = WaitForSingleObject(pi.hProcess, 100); if (r == WAIT_OBJECT_0) break; }
            if (r != WAIT_OBJECT_0) { TerminateProcess(pi.hProcess, 9); WaitForSingleObject(pi.hProcess, 3000); }
            CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
            return r == WAIT_OBJECT_0 ? (DWORD)(GetTickCount64() - t0) : 99999;
        };
        // (A) wanted = 0
        g_anSid = 0x1001; m[14] = 0; m[15] = g_anSid; m[16] = GetTickCount(); m[17] = 0; m[63] = 0;
        DWORD ms = broker(5000, nullptr);
        pruef("A wanted=0: Broker endet sofort", ms < 3000, std::to_string(ms) + " ms");
        pruef("A wanted=0: Sitzung nicht uebernommen", m[14] != g_anSid && m[63] != g_anSid, "mem14=" + std::to_string(m[14]));
        // (B) aktiver Broker
        g_anSid = 0x2001; m[0] = 0x4C4F5341; m[1] = GetTickCount(); m[2] = 1; m[14] = 0; m[15] = g_anSid; m[16] = GetTickCount(); m[17] = 1; m[63] = 0;
        ms = broker(5000, [&]() { m[1] = GetTickCount(); m[16] = GetTickCount(); });
        pruef("B aktiver Broker: Zweitstart endet", ms < 3000 && m[14] != g_anSid, std::to_string(ms) + " ms");
        // (C) Vorgaenger regulaer beendet, frischer Tick
        g_anSid = 0x3001; m[1] = GetTickCount(); m[2] = 0; m[9] = 0; m[14] = 0; m[15] = g_anSid; m[16] = GetTickCount(); m[17] = 1; m[61] = m[62] = m[63] = 0;
        ULONGLONG c0 = GetTickCount64(); bool sah3 = false, hbIn3 = true; uint32_t last1 = 0;
        ms = broker(60000, [&]() {
            m[16] = GetTickCount(); if (GetTickCount64() - c0 > 4000) m[17] = 0;
            if (m[2] == 3) { sah3 = true; if (last1 && (uint32_t)(GetTickCount() - m[1]) > 1500) hbIn3 = false; last1 = m[1]; }
        });
        std::atomic_thread_fence(std::memory_order_acquire);
        pruef("C nach regulaerem Vorgaenger: Broker laeuft an (Echo)", m[14] == g_anSid, "mem14=" + std::to_string(m[14]));
        pruef("C Ergebnis traegt diese Sitzung", m[63] == g_anSid, "mem63=" + std::to_string(m[63]) + " " + std::to_string(ms) + " ms");
        if (m[9] != 100) pruef("C Auswertung meldet Zustand 3 mit frischem Herzschlag", sah3 && hbIn3, std::string(sah3 ? "gesehen" : "nicht gesehen") + (hbIn3 ? "" : ", Herzschlag stand"));
        if (m[61] && m[62]) {
            wchar_t nb[64]; swprintf_s(nb, L"report-%08u-%06u.json", m[61], m[62]);
            std::wstring pf = analyzeDirW() + L"\\" + nb;
            bool da = GetFileAttributesW(pf.c_str()) != INVALID_FILE_ATTRIBUTES;
            pruef("C (mit Rechten) gemeldeter Bericht existiert", da, narrow(nb));
            if (da) {   // gemeinsame Zeitachse: Sensor-Spur (4 Hz) muss die ganze Dauer abdecken
                json r = json::parse(readFile(pf), nullptr, false);
                double durS = r.is_object() ? jv(r, "durS", 0.0) : 0.0;
                size_t ng = (r.is_object() && r.contains("tracks") && r["tracks"].contains("gpu") && r["tracks"]["gpu"].is_array()) ? r["tracks"]["gpu"].size() : 0;
                double ft0 = (r.is_object() && r.contains("ftFull") && r["ftFull"].is_object()) ? jv(r["ftFull"], "t0", 0.0) : -1;
                char ib[160]; sprintf_s(ib, "durS=%.0f gpuSpur=%.2fs frames=%llu ftFull.t0=%.3f", durS, ng * 0.25, (unsigned long long)(r.is_object() ? jv(r, "frames", 0ull) : 0ull), ft0);
                pruef("C Sensor-Spur auf gemeinsamer Zeitachse (deckt Dauer ab)", durS > 0 && ng * 0.25 >= durS - 1.5 && ng * 0.25 <= durS + 1.5, ib);
                unsigned long long nf = r.is_object() ? jv(r, "frames", 0ull) : 0ull;
                if (nf) pruef("C Frame-Zeiten auf derselben Achse (0 < ftFull.t0 < Dauer)", ft0 > 0 && ft0 < durS + 1.0, ib);
                else res += "INFO C keine Frames im Testfenster (kein Programm praesentierte)\n";
            }
            if (da) DeleteFileW(pf.c_str());   // Testbericht nicht im Verlauf lassen
        } else pruef("C (ohne Rechte) Fehlercode Messquelle", m[9] == 100 && m[2] == 2, "mem9=" + std::to_string(m[9]) + " state=" + std::to_string(m[2]));
        m[17] = 0; m[2] = 0; m[15] = 0; m[63] = 0;
        UnmapViewOfFile(m);
        writeFile(std::wstring(tmp) + L"\\k-toolz-test.txt", res + (fehler ? "FEHLER: " + std::to_string(fehler) + "\n" : "alle ok\n"));
        return 0;
    }
    for (int i = 1; i < argc; ++i) if (wcscmp(argv[i], L"--test-analyze-rettung") == 0) {
        // Blackbox-Rettung (Pruefbericht M2) mit dem ECHTEN Code: liegengebliebene findings.jsonl
        // (eine Zeile abgeschnitten wie nach Absturz) -> unvollstaendiger Bericht, jsonl weg.
        // Vorhandene echte Dateien werden vorher weggesichert und danach zurueckgelegt.
        wchar_t tmp[MAX_PATH] = {}; GetEnvironmentVariableW(L"TEMP", tmp, MAX_PATH);
        std::string res; int fehler = 0;
        auto pruef = [&](const char* n, bool ok, const std::string& d) { res += std::string(ok ? "OK   " : "FEHL ") + n + "  -> " + d + "\n"; if (!ok) ++fehler; };
        const std::wstring cur = analyzeDirW() + L"\\current", jf = cur + L"\\findings.jsonl", cf = cur + L"\\context.json";
        CreateDirectoryW(analyzeDirW().c_str(), nullptr); CreateDirectoryW(cur.c_str(), nullptr);
        const bool hatJ = MoveFileExW(jf.c_str(), (jf + L".testsicherung").c_str(), MOVEFILE_REPLACE_EXISTING) != 0;
        const bool hatC = MoveFileExW(cf.c_str(), (cf + L".testsicherung").c_str(), MOVEFILE_REPLACE_EXISTING) != 0;
        writeFile(cf, "{\"game\":\"C:\\\\Spiele\\\\Test\\\\testspiel.exe\",\"resolution\":\"1920x1080@60\"}");
        writeFile(jf,
            "{\"id\":1,\"t\":12.500,\"ftMs\":80.0,\"medianMs\":16.7,\"suspects\":[{\"kind\":\"process\",\"name\":\"stoerer.exe\",\"evidence\":\"62% Kernlast im Ruckler-Fenster (Basis 3%)\",\"score\":0.90}]}\n"
            "{\"id\":2,\"t\":30.000,\"ftMs\":70.0,\"medianMs\":16.7,\"suspects\":[{\"kind\":\"process\",\"name\":\"stoerer.exe\",\"evidence\":\"x\",\"score\":0.80}]}\n"
            "{\"id\":3,\"t\":61.200,\"ftMs\":95.0,\"medianMs\":16.7,\"suspects\":[{\"kind\":\"game-internal\",\"name\":\"\",\"evidence\":\"\",\"score\":0.30}]}\n"
            "{\"id\":4,\"t\":70.0,\"ftMs\":9");   // abgeschnitten
        WIN32_FILE_ATTRIBUTE_DATA fa{}; GetFileAttributesExW(jf.c_str(), GetFileExInfoStandard, &fa);
        FILETIME lft{}; SYSTEMTIME st{}; FileTimeToLocalFileTime(&fa.ftLastWriteTime, &lft); FileTimeToSystemTime(&lft, &st);
        char ts[32]; sprintf_s(ts, "%04d%02d%02d-%02d%02d%02d", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
        const std::wstring rp = analyzeDirW() + L"\\report-" + widen(ts) + L".json";
        const bool schonDa = GetFileAttributesW(rp.c_str()) != INVALID_FILE_ATTRIBUTES;
        analyzeRescueFindings();
        json r = json::parse(readFile(rp), nullptr, false);
        pruef("Bericht entstanden", !schonDa && r.is_object(), narrow(rp.substr(rp.find_last_of(L'\\') + 1)));
        if (r.is_object()) {
            pruef("als unvollstaendig markiert", jv(r, "incomplete", false), "");
            pruef("3 Befunde (abgeschnittene Zeile verworfen)", jv(r, "spikes", 0) == 3 && r["findings"].size() == 3, std::to_string(jv(r, "spikes", 0)));
            pruef("Urteil = Hauptverdaechtiger", jv(r, "verdictKey", "") == "process" && jv(r, "verdictName", "") == "stoerer.exe" && jv(r, "verdictHits", 0) == 2,
                  jv(r, "verdictKey", "") + "/" + jv(r, "verdictName", "") + "/" + std::to_string(jv(r, "verdictHits", 0)));
            pruef("Spiel aus context.json", jv(r, "game", "") == "testspiel.exe", jv(r, "game", ""));
            pruef("Dauer deckt letzten Befund ab (aufgerundet)", jv(r, "durS", 0.0) == 62.0, std::to_string(jv(r, "durS", 0.0)));   // letzter Befund t=61,2 -> Achse bis 62, sonst faellt er hinter das Ende
            pruef("Werkbank-tauglich (ftSeries-Array)", r.contains("ftSeries") && r["ftSeries"].is_array(), "");
        }
        pruef("findings.jsonl danach weg", GetFileAttributesW(jf.c_str()) == INVALID_FILE_ATTRIBUTES, "");
        // aufraeumen + Originale zuruecklegen
        if (!schonDa) DeleteFileW(rp.c_str());
        DeleteFileW(jf.c_str()); DeleteFileW(cf.c_str());
        if (hatJ) MoveFileExW((jf + L".testsicherung").c_str(), jf.c_str(), MOVEFILE_REPLACE_EXISTING);
        if (hatC) MoveFileExW((cf + L".testsicherung").c_str(), cf.c_str(), MOVEFILE_REPLACE_EXISTING);
        writeFile(std::wstring(tmp) + L"\\k-toolz-test.txt", res + (fehler ? "FEHLER: " + std::to_string(fehler) + "\n" : "alle ok\n"));
        return 0;
    }
    for (int i = 1; i < argc; ++i) if (wcscmp(argv[i], L"--test-pdh-kosten") == 0) {
        // Messung statt Annahme (Bedingung < 1 % Overhead): CPU-Zeit je PDH-Abfrage der
        // GPU-3D-Zaehler inkl. Auswertung, wie sie der Analyse-Broker 1x/s (NVIDIA) bzw. 10x/s
        // (Rueckfall) macht. Prueft zugleich pdhGpuLuidOfPid gegen die Instanz mit der hoechsten Last.
        wchar_t tmp[MAX_PATH] = {}; GetEnvironmentVariableW(L"TEMP", tmp, MAX_PATH);
        std::string res;
        PDH_HQUERY pq = nullptr; PDH_HCOUNTER pc = nullptr;
        if (PdhOpenQueryW(nullptr, 0, &pq) != ERROR_SUCCESS || PdhAddEnglishCounterW(pq, L"\\GPU Engine(*engtype_3D)\\Utilization Percentage", 0, &pc) != ERROR_SUCCESS) {
            writeFile(std::wstring(tmp) + L"\\k-toolz-test.txt", "FEHL PDH-Zaehler nicht verfuegbar\n"); return 1;
        }
        PdhCollectQueryData(pq); Sleep(200);
        // Wandzeit per QPC als OBERE Schranke der CPU-Zeit (ein Thread, kein Warten im Aufruf
        // ausser PDH selbst); GetThreadTimes zaehlt nur in 15,6-ms-Schritten und taugt hier nicht.
        LARGE_INTEGER qf; QueryPerformanceFrequency(&qf);
        auto cpuUs = [&qf]() { LARGE_INTEGER q; QueryPerformanceCounter(&q); return (uint64_t)(q.QuadPart * 1000000 / qf.QuadPart); };
        const int N = 50; uint64_t sum = 0, mx = 0; int luidOk = 0, luidProben = 0; DWORD inst = 0;
        for (int k = 0; k < N; ++k) {
            Sleep(100);
            uint64_t c0 = cpuUs();
            PdhCollectQueryData(pq);
            double v = 0; lubroker::pdhGpu3dLast(pc, nullptr, v);
            // Instanz mit der hoechsten Last -> deren PID/LUID als Erwartung
            DWORD bs = 0, cnt = 0; uint32_t pid = 0; std::wstring erwartet;
            if (PdhGetFormattedCounterArrayW(pc, PDH_FMT_DOUBLE, &bs, &cnt, nullptr) == PDH_MORE_DATA && bs) {
                std::vector<uint8_t> buf(bs); auto* it = (PDH_FMT_COUNTERVALUE_ITEM_W*)buf.data();
                if (PdhGetFormattedCounterArrayW(pc, PDH_FMT_DOUBLE, &bs, &cnt, it) == ERROR_SUCCESS) {
                    inst = cnt; double best = -1;
                    for (DWORD j = 0; j < cnt; ++j) if (it[j].szName && it[j].FmtValue.doubleValue > best) {
                        unsigned p2 = 0; if (swscanf_s(it[j].szName, L"pid_%u_", &p2) != 1) continue;
                        const wchar_t* l = wcsstr(it[j].szName, L"luid_"); const wchar_t* e = l ? wcsstr(l, L"_phys_") : nullptr;
                        if (!l || !e) continue;
                        best = it[j].FmtValue.doubleValue; pid = p2; erwartet.assign(l, e);
                    }
                }
            }
            uint64_t c1 = cpuUs();
            std::wstring l; double u = 0;
            uint64_t c2 = cpuUs();
            bool got = pid && lubroker::pdhGpuLuidOfPid(pc, pid, l, u);
            uint64_t c3 = cpuUs();
            uint64_t d = (c1 - c0) + (c3 - c2);   // Abfrage + Gesamtlast + LUID-Suche (ohne Testauswertung)
            sum += d; if (d > mx) mx = d;
            if (pid) { ++luidProben; if (got && _wcsicmp(l.c_str(), erwartet.c_str()) == 0) ++luidOk; }
        }
        PdhCloseQuery(pq);
        double avg = (double)sum / N;
        char b[256];
        sprintf_s(b, "PDH-Instanzen: %lu\nZeit je Abfrage (obere Schranke CPU): Mittel %.0f us, Max %llu us\n", inst, avg, (unsigned long long)mx); res += b;
        sprintf_s(b, "Last eines Kerns: 1 Hz = %.2f Promille, 10 Hz = %.2f Promille\n", avg / 1000.0, avg / 100.0); res += b;
        sprintf_s(b, "%s LUID-Zuordnung %d/%d\n", (luidProben && luidOk == luidProben) ? "OK  " : "FEHL", luidOk, luidProben); res += b;
        for (auto& a2 : lubroker::brokerAdapters()) { sprintf_s(b, "Adapter vendor=0x%04X %ls\n", a2.vendor, a2.luidKey.c_str()); res += b; }
        writeFile(std::wstring(tmp) + L"\\k-toolz-test.txt", res);
        return 0;
    }
    for (int i = 1; i < argc; ++i) if (wcscmp(argv[i], L"--test-fps-proto") == 0) {
        // FPS-Broker (PlainOSD) mit dem ECHTEN Code, unelevated: liefert er mit QPC-Zeitstempeln
        // (RAW_TIMESTAMP) weiter eine plausible Rate? Laeuft schon ein Broker, wird nicht getestet.
        wchar_t tmp[MAX_PATH] = {}; GetEnvironmentVariableW(L"TEMP", tmp, MAX_PATH);
        std::wstring outF = std::wstring(tmp) + L"\\k-toolz-test.txt";
        HANDLE sh = CreateFileMappingA(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, 64, "Local\\KToolzOSDFps");
        uint32_t* m = sh ? (uint32_t*)MapViewOfFile(sh, FILE_MAP_ALL_ACCESS, 0, 0, 0) : nullptr;
        if (!m) { writeFile(outF, "FEHL SHM\n"); return 1; }
        if (m[1] && (uint32_t)(GetTickCount() - m[1]) < 3000) { writeFile(outF, "ABBRUCH: FPS-Broker laeuft bereits (OSD an)\n"); return 1; }
        m[6] = GetTickCount(); m[8] = 0;
        wchar_t exe[MAX_PATH]; GetModuleFileNameW(nullptr, exe, MAX_PATH);
        std::wstring cmd = L"\"" + std::wstring(exe) + L"\" --fps-broker";
        STARTUPINFOW si{ sizeof(si) }; PROCESS_INFORMATION pi{};
        if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) { writeFile(outF, "FEHL Start\n"); return 1; }
        uint32_t maxFps = 0, pidAtMax = 0, samples = 0, mitRate = 0;
        ULONGLONG t0 = GetTickCount64();
        while (GetTickCount64() - t0 < 6000) {
            m[6] = GetTickCount(); Sleep(100);
            if (m[1] && (uint32_t)(GetTickCount() - m[1]) < 500) { ++samples; if (m[2]) ++mitRate; if (m[2] > maxFps) { maxFps = m[2]; pidAtMax = m[5]; } }
        }
        // Heartbeat einstellen -> Broker muss von selbst enden (8 s Anlauf + 5 s ohne App)
        DWORD w = WaitForSingleObject(pi.hProcess, 20000);
        if (w != WAIT_OBJECT_0) TerminateProcess(pi.hProcess, 9);
        CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
        char b[256]; sprintf_s(b, "Proben=%u mit Rate=%u maxFps=%u Prozess=%s; Broker endete selbst=%s\n", samples, mitRate, maxFps,
                               pidAtMax ? luetw::pidExeName(pidAtMax).c_str() : "-", w == WAIT_OBJECT_0 ? "ja" : "NEIN");
        std::string r = std::string(samples > 20 && maxFps > 0 && maxFps < 1000 && w == WAIT_OBJECT_0 ? "OK   " : "FEHL ") + b;
        UnmapViewOfFile(m); CloseHandle(sh);
        writeFile(outF, r);
        return 0;
    }
    for (int i = 1; i < argc; ++i) if (wcscmp(argv[i], L"--test-broker-copy") == 0) {
        // Geschuetzte Broker-Kopie (H1), ohne Adminrechte pruefbar: Signaturvergleich, Tausch in einem
        // Temp-Ordner, eingeschraenkter Token, erzeugte PowerShell-Bausteine (Parser-Pruefung extern).
        // Stellvertreter fuer "gleich signiert": zwei signierte K-Toolz-Setups aus argv (Pfad A, B),
        // fuer "fremd signiert" argv C, fuer "unsigniert" diese Testbuild-exe.
        wchar_t tmp[MAX_PATH] = {}; GetEnvironmentVariableW(L"TEMP", tmp, MAX_PATH);
        std::string res; int fehler = 0;
        auto pruef = [&](const std::string& n, bool ok, const std::string& info) { res += (ok ? "OK   " : "FEHL ") + n + (info.empty() ? "" : "  -> " + info) + "\n"; if (!ok) ++fehler; };
        std::wstring A, Bv, C;
        for (int k = 1; k + 1 < argc; ++k) { if (!wcscmp(argv[k], L"--a")) A = argv[k + 1]; if (!wcscmp(argv[k], L"--b")) Bv = argv[k + 1]; if (!wcscmp(argv[k], L"--c")) C = argv[k + 1]; }
        wchar_t me[MAX_PATH]; GetModuleFileNameW(nullptr, me, MAX_PATH);
        std::string g;
        pruef("Signatur A gueltig", !lucopy::signerThumbprint(A).empty(), lucopy::signerThumbprint(A));
        pruef("A->B gleich signiert: erlaubt", lucopy::updateAllowed(A, Bv, g), g);
        pruef("Versionen lesbar, B neuer als A", lucopy::fileVersion(A) && lucopy::fileVersion(Bv) > lucopy::fileVersion(A), "");
        pruef("B->A aeltere Version: verweigert", !lucopy::updateAllowed(Bv, A, g), g);
        pruef("A->C fremd signiert: verweigert", !lucopy::updateAllowed(A, C, g), g);
        pruef("A->Testbuild unsigniert: verweigert", !lucopy::updateAllowed(A, me, g), g);
        pruef("Testbuild als Kopie: nie Selbstaktualisierung", !lucopy::updateAllowed(me, A, g), g);
        pruef("copyServes: gleiche Datei", lucopy::copyServes(me, me), "");
        pruef("copyServes: unsignierte Kopie, andere exe -> nein", !lucopy::copyServes(me, A), "");
        // Tausch im Temp-Ordner
        std::wstring d = std::wstring(tmp) + L"\\ktz-copytest";
        CreateDirectoryW(d.c_str(), nullptr);
        std::wstring self = d + L"\\k-toolz.exe";
        auto frisch = [&]() { WIN32_FIND_DATAW fd{}; HANDLE h = FindFirstFileW((d + L"\\*").c_str(), &fd);
            if (h != INVALID_HANDLE_VALUE) { do if (fd.cFileName[0] != L'.') DeleteFileW((d + L"\\" + fd.cFileName).c_str()); while (FindNextFileW(h, &fd)); FindClose(h); }
            CopyFileW(A.c_str(), self.c_str(), FALSE); };
        frisch(); std::string log;
        lucopy::selfUpdateAt(self, Bv, log, false);
        pruef("Tausch gleich signiert: Kopie = neue Version", lucopy::fileSha256(self) == lucopy::fileSha256(Bv), log);
        { WIN32_FIND_DATAW fd{}; HANDLE h = FindFirstFileW((d + L"\\k-toolz.alt-*.exe").c_str(), &fd); bool alt = h != INVALID_HANDLE_VALUE; if (alt) FindClose(h);
          pruef("Tausch: alte Version beiseitegelegt, kein .neu-Rest", alt && GetFileAttributesW((d + L"\\k-toolz.neu.exe").c_str()) == INVALID_FILE_ATTRIBUTES, ""); }
        frisch(); log.clear(); lucopy::selfUpdateAt(self, C, log, false);
        pruef("Tausch fremd signiert: Kopie unveraendert", lucopy::fileSha256(self) == lucopy::fileSha256(A) && GetFileAttributesW((d + L"\\k-toolz.neu.exe").c_str()) == INVALID_FILE_ATTRIBUTES, log);
        frisch(); log.clear(); lucopy::selfUpdateAt(self, me, log, false);
        pruef("Tausch unsigniert: Kopie unveraendert", lucopy::fileSha256(self) == lucopy::fileSha256(A), log);
        frisch(); log.clear(); lucopy::selfUpdateAt(self, A, log, false);
        pruef("Gleicher Stand: nichts zu tun", log.empty() && lucopy::fileSha256(self) == lucopy::fileSha256(A), log);
        frisch(); log.clear(); lucopy::selfUpdateAt(self, Bv, log, false);   // alt-Datei liegt jetzt
        log.clear(); lucopy::selfUpdateAt(self, Bv, log, false);              // naechster Lauf raeumt sie weg
        { WIN32_FIND_DATAW fd{}; HANDLE h = FindFirstFileW((d + L"\\k-toolz.alt-*.exe").c_str(), &fd); bool alt = h != INVALID_HANDLE_VALUE; if (alt) FindClose(h);
          pruef("Reste frueherer Tausche werden aufgeraeumt", !alt, ""); }
        frisch(); DeleteFileW(self.c_str()); DeleteFileW((d + L"\\k-toolz.exe").c_str()); RemoveDirectoryW(d.c_str());
        // Eingeschraenkter Token
        {
            lucopy::UserFsScope us;
            HANDLE tt = nullptr; bool med = false, admDeny = true;
            if (us.active() && OpenThreadToken(GetCurrentThread(), TOKEN_QUERY, TRUE, &tt)) {
                BYTE b[512]; DWORD n = 0;
                if (GetTokenInformation(tt, TokenIntegrityLevel, b, sizeof(b), &n)) {
                    PSID sid = ((TOKEN_MANDATORY_LABEL*)b)->Label.Sid;
                    med = *GetSidSubAuthority(sid, *GetSidSubAuthorityCount(sid) - 1) == SECURITY_MANDATORY_MEDIUM_RID;
                }
                BYTE adm[SECURITY_MAX_SID_SIZE]; DWORD an = sizeof(adm); CreateWellKnownSid(WinBuiltinAdministratorsSid, nullptr, adm, &an);
                BOOL ist = FALSE; CheckTokenMembership(tt, adm, &ist); admDeny = !ist;
                CloseHandle(tt);
            }
            std::wstring tf = std::wstring(tmp) + L"\\ktz-scope-test.txt";
            bool schreibt = writeFile(tf, "x"); DeleteFileW(tf.c_str());
            pruef("UserFsScope: aktiv, mittlere Integritaet, Administratoren nicht wirksam", us.active() && med && admDeny, "");
            pruef("UserFsScope: Benutzerordner weiter beschreibbar", schreibt, "");
        }
        // PowerShell-Bausteine fuer die externe Parser-Pruefung ausgeben
        std::wstring ps = std::wstring(kUnregisterLegacy) + psBrokerCopy() + psBrokerAction(L"a", L"--analyze-broker")
            + L"$p=New-ScheduledTaskPrincipal -UserId $env:USERNAME -RunLevel Highest -LogonType Interactive; ";
        { std::string u8 = narrow(ps); writeFile(std::wstring(tmp) + L"\\k-toolz-test-ps.txt", u8); }
        writeFile(std::wstring(tmp) + L"\\k-toolz-test.txt", res + (fehler ? "FEHLER: " + std::to_string(fehler) + "\n" : "alle ok\n"));
        return 0;
    }
    for (int i = 1; i < argc; ++i) if (wcscmp(argv[i], L"--test-runcapture") == 0) {
        // Belegt den ECHTEN Timeout von runCaptureOutput: ein Kind, das 60s schweigt,
        // muss nach ~3s beendet zurueckkommen (vorher blockierte ReadFile unbegrenzt).
        // Dazu der Normalfall (Ausgabe kommt an) und der Spaetzuender (Ausgabe nach 1s).
        wchar_t tmp[MAX_PATH] = {}; GetEnvironmentVariableW(L"TEMP", tmp, MAX_PATH);
        std::string res;
        ULONGLONG t0 = GetTickCount64();
        std::string a = runCaptureOutput(L"powershell -NoProfile -Command \"Start-Sleep 60\"", 3000);
        res += "stumm60s: " + std::to_string(GetTickCount64() - t0) + "ms (soll ~3000) bytes=" + std::to_string(a.size()) + "\n";
        t0 = GetTickCount64();
        std::string b = runCaptureOutput(L"cmd /c echo hallo", 3000);
        res += "echo: " + std::to_string(GetTickCount64() - t0) + "ms ausgabe=" + (b.find("hallo") != std::string::npos ? "ok" : "FEHLT") + "\n";
        t0 = GetTickCount64();
        std::string c = runCaptureOutput(L"powershell -NoProfile -Command \"Start-Sleep 1; 'spaet'\"", 8000);
        res += "spaet1s: " + std::to_string(GetTickCount64() - t0) + "ms ausgabe=" + (c.find("spaet") != std::string::npos ? "ok" : "FEHLT") + "\n";
        writeFile(std::wstring(tmp) + L"\\k-toolz-test.txt", res);
        return 0;
    }
    for (int i = 1; i < argc; ++i) if (wcscmp(argv[i], L"--test-hdr") == 0) {
        auto st = lulaunch::hdrState();
        wchar_t tmp[MAX_PATH] = {}; GetEnvironmentVariableW(L"TEMP", tmp, MAX_PATH);
        writeFile(std::wstring(tmp) + L"\\k-toolz-test.txt",
            std::string("capable=") + (st.capable ? "1" : "0") + " enabled=" + (st.enabled ? "1" : "0") + "\n");
        return 0;
    }
    for (int i = 1; i < argc; ++i) if (wcscmp(argv[i], L"--test-ipc") == 0) {
        json s = handleChannel("get-app-settings", json::array());
        json m = s; m.update(json{ {"__testfeld", 42} });
        wchar_t tmp[MAX_PATH] = {}; GetEnvironmentVariableW(L"TEMP", tmp, MAX_PATH);
        writeFile(std::wstring(tmp) + L"\\k-toolz-test.txt",
            "settings_keys=" + std::to_string(s.size()) + " merged_keys=" + std::to_string(m.size()) +
            " testfeld=" + std::to_string(jv(m, "__testfeld", 0)) + "\n");
        return 0;
    }
    auto hasIndex = [](const std::wstring& d) { return GetFileAttributesW((d + L"\\index.html").c_str()) != INVALID_FILE_ATTRIBUTES; };
    g_appDir.clear();
    for (int i = 1; i < argc; ++i) if (wcscmp(argv[i], L"--appdir") == 0 && i + 1 < argc) g_appDir = argv[i + 1];
    if (g_appDir.empty() || !hasIndex(g_appDir)) {
        wchar_t cwd[MAX_PATH] = {}; GetCurrentDirectoryW(MAX_PATH, cwd);
        if (hasIndex(cwd)) g_appDir = cwd;
        else {
            wchar_t exe[MAX_PATH] = {}; GetModuleFileNameW(nullptr, exe, MAX_PATH);
            std::wstring d = exe; d = d.substr(0, d.find_last_of(L'\\'));
            for (int up = 0; up < 6 && !d.empty(); ++up) {
                if (hasIndex(d)) { g_appDir = d; break; }
                size_t p = d.find_last_of(L'\\'); if (p == std::wstring::npos) break; d = d.substr(0, p);
            }
        }
    }
    if (g_appDir.empty() || !hasIndex(g_appDir)) {
        MessageBoxW(nullptr, zs(L"index.html nicht gefunden.\nMit --appdir <Ordner> starten.", L"index.html not found.\nStart with --appdir <folder>."), L"K-Toolz", MB_ICONERROR); return 1;
    }
    // Datenordner JETZT anlegen, nicht erst beim ersten Schrieb: die WebView2-
    // Ordnerzuordnung (data.lumora -> dataDir) und das erste Lesen von games.json/
    // prefs.json passieren frueher. Fehlt der Ordner dort, startet die UI mit leerer
    // Bibliothek und wirft den Spielsuche-Dialog hoch - selbst wenn spaeter alles
    // korrekt gespeichert wuerde. media\ gleich mit (Cover/Hero landen dort).
    SHCreateDirectoryExW(nullptr, dataDir().c_str(), nullptr);
    SHCreateDirectoryExW(nullptr, (dataDir() + L"\\media").c_str(), nullptr);
    // Altdaten aus der Zeit VOR dem Rebrand uebernehmen (Ordner "hdr-launcher").
    // Das tat die Electron-Version (migrateOldUserData in main.js) - beim nativen Umbau
    // ist es mituebersehen worden. Betroffen ist, wer von einer Vor-Rebrand-Version
    // direkt auf die native springt: dessen Bibliothek waere sonst leer.
    // Nur EINMAL: sobald games.json existiert, passiert hier nichts mehr.
    {
        std::wstring cur = dataDir();
        wchar_t appdata[MAX_PATH] = {}; GetEnvironmentVariableW(L"APPDATA", appdata, MAX_PATH);
        std::wstring alt = std::wstring(appdata) + L"\\hdr-launcher";
        bool haveGames = GetFileAttributesW((cur + L"\\games.json").c_str()) != INVALID_FILE_ATTRIBUTES;
        bool haveAlt = GetFileAttributesW(alt.c_str()) != INVALID_FILE_ATTRIBUTES;
        if (!haveGames && haveAlt && alt != cur) {
            for (const wchar_t* f : { L"games.json", L"prefs.json", L"app-settings.json", L"window-state.json" })
                CopyFileW((alt + L"\\" + f).c_str(), (cur + L"\\" + f).c_str(), TRUE);   // TRUE = nichts ueberschreiben
            std::wstring am = alt + L"\\media";
            if (GetFileAttributesW(am.c_str()) != INVALID_FILE_ATTRIBUTES) {
                WIN32_FIND_DATAW fd{};
                HANDLE h = FindFirstFileW((am + L"\\*").c_str(), &fd);
                if (h != INVALID_HANDLE_VALUE) {
                    do {
                        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
                        CopyFileW((am + L"\\" + fd.cFileName).c_str(), (cur + L"\\media\\" + fd.cFileName).c_str(), TRUE);
                    } while (FindNextFileW(h, &fd));
                    FindClose(h);
                }
            }
            bcLogStream("Altdaten aus hdr-launcher uebernommen");
        }
    }

    for (int i = 1; i < argc; ++i) {
        if (wcsncmp(argv[i], L"--mode=", 7) == 0) { std::string m = narrow(argv[i] + 7); if (moduleDef(m)) g_startMode = m; }
        if (wcscmp(argv[i], L"--welcome") == 0) g_forceWelcome = true;
    }
    adoptInstallModules();   // Modulwahl des Installers (einmalig) - vor Titel/Icon/Reitern
    // Kein Testzweig hat gegriffen: unbekannter --test-Schalter. Nicht als normale App weiterlaufen -
    // Testlaeufe umgehen die Einzelinstanz-Sperre, es entstuende eine zweite App neben der laufenden.
    if (isTestRun) return 2;
    // StreamToFriend-Verschluesselung: Ablageort + Protokoll setzen, Schluesselreste eines Absturzes entfernen
    lucert::init(dataDir(), [](const std::string& m) { bcLogStream("tls: " + m); });
    fadenStart([]() { if (int n = lucert::cleanupKeystore()) bcLogStream("tls: " + std::to_string(n) + " Schluesselreste entfernt"); }).detach();
    WNDCLASSW wc{}; wc.lpfnWndProc = wndProc; wc.hInstance = hInst; wc.lpszClassName = L"KToolzShell";
    wc.hIcon = appIcon(loadSettings(), GetSystemMetrics(SM_CXICON)); wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);   // Anzeigename-Regel
    wc.hbrBackground = CreateSolidBrush(RGB(20, 20, 20));   // #141414 = Titelleiste: der obere Greifstreifen ist damit unsichtbar
    RegisterClassW(&wc);
    g_wmTaskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");
    // Fensterzustand wie Electron aus window-state.json (Position nur, wenn noch auf einem Monitor sichtbar)
    std::string stRoh = readFile(windowStatePath());
    json st = json::parse(stRoh, nullptr, false);
    if (!st.is_object()) st = json::object();
    // Diagnose: WAS wurde geladen? Der Vollbild-Zustand ging trotz korrekt aussehender
    // Datei verloren - ob die Datei zum Startzeitpunkt lesbar war und was drinstand,
    // liess sich hinterher nicht mehr feststellen. Eine Zeile je Start klaert das.
    bcLogStream("fensterzustand geladen: " + std::string(stRoh.empty() ? "DATEI FEHLT/UNLESBAR"
        : (!json::parse(stRoh, nullptr, false).is_object() ? "NICHT PARSEBAR (" + std::to_string(stRoh.size()) + " Bytes)"
        : "max=" + std::to_string((int)jv(st, "maximized", false))
          + " " + std::to_string(jv(st, "width", 900)) + "x" + std::to_string(jv(st, "height", 600))
          + "@" + std::to_string(jv(st, "x", -1)) + "," + std::to_string(jv(st, "y", -1)))));
    UINT sdpi = GetDpiForSystem(); if (!sdpi) sdpi = 96;   // DIP -> physisch (Electron-kompatible Datei)
    int wwidth = MulDiv(jv(st, "width", 900), sdpi, 96), wheight = MulDiv(jv(st, "height", 600), sdpi, 96);
    int wx = CW_USEDEFAULT, wy = CW_USEDEFAULT;
    if (st.contains("x") && st.contains("y")) {
        RECT tr{ MulDiv(jv(st, "x", 0), sdpi, 96), MulDiv(jv(st, "y", 0), sdpi, 96), 0, 0 };
        tr.right = tr.left + wwidth; tr.bottom = tr.top + wheight;
        if (MonitorFromRect(&tr, MONITOR_DEFAULTTONULL)) { wx = tr.left; wy = tr.top; }
    }
    HWND hwnd = CreateWindowExW(0, L"KToolzShell", appDisplayName().c_str(), WS_OVERLAPPEDWINDOW,
        wx, wy, wwidth, wheight, nullptr, nullptr, hInst, nullptr);
    g_hwnd = hwnd;
    applyIdentity();   // Titel + kleines/grosses Icon nach Anzeigename-Regel
    // Runde Fensterecken (Windows 11): unser eigener WM_NCCALCSIZE-Zuschnitt (Custom-
    // Titelleiste statt Systemrahmen) unterdrueckt DWMs automatische Rundung, die
    // Electron/Chromium-Fenster ohne Weiteres bekommen - seit dem Umstieg wirkten unsere
    // Fenster deshalb eckig. Gleiche Behandlung wie schon beim Tuersteher-Fenster.
    { DWM_WINDOW_CORNER_PREFERENCE cp = DWMWCP_ROUND;
      DwmSetWindowAttribute(hwnd, DWMWA_WINDOW_CORNER_PREFERENCE, &cp, sizeof(cp)); }
    // Frame-Neuberechnung erzwingen (WM_NCCALCSIZE greift sonst erst bei der naechsten Groessenaenderung)
    SetWindowPos(hwnd, nullptr, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_FRAMECHANGED);
    // --minimized (Autostart): versteckt starten (Tray uebernimmt); sonst normal/maximiert.
    bool startMin = false;
    for (int i = 1; i < argc; ++i) if (wcscmp(argv[i], L"--minimized") == 0) startMin = true;
    g_startMaximized = jv(st, "maximized", false);   // showMainWindow zieht das beim ersten Zeigen nach
    if (startMin) createTray();                        // versteckt: KEIN ShowWindow -> Zustand wirkt erst beim Oeffnen
    else { ShowWindow(hwnd, g_startMaximized ? SW_MAXIMIZE : nShow); g_mainShownOnce = true; }
    if (jv(loadSettings(), "minimizeToTray", false)) createTray();
    registerHotkeys();
    applyAutostart();
    // Datenordner-Selbstpruefung (Diagnosezeile, Anwenderfall: Einstellungen weg,
    // Spielsuche bei jedem Start - beides haengt an %APPDATA%\lumora, ueber den das Log
    // in %TEMP% bisher nichts sagte). Haelt fest: tatsaechlicher Pfad (Umleitung auf
    // Netz/OneDrive sofort sichtbar), Schreib-Lese-Probe MIT Dauer, Zustand der beiden
    // Kerndateien. Laeuft im Hintergrund - haengt der Datenordner, haengt nicht der Start.
    fadenStart([]() {
        ULONGLONG t0 = GetTickCount64();
        std::wstring probe = dataDir() + L"\\startprobe.tmp";
        bool wr = writeFile(probe, "probe");
        bool rb = wr && readFile(probe) == "probe";
        DeleteFileW(probe.c_str());
        json s = json::parse(readFile(settingsPath()), nullptr, false);
        std::string g = readFile(dataDir() + L"\\games.json");
        json gj = json::parse(g, nullptr, false);
        bcLogStream("startprobe: dir=" + narrow(dataDir())
            + " schreiben=" + (wr ? "ok" : "FEHLER") + " ruecklesen=" + (rb ? "ok" : "FEHLER")
            + " dauer=" + std::to_string(GetTickCount64() - t0) + "ms"
            + " settings=" + (s.is_object() ? "ok(" + std::to_string(s.size()) + " Schluessel)" : "DEFEKT/FEHLT")
            + " games=" + (gj.is_array() ? "ok(" + std::to_string(gj.size()) + " Spiele)" : (g.empty() ? "FEHLT" : "DEFEKT")));
    }).detach();
    registerProtocol();   // lumora://-Handler auf die native exe (Umstieg von Electron)
    setupAutoUpdate();    // 4 s nach Start still nach einer neueren Version schauen
    // Deep-Link als Startargument (lumora://... - KALTSTART ueber den "Mit Lumora
    // mitstreamen"-Grid-Button): NICHT sofort verarbeiten! Das WebView2 laedt asynchron;
    // ein sofortiges sendToUi("deep-join") verpufft im WM_SHELL_REPLY-Handler (g_webview
    // noch null) und die App oeffnete sich nur, ohne in den Stream-Tab/Beitritts-Flow zu
    // springen (real gemeldet). Wie Electron (bcColdLink, 1200ms nach ready): Link merken
    // und per Timer nachreichen, wenn die UI ihre Listener registriert hat.
    for (int i = 1; i < argc; ++i) { std::string a = narrow(argv[i]); if (a.rfind("ktoolz://", 0) == 0 || a.rfind("lumora://", 0) == 0) { g_coldDeepLink = a; SetTimer(hwnd, TIMER_COLDLINK, 2500, nullptr); } }
    loadPendingSessions();                           // Spielzeit der letzten, nicht abgeschlossenen Sitzung
    SetTimer(hwnd, TIMER_EXTWATCH, 2000, nullptr);   // Fremdstart-Watcher (HDR-Automatik + Spielzeit fuer nicht-Lumora-Starts)
    SetTimer(hwnd, TIMER_NETSTAT, 1000, nullptr);    // Netzwerk-Statistik: Ziel-PID melden + Broker-Heartbeat (1 Hz, billig ohne Spiel)
    SetTimer(hwnd, TIMER_OSDPRELOAD, 3000, nullptr); // OSD-WebView2 ~3s nach Start vorwaermen (Browser-Prozess laeuft dann schon) -> Oeffnen sofort
    SetTimer(hwnd, TIMER_FIRSTSETUP, 3500, nullptr); // Einzelprodukt-Ersteinrichtung nach dem ersten Bild (tut nichts, wenn nichts ansteht)
    migrateLegacyTasks();                             // Aufgaben aus Lumora-Zeiten (LumoraOSD-*) entfernen; neue Namen entstehen bei Bedarf
    // schtask-Cache im Hintergrund vorwaermen: die Einstellungs-Seite (osd-sources)
    // liest ihn nur noch - ohne Vorwaermung zeigte der allererste Blick "nicht
    // eingerichtet", bis die Hintergrund-Messung durch ist. Drei PowerShell-Laeufe,
    // seriell, unkritisch - aber NIE auf dem UI-Thread (realer Fall: Eingaben tot).
    fadenStart([]() { fpsTaskPresent(); senseTaskPresent(); schtaskPresent(L"K-Toolz-Analyze"); }).detach();
    timeBeginPeriod(1);                              // praeziser Hintergrund-Poll (wie Electron/RTSS)
    startHotkeyPollThread();   // Gamepad-/Tastatur-Hotkey-Poll im EIGENEN Thread (125 Hz), entkoppelt vom
                               // UI-Thread: schnelles Toggeln + 2-Tasten-Kombis gehen nicht mehr verloren,
                               // wenn ein Toggle den UI-Thread kurz blockiert (Flanken werden gepostet)
    lubridge::init(sendToUi);                        // Eingabe-Bruecke: Push-Kanal verdrahten (Thread startet erst bei Nutzung)
    lubridge::g_diag = [](const std::string& s) { bcLogStream(s); };   // HID-Report-Diagnose ins Stream-Log (1x je Report-ID bei offenem Eingabe-Tab)
    if (obsQuelle(loadSettings())) fadenStart([]() { obsEingangAbgleich(); }).detach();   // OBS darf den Stream ab Programmstart ausloesen
    lulan::listenStart();                            // LAN-Beacon-Empfang ab Start (fremde Gruppen sehen)
    groupCheckLastCodeAsync();                       // einmal: lebt der gemerkte Gruppencode noch? (lastCodeAlive fuer die UI)
    SetTimer(hwnd, TIMER_LANPUSH, 5000, nullptr);    // im LAN sichtbare Gruppen an die UI
    SetTimer(hwnd, TIMER_ZERT, 60000, nullptr);
    SetTimer(hwnd, TIMER_SRCWATCH, 3000, nullptr);   // Quellen-Watcher (sources-updated bei Fensteraenderungen)
    syncOsdVisibility();   // OSD-Overlay gemaess Einstellung anzeigen

    // ### GESCHWISTER-FENSTER - Aenderungen hier ueberall nachziehen!
    // Gleiches Muster in createDoormanWindow/createOsdWindow/createAnalyzeOsdWindow/
    // createOsdEditWindow/createWerkbankWindow. Ausfuehrliche Begruendung ueber createDoormanWindow.
    // WebView2-Umgebung (System-Runtime; UserData separat, stoert die Electron-App nicht).
    std::wstring userData = webviewDataDir();
    HRESULT hr = CreateCoreWebView2EnvironmentWithOptions(nullptr, userData.c_str(), nullptr,
        Callback<ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler>(
            [hwnd](HRESULT res, ICoreWebView2Environment* env) -> HRESULT {
                if (FAILED(res) || !env) { MessageBoxW(hwnd, zs(L"WebView2-Runtime nicht verfügbar.\n(Installer bringt den Bootstrapper mit.)", L"WebView2 runtime not available.\n(The installer includes it.)"), L"K-Toolz", MB_ICONERROR); PostQuitMessage(2); return res; }
                env->CreateCoreWebView2Controller(hwnd,
                    Callback<ICoreWebView2CreateCoreWebView2ControllerCompletedHandler>(
                        [hwnd](HRESULT res2, ICoreWebView2Controller* ctrl) -> HRESULT {
                            if (FAILED(res2) || !ctrl) { PostQuitMessage(3); return res2; }
                            g_controller = ctrl;
                            g_controller->get_CoreWebView2(&g_webview);
                            placeWebView(hwnd);
                            // Dokument-Fokus sofort setzen (Gamepad-API braucht ihn; das erste
                            // WM_SETFOCUS kam ggf. schon VOR der Controller-Erzeugung)
                            g_controller->MoveFocus(COREWEBVIEW2_MOVE_FOCUS_REASON_PROGRAMMATIC);
                            // -webkit-app-region:drag aus styles.css aktivieren (Fenster ziehen,
                            // Doppelklick-Maximieren, System-Menue - wie Electrons frame:false).
                            { ComPtr<ICoreWebView2Settings> set0; g_webview->get_Settings(&set0);
                              ComPtr<ICoreWebView2Settings9> set9; if (set0) set0.As(&set9);
                              if (set9) set9->put_IsNonClientRegionSupportEnabled(TRUE); }
                            // Projektordner als https://app.k-toolz/, Datenordner (%APPDATA%\lumora)
                            // als https://data.lumora/ einblenden (sendSync-Emulation + spaeter Medien)
                            ComPtr<ICoreWebView2_3> wv3; g_webview.As(&wv3);
                            if (wv3) {
                                wv3->SetVirtualHostNameToFolderMapping(L"app.k-toolz", g_appDir.c_str(), COREWEBVIEW2_HOST_RESOURCE_ACCESS_KIND_ALLOW);
                                wv3->SetVirtualHostNameToFolderMapping(L"data.k-toolz", dataDir().c_str(), COREWEBVIEW2_HOST_RESOURCE_ACCESS_KIND_ALLOW);
                                // Cover/Hero: aktueller Medienordner + Alt-Pfad (hdr-launcher) aus aelteren games.json-Eintraegen
                                wv3->SetVirtualHostNameToFolderMapping(L"media.k-toolz", (dataDir() + L"\\media").c_str(), COREWEBVIEW2_HOST_RESOURCE_ACCESS_KIND_ALLOW);
                                wchar_t ad[MAX_PATH] = {}; GetEnvironmentVariableW(L"APPDATA", ad, MAX_PATH);
                                wv3->SetVirtualHostNameToFolderMapping(L"media0.k-toolz", (std::wstring(ad) + L"\\hdr-launcher\\media").c_str(), COREWEBVIEW2_HOST_RESOURCE_ACCESS_KIND_ALLOW);
                            }
                            std::wstring shim = SHIM_JS;   // Versions-Platzhalter fuellen
                            size_t vp = shim.find(L"%SHELL_VERSION%");
                            if (vp != std::wstring::npos) shim.replace(vp, 15, widen(shellVersion()));
                            // Sicherheitsnetz: Gamepad-Listener/-API im Renderer hart stubben. Die UI nutzt
                            // den nativen 'gp-state'-Push; wuerde (auch versehentlich, z.B. durch kuenftigen
                            // Code) wieder ein gamepadconnected-Listener registriert, startet Chromiums
                            // Gamepad-Monitor im Browserprozess und dessen Dauerpoll der leeren XInput-
                            // Plaetze killt den Xbox-Dongle-Reconnect (per Bisektion bewiesen, Juli 2026).
                            shim += L"\n(()=>{const a=window.addEventListener.bind(window);"
                                L"window.addEventListener=(t,...r)=>{if(t==='gamepadconnected'||t==='gamepaddisconnected')return;return a(t,...r);};"
                                L"try{Object.defineProperty(Navigator.prototype,'getGamepads',{value:()=>[]});}catch(e){}})();";
                            g_webview->AddScriptToExecuteOnDocumentCreated(shim.c_str(), nullptr);
                            g_webview->add_WebMessageReceived(
                                Callback<ICoreWebView2WebMessageReceivedEventHandler>(
                                    [](ICoreWebView2*, ICoreWebView2WebMessageReceivedEventArgs* args) -> HRESULT {
                                        LPWSTR j = nullptr;
                                        if (SUCCEEDED(args->get_WebMessageAsJson(&j)) && j) { onWebMessage(j, g_hwnd); CoTaskMemFree(j); }
                                        return S_OK;
                                    }).Get(), nullptr);
                            // Renderer-Absturz abfangen und die Oberflaeche neu laden. Bei Electron
                            // fing Chromium das ab; nativ blieb sonst ein WEISSES, totes Fenster zurueck -
                            // besonders relevant fuer einen Launcher neben GPU-Last: ein Grafiktreiber-
                            // Reset (TDR) waehrend des Spielens kann den Render-Prozess mitreissen.
                            // Nur der Render-/GPU-Prozess wird neu geladen; ein Absturz des Browser-
                            // Kernprozesses ist nicht reparabel (dann bleibt es beim Fehlerbild).
                            g_webview->add_ProcessFailed(
                                Callback<ICoreWebView2ProcessFailedEventHandler>(
                                    [](ICoreWebView2* wv, ICoreWebView2ProcessFailedEventArgs* a) -> HRESULT {
                                        COREWEBVIEW2_PROCESS_FAILED_KIND kind{};
                                        if (a) a->get_ProcessFailedKind(&kind);
                                        bcLogStream("webview: Prozess ausgefallen (kind=" + std::to_string((int)kind) + ") - lade neu");
                                        if (kind == COREWEBVIEW2_PROCESS_FAILED_KIND_RENDER_PROCESS_EXITED
                                         || kind == COREWEBVIEW2_PROCESS_FAILED_KIND_RENDER_PROCESS_UNRESPONSIVE) {
                                            if (wv) wv->Reload();
                                        }
                                        return S_OK;
                                    }).Get(), nullptr);
                            g_webview->Navigate(L"https://app.k-toolz/index.html");
                            return S_OK;
                        }).Get());
                return S_OK;
            }).Get());
    if (FAILED(hr)) { MessageBoxW(hwnd, zs(L"WebView2-Init fehlgeschlagen.", L"WebView2 could not be started."), L"K-Toolz", MB_ICONERROR); return 2; }

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0)) { TranslateMessage(&msg); DispatchMessageW(&msg); }
    stopHotkeyPollThread();   // Hotkey-Poll-Thread sauber beenden (bevor statische Zustaende abgeraeumt werden)
    lubridge::shutdown();   // virtuelles Pad entfernen + Bridge-Thread beenden (sonst haengt der Prozess)
    return 0;
}
