// Kernel-ETW-Konsument fuer die Ruckler-Blackbox (Design: capture-cpp/BOTTLENECK-PLAN.md).
// EIGENE System-Logger-Session (EVENT_TRACE_SYSTEM_LOGGER_MODE, Win10 2004+/Build 19041):
// liefert die klassischen Kernel-Events (DPC/ISR mit Treiber-Routine, Context-Switches,
// Disk-I/O, Prozess-Start/Ende) OHNE den Legacy "NT Kernel Logger" zu belegen - der
// existiert nur 1x systemweit und wuerde mit LatencyMon/xperf kollidieren; System-Logger-
// Sessions gibt es bis zu 8 parallel. Aktivierung ueber die klassischen EnableFlags
// (dokumentierter Weg fuer System-Logger-Sessions) -> Events kommen mit den seit
// Jahrzehnten stabilen MOF-Layouts der Kernel-Gruppen (PerfInfo/Thread/DiskIo/Process),
// keine fragilen Keyword-Konstanten der neuen Einzel-Provider noetig.
// Braucht Adminrechte -> laeuft ausschliesslich im elevated Analyze-Broker
// (geplante Aufgabe LumoraOSD-Analyze, gleiches Muster wie LumoraOSD-FPS).
//
// WICHTIG (Overhead-Budget <1%, s. BOTTLENECK-PLAN Abschnitt 4): Die Callbacks laufen
// auf dem ProcessTrace-Thread. Der CSwitch-Callback feuert unter Last zehntausende
// Male pro Sekunde - der Konsument (StutterAnalyzer) darf dort NUR Integer-Arithmetik
// ohne Allokation/Strings/Logs machen. Diese Datei selbst haelt sich daran: die
// TID->PID-Tabelle und die Treiber-Tabelle sind feste, vorallokierte Strukturen.
#pragma once
#include <windows.h>
#include <evntrace.h>
#include <evntcons.h>
#include <psapi.h>
#include <algorithm>
#include <functional>
#include <map>
#include <string>
#include <exception>
#include <thread>
#include <vector>

#pragma comment(lib, "advapi32.lib")

