// Spielstart-Modul (1:1-Portierung des launch-game-Handlers aus main.js):
// - HDR-Automatik (HDRCmd on/off + 3s-Wartezeit + hdr-status/launch-status-Pushes)
// - Xbox/UWP via AUMID (nativ ueber FOLDERID_AppsFolder statt Get-StartApps-PowerShell)
// - Steam-Spiele UEBER Steam (steam://rungameid - DRM + korrekte Steam-Spielzeit)
// - .lnk via ShellExecute, Admin via PowerShell Start-Process -Verb RunAs
// - Lauf-Erkennung: Steam-Registry ODER Exe-Name ODER Prozess-im-Spielordner
//   (nativ: Toolhelp-Snapshot statt tasklist/PowerShell), 4s-Takt, Start-Timeout
//   30s (Button frei) / 120s (aufgeben), Ende nach 2 leeren Checks (~8s).
// - play-session-Push (Spielzeit) + playtime-log.txt wie im Original.
#pragma once
#include <windows.h>
#include <tlhelp32.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <propkey.h>
#include <propvarutil.h>
#include <string>
#include <vector>
#include <regex>
#include "json.hpp"
#include "scan_games.h"

namespace lulaunch {
using nlohmann::json;
namespace sfs = std::filesystem;

inline std::vector<std::wstring> tokenizeArgs(const std::wstring& s) {
    std::vector<std::wstring> out;
    std::wregex re(LR"("[^"]*"|\S+)");
    for (auto it = std::wsregex_iterator(s.begin(), s.end(), re); it != std::wsregex_iterator(); ++it) {
        std::wstring t = it->str();
        if (t.size() >= 2 && t.front() == L'"' && t.back() == L'"') t = t.substr(1, t.size() - 2);
        out.push_back(t);
    }
    return out;
}

// HDR global an/aus - EIGENER Code statt HDRCmd.exe (HDRTray, GPLv3, entfernt).
// Pro aktivem Display-Target: erst die moderne 24H2-API (SET_HDR_STATE), bei
// aelterem Windows Fallback auf SET_ADVANCED_COLOR_STATE (Win10 1709+, gleiche
// Wirkung dort). HDR-faehig? -> GET_ADVANCED_COLOR_INFO_2 (highDynamicRangeSupported),
// Fallback klassisches GET_ADVANCED_COLOR_INFO (advancedColorSupported).
inline void setHDR(bool on) {
    UINT32 nPath = 0, nMode = 0;
    if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &nPath, &nMode) != ERROR_SUCCESS) return;
    std::vector<DISPLAYCONFIG_PATH_INFO> paths(nPath);
    std::vector<DISPLAYCONFIG_MODE_INFO> modes(nMode);
    if (QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &nPath, paths.data(), &nMode, modes.data(), nullptr) != ERROR_SUCCESS) return;
    paths.resize(nPath);
    for (auto& p : paths) {
        const LUID adapter = p.targetInfo.adapterId; const UINT32 target = p.targetInfo.id;
        // HDR-Faehigkeit pruefen (24H2-Info zuerst, sonst klassisch)
        bool hdrCapable = false;
        DISPLAYCONFIG_GET_ADVANCED_COLOR_INFO_2 i2{};
        i2.header = { DISPLAYCONFIG_DEVICE_INFO_GET_ADVANCED_COLOR_INFO_2, sizeof(i2), adapter, target };
        if (DisplayConfigGetDeviceInfo(&i2.header) == ERROR_SUCCESS) hdrCapable = i2.highDynamicRangeSupported;
        else {
            DISPLAYCONFIG_GET_ADVANCED_COLOR_INFO i1{};
            i1.header = { DISPLAYCONFIG_DEVICE_INFO_GET_ADVANCED_COLOR_INFO, sizeof(i1), adapter, target };
            if (DisplayConfigGetDeviceInfo(&i1.header) == ERROR_SUCCESS) hdrCapable = i1.advancedColorSupported;
        }
        if (!hdrCapable) continue;
        // Umschalten: 24H2-API zuerst, sonst klassisch
        DISPLAYCONFIG_SET_HDR_STATE hs{};
        hs.header = { DISPLAYCONFIG_DEVICE_INFO_SET_HDR_STATE, sizeof(hs), adapter, target };
        hs.enableHdr = on ? 1 : 0;
        if (DisplayConfigSetDeviceInfo(&hs.header) == ERROR_SUCCESS) continue;
        DISPLAYCONFIG_SET_ADVANCED_COLOR_STATE as{};
        as.header = { DISPLAYCONFIG_DEVICE_INFO_SET_ADVANCED_COLOR_STATE, sizeof(as), adapter, target };
        as.enableAdvancedColor = on ? 1 : 0;
        DisplayConfigSetDeviceInfo(&as.header);
    }
}

