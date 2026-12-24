#pragma once
// Geschuetzte Broker-Kopie (Pruefbericht StutterHunter H1).
//
// Die Mess-Broker (Analyse, FPS, Sensoren) laufen als geplante Aufgabe mit hoechsten Rechten.
// Frueher startete die Aufgabe die k-toolz.exe im Benutzerprofil (%LOCALAPPDATA%\Programs) -
// jedes Programm des Nutzers konnte sie (oder eine DLL daneben) austauschen und per
// "schtasks /run" ohne UAC-Abfrage mit Adminrechten ausfuehren lassen.
//
// Jetzt: Das (ohnehin erhoehte) Einrichten kopiert die exe nach
//   %ProgramFiles%\K-Toolz\<Benutzer-SID>\k-toolz.exe   (nur Administratoren duerfen schreiben)
// und die Aufgabe startet diese Kopie mit "--quelle <installierte exe>". Nach einem App-Update
// aktualisiert sich die Kopie beim naechsten Broker-Start selbst - aber NUR, wenn die neue exe
// gueltig und mit DEMSELBEN Zertifikat signiert ist wie die laufende Kopie (Pruefung an der
// bereits in den geschuetzten Ordner kopierten Datei, kein Tausch zwischen Pruefung und Start).
// Unsignierte Testbuilds werden nie uebernommen; die Shell bietet dann "neu einrichten" an.
#include <windows.h>
#include <shlobj.h>
#include <bcrypt.h>
#include <wintrust.h>
#include <softpub.h>
#include <sddl.h>
#include <string>
#include <vector>
#pragma comment(lib, "bcrypt.lib")
#pragma comment(lib, "version.lib")
#pragma comment(lib, "wintrust.lib")
#pragma comment(lib, "crypt32.lib")

namespace lucopy {

// %ProgramFiles%\K-Toolz (KnownFolder, nicht die Umgebung - die gehoert dem Aufrufer)
inline std::wstring protectedRoot() {
    PWSTR pf = nullptr; std::wstring r;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_ProgramFiles, 0, nullptr, &pf)) && pf) r = std::wstring(pf) + L"\\K-Toolz";
    if (pf) CoTaskMemFree(pf);
    return r;
}
// SID des Prozess-Benutzers als Text (S-1-5-21-...); leer bei Fehler
inline std::wstring userSid() {
    HANDLE tok = nullptr; std::wstring r;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok)) return r;
    BYTE buf[256]; DWORD n = 0;
    if (GetTokenInformation(tok, TokenUser, buf, sizeof(buf), &n)) {
        LPWSTR s = nullptr;
        if (ConvertSidToStringSidW(((TOKEN_USER*)buf)->User.Sid, &s) && s) { r = s; LocalFree(s); }
    }
    CloseHandle(tok);
    return r;
}
inline std::wstring protectedDir() { std::wstring r = protectedRoot(), s = userSid(); return (r.empty() || s.empty()) ? L"" : r + L"\\" + s; }
inline std::wstring protectedExe() { std::wstring d = protectedDir(); return d.empty() ? L"" : d + L"\\k-toolz.exe"; }
// Liegt der Pfad im geschuetzten Wurzelordner? (Gross/klein egal)
inline bool inProtectedRoot(const std::wstring& p) {
    std::wstring r = protectedRoot();
    return !r.empty() && p.size() > r.size() + 1 && _wcsnicmp(p.c_str(), r.c_str(), r.size()) == 0 && p[r.size()] == L'\\';
}

// SHA-256 einer Datei (Hex, leer bei Fehler)
inline std::string fileSha256(const std::wstring& path) {
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (f == INVALID_HANDLE_VALUE) return "";
    BCRYPT_ALG_HANDLE alg = nullptr; BCRYPT_HASH_HANDLE h = nullptr; std::string out;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) == 0 && BCryptCreateHash(alg, &h, nullptr, 0, nullptr, 0, 0) == 0) {
        static thread_local BYTE buf[1 << 16]; DWORD rd = 0; bool ok = true;
        while (ReadFile(f, buf, sizeof(buf), &rd, nullptr) && rd) if (BCryptHashData(h, buf, rd, 0) != 0) { ok = false; break; }
        BYTE dig[32];
        if (ok && BCryptFinishHash(h, dig, 32, 0) == 0) {
            static const char* hx = "0123456789abcdef";
            for (BYTE b : dig) { out += hx[b >> 4]; out += hx[b & 15]; }
        }
    }
    if (h) BCryptDestroyHash(h);
    if (alg) BCryptCloseAlgorithmProvider(alg, 0);
    CloseHandle(f);
    return out;
}

