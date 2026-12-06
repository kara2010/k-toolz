// Spiele-Scanner (Portierung aus main.js, identische Heuristik/Formate):
// scanSteam (Registry SteamPath + libraryfolders.vdf + appmanifest_*.acf),
// scanXbox (<Laufwerk>:\XboxGames\<Name>\Content), scanFolder (Unterordner).
// Ergebnis je Spiel: {name, path, source} - exakt wie der Electron-Handler.
// Erstversion synchron im UI-Thread (kurzer Freeze beim Scan-Klick; spaeter Thread).
// Weitere Stores (Epic/GOG/Ubisoft/EA/...) folgen nach demselben Muster.
#pragma once
#include <windows.h>
#include <filesystem>
#include <functional>
#include <regex>
#include <string>
#include <vector>
#include "json.hpp"

namespace lushell {
namespace sfs = std::filesystem;
using nlohmann::json;

// Skip-Muster 1:1 aus main.js (Installer/Redist/Helfer-Exes bzw. Support-Ordner).
static const std::regex SKIP_EXE_RE(
    "\\b(setup|install\\w*|uninst|redist|vcredist|dotnet|dxsetup|directx|crash|report|handler|helper|register|physx|oalinst|vc_redist|launcher(?!.*game)|creativeengine|anticheat|easyanticheat|battleye|beservice|touchup|cleanup|activation)\\b",
    std::regex::icase);
// Bekannte Hilfsprogramme, die SKIP_EXE_RE wegen der Wortgrenzen nicht traf (unins000.exe,
// UnityCrashHandler64.exe, CrashReportClient.exe, vcredist_x64.exe ...). Bewusst eine gezielte
// Liste: ein allgemeines "crash" ohne Wortgrenze wuerde echte Spiele (Name mit "Crash...") verwerfen.
static const std::regex SKIP_HELPER_RE(
    "^(unins\\d*|uninst.*|uninstall.*|unitycrashhandler(32|64)?|crashreportclient|crashpad_handler|crashsender.*|.*crashhandler.*|.*crashreporter.*|"
    "vcredist.*|vc_redist.*|dxsetup|dxwebsetup|dotnetfx.*|ndp\\d+.*|ue4prereqsetup.*|ueprereqsetup.*|easyanticheat.*|battleye.*|beservice.*|"
    "unrealcefsubprocess|cefsharp\\.browsersubprocess)\\.exe$",
    std::regex::icase);
static const std::regex SKIP_DIR_RE(
    "^(redist|_commonredist|directx|support|crash|logs|__installer|temp|bin32|appdata|prerequisites)\\b",
    std::regex::icase);

inline std::string toUtf8(const std::wstring& w) {
    if (w.empty()) return "";
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n, 0); WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), &s[0], n, nullptr, nullptr); return s;
}
inline std::string alnumLower(const std::string& s) {
    std::string o; for (char c : s) { if (isalnum((unsigned char)c)) o.push_back((char)tolower((unsigned char)c)); }
    return o;
}
// Pfad wie Electrons path.join normalisieren (alle / -> \): der Steam-Registry-Pfad
// kommt mit Forward-Slashes - ohne Normalisierung matcht der Duplikat-Filter des UI
// (path.toLowerCase()-Vergleich gegen games.json-Bestand) nicht (User-Befund 2026-07-20).
inline std::string pathUtf8(const std::wstring& w) {
    std::string s = toUtf8(w); for (auto& c : s) if (c == '/') c = '\\';
    return s;
}

// Verzeichnis sicher durchlaufen: das Weiterschalten eines range-for-directory_iterator wirft
// (z. B. Laufwerk verschwindet), und ein einzelner kaputter Eintrag (ungueltiges UTF-8 in
// einer .acf, falscher Typ in einem Epic-Manifest) darf nicht den ganzen Scan kosten.
// Fehler je Eintrag werden verschluckt, das Teilergebnis bleibt erhalten.
inline void forEachEntry(const sfs::path& dir, const std::function<void(const sfs::directory_entry&)>& fn) {
    std::error_code ec;
    sfs::directory_iterator it(dir, ec), end;
    for (int n = 0; !ec && it != end && n < 100000; it.increment(ec), ++n) {
        try { fn(*it); } catch (...) {}
    }
}