namespace luetw {

// Aeltere SDKs definieren den Modus nicht - Wert ist oeffentlich dokumentiert.
#ifndef EVENT_TRACE_SYSTEM_LOGGER_MODE
#define EVENT_TRACE_SYSTEM_LOGGER_MODE 0x02000000
#endif

// MOF-Gruppen-GUIDs der klassischen Kernel-Events (oeffentlich dokumentiert, stabil)
static const GUID GUID_PERFINFO = { 0xce1dbfb4, 0x137e, 0x4da6, {0x87, 0xb0, 0x3f, 0x59, 0xaa, 0x10, 0x2c, 0xbc} };
static const GUID GUID_THREAD   = { 0x3d6fa8d1, 0xfe05, 0x11d0, {0x9d, 0xda, 0x00, 0xc0, 0x4f, 0xd7, 0xba, 0x7c} };
static const GUID GUID_DISKIO   = { 0x3d6fa8d4, 0xfe05, 0x11d0, {0x9d, 0xda, 0x00, 0xc0, 0x4f, 0xd7, 0xba, 0x7c} };
static const GUID GUID_PROCESS  = { 0x3d6fa8d0, 0xfe05, 0x11d0, {0x9d, 0xda, 0x00, 0xc0, 0x4f, 0xd7, 0xba, 0x7c} };
// System-Provider (Win10 2004+): DPC/ISR kommen NICHT ueber die klassischen EnableFlags
// (gemessen 2026-07-28: CSwitch/Thread/Disk/Process ja, PerfInfo-DPC/ISR nein) - sie
// muessen zusaetzlich per EnableTraceEx2 mit diesem Provider + Keywords angefordert werden.
static const GUID GUID_SYS_INTERRUPT = { 0xd4bbee17, 0xb545, 0x4888, {0x85, 0x8b, 0x74, 0x41, 0x69, 0x01, 0x5b, 0x25} };
static const ULONGLONG SYSINT_KW_GENERAL = 0x1, SYSINT_KW_DPC = 0x4, SYSINT_KW_WDF_DPC = 0x10, SYSINT_KW_WDF_INTERRUPT = 0x20;
// Opcodes (MOF: PerfInfo ISR=67, DPC=68, TimerDPC=69, ThreadDPC=66; Thread CSwitch=36,
// Start/End/DCStart/DCEnd=1/2/3/4; DiskIo Read=10 Write=11; Process Start/End=1/2)
static const UCHAR OP_ISR = 67, OP_DPC = 68, OP_TIMERDPC = 69, OP_THREADDPC = 66;
static const UCHAR OP_CSWITCH = 36, OP_THR_START = 1, OP_THR_END = 2, OP_THR_DCSTART = 3;
static const UCHAR OP_DISK_READ = 10, OP_DISK_WRITE = 11;
static const UCHAR OP_PROC_START = 1, OP_PROC_END = 2;

// Geladene Kernel-Treiber als sortierte Basisadress-Tabelle: Routine-Adresse aus
// DPC/ISR-Events -> Treibername per Binaersuche (groesste Basis <= Adresse).
// EnumDeviceDrivers liefert keine Groessen - die naechste Basis begrenzt nach oben.
class DriverTable {
public:
    void build() {
        bases_.clear(); names_.clear(); ends_.clear();
        LPVOID img[2048]; DWORD need = 0;
        if (!EnumDeviceDrivers(img, sizeof(img), &need)) return;
        int n = (int)(need / sizeof(LPVOID)); if (n > 2048) n = 2048;
        std::vector<std::pair<uint64_t, std::string>> v;
        v.reserve(n);
        for (int i = 0; i < n; ++i) {
            // Basis 0 = vom System verborgen (ohne Rechte/KASLR-Schutz). Solche Eintraege nicht
            // aufnehmen: lauter Nullen haetten JEDE Routine dem zuletzt sortierten Treiber
            // zugeschlagen (Pruefbericht, Niedrig-Liste). Leere Tabelle -> "unbekannt".
            if (!img[i]) continue;
            wchar_t nm[64] = {};
            if (!K32GetDeviceDriverBaseNameW(img[i], nm, 63)) continue;
            std::string s; for (wchar_t c : nm) { if (!c) break; s += (char)tolower((int)c); }
            v.push_back({ (uint64_t)img[i], std::move(s) });
        }
        std::sort(v.begin(), v.end());
        bases_.reserve(v.size()); names_.reserve(v.size());
        for (auto& e : v) { bases_.push_back(e.first); names_.push_back(std::move(e.second)); }
        // Groessen aus der Modulliste des Systems: ohne sie wurde jede Adresse hinter dem
        // LETZTEN Treiber diesem zugeschlagen. Fehlt die Liste, gilt wie bisher die naechste
        // Basis als Grenze und fuer den letzten Eintrag keine.
        ends_.assign(bases_.size(), 0);
        typedef LONG (NTAPI* NtQSI)(ULONG, PVOID, ULONG, PULONG);
        auto q = (NtQSI)GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQuerySystemInformation");
        struct ModInfo { HANDLE Section; PVOID MappedBase; PVOID ImageBase; ULONG ImageSize; ULONG Flags;
                         USHORT LoadOrderIndex, InitOrderIndex, LoadCount, OffsetToFileName; UCHAR FullPathName[256]; };
        if (q && !bases_.empty()) {
            ULONG len = 0; q(11 /*SystemModuleInformation*/, nullptr, 0, &len);
            if (len > 0 && len < (16u << 20)) {
                std::vector<uint8_t> buf(len + 4096);
                if (q(11, buf.data(), (ULONG)buf.size(), &len) >= 0) {
                    ULONG cnt = *(ULONG*)buf.data();
                    auto* mods = (ModInfo*)(buf.data() + sizeof(void*));   // NumberOfModules + Ausrichtung
                    if (sizeof(void*) + (size_t)cnt * sizeof(ModInfo) <= buf.size())
                        for (ULONG i = 0; i < cnt; ++i) {
                            uint64_t b = (uint64_t)mods[i].ImageBase;
                            if (!b || !mods[i].ImageSize) continue;
                            auto it = std::lower_bound(bases_.begin(), bases_.end(), b);
                            if (it != bases_.end() && *it == b) ends_[it - bases_.begin()] = b + mods[i].ImageSize;
                        }
                }
            }
        }
    }
    // Index in die Tabelle (fuer den heissen Pfad: KEINE Strings) - -1 = unbekannt
    int indexOf(uint64_t routine) const {
        if (bases_.empty() || routine < bases_[0]) return -1;
        auto it = std::upper_bound(bases_.begin(), bases_.end(), routine);
        int i = (int)(it - bases_.begin()) - 1;
        if (i >= 0 && i < (int)ends_.size() && ends_[i] && routine >= ends_[i]) return -1;   // hinter dem Modul
        return i;
    }
    // Nur fuer den Selbsttest: Tabelle mit bekannten Basen/Enden fuellen (aufsteigend sortiert)
    void testFuellen(const std::vector<uint64_t>& b, const std::vector<uint64_t>& e) {
        bases_ = b; ends_ = e; names_.assign(b.size(), std::string("test.sys"));
    }
    size_t mitGroesse() const { size_t n = 0; for (auto e : ends_) if (e) ++n; return n; }
    const std::string& name(int idx) const { static const std::string leer = zs("(unbekannt)", "(unknown)"); return (idx >= 0 && idx < (int)names_.size()) ? names_[idx] : leer; }
    size_t size() const { return names_.size(); }
private:
    std::vector<uint64_t> bases_;
    std::vector<std::string> names_;
    std::vector<uint64_t> ends_;   // Modulende je Eintrag (0 = unbekannt)
};

class KernelTrace {
public:
    // Alle Callbacks laufen auf dem ProcessTrace-Thread. t in Sekunden auf der t0-Basis.
    struct Sinks {
        // DPC oder ISR eines Treibers: durUs = Dauer der Routine (Event-Ende minus InitialTime)
        std::function<void(double t, double durUs, int driverIdx, bool isr)> dpcIsr;
        // Context-Switch auf Kern cpu: newTid uebernimmt (0 = Idle). pid via pidOfTid().
        std::function<void(double t, uint32_t cpu, uint32_t oldTid, uint32_t newTid)> cswitch;
        // Disk-Transfer abgeschlossen: latMs = HighResResponseTime
        std::function<void(double t, uint32_t bytes, double latMs)> diskIo;
        // Prozess gestartet/beendet
        std::function<void(double t, uint32_t pid, bool start)> proc;
    };