// Authenticode: gueltig (Kette bis zu einer vertrauenswuerdigen Wurzel, keine UI, ohne
// Online-Sperrlistenabruf) UND SHA-1-Fingerabdruck des Signaturzertifikats. Leer = nicht
// (gueltig) signiert. Gleiches Mass wie Get-AuthenticodeSignature .SignerCertificate.Thumbprint.
inline std::string signerThumbprint(const std::wstring& path) {
    WINTRUST_FILE_INFO fi{}; fi.cbStruct = sizeof(fi); fi.pcwszFilePath = path.c_str();
    WINTRUST_DATA wd{}; wd.cbStruct = sizeof(wd);
    wd.dwUIChoice = WTD_UI_NONE; wd.fdwRevocationChecks = WTD_REVOKE_NONE;
    wd.dwUnionChoice = WTD_CHOICE_FILE; wd.pFile = &fi;
    wd.dwStateAction = WTD_STATEACTION_VERIFY; wd.dwProvFlags = WTD_CACHE_ONLY_URL_RETRIEVAL;
    GUID act = WINTRUST_ACTION_GENERIC_VERIFY_V2;
    LONG st = WinVerifyTrust((HWND)INVALID_HANDLE_VALUE, &act, &wd);
    std::string out;
    if (st == ERROR_SUCCESS) {
        CRYPT_PROVIDER_DATA* pd = WTHelperProvDataFromStateData(wd.hWVTStateData);
        CRYPT_PROVIDER_SGNR* sg = pd ? WTHelperGetProvSignerFromChain(pd, 0, FALSE, 0) : nullptr;
        CRYPT_PROVIDER_CERT* pc = sg ? WTHelperGetProvCertFromChain(sg, 0) : nullptr;
        if (pc && pc->pCert) {
            BYTE th[20]; DWORD n = sizeof(th);
            if (CertGetCertificateContextProperty(pc->pCert, CERT_SHA1_HASH_PROP_ID, th, &n) && n == 20) {
                static const char* hx = "0123456789ABCDEF";
                for (DWORD i = 0; i < n; ++i) { out += hx[th[i] >> 4]; out += hx[th[i] & 15]; }
            }
        }
    }
    wd.dwStateAction = WTD_STATEACTION_CLOSE;
    WinVerifyTrust((HWND)INVALID_HANDLE_VALUE, &act, &wd);
    return out;
}

// Dateiversion (Ressource) als Zahl, 0 = keine
inline uint64_t fileVersion(const std::wstring& p) {
    DWORD h = 0, n = GetFileVersionInfoSizeW(p.c_str(), &h);
    if (!n) return 0;
    std::vector<BYTE> b(n);
    VS_FIXEDFILEINFO* fi = nullptr; UINT l = 0;
    if (!GetFileVersionInfoW(p.c_str(), 0, n, b.data()) || !VerQueryValueW(b.data(), L"\\", (void**)&fi, &l) || !fi || l < sizeof(*fi)) return 0;
    return ((uint64_t)fi->dwFileVersionMS << 32) | fi->dwFileVersionLS;
}

// Darf die Kopie 'kopie' durch 'neu' ersetzt werden? Nur wenn beide gueltig und mit
// demselben Zertifikat signiert sind und 'neu' nicht AELTER ist - sonst liesse sich die
// erhoeht laufende Kopie ohne Rueckfrage auf einen alten Stand mit behobenen Fehlern
// zuruecksetzen. Wer bewusst zurueckgeht, richtet mit einer Windows-Abfrage neu ein.
// 'grund' fuer das Protokoll.
inline bool updateAllowed(const std::wstring& kopie, const std::wstring& neu, std::string& grund) {
    std::string a = signerThumbprint(kopie);
    if (a.empty()) { grund = "laufende Kopie nicht gueltig signiert (Testbuild) - nur per Neueinrichtung"; return false; }
    std::string b = signerThumbprint(neu);
    if (b.empty()) { grund = "neue exe nicht gueltig signiert"; return false; }
    if (a != b) { grund = "anderes Signaturzertifikat (" + b + " statt " + a + ")"; return false; }
    if (fileVersion(neu) < fileVersion(kopie)) { grund = "aeltere Version als die laufende Kopie"; return false; }
    grund = "gleiche Signatur";
    return true;
}