struct ExeCand { std::wstring name, full; unsigned long long size; };

inline void collectExes(const sfs::path& dir, int depth, std::vector<ExeCand>& out) {
    if (depth > 2) return;
    forEachEntry(dir, [&](const sfs::directory_entry& e) {
        std::error_code ec;
        if (e.is_regular_file(ec)) {
            std::wstring fn = e.path().filename().wstring();
            std::string fn8 = toUtf8(fn);
            if (fn8.size() > 4 && _wcsicmp(fn.c_str() + fn.size() - 4, L".exe") == 0 && !std::regex_search(fn8, SKIP_EXE_RE) && !std::regex_match(fn8, SKIP_HELPER_RE)) {
                unsigned long long sz = e.file_size(ec); if (ec) { ec.clear(); sz = 0; }
                out.push_back({ fn, e.path().wstring(), sz });
            }
        } else if (e.is_directory(ec) && depth < 2) {
            std::string dn = toUtf8(e.path().filename().wstring());
            if (!std::regex_search(dn, SKIP_DIR_RE)) collectExes(e.path(), depth + 1, out);
        }
    });
}

// Groesste/bestbenannte Exe im Spielordner (Score = Dateigroesse + Namens-Bonus, wie main.js).
inline std::wstring findMainExe(const sfs::path& gameDir, const std::wstring& gameName) {
    std::vector<ExeCand> exes; collectExes(gameDir, 0, exes);
    if (exes.empty()) return L"";
    std::string nameBase = alnumLower(toUtf8(gameName.empty() ? gameDir.filename().wstring() : gameName));
    const ExeCand* best = nullptr; double bestScore = -1;
    for (auto& e : exes) {
        std::string base = toUtf8(e.name); if (base.size() > 4) base = base.substr(0, base.size() - 4);
        base = alnumLower(base);
        double score = (double)e.size;
        if (base == nameBase) score += 1e12;
        else if (!base.empty() && !nameBase.empty() && (nameBase.find(base) != std::string::npos || base.find(nameBase) != std::string::npos)) score += 1e9;
        if (score > bestScore) { bestScore = score; best = &e; }
    }
    return best ? best->full : L"";
}

// Manifeste/VDF sind wenige KB; die Grenze schuetzt vor riesigen oder endlosen Dateien.
inline std::string readTextFile(const sfs::path& p, size_t maxBytes = 4u * 1024 * 1024) {
    FILE* f = nullptr; _wfopen_s(&f, p.wstring().c_str(), L"rb"); if (!f) return "";
    std::string s; char buf[8192]; size_t n;
    while (s.size() < maxBytes && (n = fread(buf, 1, sizeof(buf), f)) > 0) s.append(buf, n);
    fclose(f); return s;
}
inline std::string vdfValue(const std::string& content, const std::string& key) {
    std::smatch m;
    if (std::regex_search(content, m, std::regex("\"" + key + "\"\\s+\"([^\"]+)\"", std::regex::icase))) return m[1];
    return "";
}