    // t0Shared: gemeinsame QPC-Basis mit anderen Quellen (0 = eigenes t0 beim ersten Event).
    bool start(Sinks sinks, int64_t t0Shared = 0) {
        sinks_ = std::move(sinks);
        QueryPerformanceFrequency((LARGE_INTEGER*)&qpf_);
        t0_ = t0Shared;
        drivers_.build();
        tidPid_.assign(TIDMAP_SLOTS * 2, 0);

        stopSessionByName();   // verwaiste Session vom letzten (abgestuerzten) Lauf raeumen

        size_t sz = sizeof(EVENT_TRACE_PROPERTIES) + (wcslen(SESSION_NAME) + 1) * sizeof(wchar_t);
        propsBuf_.assign(sz, 0);
        auto* p = (EVENT_TRACE_PROPERTIES*)propsBuf_.data();
        p->Wnode.BufferSize = (ULONG)sz;
        p->Wnode.Flags = WNODE_FLAG_TRACED_GUID;
        p->Wnode.ClientContext = 1;   // QPC-Zeitstempel (wie die Present-Session)
        p->LogFileMode = EVENT_TRACE_REAL_TIME_MODE | EVENT_TRACE_SYSTEM_LOGGER_MODE;
        p->LoggerNameOffset = sizeof(EVENT_TRACE_PROPERTIES);
        // Puffer klein halten: 64-KB-Puffer, moderat viele -> geringe Latenz, wenig RAM
        p->BufferSize = 64; p->MinimumBuffers = 16; p->MaximumBuffers = 64;
        p->FlushTimer = 1;
        // THREAD zwingend mit: CSwitch traegt nur TIDs; die Thread-Events (inkl. DCStart-
        // Rundown aller existierenden Threads beim Sessionstart) liefern TID->PID.
        p->EnableFlags = EVENT_TRACE_FLAG_CSWITCH | EVENT_TRACE_FLAG_DPC | EVENT_TRACE_FLAG_INTERRUPT
                       | EVENT_TRACE_FLAG_DISK_IO | EVENT_TRACE_FLAG_THREAD | EVENT_TRACE_FLAG_PROCESS;
        ULONG st = StartTraceW(&session_, SESSION_NAME, p);
        if (st != ERROR_SUCCESS) { lastError_ = st; return false; }
        // DPC/ISR nachtraeglich ueber den System-Interrupt-Provider anfordern (s.o.).
        // Fehlschlag ist NICHT fatal: ohne DPC/ISR bleibt die Analyse per CSwitch/Disk
        // brauchbar (Prozess-Verdaechtige), nur Treiber-Verdaechtige entfallen.
        enableIntrErr_ = EnableTraceEx2(session_, &GUID_SYS_INTERRUPT, EVENT_CONTROL_CODE_ENABLE_PROVIDER,
                                        TRACE_LEVEL_INFORMATION,
                                        SYSINT_KW_GENERAL | SYSINT_KW_DPC | SYSINT_KW_WDF_DPC | SYSINT_KW_WDF_INTERRUPT,
                                        0, 0, nullptr);

        EVENT_TRACE_LOGFILEW lf{};
        lf.LoggerName = (LPWSTR)SESSION_NAME;
        // RAW_TIMESTAMP: Zeitstempel so liefern, wie die Session sie schreibt (ClientContext=1 = QPC).
        // Ohne das rechnet ProcessTrace sie in Systemzeit (FILETIME) um - gemessen 06.12.2026:
        // Frame-t gegen einen QPC-Nullpunkt ergab 1,34e10 s. Der ganze Code teilt aber durch die
        // QPC-Frequenz und mischt mit QueryPerformanceCounter (FPS-Broker: Veraltet-Pruefung).
        lf.ProcessTraceMode = PROCESS_TRACE_MODE_REAL_TIME | PROCESS_TRACE_MODE_EVENT_RECORD | PROCESS_TRACE_MODE_RAW_TIMESTAMP;
        lf.EventRecordCallback = &KernelTrace::onEventStatic;
        lf.Context = this;
        consumer_ = OpenTraceW(&lf);
        if (consumer_ == INVALID_PROCESSTRACE_HANDLE) { lastError_ = GetLastError(); stop(); return false; }

        // Abbruch-Handler des Erzeugers erben: unter MSVC gilt std::set_terminate je Thread (M9-Schutz des Brokers)
        thread_ = std::thread([this, th = std::get_terminate()]() {
            std::set_terminate(th);
            // Konsument bewusst niederprior: ETW puffert kernel-seitig, wir duerfen hinterherlesen
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
            ProcessTrace(&consumer_, 1, nullptr, nullptr);
        });
        return true;
    }