// Aktuellen HDR-Zustand LESEN (Gegenstueck zu setHDR, gleiche API-Staffelung: 24H2-Info
// zuerst, sonst klassisch). Mehrmonitor-Semantik wie bei setHDR, das ebenfalls ueber alle
// faehigen Ziele laeuft: capable = mindestens ein HDR-faehiges Display, enabled = bei
// mindestens einem davon ist HDR eingeschaltet.
struct HdrState { bool capable = false; bool enabled = false; };
inline HdrState hdrState() {
    HdrState st;
    UINT32 nPath = 0, nMode = 0;
    if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &nPath, &nMode) != ERROR_SUCCESS) return st;
    std::vector<DISPLAYCONFIG_PATH_INFO> paths(nPath);
    std::vector<DISPLAYCONFIG_MODE_INFO> modes(nMode);
    if (QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &nPath, paths.data(), &nMode, modes.data(), nullptr) != ERROR_SUCCESS) return st;
    paths.resize(nPath);
    for (auto& p : paths) {
        const LUID adapter = p.targetInfo.adapterId; const UINT32 target = p.targetInfo.id;
        DISPLAYCONFIG_GET_ADVANCED_COLOR_INFO_2 i2{};
        i2.header = { DISPLAYCONFIG_DEVICE_INFO_GET_ADVANCED_COLOR_INFO_2, sizeof(i2), adapter, target };
        if (DisplayConfigGetDeviceInfo(&i2.header) == ERROR_SUCCESS) {
            if (i2.highDynamicRangeSupported) { st.capable = true; if (i2.highDynamicRangeUserEnabled) st.enabled = true; }
            continue;
        }
        // Aelteres Windows: advancedColor deckt dort dasselbe ab (wie in setHDR).
        DISPLAYCONFIG_GET_ADVANCED_COLOR_INFO i1{};
        i1.header = { DISPLAYCONFIG_DEVICE_INFO_GET_ADVANCED_COLOR_INFO, sizeof(i1), adapter, target };
        if (DisplayConfigGetDeviceInfo(&i1.header) == ERROR_SUCCESS) {
            if (i1.advancedColorSupported) { st.capable = true; if (i1.advancedColorEnabled) st.enabled = true; }
        }
    }
    return st;
}

// Steam-Bibliotheken (SteamPath + libraryfolders.vdf) - wie getSteamLibraries in main.js.
inline std::vector<sfs::path> steamLibs() {
    std::vector<sfs::path> libs;
    wchar_t sp[MAX_PATH] = {}; DWORD sz = sizeof(sp);
    if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\Valve\\Steam", L"SteamPath", RRF_RT_REG_SZ, nullptr, sp, &sz) != ERROR_SUCCESS) return libs;
    libs.push_back(sfs::path(sp) / L"steamapps");
    std::string lib = lushell::readTextFile(sfs::path(sp) / L"steamapps" / L"libraryfolders.vdf");
    std::regex pathRe("\"path\"\\s+\"([^\"]+)\"", std::regex::icase);
    for (auto it = std::sregex_iterator(lib.begin(), lib.end(), pathRe); it != std::sregex_iterator(); ++it) {
        std::string p = (*it)[1]; std::string clean;
        for (size_t i = 0; i < p.size(); ++i) { if (p[i] == '\\' && i + 1 < p.size() && p[i + 1] == '\\') ++i; clean.push_back(p[i]); }
        try { libs.push_back(sfs::path(sfs::u8path(clean)) / L"steamapps"); } catch (...) {}   // ungueltiges UTF-8 in der vdf: Eintrag auslassen statt werfen (L6)
    }
    return libs;
}