// Sicht der Shell: kann die geschuetzte Kopie 'kopie' die installierte 'eigen' bedienen?
// Gleich (Hash) -> ja. Sonst ja nur, wenn sie sich beim naechsten Start selbst aktualisieren
// kann (beide gleich signiert). Nein -> die App bietet "neu einrichten" an.
inline bool copyServes(const std::wstring& kopie, const std::wstring& eigen) {
    std::string hk = fileSha256(kopie);
    if (hk.empty()) return false;
    if (hk == fileSha256(eigen)) return true;
    std::string g; return updateAllowed(kopie, eigen, g);
}

// Selbstaktualisierung im erhoehten Broker-Start. Rueckgabe true = neue Version wurde
// gestartet, der Aufrufer endet sofort. 'log' bekommt eine Zeile fuer das Protokoll.
// Ablauf: nur wenn wir selbst die geschuetzte Kopie sind und --quelle bekannt ist; die neue
// exe wird ZUERST in den geschuetzten Ordner kopiert und DORT geprueft (dort kann der Nutzer
// nichts mehr tauschen), dann umbenannt (laufende exe darf umbenannt werden) und gestartet.
// Kern des Tauschs (auch fuer den Selbsttest in einem Temp-Ordner): 'self' ist die Kopie,
// die gerade laeuft bzw. die getauscht werden soll; relaunch=false startet nichts neu.
inline bool selfUpdateAt(const std::wstring& self, const std::wstring& quelle, std::string& log, bool relaunch) {
    if (quelle.empty()) return false;
    std::wstring dir = self.substr(0, self.find_last_of(L'\\'));
    // Reste frueherer Tausche aufraeumen (scheitert, solange ein alter Broker noch laeuft)
    { WIN32_FIND_DATAW fd{}; HANDLE h = FindFirstFileW((dir + L"\\k-toolz.alt-*.exe").c_str(), &fd);
      if (h != INVALID_HANDLE_VALUE) { do DeleteFileW((dir + L"\\" + fd.cFileName).c_str()); while (FindNextFileW(h, &fd)); FindClose(h); } }
    std::string mine = fileSha256(self), src = fileSha256(quelle);
    if (src.empty() || mine.empty() || mine == src) return false;
    // Mehrere Broker (FPS, Sensoren, Analyse) koennen gleichzeitig starten: einer tauscht.
    HANDLE mx = CreateMutexW(nullptr, FALSE, L"Local\\KToolzBrokerUpdate");
    // Sperre wirklich BESITZEN: frueher wurde das Ergebnis des Wartens ignoriert - nach 15 s liefen zwei
    // Tausche ungeschuetzt nebeneinander, und ReleaseMutex wurde ohne Besitz gerufen (Pruefbericht 09.12., P9).
    if (mx) {
        DWORD w = WaitForSingleObject(mx, 15000);
        if (w != WAIT_OBJECT_0 && w != WAIT_ABANDONED) { CloseHandle(mx); log = "Kopie: anderer Tausch laeuft noch - diesmal nicht getauscht"; return false; }
    }
    bool started = false;
    std::wstring neu = dir + L"\\k-toolz.neu.exe";
    if (fileSha256(self) != src) {   // evtl. hat ein anderer Broker schon getauscht
        DeleteFileW(neu.c_str());
        std::string grund;
        if (!CopyFileW(quelle.c_str(), neu.c_str(), FALSE)) log = "Kopie: Uebernahme fehlgeschlagen (CopyFile " + std::to_string(GetLastError()) + ")";
        else if (!updateAllowed(self, neu, grund)) { DeleteFileW(neu.c_str()); log = "Kopie: neue Version NICHT uebernommen - " + grund; }
        else {
            std::wstring alt = dir + L"\\k-toolz.alt-" + std::to_wstring(GetTickCount64()) + L".exe";
            if (!MoveFileExW(self.c_str(), alt.c_str(), 0)) { DeleteFileW(neu.c_str()); log = "Kopie: Umbenennen fehlgeschlagen " + std::to_string(GetLastError()); }
            else if (!MoveFileExW(neu.c_str(), self.c_str(), 0)) { MoveFileExW(alt.c_str(), self.c_str(), 0); DeleteFileW(neu.c_str()); log = "Kopie: Einsetzen fehlgeschlagen " + std::to_string(GetLastError()); }
            else log = "Kopie: neue Version uebernommen (" + grund + ")";
        }
    }
    if (mx) { ReleaseMutex(mx); CloseHandle(mx); }
    // Liegt jetzt eine andere Version unter unserem Pfad als die, die gerade laeuft? -> neu starten
    if (relaunch && fileSha256(self) != mine) {
        std::wstring cmd = GetCommandLineW();
        STARTUPINFOW si{ sizeof(si) }; PROCESS_INFORMATION pi{};
        if (CreateProcessW(self.c_str(), cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, dir.c_str(), &si, &pi)) {
            CloseHandle(pi.hThread); CloseHandle(pi.hProcess); started = true;
        } else log += " / Neustart fehlgeschlagen " + std::to_string(GetLastError());
    }
    return started;
}
inline bool selfUpdate(const std::wstring& quelle, std::string& log) {
    wchar_t me[MAX_PATH]; if (!GetModuleFileNameW(nullptr, me, MAX_PATH)) return false;
    if (!inProtectedRoot(me)) return false;   // alte Aufgabe (exe im Benutzerprofil): nichts tauschen
    return selfUpdateAt(me, quelle, log, true);
}