inline json scanSteam() {
    json out = json::array();
    wchar_t sp[MAX_PATH] = {}; DWORD sz = sizeof(sp);
    if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\Valve\\Steam", L"SteamPath", RRF_RT_REG_SZ, nullptr, sp, &sz) != ERROR_SUCCESS) return out;
    std::vector<sfs::path> libs; libs.push_back(sfs::path(sp) / L"steamapps");
    std::string lib = readTextFile(sfs::path(sp) / L"steamapps" / L"libraryfolders.vdf");
    std::regex pathRe("\"path\"\\s+\"([^\"]+)\"", std::regex::icase);
    for (auto it = std::sregex_iterator(lib.begin(), lib.end(), pathRe); it != std::sregex_iterator(); ++it) {
        std::string p = (*it)[1]; std::string clean; for (size_t i = 0; i < p.size(); ++i) { if (p[i] == '\\' && i + 1 < p.size() && p[i + 1] == '\\') ++i; clean.push_back(p[i]); }
        try { libs.push_back(sfs::path(sfs::u8path(clean)) / L"steamapps"); } catch (...) {}
    }
    for (auto& lp : libs) {
        forEachEntry(lp, [&](const sfs::directory_entry& e) {
            std::error_code ec;
            std::wstring fn = e.path().filename().wstring();
            if (fn.rfind(L"appmanifest_", 0) != 0 || e.path().extension() != L".acf") return;
            std::string acf = readTextFile(e.path());
            std::string name = vdfValue(acf, "name"), inst = vdfValue(acf, "installdir");
            if (name.empty() || inst.empty()) return;
            sfs::path gameDir = lp / L"common" / sfs::u8path(inst);
            if (!sfs::exists(gameDir, ec)) return;
            std::wstring exe = findMainExe(gameDir, sfs::u8path(name).wstring());
            if (!exe.empty()) out.push_back({ {"name", name}, {"path", pathUtf8(exe)}, {"source", "Steam"} });
        });
    }
    return out;
}

inline json scanXbox() {
    json out = json::array(); std::error_code ec;
    DWORD drives = GetLogicalDrives();
    for (int d = 0; d < 26; ++d) {
        if (!(drives & (1u << d))) continue;
        sfs::path root = std::wstring(1, L'A' + d) + L":\\XboxGames";
        if (!sfs::exists(root, ec)) continue;
        forEachEntry(root, [&](const sfs::directory_entry& e) {
            std::error_code ec;
            if (!e.is_directory(ec)) return;
            sfs::path content = e.path() / L"Content";
            sfs::path dir = sfs::exists(content, ec) ? content : e.path();
            std::wstring exe = findMainExe(dir, e.path().filename().wstring());
            if (!exe.empty()) out.push_back({ {"name", toUtf8(e.path().filename().wstring())}, {"path", pathUtf8(exe)}, {"source", "Xbox"} });
        });
    }
    return out;
}

inline json scanFolder(const std::wstring& folder) {
    json out = json::array();
    forEachEntry(folder, [&](const sfs::directory_entry& e) {
        std::error_code ec;
        if (!e.is_directory(ec)) return;
        std::string dn = toUtf8(e.path().filename().wstring());
        if (std::regex_search(dn, SKIP_DIR_RE)) return;
        std::wstring exe = findMainExe(e.path(), e.path().filename().wstring());
        if (!exe.empty()) out.push_back({ {"name", dn}, {"path", pathUtf8(exe)}, {"source", "Ordner"} });
    });
    return out;
}