// AppId zu einer Exe unterhalb steamapps/common/<installdir>/ (acf-Scan wie main.js).
inline std::string steamAppIdForExeRoh(const std::wstring& exePath) {
    std::string p8 = lushell::toUtf8(exePath); for (auto& c : p8) c = (char)tolower((unsigned char)c);
    std::smatch m;
    if (!std::regex_search(p8, m, std::regex(R"(steamapps[\\/]+common[\\/]+([^\\/]+)[\\/])"))) return "";
    std::string installdir = m[1];
    std::error_code ec;
    for (auto& lib : steamLibs()) {
        for (auto& e : sfs::directory_iterator(lib, ec)) {
            std::wstring fn = e.path().filename().wstring();
            if (fn.rfind(L"appmanifest_", 0) != 0 || e.path().extension() != L".acf") continue;
            std::string acf = lushell::readTextFile(e.path());
            std::string dir = lushell::vdfValue(acf, "installdir");
            for (auto& c : dir) c = (char)tolower((unsigned char)c);
            if (dir == installdir) {
                std::string id = lushell::vdfValue(acf, "appid");
                if (id.empty()) { std::smatch mm; std::string f8 = lushell::toUtf8(fn); if (std::regex_search(f8, mm, std::regex("\\d+"))) id = mm[0]; }
                return id;
            }
        }
    }
    return "";
}
// Nicht werfende Huelle: Verzeichnis-Durchlauf und Pfadumwandlung koennen werfen (Laufwerk weg, kaputte
// Manifeste). Der Aufrufer bekam dann "Startfehler" bzw. kein Symbol - jetzt gilt das Spiel schlicht als
// "nicht ueber Steam" (Pruefbericht 09.12., L6).
inline std::string steamAppIdForExe(const std::wstring& exePath) {
    try { return steamAppIdForExeRoh(exePath); } catch (...) { return ""; }
}

// Laeuft das Steam-Spiel laut Steam? (Registry Apps\<id>\Running) 1/0/-1=unbekannt.
inline int steamAppRunning(const std::string& appId) {
    DWORD v = 0, sz = sizeof(v);
    std::wstring key = L"Software\\Valve\\Steam\\Apps\\" + luart::toW(appId);
    if (RegGetValueW(HKEY_CURRENT_USER, key.c_str(), L"Running", RRF_RT_REG_DWORD, nullptr, &v, &sz) != ERROR_SUCCESS) return -1;
    return v ? 1 : 0;
}

// .lnk-Ziel nativ aufloesen (IShellLink statt PowerShell/WScript).
inline std::wstring resolveLnkTarget(const std::wstring& lnkPath) {
    std::wstring target;
    IShellLinkW* sl = nullptr;
    if (SUCCEEDED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&sl)))) {
        IPersistFile* pf = nullptr;
        if (SUCCEEDED(sl->QueryInterface(IID_PPV_ARGS(&pf)))) {
            if (SUCCEEDED(pf->Load(lnkPath.c_str(), STGM_READ))) {
                wchar_t buf[MAX_PATH] = {};
                if (SUCCEEDED(sl->GetPath(buf, MAX_PATH, nullptr, 0)) && buf[0]) target = buf;
            }
            pf->Release();
        }
        sl->Release();
    }
    return target;
}
// Prozessname zum Spielpfad (bei .lnk das Ziel; Fallback <name>.exe wie main.js).
inline std::wstring resolveProcessName(const std::wstring& gamePath) {
    sfs::path p = gamePath;
    std::wstring ext = p.extension().wstring(); for (auto& c : ext) c = towlower(c);
    if (ext != L".lnk") return p.filename().wstring();
    std::wstring t = resolveLnkTarget(gamePath);
    if (!t.empty()) return sfs::path(t).filename().wstring();
    return p.stem().wstring() + L".exe";
}

// Xbox/UWP: AUMID ueber den AppsFolder (nativ statt Get-StartApps): Namens-Match
// "<XboxGames-Ordnername>*", kuerzester Treffer gewinnt (wie das PowerShell-Original).
inline std::wstring xboxAumidForGame(const std::wstring& gamePath) {
    std::wsmatch m;
    if (!std::regex_search(gamePath, m, std::wregex(LR"(\\XboxGames\\([^\\]+)\\)", std::regex::icase))) return L"";
    std::wstring folder = m[1]; std::wstring folderLow = folder; for (auto& c : folderLow) c = towlower(c);
    std::wstring bestId; size_t bestLen = SIZE_MAX;
    IShellItem* apps = nullptr;
    if (FAILED(SHGetKnownFolderItem(FOLDERID_AppsFolder, KF_FLAG_DEFAULT, nullptr, IID_PPV_ARGS(&apps)))) return L"";
    IEnumShellItems* en = nullptr;
    if (SUCCEEDED(apps->BindToHandler(nullptr, BHID_EnumItems, IID_PPV_ARGS(&en)))) {
        IShellItem* it = nullptr; ULONG got = 0;
        while (en->Next(1, &it, &got) == S_OK && got) {
            LPWSTR name = nullptr;
            if (SUCCEEDED(it->GetDisplayName(SIGDN_NORMALDISPLAY, &name)) && name) {
                std::wstring n = name; std::wstring nl = n; for (auto& c : nl) c = towlower(c);
                if (nl.rfind(folderLow, 0) == 0 && n.size() < bestLen) {
                    IShellItem2* it2 = nullptr;
                    if (SUCCEEDED(it->QueryInterface(IID_PPV_ARGS(&it2)))) {
                        LPWSTR id = nullptr;
                        if (SUCCEEDED(it2->GetString(PKEY_AppUserModel_ID, &id)) && id) { bestId = id; bestLen = n.size(); CoTaskMemFree(id); }
                        it2->Release();
                    }
                }
                CoTaskMemFree(name);
            }
            it->Release();
        }
        en->Release();
    }
    apps->Release();
    return bestId;
}