    void stop() {
        if (session_) {
            // Verlust-Zaehler VOR dem Stop abfragen: verworfene Events/Puffer machen jede
            // Berichts-Aussage weicher - ohne die Zahl saehe ein uebergelaufener Trace
            // "sauber" aus (Overhead wuerde sich durch Datenverlust selbst wegmessen).
            std::vector<char> qb(propsBuf_);
            auto* q = (EVENT_TRACE_PROPERTIES*)qb.data();
            if (ControlTraceW(session_, nullptr, q, EVENT_TRACE_CONTROL_QUERY) == ERROR_SUCCESS) {
                eventsLost_ = q->EventsLost; buffersLost_ = q->RealTimeBuffersLost;
            }
            auto* p = (EVENT_TRACE_PROPERTIES*)propsBuf_.data();
            ControlTraceW(session_, nullptr, p, EVENT_TRACE_CONTROL_STOP);
            session_ = 0;
        }
        if (consumer_ != INVALID_PROCESSTRACE_HANDLE) { CloseTrace(consumer_); consumer_ = INVALID_PROCESSTRACE_HANDLE; }
        if (thread_.joinable()) thread_.join();
    }
    uint32_t eventsLost() const { return eventsLost_; }     // nach stop() gueltig
    uint32_t buffersLost() const { return buffersLost_; }
    ~KernelTrace() { stop(); }