// ---- Registry-Helfer (HKLM-Stores) ----
inline std::vector<std::wstring> regSubkeys(HKEY root, const std::wstring& path) {
    std::vector<std::wstring> out; HKEY k = nullptr;
    if (RegOpenKeyExW(root, path.c_str(), 0, KEY_READ | KEY_WOW64_64KEY, &k) != ERROR_SUCCESS) return out;
    wchar_t name[256]; DWORD len;
    for (DWORD i = 0;; ++i) { len = 256; if (RegEnumKeyExW(k, i, name, &len, nullptr, nullptr, nullptr, nullptr) != ERROR_SUCCESS) break; out.push_back(name); }
    RegCloseKey(k);
    return out;
}
inline std::wstring regStr(HKEY root, const std::wstring& path, const std::wstring& value) {
    wchar_t buf[1024] = {}; DWORD sz = sizeof(buf);
    if (RegGetValueW(root, path.c_str(), value.c_str(), RRF_RT_REG_SZ | RRF_SUBKEY_WOW6464KEY, nullptr, buf, &sz) != ERROR_SUCCESS) return L"";
    return buf;
}
inline std::vector<std::wstring> driveLetters() {
    std::vector<std::wstring> out; DWORD drives = GetLogicalDrives();
    for (int d = 2; d < 26; ++d) if (drives & (1u << d)) out.push_back(std::wstring(1, L'A' + d));   // C..Z
    if (out.empty()) out.push_back(L"C");
    return out;
}
// Mehrere Wurzelordner: jeder Unterordner = ein Spiel-Kandidat (Amazon/Riot/EA-Muster).
inline json scanFolderRoots(const std::vector<std::wstring>& roots, const char* source) {
    json out = json::array(); std::error_code ec;
    for (auto& root : roots) {
        if (!sfs::exists(root, ec)) continue;
        forEachEntry(root, [&](const sfs::directory_entry& e) {
            std::error_code ec;
            if (!e.is_directory(ec)) return;
            std::string dn = toUtf8(e.path().filename().wstring());
            if (std::regex_search(dn, SKIP_DIR_RE)) return;
            std::wstring exe = findMainExe(e.path(), e.path().filename().wstring());
            if (!exe.empty()) out.push_back({ {"name", dn}, {"path", pathUtf8(exe)}, {"source", source} });
        });
    }
    return out;
}