// Prozess mit diesem Exe-Namen vorhanden? (Toolhelp-Snapshot statt tasklist-CSV)
inline bool processByName(const std::wstring& exeName) {
    std::wstring low = exeName; for (auto& c : low) c = towlower(c);
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return false;
    PROCESSENTRY32W pe{ sizeof(pe) }; bool found = false;
    if (Process32FirstW(snap, &pe)) do {
        std::wstring n = pe.szExeFile; for (auto& c : n) c = towlower(c);
        if (n == low) { found = true; break; }
    } while (Process32NextW(snap, &pe));
    CloseHandle(snap);
    return found;
}

// Ordner-Praefixe fuer den Vergleich mit Prozess-Pfaden (klein, mit Endtrenner). Windows meldet
// Prozesse von Netz- oder subst-Laufwerken mit dem AUFGELOESTEN Pfad (UNC statt Z:\\, gemessen) -
// darum zusaetzlich den aufgeloesten Ordnerpfad (GetFinalPathNameByHandle) mitpruefen.
inline std::vector<std::wstring> folderPrefixes(const std::wstring& dir) {
    std::vector<std::wstring> out;
    auto add = [&](std::wstring p) {
        for (auto& c : p) { c = towlower(c); if (c == L'/') c = L'\\'; }
        if (!p.empty() && p.back() != L'\\') p += L'\\';
        if (!p.empty() && std::find(out.begin(), out.end(), p) == out.end()) out.push_back(p);
    };
    add(dir);
    HANDLE h = CreateFileW(dir.c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (h != INVALID_HANDLE_VALUE) {
        wchar_t buf[MAX_PATH * 2] = {};
        DWORD n = GetFinalPathNameByHandleW(h, buf, MAX_PATH * 2, FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
        CloseHandle(h);
        if (n > 0 && n < MAX_PATH * 2) {
            std::wstring p = buf;
            if (p.rfind(L"\\\\?\\UNC\\", 0) == 0) p = L"\\\\" + p.substr(8);
            else if (p.rfind(L"\\\\?\\", 0) == 0) p = p.substr(4);
            add(p);
        }
    }
    return out;
}
inline bool startsWithAny(const std::wstring& low, const std::vector<std::wstring>& prefixes) {
    for (auto& p : prefixes) if (low.rfind(p, 0) == 0) return true;
    return false;
}

// Irgendein Prozess aus dem Spielordner? (Launcher-Exes/anderer Prozessname/DRM-frei)
inline bool anyProcessInFolder(const std::wstring& dir) {
    std::vector<std::wstring> prefixes = folderPrefixes(dir);
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return false;
    PROCESSENTRY32W pe{ sizeof(pe) }; bool found = false;
    if (Process32FirstW(snap, &pe)) do {
        HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pe.th32ProcessID);
        if (!h) continue;
        wchar_t buf[MAX_PATH * 2] = {}; DWORD len = MAX_PATH * 2;
        if (QueryFullProcessImageNameW(h, 0, buf, &len)) {
            std::wstring p = buf; for (auto& c : p) c = towlower(c);
            if (startsWithAny(p, prefixes)) found = true;
        }
        CloseHandle(h);
        if (found) break;
    } while (Process32NextW(snap, &pe));
    CloseHandle(snap);
    return found;
}

// Diagnose-Protokoll der Spielzeit-Erfassung (%APPDATA%\lumora\playtime-log.txt).
inline void playLog(const std::wstring& dataDir, const std::string& msg) {
    FILE* f = nullptr; _wfopen_s(&f, (dataDir + L"\\playtime-log.txt").c_str(), L"ab");
    if (!f) return;
    SYSTEMTIME st; GetSystemTime(&st);
    char ts[40]; sprintf_s(ts, "%04d-%02d-%02dT%02d:%02d:%02d.%03dZ", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
    fprintf(f, "%s  %s\n", ts, msg.c_str());
    fclose(f);
}

// Laufende Eigenstart-Ueberwachung (ein Eintrag pro launch-game; Tick alle 4s im UI-Timer).
struct LaunchSession {
    std::wstring gamePath, gameDir, exeName;
    std::string appId;              // Steam-AppId ('' = keins)
    bool isLnk = false, useHdr = false;
    bool started = false, reenabled = false, done = false;
    int absent = 0;
    ULONGLONG launchTs = 0, startTs = 0;
    // Event-getriebene Ende-Erkennung: SYNCHRONIZE-Handle auf den erkannten Spielprozess
    // + Threadpool-Wait (RegisterWaitForSingleObject). Beim Prozess-Exit weckt der Wait
    // den UI-Thread SOFORT statt aufs 4s-Polling zu warten -> HDR geht Sekunden frueher
    // wieder aus. Polling bleibt als Sicherheitsnetz (Steam-Registry-Pfad hat keine PID;
    // DRM-Handoff wechselt Prozesse).
    DWORD pid = 0;
    HANDLE hProc = nullptr, hWait = nullptr;
    // Vordergrund-Uebergabe ans Spiel (s. raiseGameWindow in main.cpp): das Spielfenster
    // entsteht oft erst Sekunden nach dem Prozess, darum wird ab STARTED eine Weile lang
    // pro Tick versucht, es nach vorne zu holen - hoechstens einmal erfolgreich.
    bool raised = false;
    ULONGLONG raiseUntil = 0;
};

// Sammelordner (Laufwerkswurzel, Bibliotheks-/Programmordner): "irgendein Prozess aus diesem
// Ordner" sagt dort nichts ueber das Spiel - ein fremdes Programm im selben Sammelordner sperrte
// sonst weitere Starts ("laeuft bereits") und zaehlte als Spielzeit.
inline bool isGenericFolder(const std::wstring& dir) {
    std::wstring d = dir; while (!d.empty() && (d.back() == L'\\' || d.back() == L'/')) d.pop_back();
    if (d.size() <= 2) return true;                                    // "C:" bzw. leer
    size_t sl = d.find_last_of(L"\\/");
    std::wstring last = sl == std::wstring::npos ? d : d.substr(sl + 1);
    for (auto& c : last) c = towlower(c);
    static const wchar_t* generic[] = { L"common", L"steamapps", L"steamlibrary", L"games", L"spiele", L"program files",
        L"program files (x86)", L"programme", L"xboxgames", L"epic games", L"gog games", L"desktop", L"downloads",
        L"windows", L"system32", L"users" };
    for (auto g : generic) if (last == g) return true;
    return false;
}
// Laeuft ein Prozess mit diesem Exe-Namen aus diesem Ordner (oder darunter)? Ist mindestens ein
// gleichnamiger Prozess nicht lesbar (Administrator), gilt er als moeglicher Treffer (wie bisher).
inline bool processFromFolder(const std::wstring& exeName, const std::wstring& dir) {
    std::wstring low = exeName; for (auto& c : low) c = towlower(c);
    std::vector<std::wstring> prefixes = folderPrefixes(dir);
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return true;
    PROCESSENTRY32W pe{ sizeof(pe) }; bool hit = false;
    if (Process32FirstW(snap, &pe)) do {
        std::wstring n = pe.szExeFile; for (auto& c : n) c = towlower(c);
        if (n != low) continue;
        HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pe.th32ProcessID);
        if (!h) { hit = true; break; }
        wchar_t buf[MAX_PATH * 2] = {}; DWORD len = MAX_PATH * 2;
        if (QueryFullProcessImageNameW(h, 0, buf, &len)) {
            std::wstring p = buf; for (auto& c : p) c = towlower(c);
            if (startsWithAny(p, prefixes)) hit = true;
        } else hit = true;
        CloseHandle(h);
        if (hit) break;
    } while (Process32NextW(snap, &pe));
    CloseHandle(snap);
    return hit;
}

inline bool probeRunning(const LaunchSession& s) {
    if (!s.appId.empty() && steamAppRunning(s.appId) == 1) return true;   // 1) Steam-Registry
    // 2) Exe-Name - bei echten Programmdateien NUR aus dem Spielordner (wie der Fremdstart-Waechter):
    // ein gleichnamiges fremdes Programm (launcher.exe, game.exe, start.exe ...) galt sonst als
    // "Spiel laeuft" - Start gesperrt, Spielzeit gezaehlt, HDR blieb an. Bei Verknuepfungen ist der
    // Ordner der Verknuepfung nicht der des Ziels, dort bleibt es beim reinen Namen.
    if (s.isLnk ? processByName(s.exeName) : processFromFolder(s.exeName, s.gameDir)) return true;
    if (!s.isLnk && !isGenericFolder(s.gameDir) && anyProcessInFolder(s.gameDir)) return true;   // 3) Ordner-Prozess (nur echter Spielordner)
    return false;
}

// PID des Spielprozesses (0 = keine gefunden) - fuer den Prozess-Exit-Wait. Die
// Steam-Registry liefert keine PID; dort bleibt es beim reinen Polling-Fallback.
inline DWORD pidByName(const std::wstring& exeName) {
    std::wstring low = exeName; for (auto& c : low) c = towlower(c);
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return 0;
    PROCESSENTRY32W pe{ sizeof(pe) }; DWORD pid = 0;
    if (Process32FirstW(snap, &pe)) do {
        std::wstring n = pe.szExeFile; for (auto& c : n) c = towlower(c);
        if (n == low) { pid = pe.th32ProcessID; break; }
    } while (Process32NextW(snap, &pe));
    CloseHandle(snap);
    return pid;
}
// PID eines Prozesses mit diesem Namen aus diesem Ordner (oder darunter); nicht lesbare Prozesse
// zaehlen hier NICHT (ohne Pfad keine Zuordnung - dann bleibt das Polling als Sicherheitsnetz).
inline DWORD pidByNameInFolder(const std::wstring& exeName, const std::wstring& dir) {
    std::wstring low = exeName; for (auto& c : low) c = towlower(c);
    std::vector<std::wstring> prefixes = folderPrefixes(dir);
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return 0;
    PROCESSENTRY32W pe{ sizeof(pe) }; DWORD pid = 0;
    if (Process32FirstW(snap, &pe)) do {
        std::wstring n = pe.szExeFile; for (auto& c : n) c = towlower(c);
        if (n != low) continue;
        HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pe.th32ProcessID);
        if (!h) continue;
        wchar_t buf[MAX_PATH * 2] = {}; DWORD len = MAX_PATH * 2;
        if (QueryFullProcessImageNameW(h, 0, buf, &len)) {
            std::wstring p = buf; for (auto& c : p) c = towlower(c);
            if (startsWithAny(p, prefixes)) pid = pe.th32ProcessID;
        }
        CloseHandle(h);
        if (pid) break;
    } while (Process32NextW(snap, &pe));
    CloseHandle(snap);
    return pid;
}
inline DWORD pidInFolder(const std::wstring& dir) {
    std::wstring prefix = dir; if (!prefix.empty() && prefix.back() != L'\\') prefix += L'\\';
    for (auto& c : prefix) c = towlower(c);
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return 0;
    PROCESSENTRY32W pe{ sizeof(pe) }; DWORD pid = 0;
    if (Process32FirstW(snap, &pe)) do {
        HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pe.th32ProcessID);
        if (!h) continue;
        wchar_t buf[MAX_PATH * 2] = {}; DWORD len = MAX_PATH * 2;
        if (QueryFullProcessImageNameW(h, 0, buf, &len)) {
            std::wstring p = buf; for (auto& c : p) c = towlower(c);
            if (p.rfind(prefix, 0) == 0) pid = pe.th32ProcessID;
        }
        CloseHandle(h);
        if (pid) break;
    } while (Process32NextW(snap, &pe));
    CloseHandle(snap);
    return pid;
}
inline DWORD probePid(const LaunchSession& s) {
    // Gleiche Regel wie probeRunning: Name + Spielordner; "irgendein Prozess aus dem Ordner" nur bei
    // einem echten Spielordner (kein Sammelordner) - sonst haengt der Exit-Wait an einem fremden Programm.
    DWORD pid = s.isLnk ? pidByName(s.exeName) : pidByNameInFolder(s.exeName, s.gameDir);
    if (!pid && !s.isLnk && !isGenericFolder(s.gameDir)) pid = pidInFolder(s.gameDir);
    return pid;
}

} // namespace lulaunch