    // CSwitch-Flut-Notbremse (Selbst-CPU-Watchdog im Broker): nur den teuersten Flag abschalten,
    // DPC/ISR/Disk bleiben aktiv. THREAD bleibt an (billig, PID-Aufloesung weiter noetig).
    void dropCSwitch() {
        if (!session_) return;
        auto* p = (EVENT_TRACE_PROPERTIES*)propsBuf_.data();
        p->EnableFlags &= ~EVENT_TRACE_FLAG_CSWITCH;
        ControlTraceW(session_, nullptr, p, EVENT_TRACE_CONTROL_UPDATE);
    }

    // TID -> PID aus der Thread-Event-Tabelle (heisser Pfad: offene Adressierung, keine Locks -
    // Schreiber und Leser sind derselbe ProcessTrace-Thread). 0 = Idle/unbekannt.
    uint32_t pidOfTid(uint32_t tid) const {
        if (!tid) return 0;
        uint32_t h = (tid * 2654435761u) & (TIDMAP_SLOTS - 1);
        for (uint32_t i = 0; i < 64; ++i) {
            uint32_t s = (h + i) & (TIDMAP_SLOTS - 1);
            uint32_t k = tidPid_[s * 2];
            if (k == tid) return tidPid_[s * 2 + 1];
            if (k == 0) return 0;
        }
        return 0;
    }
    const DriverTable& drivers() const { return drivers_; }
    ULONG lastError() const { return lastError_; }
    ULONG enableIntrError() const { return enableIntrErr_; }
    // Diagnose (nur fuer --analyze-dump): Zaehler je Provider-GUID+Opcode einschalten.
    void setGuidStats(std::map<std::string, uint64_t>* m) { guidStats_ = m; }
    int64_t t0() const { return t0_; }
    int64_t qpf() const { return qpf_; }
    uint64_t eventCount() const { return eventCount_; }

    static void stopOrphan() {   // beim App-/Broker-Start: Session-Leiche eines Absturzes raeumen
        KernelTrace k; k.stopSessionByName();
    }

private:
    static constexpr const wchar_t* SESSION_NAME = L"KToolzAnalyzeTrace";
    static constexpr uint32_t TIDMAP_SLOTS = 16384;   // 2er-Potenz (Maske)

    void stopSessionByName() {
        size_t sz = sizeof(EVENT_TRACE_PROPERTIES) + 1024;
        std::vector<char> buf(sz, 0);
        auto* p = (EVENT_TRACE_PROPERTIES*)buf.data();
        p->Wnode.BufferSize = (ULONG)sz;
        p->LoggerNameOffset = sizeof(EVENT_TRACE_PROPERTIES);
        ControlTraceW(0, SESSION_NAME, p, EVENT_TRACE_CONTROL_STOP);
    }

    void tidPidSet(uint32_t tid, uint32_t pid) {
        if (!tid) return;
        uint32_t h = (tid * 2654435761u) & (TIDMAP_SLOTS - 1);
        for (uint32_t i = 0; i < 64; ++i) {
            uint32_t s = (h + i) & (TIDMAP_SLOTS - 1);
            uint32_t k = tidPid_[s * 2];
            if (k == 0 || k == tid) { tidPid_[s * 2] = tid; tidPid_[s * 2 + 1] = pid; return; }
        }
        // Tabelle in dieser Region voll: Eintrag verfaellt (naechster CSwitch dieses TIDs
        // liefert dann pid 0 -> zaehlt als "unbekannt", verfaelscht keine Verdaechtigen).
    }