// ---- Restliche Stores (Portierung 1:1 aus main.js) ----
inline json scanEpic() {   // ProgramData-Manifeste (.item-JSON)
    json out = json::array();
    sfs::path dir = L"C:\\ProgramData\\Epic\\EpicGamesLauncher\\Data\\Manifests";
    // Typsicher lesen: json::value() wirft bei falschem Typ (ein einziges kaputtes .item kostete den Scan).
    auto str = [](const json& d, const char* k) { auto it = d.find(k); return (it != d.end() && it->is_string()) ? it->get<std::string>() : std::string(); };
    auto flag = [](const json& d, const char* k) { auto it = d.find(k); return it != d.end() && it->is_boolean() && it->get<bool>(); };
    forEachEntry(dir, [&](const sfs::directory_entry& e) {
        std::error_code ec;
        if (e.path().extension() != L".item") return;
        json d = json::parse(readTextFile(e.path()), nullptr, false);
        if (!d.is_object() || !flag(d, "bIsApplication") || flag(d, "bIsIncompleteInstall")) return;
        std::string name = str(d, "DisplayName"), loc = str(d, "InstallLocation"), lexe = str(d, "LaunchExecutable");
        if (name.empty() || loc.empty()) return;
        std::wstring exe = lexe.empty() ? findMainExe(sfs::u8path(loc), sfs::u8path(name).wstring())
                                        : (sfs::u8path(loc) / sfs::u8path(lexe)).wstring();
        if (!exe.empty() && sfs::exists(exe, ec)) out.push_back({ {"name", name}, {"path", pathUtf8(exe)}, {"source", "Epic"} });
    });
    return out;
}
inline json scanGOG() {   // Registry GOG.com\Games: gameName/exe/path
    json out = json::array(); std::vector<std::string> seen; std::error_code ec;
    for (const wchar_t* base : { L"SOFTWARE\\WOW6432Node\\GOG.com\\Games", L"SOFTWARE\\GOG.com\\Games" }) {
        for (auto& sub : regSubkeys(HKEY_LOCAL_MACHINE, base)) {
            std::wstring key = std::wstring(base) + L"\\" + sub;
            std::wstring name = regStr(HKEY_LOCAL_MACHINE, key, L"gameName");
            if (name.empty()) continue;
            std::wstring exe = regStr(HKEY_LOCAL_MACHINE, key, L"exe");
            std::wstring dir = regStr(HKEY_LOCAL_MACHINE, key, L"path");
            if (!exe.empty() && exe.find(L'\\') == std::wstring::npos && !dir.empty()) exe = (sfs::path(dir) / exe).wstring();
            if ((exe.empty() || !sfs::exists(exe, ec)) && !dir.empty() && sfs::exists(dir, ec)) exe = findMainExe(dir, name);
            if (exe.empty() || !sfs::exists(exe, ec)) continue;
            std::string k = toUtf8(exe); for (auto& c : k) c = (char)tolower((unsigned char)c);
            bool dup = false; for (auto& s : seen) if (s == k) { dup = true; break; }
            if (!dup) { seen.push_back(k); out.push_back({ {"name", toUtf8(name)}, {"path", pathUtf8(exe)}, {"source", "GOG"} }); }
        }
    }
    return out;
}
inline json scanUbisoft() {   // Registry Ubisoft\Launcher\Installs: InstallDir
    json out = json::array(); std::error_code ec;
    const wchar_t* base = L"SOFTWARE\\WOW6432Node\\Ubisoft\\Launcher\\Installs";
    for (auto& sub : regSubkeys(HKEY_LOCAL_MACHINE, base)) {
        std::wstring dir = regStr(HKEY_LOCAL_MACHINE, std::wstring(base) + L"\\" + sub, L"InstallDir");
        if (dir.empty() || !sfs::exists(dir, ec)) continue;
        while (!dir.empty() && (dir.back() == L'\\' || dir.back() == L'/')) dir.pop_back();
        std::wstring name = sfs::path(dir).filename().wstring();
        std::wstring exe = findMainExe(dir, name);
        if (!exe.empty()) out.push_back({ {"name", toUtf8(name)}, {"path", pathUtf8(exe)}, {"source", "Ubisoft"} });
    }
    return out;
}
inline json scanEA() {   // uebliche EA/Origin-Installationsordner
    std::vector<std::wstring> roots;
    for (auto& d : driveLetters()) {
        roots.push_back(d + L":\\Program Files\\EA Games");
        roots.push_back(d + L":\\Program Files (x86)\\EA Games");
        roots.push_back(d + L":\\Program Files\\Origin Games");
        roots.push_back(d + L":\\Program Files (x86)\\Origin Games");
        roots.push_back(d + L":\\EA Games");
    }
    return scanFolderRoots(roots, "EA");
}
inline json scanRockstar() {   // Registry Rockstar Games: InstallFolder (Launcher/Social Club skippen)
    json out = json::array(); std::vector<std::string> seen; std::error_code ec;
    std::wregex skip(LR"(^(launcher|social club|rockstar games launcher)$)", std::regex::icase);
    for (const wchar_t* base : { L"SOFTWARE\\WOW6432Node\\Rockstar Games", L"SOFTWARE\\Rockstar Games" }) {
        for (auto& sub : regSubkeys(HKEY_LOCAL_MACHINE, base)) {
            if (std::regex_match(sub, skip)) continue;
            std::wstring dir = regStr(HKEY_LOCAL_MACHINE, std::wstring(base) + L"\\" + sub, L"InstallFolder");
            if (dir.empty() || !sfs::exists(dir, ec)) continue;
            std::wstring exe = findMainExe(dir, sub);
            if (exe.empty()) continue;
            std::string k = toUtf8(exe); for (auto& c : k) c = (char)tolower((unsigned char)c);
            bool dup = false; for (auto& s : seen) if (s == k) { dup = true; break; }
            if (!dup) { seen.push_back(k); out.push_back({ {"name", toUtf8(sub)}, {"path", pathUtf8(exe)}, {"source", "Rockstar"} }); }
        }
    }
    return out;
}
inline json scanBattleNet() {   // Uninstall-Eintraege mit Publisher=Blizzard (Battle.net/Agent skippen)
    json out = json::array(); std::vector<std::string> seen; std::error_code ec;
    std::wregex isBnet(LR"(battle\.?net|agent)", std::regex::icase);
    for (const wchar_t* base : { L"SOFTWARE\\WOW6432Node\\Microsoft\\Windows\\CurrentVersion\\Uninstall", L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Uninstall" }) {
        for (auto& sub : regSubkeys(HKEY_LOCAL_MACHINE, base)) {
            std::wstring key = std::wstring(base) + L"\\" + sub;
            std::wstring pub = regStr(HKEY_LOCAL_MACHINE, key, L"Publisher");
            std::wstring publow = pub; for (auto& c : publow) c = towlower(c);
            if (publow.find(L"blizzard") == std::wstring::npos) continue;
            std::wstring name = regStr(HKEY_LOCAL_MACHINE, key, L"DisplayName");
            std::wstring dir = regStr(HKEY_LOCAL_MACHINE, key, L"InstallLocation");
            while (!dir.empty() && iswspace(dir.back())) dir.pop_back();
            if (dir.empty() || !sfs::exists(dir, ec)) continue;
            if (!name.empty() && std::regex_search(name, isBnet)) continue;
            std::wstring exe = findMainExe(dir, name.empty() ? sfs::path(dir).filename().wstring() : name);
            if (exe.empty()) continue;
            std::string k = toUtf8(exe); for (auto& c : k) c = (char)tolower((unsigned char)c);
            bool dup = false; for (auto& s : seen) if (s == k) { dup = true; break; }
            if (!dup) { seen.push_back(k); out.push_back({ {"name", toUtf8(name.empty() ? sfs::path(dir).filename().wstring() : name)}, {"path", pathUtf8(exe)}, {"source", "Battle.net"} }); }
        }
    }
    return out;
}
inline json scanAmazon() {
    std::vector<std::wstring> roots;
    for (auto& d : driveLetters()) roots.push_back(d + L":\\Amazon Games\\Library");
    wchar_t up[MAX_PATH] = {}; GetEnvironmentVariableW(L"USERPROFILE", up, MAX_PATH);
    if (up[0]) roots.push_back(std::wstring(up) + L"\\Amazon Games\\Library");
    return scanFolderRoots(roots, "Amazon");
}
inline json scanRiot() {
    std::vector<std::wstring> roots;
    for (auto& d : driveLetters()) { roots.push_back(d + L":\\Riot Games"); roots.push_back(d + L":\\Program Files\\Riot Games"); }
    return scanFolderRoots(roots, "Riot");
}

// scan-games-Handler: alle 10 Stores + Zusatzordner, nach Pfad dedupliziert (wie main.js).
inline json scanGames(const json& extraFolders) {
    // Jede Quelle einzeln abgesichert: faellt eine aus, liefern die anderen trotzdem ihre Funde
    // (vorher: eine Ausnahme irgendwo -> Antwort null -> die Oberflaeche blieb bei "wird gescannt").
    json all = json::array();
    auto add = [&](const std::function<json()>& scan) {
        try { json r = scan(); if (r.is_array()) for (auto& g : r) all.push_back(g); } catch (...) {}
    };
    add(scanSteam); add(scanEpic); add(scanGOG); add(scanUbisoft); add(scanXbox);
    add(scanEA); add(scanRockstar); add(scanBattleNet); add(scanAmazon); add(scanRiot);
    if (extraFolders.is_array())
        for (auto& f : extraFolders)
            if (f.is_string()) {
                const std::string& f8 = f.get_ref<const std::string&>();
                int n = MultiByteToWideChar(CP_UTF8, 0, f8.c_str(), -1, nullptr, 0);
                if (n <= 1) continue;
                std::wstring wf(n - 1, 0); MultiByteToWideChar(CP_UTF8, 0, f8.c_str(), -1, &wf[0], n);
                add([&] { return scanFolder(wf); });
            }
    json out = json::array(); std::vector<std::string> seen;
    for (auto& g : all) {
        if (!g.is_object() || !g.contains("path") || !g["path"].is_string()) continue;
        std::string k = g["path"].get<std::string>(); for (auto& c : k) c = (char)tolower((unsigned char)c);
        bool dup = false; for (auto& s : seen) if (s == k) { dup = true; break; }
        if (!dup) { seen.push_back(k); out.push_back(g); }
    }
    return out;
}

} // namespace lushell