// Dateizugriffe des erhoehten Brokers im BENUTZER-Ordner (%APPDATA%\K-Toolz) laufen mit einem
// eingeschraenkten Token: Administratoren-Gruppe nur noch "deny-only", alle Privilegien weg,
// mittlere Integritaetsstufe - also mit den Rechten eines normalen Programms des Nutzers.
// Eine dort angelegte Junction/Verknuepfung auf Systemdateien verschafft so keine Adminrechte
// mehr (Loeschen/Ueberschreiben beliebiger Dateien). Handles, die im Bereich geoeffnet wurden,
// duerfen danach weiter benutzt werden (Zugriff wird beim Oeffnen geprueft).
class UserFsScope {
public:
    UserFsScope() {
        HANDLE tok = nullptr;
        if (!OpenProcessToken(GetCurrentProcess(), TOKEN_DUPLICATE | TOKEN_QUERY | TOKEN_ADJUST_DEFAULT | TOKEN_ASSIGN_PRIMARY, &tok)) return;
        BYTE adm[SECURITY_MAX_SID_SIZE]; DWORD an = sizeof(adm);
        HANDLE restr = nullptr;
        if (CreateWellKnownSid(WinBuiltinAdministratorsSid, nullptr, adm, &an)) {
            SID_AND_ATTRIBUTES dis{ adm, 0 };
            CreateRestrictedToken(tok, DISABLE_MAX_PRIVILEGE, 1, &dis, 0, nullptr, 0, nullptr, &restr);
        }
        CloseHandle(tok);
        if (!restr) return;
        BYTE ml[SECURITY_MAX_SID_SIZE]; DWORD mn = sizeof(ml);
        if (CreateWellKnownSid(WinMediumLabelSid, nullptr, ml, &mn)) {
            TOKEN_MANDATORY_LABEL tml{}; tml.Label.Sid = ml; tml.Label.Attributes = SE_GROUP_INTEGRITY;
            SetTokenInformation(restr, TokenIntegrityLevel, &tml, sizeof(tml) + GetLengthSid(ml));
        }
        HANDLE imp = nullptr;
        if (DuplicateToken(restr, SecurityImpersonation, &imp)) {
            if (SetThreadToken(nullptr, imp)) active_ = true;
            CloseHandle(imp);
        }
        CloseHandle(restr);
    }
    ~UserFsScope() { if (active_) RevertToSelf(); }
    bool active() const { return active_; }
    UserFsScope(const UserFsScope&) = delete; UserFsScope& operator=(const UserFsScope&) = delete;
private:
    bool active_ = false;
};

} // namespace lucopy