    static void WINAPI onEventStatic(EVENT_RECORD* er) {
        ((KernelTrace*)er->UserContext)->onEvent(er);
    }

    double toT(int64_t qpc) {
        if (!t0_) t0_ = qpc;
        return (double)(qpc - t0_) / (double)qpf_;
    }

    void onEvent(EVENT_RECORD* er) {
        const auto& h = er->EventHeader;
        UCHAR op = h.EventDescriptor.Opcode;
        const uint8_t* d = (const uint8_t*)er->UserData;
        USHORT len = er->UserDataLength;
        ++eventCount_;
        if (guidStats_) {   // Diagnosemodus: welche GUID/Opcode-Kombis kommen wirklich an?
            char k[80]; const GUID& g = h.ProviderId;
            sprintf_s(k, "%08lX-%04X-%04X-%02X%02X op=%u id=%u len=%u", g.Data1, g.Data2, g.Data3,
                      g.Data4[0], g.Data4[1], (unsigned)op, (unsigned)h.EventDescriptor.Id, (unsigned)len);
            (*guidStats_)[k]++;
        }

        if (IsEqualGUID(h.ProviderId, GUID_PERFINFO)) {
            // DPC/ISR (64-bit-Layout): InitialTime u64 @0 (QPC, Routinen-EINTRITT; das Event
            // selbst wird beim AUSTRITT geloggt -> Dauer = EventTs - InitialTime, xperf-Methode),
            // Routine ptr @8.
            if ((op == OP_DPC || op == OP_TIMERDPC || op == OP_THREADDPC || op == OP_ISR) && len >= 16) {
                int64_t init = *(const int64_t*)(d);
                uint64_t routine = *(const uint64_t*)(d + 8);
                // GEMESSEN 2026-07-28 (Dump v3): InitialTime und EventHeader.TimeStamp laufen auf
                // System-Logger-Sessions in VERSCHIEDENEN Epochen (Differenz konstant ~1.34e17
                // Ticks = FILETIME- gegen QPC-Basis), aber mit IDENTISCHER Tickrate (beide 10 MHz).
                // Beweis: die Differenz streute ueber 5 s nur um 242 us - das sind die echten
                // Routinen-Dauern auf einem konstanten Sockel. Also den Sockel selbst
                // herauskalibrieren statt Epochen zu raten: kleinste beobachtete Differenz =
                // kuerzeste Routine (~0 us). Kalibrierfenster 30 s gegen Uhren-Drift (NTP).
                // Seit RAW_TIMESTAMP (06.12.2026) laufen beide auf QPC, der Sockel ist ~0; die
                // Kalibrierung bleibt als Absicherung (anderer Zeitstempel-Modus, alte Sessions).
                int64_t rawDelta = h.TimeStamp.QuadPart - init;
                if (rawDelta < winMin_) winMin_ = rawDelta;
                if (epochOff_ == INT64_MAX) { epochOff_ = rawDelta; winStart_ = h.TimeStamp.QuadPart; }
                // Laufendes Minimum sofort uebernehmen - auch im ersten Fenster. Vorher galt bis
                // 30 s der Wert des ALLERERSTEN Ereignisses; war das eine lange DPC, waren alle
                // Dauern bis dahin zu kurz (Pruefbericht M8). Nach oben (Uhren-Drift) folgt der
                // Sockel weiter nur alle 30 s dem Fenster-Minimum.
                if (rawDelta < epochOff_) epochOff_ = rawDelta;
                if (h.TimeStamp.QuadPart - winStart_ > qpf_ * 30) {
                    epochOff_ = winMin_; winMin_ = INT64_MAX; winStart_ = h.TimeStamp.QuadPart;
                }
                // Keine DPC/ISR dauert eine Sekunde: so ein Wert ist ein Sprung der Zeitbasis.
                // Neu kalibrieren und das Ereignis nicht als Riesen-DPC melden.
                if (rawDelta - epochOff_ > qpf_) { epochOff_ = rawDelta; winMin_ = rawDelta; winStart_ = h.TimeStamp.QuadPart; return; }
                double durUs = (double)(rawDelta - epochOff_) * 1e6 / (double)qpf_;
                if (durUs < 0) durUs = 0;
                if (sinks_.dpcIsr) sinks_.dpcIsr(toT(h.TimeStamp.QuadPart), durUs, drivers_.indexOf(routine), op == OP_ISR);
            }
            return;
        }
        if (IsEqualGUID(h.ProviderId, GUID_THREAD)) {
            if (op == OP_CSWITCH && len >= 8) {
                // CSwitch: NewThreadId u32 @0, OldThreadId u32 @4. Kern-Nummer aus dem
                // Puffer-Kontext (PROCESSOR_INDEX-Variante fuer >64-Kern-Systeme beachten).
                uint32_t newTid = *(const uint32_t*)(d);
                uint32_t oldTid = *(const uint32_t*)(d + 4);
                uint32_t cpu = (h.Flags & EVENT_HEADER_FLAG_PROCESSOR_INDEX)
                    ? er->BufferContext.ProcessorIndex : er->BufferContext.ProcessorNumber;
                if (sinks_.cswitch) sinks_.cswitch(toT(h.TimeStamp.QuadPart), cpu, oldTid, newTid);
            } else if ((op == OP_THR_START || op == OP_THR_DCSTART || op == 4 /*DCEnd traegt auch PID/TID*/) && len >= 8) {
                // Thread_TypeGroup1: ProcessId u32 @0, TThreadId u32 @4. DCStart = Rundown
                // aller BEIM SESSIONSTART existierenden Threads -> Tabelle ist sofort komplett.
                uint32_t pid = *(const uint32_t*)(d);
                uint32_t tid = *(const uint32_t*)(d + 4);
                tidPidSet(tid, pid);
            }
            return;
        }
        if (IsEqualGUID(h.ProviderId, GUID_DISKIO)) {
            if ((op == OP_DISK_READ || op == OP_DISK_WRITE) && len >= 48) {
                // DiskIo_TypeGroup1 (64-bit): TransferSize u32 @8, HighResResponseTime u64 @40 (QPC-Ticks)
                uint32_t bytes = *(const uint32_t*)(d + 8);
                uint64_t resp = *(const uint64_t*)(d + 40);
                double latMs = (double)resp * 1000.0 / (double)qpf_;
                if (sinks_.diskIo) sinks_.diskIo(toT(h.TimeStamp.QuadPart), bytes, latMs);
            }
            return;
        }
        if (IsEqualGUID(h.ProviderId, GUID_PROCESS)) {
            if ((op == OP_PROC_START || op == OP_PROC_END) && len >= 12) {
                // Process_TypeGroup1 (64-bit): UniqueProcessKey ptr @0, ProcessId u32 @8.
                // Den Exe-Namen NICHT aus dem Payload parsen (variables Layout) - der
                // Konsument loest ihn bei Bedarf ueber pidExeName() auf (Prozess lebt gerade).
                uint32_t pid = *(const uint32_t*)(d + 8);
                if (sinks_.proc) sinks_.proc(toT(h.TimeStamp.QuadPart), pid, op == OP_PROC_START);
            }
            return;
        }
    }

    Sinks sinks_;
    DriverTable drivers_;
    std::vector<uint32_t> tidPid_;   // [slot*2]=tid, [slot*2+1]=pid
    TRACEHANDLE session_ = 0;
    TRACEHANDLE consumer_ = INVALID_PROCESSTRACE_HANDLE;
    std::vector<char> propsBuf_;
    uint32_t eventsLost_ = 0, buffersLost_ = 0;   // ETW-Verluste (stop() fuellt sie)
    std::thread thread_;
    int64_t qpf_ = 1, t0_ = 0;
    int64_t epochOff_ = INT64_MAX, winMin_ = INT64_MAX, winStart_ = 0;   // Epochen-Sockel der DPC/ISR-Dauern
    ULONG lastError_ = 0, enableIntrErr_ = 0;
    uint64_t eventCount_ = 0;
    std::map<std::string, uint64_t>* guidStats_ = nullptr;   // nur im Diagnosemodus gesetzt
};

} // namespace luetw
