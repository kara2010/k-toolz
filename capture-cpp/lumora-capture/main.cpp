// k-toolz-capture (C++, Phase 2 v2): echter Helfer mit Encoder-Abstraktion.
// WGC-Monitor -> VideoProcessor NV12 -> Encoder (NVENC ODER AMF, GPU-Auto-Auswahl,
// Zero-Copy) -> eigener MPEG-TS-Mux -> UDP an mediamtx. LIVE, OHNE FFmpeg.
// Aufruf: k-toolz-capture [--encoder auto|nvenc|amf|qsv] [--codec auto|h264|av1] [--fps N] [--bitrate MBIT]
//                        [--mtx-host IP] [--mtx-port P] [--frames N] [--tsout DATEI]
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <dwmapi.h>
#include <objidl.h>
#include <gdiplus.h>
#pragma comment(lib, "dwmapi.lib")
#pragma comment(lib, "gdiplus.lib")
#include <d3d11.h>
#include <dxgi.h>
#include <dxgi1_6.h>
#include <winrt/base.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Graphics.Capture.h>
#include <winrt/Windows.Graphics.DirectX.h>
#include <winrt/Windows.Graphics.DirectX.Direct3D11.h>
#include <windows.graphics.capture.interop.h>
#include <windows.graphics.directx.direct3d11.interop.h>
#include <cstdio>
#include <cstdint>
#include <vector>
#include <thread>
#include <chrono>
#include <string>
#include <mutex>
#include <atomic>
#include <functional>
#include <deque>
#include <cmath>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <audioclientactivationparams.h>
#include <mmreg.h>
#include <ks.h>
#include <ksmedia.h>
#include <wrl/implements.h>
#include <d3dcompiler.h>
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "d3dcompiler.lib")
#pragma comment(lib, "mmdevapi.lib")
#include "opus.h"
#include "nvEncodeAPI.h"
#include "public/include/core/Factory.h"
#include "public/include/core/Context.h"
#include "public/include/core/Surface.h"
#include "public/include/core/Buffer.h"
#include "public/include/components/Component.h"
#include "public/include/components/VideoEncoderVCE.h"
#include "public/include/components/VideoEncoderAV1.h"
#include "vpl/mfxvideo.h"
#include "vpl/mfxdispatcher.h"
#pragma comment(lib, "ws2_32.lib")

namespace wg {
    using namespace winrt::Windows::Graphics;
    using namespace winrt::Windows::Graphics::Capture;
    using namespace winrt::Windows::Graphics::DirectX;
    using namespace winrt::Windows::Graphics::DirectX::Direct3D11;
}

// ================= Steuerdateien in %TEMP% (Unicode-fest) =================
// Wie die Shell (tempPath dort: GetEnvironmentVariableW(L"TEMP")) ueber die W-APIs. Frueher
// getenv + A-APIs: bei einem Benutzernamen ausserhalb der ANSI-Codepage zeigte der Pfad ins
// Leere und Live-Bitrate, Codec-Bedarf, Quellwechsel und HDR-Regler wirkten still nicht.
static std::wstring tempPathW(const wchar_t* name) {
    std::wstring t(32768, L'\0');
    DWORD n = GetEnvironmentVariableW(L"TEMP", &t[0], (DWORD)t.size());
    if (n == 0 || n >= t.size()) t = L"."; else t.resize(n);
    return t + L"\\" + name;
}
static uint64_t fileMtime(const std::wstring& p) {   // 0 = Datei fehlt
    WIN32_FILE_ATTRIBUTE_DATA fa{};
    if (!GetFileAttributesExW(p.c_str(), GetFileExInfoStandard, &fa)) return 0;
    return ((uint64_t)fa.ftLastWriteTime.dwHighDateTime << 32) | fa.ftLastWriteTime.dwLowDateTime;
}
// Steuerdatei nur bei geaenderter mtime lesen. Die mtime wird ERST nach erfolgreichem Oeffnen
// uebernommen (Pruefbericht: frueher davor - hielt die Shell die Datei beim Pollen gerade
// offen, ging die Aenderung bis zum naechsten Schreiben verloren). Fehlt die Datei, gilt 0.
static bool pollCtlFile(const std::wstring& p, uint64_t& lastMt, std::string& content) {
    uint64_t mt = fileMtime(p);
    if (mt == lastMt) return false;
    if (mt == 0) { lastMt = 0; return false; }
    FILE* f = nullptr; if (_wfopen_s(&f, p.c_str(), L"rb") != 0 || !f) return false;   // naechster Poll versucht es erneut
    char buf[512] = { 0 }; size_t n = fread(buf, 1, sizeof(buf) - 1, f); fclose(f);   // Mikrofon-Datei traegt eine Geraete-ID
    content.assign(buf, n); lastMt = mt; return true;
}

// ================= MPEG-TS-Muxer (bewiesen gegen mediamtx) =================
static const int PID_PMT = 0x1000, PID_VIDEO = 0x0100, PID_AUDIO = 0x0101, PID_VIDEO_AV1 = 0x0102;
static uint8_t g_ccVideo = 0, g_ccPat = 0, g_ccPmt = 0, g_ccAudio = 0, g_ccVideoAv1 = 0;
static bool g_withAudio = false;
// Bedarfsgesteuert: es laeuft genau die Codec-Menge, die die aktuellen Zuschauer brauchen
// (Shell -> k-toolz-codec.txt). g_h264/g_av1 steuern PMT-Deklaration UND Mux. Mindestens
// einer ist immer an; der jeweils primaere (H.264 wenn an, sonst AV1) traegt den PCR.
static bool g_h264 = true;            // H.264 auf PID_VIDEO aktiv
static bool g_av1 = false;            // AV1 zusaetzlich/alternativ auf PID_VIDEO_AV1 aktiv
static bool g_audioNoBytes = false;   // Diagnose: Audio in PMT deklarieren, aber keine Audio-Pakete senden
// Opus erst in der PMT ankuendigen, wenn der Ton-Thread seinen Encoder wirklich laufen hat
// (Pruefbericht: frueher auch bei gescheitertem Ton deklariert). Ton-Thread setzt das Flag.
static std::atomic<bool> g_audioActive{ false };
static uint64_t g_audioMuxed = 0;
static uint32_t crc32_mpeg(const uint8_t* d, int len) { uint32_t c = 0xFFFFFFFF; for (int i = 0; i < len; ++i) { c ^= (uint32_t)d[i] << 24; for (int b = 0; b < 8; ++b) c = (c & 0x80000000) ? (c << 1) ^ 0x04C11DB7 : (c << 1); } return c; }
static void writeTS(std::vector<uint8_t>& out, int pid, bool pusi, uint8_t& cc, const uint8_t* payload, int payloadLen, bool wantPCR, uint64_t pcr) {
    uint8_t pkt[188]; memset(pkt, 0xFF, 188); pkt[0] = 0x47; pkt[1] = (pusi ? 0x40 : 0x00) | ((pid >> 8) & 0x1F); pkt[2] = pid & 0xFF;
    // Erstes Paket: Adaptation Field = 1 Laengenbyte + adaptation_field_length Bytes (Flags-Byte,
    // ggf. 6 Byte PCR, Rest 0xFF-Stuffing). afTotal = alles zwischen 4-Byte-Header und Nutzlast.
    // GRENZFALL (Pruefbericht 05.12.): fehlt genau 1 Byte zum vollen Paket (ohne PCR), passt nur
    // das Laengenbyte mit Wert 0 hinein - KEIN Flags-Byte. Der alte Code schrieb beide Bytes,
    // kopierte die Nutzlast bis pkt[188] (1 Byte Stack-Ueberlauf) und verlor das letzte Nutzbyte.
    int maxPayload = wantPCR ? 188 - 4 - 8 : 188 - 4;
    int take = payloadLen < maxPayload ? payloadLen : maxPayload;
    int afTotal = 184 - take;   // 0 (kein AF), 1 (nur Laengenbyte), >=2 (Laenge + Flags [+ PCR] + Stuffing)
    pkt[3] = (afTotal > 0 ? 0x30 : 0x10) | (cc & 0x0F); cc = (cc + 1) & 0x0F; int p = 4;
    if (afTotal > 0) { pkt[p++] = (uint8_t)(afTotal - 1);
        if (afTotal >= 2) { pkt[p++] = wantPCR ? 0x10 : 0x00;
            if (wantPCR) { uint64_t base = pcr / 300; uint32_t ext = (uint32_t)(pcr % 300); pkt[p++] = (uint8_t)(base >> 25); pkt[p++] = (uint8_t)(base >> 17); pkt[p++] = (uint8_t)(base >> 9); pkt[p++] = (uint8_t)(base >> 1); pkt[p++] = (uint8_t)(((base & 1) << 7) | 0x7E | ((ext >> 8) & 1)); pkt[p++] = (uint8_t)(ext & 0xFF); } }
        while (p < 4 + afTotal) pkt[p++] = 0xFF; }
    memcpy(pkt + p, payload, take); out.insert(out.end(), pkt, pkt + 188); int off = take;
    while (off < payloadLen) { uint8_t k[188]; memset(k, 0xFF, 188); k[0] = 0x47; k[1] = (pid >> 8) & 0x1F; k[2] = pid & 0xFF;
        int rem = payloadLen - off, mp = 184, stf = 0; if (rem < mp) { stf = mp - rem; k[3] = 0x30 | (cc & 0x0F); } else k[3] = 0x10 | (cc & 0x0F); cc = (cc + 1) & 0x0F; int q = 4;
        if (stf > 0) { k[q++] = (uint8_t)(stf - 1); if (stf >= 2) k[q++] = 0x00; for (int i = 0; i < stf - 2; ++i) k[q++] = 0xFF; }
        int t = rem < (188 - q) ? rem : (188 - q); memcpy(k + q, payload + off, t); off += t; out.insert(out.end(), k, k + 188); }
}
static void writePSI(std::vector<uint8_t>& out, int pid, uint8_t& cc, const uint8_t* sec, int n) { uint8_t k[188]; memset(k, 0xFF, 188); k[0] = 0x47; k[1] = 0x40 | ((pid >> 8) & 0x1F); k[2] = pid & 0xFF; k[3] = 0x10 | (cc & 0x0F); cc = (cc + 1) & 0x0F; k[4] = 0x00; memcpy(k + 5, sec, n); out.insert(out.end(), k, k + 188); }
static void buildPAT(std::vector<uint8_t>& o) { uint8_t s[16]; int n = 0; s[n++] = 0; s[n++] = 0xB0; s[n++] = 0x0D; s[n++] = 0; s[n++] = 1; s[n++] = 0xC1; s[n++] = 0; s[n++] = 0; s[n++] = 0; s[n++] = 1; s[n++] = 0xE0 | ((PID_PMT >> 8) & 0x1F); s[n++] = PID_PMT & 0xFF; uint32_t c = crc32_mpeg(s, n); s[n++] = c >> 24; s[n++] = c >> 16; s[n++] = c >> 8; s[n++] = c; writePSI(o, 0, g_ccPat, s, n); }
// PMT-version_number (5 Bit): bei jeder Inhaltsaenderung (Codec-Menge, Ton) um 1 weiterzaehlen
// (ISO/IEC 13818-1: Version wechselt, wenn sich die Sektion aendert) - frueher fest 0.
static uint8_t g_pmtVersion = 0; static int g_pmtSig = -1;
static void buildPMT(std::vector<uint8_t>& o) { uint8_t s[64]; int n = 0;
    bool withAudio = g_withAudio && g_audioActive;
    int sig = (g_h264 ? 1 : 0) | (g_av1 ? 2 : 0) | (withAudio ? 4 : 0);
    if (g_pmtSig >= 0 && sig != g_pmtSig) g_pmtVersion = (uint8_t)((g_pmtVersion + 1) & 0x1F);
    g_pmtSig = sig;
    s[n++] = 2; s[n++] = 0xB0; int lenPos = n; s[n++] = 0; s[n++] = 0; s[n++] = 1; s[n++] = (uint8_t)(0xC1 | (g_pmtVersion << 1)); s[n++] = 0; s[n++] = 0;
    int pcrPid = g_h264 ? PID_VIDEO : PID_VIDEO_AV1;   // PCR traegt der primaere laufende Video-PID
    s[n++] = 0xE0 | ((pcrPid >> 8) & 0x1F); s[n++] = pcrPid & 0xFF; s[n++] = 0xF0; s[n++] = 0;
    if (g_h264) { s[n++] = 0x1B; s[n++] = 0xE0 | ((PID_VIDEO >> 8) & 0x1F); s[n++] = PID_VIDEO & 0xFF; s[n++] = 0xF0; s[n++] = 0; }        // Video H.264
    if (g_av1) { s[n++] = 0x06; s[n++] = 0xE0 | ((PID_VIDEO_AV1 >> 8) & 0x1F); s[n++] = PID_VIDEO_AV1 & 0xFF; s[n++] = 0xF0; s[n++] = 0x06; // Video AV1 (kein Standard-stream_type: 0x06 private)
        s[n++] = 0x05; s[n++] = 0x04; s[n++] = 'A'; s[n++] = 'V'; s[n++] = '0'; s[n++] = '1'; }  // registration_descriptor "AV01"
    if (withAudio) { s[n++] = 0x06; s[n++] = 0xE0 | ((PID_AUDIO >> 8) & 0x1F); s[n++] = PID_AUDIO & 0xFF; s[n++] = 0xF0; s[n++] = 0x0A; // Audio Opus (PES private data, stream_type 0x06)
        s[n++] = 0x05; s[n++] = 0x04; s[n++] = 'O'; s[n++] = 'p'; s[n++] = 'u'; s[n++] = 's';   // registration_descriptor "Opus"
        s[n++] = 0x7F; s[n++] = 0x02; s[n++] = 0x80; s[n++] = 0x02; }                            // Opus-Erweiterungsdeskriptor: 2 Kanaele
    s[lenPos] = (uint8_t)(n - lenPos - 1 + 4);   // section_length: Rest der Sektion inkl. CRC
    uint32_t c = crc32_mpeg(s, n); s[n++] = c >> 24; s[n++] = c >> 16; s[n++] = c >> 8; s[n++] = c; writePSI(o, PID_PMT, g_ccPmt, s, n); }
static void writePTS(std::vector<uint8_t>& v, int g, uint64_t t) { v.push_back((uint8_t)((g << 4) | (((t >> 30) & 7) << 1) | 1)); v.push_back((uint8_t)((t >> 22) & 0xFF)); v.push_back((uint8_t)((((t >> 15) & 0x7F) << 1) | 1)); v.push_back((uint8_t)((t >> 7) & 0xFF)); v.push_back((uint8_t)(((t & 0x7F) << 1) | 1)); }

// ================= Encoder-Abstraktion =================
struct Encoder {
    virtual ~Encoder() {}
    virtual bool init(ID3D11Device* dev, int w, int h, int fps, int mbit, bool av1 = false) = 0; // av1=true: AV1 statt H.264 (false bei fehlender HW-Faehigkeit)
    virtual void encode(ID3D11Texture2D* nv12, std::vector<std::vector<uint8_t>>& out) = 0; // 0..N fertige AUs (H.264 Annex-B bzw. AV1 Temporal Units)
    virtual bool setBitrate(int kbit) { return true; }   // Live-Bitrate in kbit (Reconfigure OHNE Neustart); false = Encoder hat abgelehnt
    virtual const char* name() = 0;
    // Groesste Eingangsgroesse laut Treiber (H.264) - false, wenn die API nichts liefert.
    virtual bool maxSize(ID3D11Device* /*dev*/, int& /*mw*/, int& /*mh*/) { return false; }
    // Fehlgeschlagene encode()-Aufrufe IN FOLGE (Erfolg setzt auf 0). main() beendet den Prozess,
    // wenn ein Encoder ueber mehrere Sekunden nur noch scheitert - sonst lief der Helfer nach
    // einem Treiberfehler endlos ohne Bild weiter, und die Shell startete ihn nie neu.
    // Zaehlt NUR echte Fehlerrueckgaben der Encoder-API, nie ausbleibende Quell-Frames
    // (ruhiges Bild: encode() laeuft im Takt mit dem wiederholten Frame weiter und gelingt).
    int failStreak = 0;
    // Das naechste Bild wird ein Vollbild mit SPS/PPS (nur H.264; umrechnen.h schaltet daran ohne Sprung um).
    bool vollbild = false;
};

struct NvencEncoder : Encoder {
    NV_ENCODE_API_FUNCTION_LIST nv{ NV_ENCODE_API_FUNCTION_LIST_VER }; void* enc = nullptr; NV_ENC_OUTPUT_PTR outBuf = nullptr; int W = 0, H = 0;
    NV_ENC_PRESET_CONFIG pc{ NV_ENC_PRESET_CONFIG_VER }; NV_ENC_INITIALIZE_PARAMS ip{ NV_ENC_INITIALIZE_PARAMS_VER };  // gespeichert fuer Live-Bitrate-Reconfigure
    // WICHTIG: rohe NVENC-Handles muessen explizit freigegeben werden. Ohne diesen Destruktor
    // leckt jeder bedarfsgesteuerte Encoder-Abbau die komplette NVENC-Session (bei 4K hunderte
    // MB Frame-/Referenzpuffer) - fuehrte zu RADAR_PRE_LEAK/Absturz beim Codec-Wechsel im Stream.
    ~NvencEncoder() override {
        if (enc) {
            if (outBuf) { nv.nvEncDestroyBitstreamBuffer(enc, outBuf); outBuf = nullptr; }
            nv.nvEncDestroyEncoder(enc); enc = nullptr;
        }
    }
    const char* name() override { return "NVENC"; }
    bool init(ID3D11Device* dev, int w, int h, int fps, int mbit, bool av1 = false) override {
        W = w; H = h; HMODULE lib = LoadLibraryW(L"nvEncodeAPI64.dll"); if (!lib) return false;
        typedef NVENCSTATUS(NVENCAPI* Fn)(NV_ENCODE_API_FUNCTION_LIST*); if (((Fn)GetProcAddress(lib, "NvEncodeAPICreateInstance"))(&nv) != NV_ENC_SUCCESS) return false;
        NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS op{ NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS_VER }; op.deviceType = NV_ENC_DEVICE_TYPE_DIRECTX; op.device = dev; op.apiVersion = NVENCAPI_VERSION;
        if (nv.nvEncOpenEncodeSessionEx(&op, &enc) != NV_ENC_SUCCESS) return false;
        GUID codec = av1 ? NV_ENC_CODEC_AV1_GUID : NV_ENC_CODEC_H264_GUID;
        pc.presetCfg.version = NV_ENC_CONFIG_VER;
        // Rueckgabe pruefen: auf GPUs ohne AV1-Encode (vor RTX 40) scheitert bereits diese
        // Abfrage mit UNSUPPORTED_PARAM - das ist zugleich unser Faehigkeits-Check.
        if (nv.nvEncGetEncodePresetConfigEx(enc, codec, NV_ENC_PRESET_P4_GUID, NV_ENC_TUNING_INFO_ULTRA_LOW_LATENCY, &pc) != NV_ENC_SUCCESS) return false;
        pc.presetCfg.rcParams.rateControlMode = NV_ENC_PARAMS_RC_CBR; pc.presetCfg.rcParams.averageBitRate = mbit * 1000000;
        // Keyframe-Lawine begrenzen: ohne VBV-Deckel liess der Treiber-Default Keyframes
        // von 780 KB zu (8x das mittlere Bild bei 50 Mbit/60 fps) - die gingen als
        // Line-Rate-Burst raus und rissen bei entfernten Zuschauern 5-47 % Verlust.
        // VBV = 4 Bildbudgets: Keyframe max ~4x Mittel, Encoder verteilt den Rest auf
        // die Folgebilder. maxBitRate schon HIER setzen (bisher erst in setBitrate -
        // der Encoder verhielt sich vor/nach der ersten Bitratenaenderung verschieden).
        pc.presetCfg.rcParams.maxBitRate = mbit * 1000000;
        pc.presetCfg.rcParams.vbvBufferSize = (uint32_t)((uint64_t)mbit * 1000000 * 4 / (fps > 0 ? fps : 60));
        pc.presetCfg.rcParams.vbvInitialDelay = pc.presetCfg.rcParams.vbvBufferSize;
        // GOP = 1s (nicht 2s): halbiert die Wartezeit bis zum ersten Bild fuer neue
        // Zuschauer/die Vorschau (gleiche Erkenntnis wie im FFmpeg-Pfad, s. main.js bcEncoderArgs).
        pc.presetCfg.gopLength = fps; pc.presetCfg.frameIntervalP = 1;
        if (av1) { pc.presetCfg.encodeCodecConfig.av1Config.repeatSeqHdr = 1; pc.presetCfg.encodeCodecConfig.av1Config.idrPeriod = fps; }
        else { pc.presetCfg.encodeCodecConfig.h264Config.repeatSPSPPS = 1; pc.presetCfg.encodeCodecConfig.h264Config.idrPeriod = fps; }
        ip.encodeGUID = codec; ip.presetGUID = NV_ENC_PRESET_P4_GUID; ip.tuningInfo = NV_ENC_TUNING_INFO_ULTRA_LOW_LATENCY;
        ip.encodeWidth = w; ip.encodeHeight = h; ip.darWidth = w; ip.darHeight = h; ip.frameRateNum = fps; ip.frameRateDen = 1; ip.enablePTD = 1; ip.encodeConfig = &pc.presetCfg;
        if (nv.nvEncInitializeEncoder(enc, &ip) != NV_ENC_SUCCESS) return false;
        NV_ENC_CREATE_BITSTREAM_BUFFER cb{ NV_ENC_CREATE_BITSTREAM_BUFFER_VER };
        NVENCSTATUS bs = nv.nvEncCreateBitstreamBuffer(enc, &cb);   // Rueckgabe pruefen: ohne Puffer scheitert jedes Encode still
        if (bs != NV_ENC_SUCCESS || !cb.bitstreamBuffer) { printf("NVENC-FEHLER: nvEncCreateBitstreamBuffer status=%d\n", (int)bs); return false; }
        outBuf = cb.bitstreamBuffer; return true;
    }
    bool maxSize(ID3D11Device* dev, int& mw, int& mh) override {   // NV_ENC_CAPS_WIDTH_MAX/HEIGHT_MAX fuer H.264
        HMODULE lib = LoadLibraryW(L"nvEncodeAPI64.dll"); if (!lib) return false;
        typedef NVENCSTATUS(NVENCAPI* Fn)(NV_ENCODE_API_FUNCTION_LIST*); auto fn = (Fn)GetProcAddress(lib, "NvEncodeAPICreateInstance"); if (!fn) return false;
        NV_ENCODE_API_FUNCTION_LIST f{ NV_ENCODE_API_FUNCTION_LIST_VER }; if (fn(&f) != NV_ENC_SUCCESS) return false;
        NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS op{ NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS_VER }; op.deviceType = NV_ENC_DEVICE_TYPE_DIRECTX; op.device = dev; op.apiVersion = NVENCAPI_VERSION;
        void* e = nullptr; if (f.nvEncOpenEncodeSessionEx(&op, &e) != NV_ENC_SUCCESS || !e) return false;
        NV_ENC_CAPS_PARAM cp{ NV_ENC_CAPS_PARAM_VER }; int w = 0, h = 0;
        cp.capsToQuery = NV_ENC_CAPS_WIDTH_MAX; bool ok = f.nvEncGetEncodeCaps(e, NV_ENC_CODEC_H264_GUID, &cp, &w) == NV_ENC_SUCCESS;
        cp.capsToQuery = NV_ENC_CAPS_HEIGHT_MAX; ok = ok && f.nvEncGetEncodeCaps(e, NV_ENC_CODEC_H264_GUID, &cp, &h) == NV_ENC_SUCCESS;
        f.nvEncDestroyEncoder(e);
        if (!ok || w <= 0 || h <= 0) return false;
        mw = w; mh = h; return true;
    }
    bool setBitrate(int kbit) override {   // CBR-Bitrate live umstellen (nahtlos, kein Stream-Abriss)
        pc.presetCfg.rcParams.averageBitRate = kbit * 1000; pc.presetCfg.rcParams.maxBitRate = kbit * 1000;
        // VBV mitziehen - sonst begrenzt nach einem Abstieg auf 8 Mbit noch der alte
        // 50-Mbit-Deckel (wirkungslos) bzw. nach einem Aufstieg ein zu kleiner.
        pc.presetCfg.rcParams.vbvBufferSize = (uint32_t)((uint64_t)kbit * 1000 * 4 / (ip.frameRateNum > 0 ? ip.frameRateNum : 60));
        pc.presetCfg.rcParams.vbvInitialDelay = pc.presetCfg.rcParams.vbvBufferSize;
        NV_ENC_RECONFIGURE_PARAMS rp{ NV_ENC_RECONFIGURE_PARAMS_VER }; rp.reInitEncodeParams = ip;
        NVENCSTATUS st = nv.nvEncReconfigureEncoder(enc, &rp);
        if (st != NV_ENC_SUCCESS) { printf("NVENC-FEHLER: nvEncReconfigureEncoder status=%d (Bitrate %d kbit)\n", (int)st, kbit); return false; }
        return true;
    }
    void encode(ID3D11Texture2D* nv12, std::vector<std::vector<uint8_t>>& out) override {
        NV_ENC_REGISTER_RESOURCE rr{ NV_ENC_REGISTER_RESOURCE_VER }; rr.resourceType = NV_ENC_INPUT_RESOURCE_TYPE_DIRECTX; rr.resourceToRegister = nv12; rr.width = W; rr.height = H; rr.pitch = 0; rr.bufferFormat = NV_ENC_BUFFER_FORMAT_NV12;
        NVENCSTATUS st = nv.nvEncRegisterResource(enc, &rr);
        if (st != NV_ENC_SUCCESS) { fail("nvEncRegisterResource", st); return; }
        NV_ENC_MAP_INPUT_RESOURCE mr{ NV_ENC_MAP_INPUT_RESOURCE_VER }; mr.registeredResource = rr.registeredResource;
        st = nv.nvEncMapInputResource(enc, &mr);
        if (st != NV_ENC_SUCCESS) { fail("nvEncMapInputResource", st); nv.nvEncUnregisterResource(enc, rr.registeredResource); return; }
        NV_ENC_PIC_PARAMS pp{ NV_ENC_PIC_PARAMS_VER }; pp.inputBuffer = mr.mappedResource; pp.bufferFmt = NV_ENC_BUFFER_FORMAT_NV12; pp.inputWidth = W; pp.inputHeight = H; pp.outputBitstream = outBuf; pp.pictureStruct = NV_ENC_PIC_STRUCT_FRAME;
        if (vollbild) { vollbild = false; pp.encodePicFlags = NV_ENC_PIC_FLAG_FORCEIDR | NV_ENC_PIC_FLAG_OUTPUT_SPSPPS; }
        st = nv.nvEncEncodePicture(enc, &pp);
        if (st == NV_ENC_SUCCESS) { NV_ENC_LOCK_BITSTREAM lb{ NV_ENC_LOCK_BITSTREAM_VER }; lb.outputBitstream = outBuf;
            st = nv.nvEncLockBitstream(enc, &lb);
            if (st == NV_ENC_SUCCESS) { out.emplace_back((uint8_t*)lb.bitstreamBufferPtr, (uint8_t*)lb.bitstreamBufferPtr + lb.bitstreamSizeInBytes); nv.nvEncUnlockBitstream(enc, outBuf); failStreak = 0; }
            else fail("nvEncLockBitstream", st); }
        else if (st == NV_ENC_ERR_NEED_MORE_INPUT) failStreak = 0;   // kein Fehler (laut API: Ausgabe folgt mit spaeterem Bild)
        else fail("nvEncEncodePicture", st);
        nv.nvEncUnmapInputResource(enc, mr.mappedResource); nv.nvEncUnregisterResource(enc, rr.registeredResource);
    }
    // Encoder-Fehler ratenbegrenzt loggen (1x/s) und in Folge zaehlen (s. Encoder::failStreak).
    uint64_t lastErrLog = 0;
    void fail(const char* what, NVENCSTATUS code) {
        failStreak++;
        uint64_t now = GetTickCount64() / 1000;
        if (now != lastErrLog) { lastErrLog = now; printf("NVENC-FEHLER: %s status=%d (%s, %d in Folge)\n", what, (int)code, ip.encodeGUID == NV_ENC_CODEC_AV1_GUID ? "AV1" : "H264", failStreak); }
    }
};

struct AmfEncoder : Encoder {
    amf::AMFContextPtr context; amf::AMFComponentPtr encoder;
    winrt::com_ptr<ID3D11DeviceContext> d3dctx; int encW = 0, encH = 0, encFps = 60; uint64_t frameNo = 0; bool isAv1 = false;
    // AMF-Smart-Pointer released ohnehin, aber explizit Terminate() gibt die VCN-/Surface-Puffer
    // sofort frei (sonst analoges Leck wie bei NVENC beim bedarfsgesteuerten Encoder-Abbau).
    ~AmfEncoder() override {
        if (encoder) { encoder->Terminate(); encoder = nullptr; }
        if (context) { context->Terminate(); context = nullptr; }
    }
    const char* name() override { return "AMF"; }
    bool init(ID3D11Device* dev, int w, int h, int fps, int mbit, bool av1 = false) override {
        encW = w; encH = h; encFps = fps > 0 ? fps : 60; isAv1 = av1; dev->GetImmediateContext(d3dctx.put());
        HMODULE lib = LoadLibraryW(AMF_DLL_NAME); if (!lib) return false;
        auto amfInit = (AMFInit_Fn)GetProcAddress(lib, AMF_INIT_FUNCTION_NAME); if (!amfInit) return false;
        amf::AMFFactory* f = nullptr; if (amfInit(AMF_FULL_VERSION, &f) != AMF_OK) return false;
        if (f->CreateContext(&context) != AMF_OK) return false; if (context->InitDX11(dev) != AMF_OK) return false;
        if (av1) {
            // AV1-Component (VCN4+, ab RX 7000); CreateComponent scheitert auf aelterer HW -
            // das ist zugleich unser Faehigkeits-Check. Eigener Property-Namespace (AV1_*),
            // sonst gleiche Philosophie wie der AVC-Pfad unten: CBR, Low-Latency, kein Filler,
            // Keyframe alle 1s mit Sequence-Header (Zuschauer-Einstieg).
            AMF_RESULT cr = f->CreateComponent(context, AMFVideoEncoder_AV1, &encoder);
            if (cr != AMF_OK) { printf("AV1-PROBE: CreateComponent status=%d\n", (int)cr); return false; }
            encoder->SetProperty(AMF_VIDEO_ENCODER_AV1_USAGE, AMF_VIDEO_ENCODER_AV1_USAGE_LOW_LATENCY);
            encoder->SetProperty(AMF_VIDEO_ENCODER_AV1_RATE_CONTROL_METHOD, AMF_VIDEO_ENCODER_AV1_RATE_CONTROL_METHOD_CBR);
            encoder->SetProperty(AMF_VIDEO_ENCODER_AV1_QUALITY_PRESET, AMF_VIDEO_ENCODER_AV1_QUALITY_PRESET_SPEED);   // s. H.264-Pfad (VCN-Engine-Entlastung)
            encoder->SetProperty(AMF_VIDEO_ENCODER_AV1_FILLER_DATA, false);
            encoder->SetProperty(AMF_VIDEO_ENCODER_AV1_TARGET_BITRATE, (amf_int64)mbit * 1000000);
            // Keyframe-Lawine begrenzen (wie NVENC): Peak = Target, VBV = 4 Bildbudgets.
            encoder->SetProperty(AMF_VIDEO_ENCODER_AV1_PEAK_BITRATE, (amf_int64)mbit * 1000000);
            encoder->SetProperty(AMF_VIDEO_ENCODER_AV1_VBV_BUFFER_SIZE, (amf_int64)mbit * 1000000 * 4 / (fps > 0 ? fps : 60));
            encoder->SetProperty(AMF_VIDEO_ENCODER_AV1_FRAMESIZE, ::AMFConstructSize(w, h));
            encoder->SetProperty(AMF_VIDEO_ENCODER_AV1_FRAMERATE, ::AMFConstructRate(fps, 1));
            encoder->SetProperty(AMF_VIDEO_ENCODER_AV1_GOP_SIZE, (amf_int64)fps);
            encoder->SetProperty(AMF_VIDEO_ENCODER_AV1_HEADER_INSERTION_MODE, AMF_VIDEO_ENCODER_AV1_HEADER_INSERTION_MODE_KEY_FRAME_ALIGNED);
            AMF_RESULT ir = encoder->Init(amf::AMF_SURFACE_NV12, w, h);
            if (ir != AMF_OK) printf("AV1-PROBE: Init status=%d (%dx%d)\n", (int)ir, w, h);
            return ir == AMF_OK;
        }
        if (f->CreateComponent(context, AMFVideoEncoderVCE_AVC, &encoder) != AMF_OK) return false;
        // USAGE zuerst (setzt Defaults); danach unsere Werte. WebRTC-sauber wie NVENC:
        // echtes CBR (keine VBR-Bursts, die den WHEP-Decoder abwuergen), Low-Latency-Modus,
        // KEINE Filler-Daten. B-Frames sind unter LOW_LATENCY ohnehin 0 (kein Reordering).
        encoder->SetProperty(AMF_VIDEO_ENCODER_USAGE, AMF_VIDEO_ENCODER_USAGE_LOW_LATENCY);
        encoder->SetProperty(AMF_VIDEO_ENCODER_RATE_CONTROL_METHOD, AMF_VIDEO_ENCODER_RATE_CONTROL_METHOD_CBR);
        encoder->SetProperty(AMF_VIDEO_ENCODER_LOWLATENCY_MODE, true);
        // QUALITY_PRESET_SPEED statt AMF-Default (Balanced): bei 4K60 + parallelem 4K-Decode
        // (Vorschau/Videowiedergabe) auf derselben VCN-Engine schaffte der Default nur ~52fps
        // Encode (SubmitInput AMF_INPUT_FULL ~1x/s, real gemessen 2026-07-23). SPEED entlastet
        // die Engine; der Qualitaetsverlust ist bei CBR/hohen Bitraten gering.
        encoder->SetProperty(AMF_VIDEO_ENCODER_QUALITY_PRESET, AMF_VIDEO_ENCODER_QUALITY_PRESET_SPEED);
        // AMF defaultet unter LOW_LATENCY auf Profile MAIN (CABAC) - real auf AMD bestaetigt
        // (mediamtx meldet "profile":"Main" fuer den einkommenden Track). Viele WebRTC-Decoder
        // (v.a. Firefox' eingebetteter OpenH264, aber auch etliche Chromium-Sandboxes/Hardware-
        // Pfade) koennen NUR Constrained-Baseline (CAVLC, keine B-Frames) zuverlaessig decodieren
        // - das ist der von WebRTC/RFC6184 als Minimalkonsens vorausgesetzte Modus. NVENC laeuft
        // ueber denselben Pfad ohne explizites Profile und landet dort offenbar kompatibel;
        // AMF nicht. Deshalb hier hart auf Baseline zwingen statt AMF-Default zu vertrauen.
        encoder->SetProperty(AMF_VIDEO_ENCODER_PROFILE, AMF_VIDEO_ENCODER_PROFILE_BASELINE);
        encoder->SetProperty(AMF_VIDEO_ENCODER_FILLER_DATA_ENABLE, false);
        encoder->SetProperty(AMF_VIDEO_ENCODER_TARGET_BITRATE, (amf_int64)mbit * 1000000);
        // Keyframe-Lawine begrenzen (wie NVENC): Peak = Target, VBV = 4 Bildbudgets.
        encoder->SetProperty(AMF_VIDEO_ENCODER_PEAK_BITRATE, (amf_int64)mbit * 1000000);
        encoder->SetProperty(AMF_VIDEO_ENCODER_VBV_BUFFER_SIZE, (amf_int64)mbit * 1000000 * 4 / (fps > 0 ? fps : 60));
        encoder->SetProperty(AMF_VIDEO_ENCODER_FRAMESIZE, ::AMFConstructSize(w, h));
        encoder->SetProperty(AMF_VIDEO_ENCODER_FRAMERATE, ::AMFConstructRate(fps, 1));
        // GOP = 1s (nicht 2s): halbiert die Wartezeit bis zum ersten Bild fuer neue
        // Zuschauer/die Vorschau (gleiche Erkenntnis wie im FFmpeg-Pfad, s. main.js bcEncoderArgs).
        // IDR_PERIOD ist unter LOW_LATENCY nachweislich unzuverlaessig (s. FORCE_PICTURE_TYPE
        // unten) - trotzdem gesetzt, falls AMF sie in anderen Faellen doch honoriert.
        encoder->SetProperty(AMF_VIDEO_ENCODER_IDR_PERIOD, (amf_int64)fps);
        encoder->SetProperty(AMF_VIDEO_ENCODER_HEADER_INSERTION_SPACING, (amf_int64)fps); // SPS/PPS periodisch (Zuschauer-Einstieg)
        return encoder->Init(amf::AMF_SURFACE_NV12, w, h) == AMF_OK;
    }
    void encode(ID3D11Texture2D* nv12, std::vector<std::vector<uint8_t>>& out) override {
        // WICHTIG: NICHT die geteilte nv12-Textur direkt an AMF wrappen. SubmitInput ist
        // asynchron - der Encoder liest die Surface SPAETER, waehrend der Render-Loop nv12
        // im naechsten Takt schon wieder ueberschreibt -> zerrissene Frames -> kaputte
        // P-Frames -> Zuschauer-Bild kippt nach Sekunden auf schwarz + Reconnect-Schleife
        // (auf AMD real reproduziert; NVENC liest synchron und hat das Problem nicht).
        // Darum: eigene AMF-Surface pro Frame, nv12 hineinkopieren - AMF liest eine Surface,
        // die wir nie wieder anfassen.
        // Ausgaenge IMMER zuerst drainieren - unabhaengig davon, ob der Submit unten klappt.
        // KERNBUG (Video-Blackout nach ~30-50s, Log-belegt 2026-07-23 11:26, vAU-Zaehler im
        // Relay eingefroren, Ton lief weiter): SubmitInput liefert bei einer Lastspitze (z.B.
        // paralleles HW-Decode des YouTube-Fensters auf derselben iGPU) AMF_INPUT_FULL. Der
        // alte Code wertete ALLES != AMF_OK als Fehler und kehrte VOR QueryOutput zurueck -
        // die Eingangsqueue wurde nie geleert, jeder Folge-Submit scheiterte wieder an
        // INPUT_FULL, der Encoder blieb fuer immer still verstopft. Darum: erst drainieren,
        // dann submitten; bei INPUT_FULL nach dem Drain EINMAL wiederholen, sonst diesen
        // Frame auslassen (der naechste Tick versucht es erneut - kein Dauerstau mehr).
        auto drain = [&]() {
            amf::AMFDataPtr data;
            while (encoder->QueryOutput(&data) == AMF_OK && data) { amf::AMFBufferPtr b(data); if (b) out.emplace_back((uint8_t*)b->GetNative(), (uint8_t*)b->GetNative() + b->GetSize()); data = nullptr; }
        };
        drain();
        amf::AMFSurfacePtr surf;
        AMF_RESULT ar = context->AllocSurface(amf::AMF_MEMORY_DX11, amf::AMF_SURFACE_NV12, encW, encH, &surf);
        if (ar != AMF_OK) { logEncErr("AllocSurface", (int)ar); return; }
        ID3D11Texture2D* dst = (ID3D11Texture2D*)surf->GetPlaneAt(0)->GetNative();
        if (!dst) { logEncErr("GetNative", 0); return; }
        d3dctx->CopyResource(dst, nv12);   // gleiche Immediate-Context-Reihenfolge: nach Blt+Flush
        // AMF-Sonderfall (bekannter WHEP-Kernbug, bereits fuer den alten FFmpeg/h264_amf-Pfad
        // dokumentiert, s. main.js "AMF-Sonderfall"): der Encoder haelt sich unter LOW_LATENCY
        // NICHT zuverlaessig an AMF_VIDEO_ENCODER_IDR_PERIOD - es kann bei EINEM IDR-Keyframe
        // fuer die gesamte Session bleiben, nur noch P-Frames danach. Ein Zuschauer, der NACH
        // diesem einen Keyframe verbindet, bekommt nie eine Referenz und das Bild bleibt
        // schwarz (matcht exakt das reale Symptom). FORCE_PICTURE_TYPE ist eine Frame-Property
        // (muss pro Submit gesetzt werden) - hier alle 1s (GOP-Laenge) hart IDR erzwingen statt
        // uns auf die (nachweislich unzuverlaessige) IDR_PERIOD-Automatik zu verlassen.
        if (vollbild && !isAv1) { surf->SetProperty(AMF_VIDEO_ENCODER_INSERT_SPS, true); surf->SetProperty(AMF_VIDEO_ENCODER_INSERT_PPS, true); }
        if (frameNo % (uint64_t)encFps == 0 || vollbild) {
            vollbild = false;
            if (isAv1) { surf->SetProperty(AMF_VIDEO_ENCODER_AV1_FORCE_FRAME_TYPE, amf_int64(AMF_VIDEO_ENCODER_AV1_FORCE_FRAME_TYPE_KEY)); surf->SetProperty(AMF_VIDEO_ENCODER_AV1_FORCE_INSERT_SEQUENCE_HEADER, true); }
            else surf->SetProperty(AMF_VIDEO_ENCODER_FORCE_PICTURE_TYPE, amf_int64(AMF_VIDEO_ENCODER_PICTURE_TYPE_IDR));
        }
        frameNo++;
        AMF_RESULT sr = encoder->SubmitInput(surf);
        if (sr == AMF_INPUT_FULL) { drain(); sr = encoder->SubmitInput(surf); }
        if (sr != AMF_OK) { logEncErr("SubmitInput", (int)sr); return; }
        failStreak = 0;
        drain();
    }
    bool maxSize(ID3D11Device* dev, int& mw, int& mh) override {   // AMFCaps -> Eingangs-Breite/Hoehe (AVC)
        HMODULE lib = LoadLibraryW(AMF_DLL_NAME); if (!lib) return false;
        auto amfInit = (AMFInit_Fn)GetProcAddress(lib, AMF_INIT_FUNCTION_NAME); if (!amfInit) return false;
        amf::AMFFactory* f = nullptr; if (amfInit(AMF_FULL_VERSION, &f) != AMF_OK || !f) return false;
        amf::AMFContextPtr c; if (f->CreateContext(&c) != AMF_OK) return false;
        bool ok = false;
        if (c->InitDX11(dev) == AMF_OK) {
            amf::AMFComponentPtr e;
            if (f->CreateComponent(c, AMFVideoEncoderVCE_AVC, &e) == AMF_OK && e) {
                amf::AMFCapsPtr caps; amf::AMFIOCapsPtr io;
                if (e->GetCaps(&caps) == AMF_OK && caps && caps->GetInputCaps(&io) == AMF_OK && io) {
                    amf_int32 wMin = 0, wMax = 0, hMin = 0, hMax = 0; io->GetWidthRange(&wMin, &wMax); io->GetHeightRange(&hMin, &hMax);
                    if (wMax > 0 && hMax > 0) { mw = wMax; mh = hMax; ok = true; }
                }
                e->Terminate();
            }
        }
        c->Terminate();
        return ok;
    }
    // Encoder-Fehler ratenbegrenzt loggen (1x/s statt 60x/s): frueher waren diese Pfade
    // KOMPLETT still - ein dauerhafter Fehler sah aus wie "laeuft", nur ohne Bild.
    uint64_t lastErrLog = 0;
    void logEncErr(const char* what, int code) {
        uint64_t now = (uint64_t)std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
        failStreak++;   // jeder Aufruf hier = encode() ohne Submit (s. Encoder::failStreak)
        if (now != lastErrLog) { lastErrLog = now; printf("AMF-FEHLER: %s status=%d (%s, %d in Folge)\n", what, code, isAv1 ? "AV1" : "H264", failStreak); }
    }
    bool setBitrate(int kbit) override {   // AMF: Bitrate live (kbit); Peak+VBV mitziehen (s. init)
        AMF_RESULT r1 = encoder->SetProperty(isAv1 ? AMF_VIDEO_ENCODER_AV1_TARGET_BITRATE : AMF_VIDEO_ENCODER_TARGET_BITRATE, (amf_int64)kbit * 1000);
        AMF_RESULT r2 = encoder->SetProperty(isAv1 ? AMF_VIDEO_ENCODER_AV1_PEAK_BITRATE : AMF_VIDEO_ENCODER_PEAK_BITRATE, (amf_int64)kbit * 1000);
        AMF_RESULT r3 = encoder->SetProperty(isAv1 ? AMF_VIDEO_ENCODER_AV1_VBV_BUFFER_SIZE : AMF_VIDEO_ENCODER_VBV_BUFFER_SIZE, (amf_int64)kbit * 1000 * 4 / (encFps > 0 ? encFps : 60));
        if (r1 != AMF_OK || r2 != AMF_OK || r3 != AMF_OK) { printf("AMF-FEHLER: Bitrate %d kbit nicht uebernommen (status %d/%d/%d, %s)\n", kbit, (int)r1, (int)r2, (int)r3, isAv1 ? "AV1" : "H264"); return false; }
        return true;
    }
};

// Intel-QSV via oneVPL (MFXVideoENCODE). Struktur wie NVENC/AMF. HINWEIS: kompiliert und
// nutzt die API korrekt, aber der echte Encode ist erst auf Intel-Silizium verifiziert -
// insbesondere der GPU->GPU-Copy in die oneVPL-Surface (Texture-Array-Subresource?) ist dort
// zu pruefen. Runtime (libmfx) kommt mit dem Intel-Treiber; Dispatcher = libvpl.dll.
struct QsvEncoder : Encoder {
    mfxLoader loader = nullptr; mfxSession session = nullptr; winrt::com_ptr<ID3D11DeviceContext> ctx;
    winrt::com_ptr<ID3D11Texture2D> staging; int encW = 0, encH = 0;
    mfxFrameInfo surfInfo{}; std::vector<uint8_t> surfBuf;
    std::vector<uint8_t> bsBuf; bool inited = false;
    // Pipelining (s. Kommentar in encode()): ein Submit bleibt zwischen zwei Aufrufen "in
    // Flight", der Sync-Wait wird erst beim naechsten Aufruf nachgeholt. surf MUSS ein Member
    // sein (nicht lokal in encode()) - der Treiber liest asynchron aus der mfxFrameSurface1-
    // Struktur, solange die Operation noch nicht synchronisiert ist; eine Stack-lokale Variable
    // waere nach Rueckkehr aus encode() bereits ungueltig/ueberschrieben (fuehrte zu kaputten
    // Access Units, Log-Beweis 2026-07-21).
    mfxSyncPoint pendingSyncp = nullptr; mfxBitstream pendingBs{}; mfxFrameSurface1 surf{};
    mfxEncodeCtrl ctrl{};   // muss wie surf bis zum Sync leben
    mfxVideoParam par{};   // Member (nicht lokal in init()): setBitrate() braucht die aktuellen
                           // Params fuer MFXVideoENCODE_Reset (Reset erwartet den VOLLEN Satz,
                           // nicht nur das geaenderte Feld).
    const char* name() override { return "QSV"; }
    ~QsvEncoder() { if (session) { if (pendingSyncp) MFXVideoCORE_SyncOperation(session, pendingSyncp, 100000); if (inited) MFXVideoENCODE_Close(session); MFXClose(session); } if (loader) MFXUnload(loader); }
    // Bitrate + VBV konsistent setzen. Zwei Fixes in einem:
    // 1) TargetKbps/MaxKbps sind mfxU16 (max 65535) - der alte (mfxU16)kbit-Cast kippte ab
    //    66 Mbit still um (200000 -> 3392 kbit). BRCParamMultiplier skaliert alle BRC-Felder,
    //    damit auch grosse Werte korrekt ankommen.
    // 2) BufferSizeInKB = 4 Bildbudgets: begrenzt die Keyframe-Groesse (Lawinen-Fix wie
    //    NVENC/AMF) statt "0 = Treiber-Auto" mit sehr grosszuegigem CPB.
    void applyRate(int kbit, int fps) {
        mfxU16 mult = (mfxU16)(kbit / 65536 + 1);
        par.mfx.BRCParamMultiplier = mult;
        par.mfx.TargetKbps = (mfxU16)(kbit / mult); par.mfx.MaxKbps = (mfxU16)(kbit / mult);
        int bufKB = (int)((int64_t)kbit * 1000 * 4 / (fps > 0 ? fps : 60) / 8 / 1000);
        par.mfx.BufferSizeInKB = (mfxU16)((bufKB / mult) > 1 ? (bufKB / mult) : 1);
        par.mfx.InitialDelayInKB = par.mfx.BufferSizeInKB;
    }
    // WICHTIGER BEFUND (Log-Beweise 2026-07-21, auf echter Intel-Hardware reproduziert, siehe
    // HANDOFF-INTEL-QSV-DEBUG.md): MFXVideoENCODE_Init schlaegt mit IOPattern=VIDEO_MEMORY
    // (D3D11-Zero-Copy) auf diesem Geraet IMMER mit status=-15 (MFX_ERR_INVALID_VIDEO_PARAM)
    // fehl - MFXVideoENCODE_Query bleibt dabei durchgehend lautlos MFX_ERR_NONE. Systematisch
    // ausgeschlossen (je isoliert getestet, status=-15 blieb JEWEILS identisch): CodecProfile/
    // CodecLevel; Adapter-Mismatch (nur EINE Implementierung passt zum Filter, kein zweideutiges
    // Index-0 auf einem Hybrid-GPU-Geraet mit Intel-iGPU + NVIDIA-dGPU); LowPower=ON;
    // BufferSizeInKB/InitialDelayInKB; CQP statt CBR (schliesst Bitrate/RateControl komplett
    // aus); GopPicSize/GopRefDist/IdrInterval/AsyncDepth; TargetUsage; NumRefFrame;
    // D3D11_CREATE_DEVICE_VIDEO_SUPPORT; ID3D10Multithread::SetMultithreadProtected(TRUE) (per
    // oneVPL-Spec zwingend, aber allein nicht ausreichend); ein komplett frisches, nie zuvor
    // benutztes D3D11-Device auf demselben Adapter (schliesst Konflikte mit der WGC/
    // VideoProcessor-Nutzung des geteilten Devices aus).
    // Mit IOPattern=MFX_IOPATTERN_IN_SYSTEM_MEMORY (sonst IDENTISCHE Session/Device/Params)
    // initialisiert der Encoder ERFOLGREICH. Der Fehler sitzt also spezifisch/ausschliesslich im
    // D3D11-Zero-Copy-Pfad dieser Treiber-/Runtime-Version (ApiVersion 1.30, Impl "mfxhw64") -
    // sehr wahrscheinlich eine echte Treiber-Einschraenkung, kein App-seitiger Parameterfehler.
    // Fix: QSV nutzt SYSTEM_MEMORY mit CPU-Readback (Staging-Textur + Map/Unmap) statt Zero-
    // Copy. NVENC/AMF bleiben unveraendert Zero-Copy (dort nicht reproduzierbar/kein Problem).
    bool init(ID3D11Device* dev, int w, int h, int fps, int mbit, bool av1 = false) override {
        mfxU32 codecId = av1 ? MFX_CODEC_AV1 : MFX_CODEC_AVC;   // AV1 ab Arc/Xe; Query/Init scheitern auf aelterer HW = Faehigkeits-Check
        dev->GetImmediateContext(ctx.put());
        // Per oneVPL-Spec fuer D3D11-HW-Beschleunigung vorgeschrieben ("The application must
        // also set multi-threading mode for the Direct3D 11 device") - bleibt trotz SYSTEM_MEMORY
        // gesetzt (schadet nicht, ist Spec-konform).
        { winrt::com_ptr<ID3D10Multithread> mt; if (SUCCEEDED(dev->QueryInterface(IID_PPV_ARGS(mt.put())))) mt->SetMultithreadProtected(TRUE); }
        encW = w; encH = h;
        D3D11_TEXTURE2D_DESC sd{}; sd.Width = w; sd.Height = h; sd.MipLevels = 1; sd.ArraySize = 1;
        sd.Format = DXGI_FORMAT_NV12; sd.SampleDesc.Count = 1; sd.Usage = D3D11_USAGE_STAGING; sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        if (FAILED(dev->CreateTexture2D(&sd, nullptr, staging.put()))) { printf("QSV-DEBUG: Staging-Textur fehlgeschlagen\n"); return false; }
        loader = MFXLoad(); if (!loader) { printf("QSV-DEBUG: MFXLoad fehlgeschlagen (Loader null)\n"); return false; }
        mfxConfig cfg = MFXCreateConfig(loader);
        mfxVariant v{}; v.Version.Version = MFX_VARIANT_VERSION; v.Type = MFX_VARIANT_TYPE_U32;
        v.Data.U32 = MFX_IMPL_TYPE_HARDWARE; MFXSetConfigFilterProperty(cfg, (const mfxU8*)"mfxImplDescription.Impl", v);
        v.Data.U32 = codecId; MFXSetConfigFilterProperty(cfg, (const mfxU8*)"mfxImplDescription.mfxEncoderDescription.encoder.CodecID", v);
        v.Data.U32 = MFX_ACCEL_MODE_VIA_D3D11; MFXSetConfigFilterProperty(cfg, (const mfxU8*)"mfxImplDescription.AccelerationMode", v);
        // Diagnose (bestaetigt kein Adapter-Mismatch): loggen, wieviele Implementierungen zum
        // Filter (HARDWARE + AVC-Encoder + D3D11) passen und welche das sind.
        for (mfxU32 ei = 0;; ++ei) {
            mfxImplDescription* idesc = nullptr;
            if (MFXEnumImplementations(loader, ei, MFX_IMPLCAPS_IMPLDESCSTRUCTURE, (mfxHDL*)&idesc) != MFX_ERR_NONE || !idesc) break;
            printf("QSV-DEBUG: Impl[%u]: Name=\"%s\" VendorID=0x%x VendorImplID=%u AccelMode=%d ApiVersion=%d.%d DeviceID=\"%s\"\n",
                ei, idesc->ImplName, idesc->VendorID, idesc->VendorImplID, (int)idesc->AccelerationMode, idesc->ApiVersion.Major, idesc->ApiVersion.Minor, idesc->Dev.DeviceID);
            MFXDispReleaseImplDescription(loader, idesc);
        }
        mfxStatus st = MFXCreateSession(loader, 0, &session);
        if (st != MFX_ERR_NONE) { printf("QSV-DEBUG: MFXCreateSession fehlgeschlagen, status=%d\n", (int)st); return false; }
        // KEIN MFXVideoCORE_SetHandle: bei reinem SYSTEM_MEMORY-Betrieb nicht noetig - mit
        // gesetztem D3D11-Handle lieferte MFXMemory_GetSurfaceForEncode status=-6
        // (MFX_ERR_INVALID_HANDLE); ohne SetHandle trat dieses Problem gar nicht erst auf (wir
        // nutzen ohnehin die klassische externe-Surface-Methode statt GetSurfaceForEncode, s.u.).
        mfxVersion ver{}; if (MFXQueryVersion(session, &ver) == MFX_ERR_NONE) printf("QSV-DEBUG: oneVPL-Session-Version Major=%d Minor=%d\n", ver.Major, ver.Minor);
        mfxIMPL implVal = 0; if (MFXQueryIMPL(session, &implVal) == MFX_ERR_NONE) printf("QSV-DEBUG: MFXQueryIMPL=0x%x (Impl=%u ViaMask=0x%x)\n", (unsigned)implVal, (unsigned)MFX_IMPL_BASETYPE(implVal), (unsigned)(implVal & 0xFF00));
        par = mfxVideoParam{};
        par.mfx.CodecId = codecId; par.mfx.TargetUsage = MFX_TARGETUSAGE_BALANCED;
        par.mfx.RateControlMethod = MFX_RATECONTROL_CBR;
        applyRate(mbit * 1000, fps);
        par.mfx.FrameInfo.FourCC = MFX_FOURCC_NV12; par.mfx.FrameInfo.ChromaFormat = MFX_CHROMAFORMAT_YUV420; par.mfx.FrameInfo.PicStruct = MFX_PICSTRUCT_PROGRESSIVE;
        par.mfx.FrameInfo.FrameRateExtN = fps; par.mfx.FrameInfo.FrameRateExtD = 1;
        par.mfx.FrameInfo.Width = (mfxU16)((w + 15) & ~15); par.mfx.FrameInfo.Height = (mfxU16)((h + 15) & ~15);
        par.mfx.FrameInfo.CropW = (mfxU16)w; par.mfx.FrameInfo.CropH = (mfxU16)h;
        // GOP = 1s (nicht 2s): halbiert die Wartezeit bis zum ersten Bild fuer neue
        // Zuschauer/die Vorschau (gleiche Erkenntnis wie im FFmpeg-Pfad, s. main.js bcEncoderArgs).
        par.mfx.GopPicSize = (mfxU16)fps; par.mfx.GopRefDist = 1; par.mfx.IdrInterval = 0;
        // AsyncDepth=2 (statt 1): erlaubt ein Frame "in Flight" waehrend encode() bereits das
        // naechste vorbereitet (s. Pipelining-Kommentar in encode()) - ohne das lehnt der
        // Treiber ein Submit ab, waehrend noch ein Sync aussteht.
        par.AsyncDepth = 2;
        par.IOPattern = MFX_IOPATTERN_IN_SYSTEM_MEMORY;
        mfxStatus qst = MFXVideoENCODE_Query(session, &par, &par);
        if (qst != MFX_ERR_NONE) printf("QSV-DEBUG: MFXVideoENCODE_Query meldet status=%d (Warnung/Fehler, Query passt Parameter evtl. an)\n", (int)qst);
        printf("QSV-DEBUG: nach Query: Width=%d Height=%d CropW=%d CropH=%d TargetUsage=%d RateControlMethod=%d IOPattern=%d TargetKbps=%d MaxKbps=%d BufferSizeInKB=%d GopPicSize=%d GopRefDist=%d IdrInterval=%d AsyncDepth=%d FourCC=%u ChromaFormat=%d PicStruct=%d FrameRate=%d/%d NumSlice=%d CodecProfile=%d CodecLevel=%d NumRefFrame=%d\n",
            par.mfx.FrameInfo.Width, par.mfx.FrameInfo.Height, par.mfx.FrameInfo.CropW, par.mfx.FrameInfo.CropH, par.mfx.TargetUsage, par.mfx.RateControlMethod, par.IOPattern,
            par.mfx.TargetKbps, par.mfx.MaxKbps, par.mfx.BufferSizeInKB, par.mfx.GopPicSize, par.mfx.GopRefDist, par.mfx.IdrInterval, par.AsyncDepth,
            par.mfx.FrameInfo.FourCC, par.mfx.FrameInfo.ChromaFormat, par.mfx.FrameInfo.PicStruct, par.mfx.FrameInfo.FrameRateExtN, par.mfx.FrameInfo.FrameRateExtD,
            par.mfx.NumSlice, par.mfx.CodecProfile, par.mfx.CodecLevel, par.mfx.NumRefFrame);
        mfxStatus ist = MFXVideoENCODE_Init(session, &par);
        if (ist < MFX_ERR_NONE) { printf("QSV-DEBUG: MFXVideoENCODE_Init fehlgeschlagen, status=%d\n", (int)ist); return false; }
        if (ist != MFX_ERR_NONE) printf("QSV-DEBUG: MFXVideoENCODE_Init Warnung, status=%d (Init trotzdem fortgesetzt)\n", (int)ist);
        // Log-Beweis 2026-07-21: bei 25 Mbit lieferte MFXVideoENCODE_EncodeFrameAsync mit dem
        // alten Puffer (1x Bitrate/Sekunde + 1MB, ~4.17MB) durchgehend status=-5
        // (MFX_ERR_NOT_ENOUGH_BUFFER) - obwohl die tatsaechlich erzeugten Frames winzig waren
        // (IDR ~184KB, P-Frames <4KB). Der Treiber prueft bs.MaxLength offenbar gegen einen
        // internen VBV/CPB-Puffergroessen-Schaetzwert (BufferSizeInKB=0="auto"), NICHT gegen die
        // tatsaechliche Ausgabegroesse - bei 8 Mbit reichte die alte Groesse zufaellig, bei
        // 25 Mbit nicht mehr. Mit 3x Bitrate/Sekunde + 2MB Headroom bei 8/25/50 Mbit real
        // getestet, kein -5 mehr.
        bsBuf.resize((size_t)mbit * 1000 * 1000 / 8 * 3 + (2 << 20));
        // WIDERLEGT (Log-Beweis 2026-07-21): MFXMemory_GetSurfaceForEncode (interne
        // Allokations-Convenience-API, seit oneVPL 2.0) liefert bei SYSTEM_MEMORY auf dieser
        // HARDWARE-Session status=-6 (MFX_ERR_INVALID_HANDLE), sowohl MIT als auch OHNE
        // vorherigem MFXVideoCORE_SetHandle - Init selbst war erfolgreich, nur diese
        // Convenience-Funktion funktioniert nicht. Klassischer Weg stattdessen: eigene
        // mfxFrameSurface1 mit Data.Y/UV auf selbstverwalteten Puffer (kein FrameInterface noetig,
        // keine Map/Release-Zyklen) - funktioniert mit jeder Session, unabhaengig von dieser Bug.
        surfInfo = par.mfx.FrameInfo;
        surfBuf.assign((size_t)surfInfo.Width * surfInfo.Height * 3 / 2, 0);
        inited = true; return true;
    }
    // FEHLTE BISHER KOMPLETT (Encoder-Basisklasse hat nur einen No-Op-Default) - main() rief
    // encoder->setBitrate(k) bei einer Bitrate-Aenderung ueber die Steuerdatei zwar auf, fuer
    // QSV passierte dabei aber schlicht nichts; das Log zeigte trotzdem "Bitrate live -> X kbit",
    // weil dieser Printf in main() unabhaengig vom tatsaechlichen Encoder-Ergebnis erfolgt.
    bool setBitrate(int kbit) override {
        if (!inited) return false;
        // Ein evtl. noch offenes Submit (s. Pipelining in encode()) muss VOR Reset
        // synchronisiert sein - Reset setzt voraus, dass kein Frame mehr asynchron in
        // Bearbeitung ist. Ergebnis wird hier verworfen (verliert hoechstens 1 Frame,
        // vernachlaessigbar bei einer seltenen manuellen Bitrate-Aenderung).
        if (pendingSyncp) { MFXVideoCORE_SyncOperation(session, pendingSyncp, 100000); pendingSyncp = nullptr; }
        mfxVideoParam prev = par;   // nachweislich funktionierender Zustand (Rueckfall-Kopie)
        applyRate(kbit, par.mfx.FrameInfo.FrameRateExtN > 0 ? par.mfx.FrameInfo.FrameRateExtN : 60);
        mfxStatus st = MFXVideoENCODE_Reset(session, &par);
        if (st < MFX_ERR_NONE) {
            // Aeltere QSV-Generationen (Gen9.5/HD630, Intel-Laptop-Log 2026-07-27): Reset kann
            // BRC-/Pufferaenderungen nicht uebernehmen (-14 MFX_ERR_INCOMPATIBLE_VIDEO_PARAM) -
            // die Bitrate blieb dadurch STILL auf dem alten Wert (bei Paketverlust genau falsch).
            // Fallback: nur die Encode-Komponente schliessen und mit den neuen Parametern frisch
            // initialisieren (gleiche Session, gleiche Pipeline; naechster Frame wird ein IDR -
            // fuer Zuschauer ein kurzer Keyframe, KEIN Stream-Abriss). Schlaegt auch das fehl,
            // zurueck auf die alten Parameter (die liefen bis eben) - schlimmstenfalls bleibt
            // die alte Bitrate aktiv, der Stream laeuft in JEDEM Fall weiter.
            printf("QSV-DEBUG: MFXVideoENCODE_Reset (Bitrate) fehlgeschlagen, status=%d -> Encoder-Re-Init\n", (int)st);
            MFXVideoENCODE_Close(session);
            size_t need = (size_t)kbit * 1000 / 8 * 3 + (2 << 20);   // Ausgabepuffer ggf. mitwachsen lassen (kein in-Flight-Frame mehr, s. Sync oben)
            if (bsBuf.size() < need) bsBuf.resize(need);
            MFXVideoENCODE_Query(session, &par, &par);
            mfxStatus i2 = MFXVideoENCODE_Init(session, &par);
            if (i2 < MFX_ERR_NONE) {
                printf("QSV-DEBUG: Re-Init mit neuer Bitrate fehlgeschlagen, status=%d -> zurueck auf alte Parameter\n", (int)i2);
                par = prev;
                MFXVideoENCODE_Query(session, &par, &par);
                mfxStatus i3 = MFXVideoENCODE_Init(session, &par);
                // Encoder ist jetzt geschlossen: inited=false -> encode() zaehlt jeden Takt als Fehler,
                // main() beendet den Prozess nach einigen Sekunden und die Shell startet neu (frueher
                // lief der Helfer hier still ohne Bild weiter).
                if (i3 < MFX_ERR_NONE) { printf("QSV-DEBUG: Re-Init mit alten Parametern fehlgeschlagen, status=%d - Encoder gestoert!\n", (int)i3); inited = false; }
                return false;
            } else printf("QSV-DEBUG: Encoder-Re-Init mit %d kbit erfolgreich\n", kbit);
        } else if (st > MFX_ERR_NONE) printf("QSV-DEBUG: MFXVideoENCODE_Reset (Bitrate) Warnung status=%d\n", (int)st);
        return true;
    }
    // Encoder-Fehler ratenbegrenzt loggen (1x/s) und in Folge zaehlen (s. Encoder::failStreak).
    uint64_t lastErrLog = 0;
    void fail(const char* what, int code) {
        failStreak++;
        uint64_t now = GetTickCount64() / 1000;
        if (now != lastErrLog) { lastErrLog = now; printf("QSV-FEHLER: %s status=%d (%d in Folge)\n", what, code, failStreak); }
    }
    void encode(ID3D11Texture2D* nv12, std::vector<std::vector<uint8_t>>& out) override {
        // Pipelining (Befund 2026-07-21, per QSV-PERF-Messung auf echter Intel-Hardware): mit
        // SOFORTIGEM Sync direkt nach jedem Submit kostete Map()+Sync() zusammen im Schnitt
        // ~14.5ms (Map ~5-6ms, Sync ~7-8ms), mit Spitzen >16.7ms (60fps-Budget) sobald beide
        // gleichzeitig langsam waren - das war die Ursache fuer die schwankende/zurueckfallende
        // Framerate im echten Stream. Fix: ein Submit bleibt bis zum NAECHSTEN encode()-Aufruf
        // offen (AsyncDepth=2 s. init) - der Sync-Wait faellt dann praktisch weg, weil die GPU
        // die HW-Kodierung des vorherigen Frames im Hintergrund laengst erledigt hat, waehrend
        // wir hier bereits den naechsten Frame lesen/vorbereiten.
        if (!inited) { fail("Encoder geschlossen", 0); return; }
        bool synced = true;
        if (pendingSyncp) {
            // Rueckgabe pruefen (frueher ungeprueft): nur ein fertig synchronisiertes Ergebnis ausgeben.
            mfxStatus ss = MFXVideoCORE_SyncOperation(session, pendingSyncp, 100000);
            if (ss == MFX_ERR_NONE) out.emplace_back(pendingBs.Data + pendingBs.DataOffset, pendingBs.Data + pendingBs.DataOffset + pendingBs.DataLength);
            else { fail("SyncOperation", (int)ss); synced = false; }
            pendingSyncp = nullptr;
        }
        // Kein Zero-Copy (s. Kommentar bei init): GPU->GPU-Readback in eine Staging-Textur, dann
        // CPU-Kopie in einen selbstverwalteten NV12-Puffer (Pitch von Quelle/Ziel koennen
        // abweichen, deshalb zeilenweise).
        ctx->CopyResource(staging.get(), nv12);
        ctx->Flush(); // ohne das kann Map() auf manchen Treibern sehr lange/unbegrenzt blockieren
        D3D11_MAPPED_SUBRESOURCE mapped{};
        HRESULT mh = ctx->Map(staging.get(), 0, D3D11_MAP_READ, 0, &mapped);
        if (FAILED(mh)) { fail("Map", (int)mh); return; }
        uint8_t* dstY = surfBuf.data();
        uint8_t* dstUV = surfBuf.data() + (size_t)surfInfo.Width * surfInfo.Height;
        const uint8_t* srcY = (const uint8_t*)mapped.pData;
        const uint8_t* srcUV = srcY + (size_t)mapped.RowPitch * encH;
        for (int y = 0; y < encH; ++y) memcpy(dstY + (size_t)surfInfo.Width * y, srcY + (size_t)mapped.RowPitch * y, (size_t)encW);
        for (int y = 0; y < encH / 2; ++y) memcpy(dstUV + (size_t)surfInfo.Width * y, srcUV + (size_t)mapped.RowPitch * y, (size_t)encW);
        ctx->Unmap(staging.get(), 0);
        // Klassische externe Surface (kein FrameInterface/GetSurfaceForEncode, s. Kommentar bei
        // init): mfxFrameSurface1 direkt mit Data.Y/UV auf unseren Puffer, Pitch=Width. surfBuf/
        // bsBuf/surf sind an dieser Stelle sicher wiederverwendbar - das vorherige Ergebnis wurde
        // oben (falls vorhanden) bereits synchronisiert und in `out` kopiert, bevor es
        // ueberschrieben wird.
        surf = mfxFrameSurface1{}; surf.Info = surfInfo; surf.Data.Y = dstY; surf.Data.UV = dstUV; surf.Data.Pitch = (mfxU16)surfInfo.Width;
        pendingBs = mfxBitstream{}; pendingBs.Data = bsBuf.data(); pendingBs.MaxLength = (mfxU32)bsBuf.size();
        mfxStatus st; ctrl = mfxEncodeCtrl{}; ctrl.FrameType = MFX_FRAMETYPE_I | MFX_FRAMETYPE_REF | MFX_FRAMETYPE_IDR;
        mfxEncodeCtrl* c = vollbild ? &ctrl : nullptr; vollbild = false;
        do { st = MFXVideoENCODE_EncodeFrameAsync(session, c, &surf, &pendingBs, &pendingSyncp); if (st == MFX_WRN_DEVICE_BUSY) Sleep(1); } while (st == MFX_WRN_DEVICE_BUSY);
        if (st != MFX_ERR_NONE) pendingSyncp = nullptr;
        if (st == MFX_ERR_NONE || st == MFX_ERR_MORE_DATA) { if (synced) failStreak = 0; }   // MORE_DATA = Encoder puffert, kein Fehler
        else fail("EncodeFrameAsync", (int)st);
    }
};

// Groesstes sichtbares Fenster finden (fuer --window), analog zum PoC-C.
struct FindCtx { HWND best = nullptr; long area = 0; HWND self = nullptr; };
static BOOL CALLBACK enumProc(HWND h, LPARAM lp) {
    auto* c = (FindCtx*)lp;
    if (h == c->self || !IsWindowVisible(h) || IsIconic(h) || GetWindowTextLengthW(h) == 0) return TRUE;
    int cloaked = 0; DwmGetWindowAttribute(h, 14 /*DWMWA_CLOAKED*/, &cloaked, sizeof(cloaked)); if (cloaked) return TRUE;
    RECT r; if (!GetWindowRect(h, &r)) return TRUE; long w = r.right - r.left, ht = r.bottom - r.top;
    if (w < 400 || ht < 300) return TRUE; long ar = w * ht; if (ar > c->area) { c->area = ar; c->best = h; }
    return TRUE;
}

// =============== Audio: WASAPI-Loopback -> libopus -> Opus-in-MPEG-TS ===============
// Ersetzt den FFmpeg-Ton-Weg. WebRTC/WHEP braucht OPUS (AAC geht dort nicht durch).
// Eigener Thread; legt fertige Opus-TS-Nutzlasten (Control-Header + Opus-Paket) mit
// 90-kHz-PTS in eine Queue. Lueckenlos Wall-Clock-getaktet (stiller Endpoint liefert
// gar nichts -> mit Stille fuellen), sonst puffert mediamtx den Ton-Track bis zum Limit.
struct AudioFrame { uint64_t pts; std::vector<uint8_t> data; };  // data = Opus-Control-Header + Opus-Paket

// Completion-Handler fuer ActivateAudioInterfaceAsync (Prozess-Loopback laeuft asynchron).
// FtmBase liefert den Free-Threaded-Marshaller (IAgileObject), den die API verlangt.
struct ActivateHandler : Microsoft::WRL::RuntimeClass<Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>, Microsoft::WRL::FtmBase, IActivateAudioInterfaceCompletionHandler> {
    HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr); HRESULT actHr = E_FAIL; Microsoft::WRL::ComPtr<IAudioClient> client;
    ~ActivateHandler() { if (ev) CloseHandle(ev); }   // Event-Handle leckte frueher je Aktivierung
    STDMETHOD(ActivateCompleted)(IActivateAudioInterfaceAsyncOperation* op) {
        HRESULT ar = E_FAIL; Microsoft::WRL::ComPtr<IUnknown> iface;
        op->GetActivateResult(&ar, iface.GetAddressOf());
        actHr = ar; if (SUCCEEDED(ar) && iface) iface.As(&client);
        SetEvent(ev); return S_OK;
    }
};

// Downmix-Matrix nach Stereo fuer MEHRKANAL-Geraete (nur > 2 Kanaele; Stereo und Mono laufen
// unveraendert ueber den bisherigen Kopierweg). Frueher wurden nur die Kanaele 0/1 genommen -
// bei 5.1/7.1 fehlte der Center (Dialoge) und die Surround-Kanaele komplett.
// Koeffizienten nach ITU-R BS.775: Lo = L + 0,7071*C + 0,7071*Ls, Ro = R + 0,7071*C + 0,7071*Rs,
// LFE entfaellt. Back-Center geht je zur Haelfte (0,7071*0,7071) auf beide Seiten. Bewusst OHNE
// Normierung: FL/FR behalten ihren bisherigen Pegel; Uebersteuerung faengt die vorhandene
// Begrenzung auf [-1, 1] ab. Kanalreihenfolge = aufsteigende Bits der Kanalmaske
// (WAVEFORMATEXTENSIBLE.dwChannelMask); ohne Maske gilt die Windows-Standardbelegung je Anzahl.
static void buildDownmix(int ch, DWORD mask, std::vector<float>& cl, std::vector<float>& cr) {
    if (mask == 0) {
        switch (ch) {
        case 3: mask = SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT | SPEAKER_FRONT_CENTER; break;
        case 4: mask = KSAUDIO_SPEAKER_QUAD; break;
        case 6: mask = KSAUDIO_SPEAKER_5POINT1; break;
        case 8: mask = KSAUDIO_SPEAKER_7POINT1_SURROUND; break;
        default: mask = 0; break;
        }
    }
    cl.assign(ch, 0.0f); cr.assign(ch, 0.0f);
    const float k = 0.70710678f;
    int c = 0;
    for (int bit = 0; bit < 32 && c < ch; ++bit) {
        DWORD sp = 1u << bit; if (!(mask & sp)) continue;
        switch (sp) {
        case SPEAKER_FRONT_LEFT: case SPEAKER_FRONT_LEFT_OF_CENTER: cl[c] = 1.0f; break;
        case SPEAKER_FRONT_RIGHT: case SPEAKER_FRONT_RIGHT_OF_CENTER: cr[c] = 1.0f; break;
        case SPEAKER_FRONT_CENTER: cl[c] = k; cr[c] = k; break;
        case SPEAKER_BACK_LEFT: case SPEAKER_SIDE_LEFT: cl[c] = k; break;
        case SPEAKER_BACK_RIGHT: case SPEAKER_SIDE_RIGHT: cr[c] = k; break;
        case SPEAKER_BACK_CENTER: cl[c] = 0.5f; cr[c] = 0.5f; break;
        default: break;   // LFE und Hoehenkanaele: nicht in den Stereo-Mix
        }
        ++c;
    }
    float sl = 0, sr = 0; for (int i = 0; i < ch; ++i) { sl += cl[i]; sr += cr[i]; }
    if (mask == 0 || c == 0 || sl == 0 || sr == 0) { cl.assign(ch, 0.0f); cr.assign(ch, 0.0f); cl[0] = 1.0f; cr[ch > 1 ? 1 : 0] = 1.0f; }   // unbekannt: wie frueher Kanaele 0/1
}

static std::string wideToUtf8(const std::wstring& w);
#include "mic.h"
#include "umrechnen.h"
static MicCapture& g_mic = *new MicCapture;   // laeuft ueber Quellwechsel hinweg weiter; absichtlich nie zerstoert (ein vorzeitiges return aus main
                                              // riefe sonst mit laufendem Faden terminate() auf und verfaelschte den Rueckgabecode, z. B. EXIT_TDR)

struct AudioCapture {
    std::thread th; std::atomic<bool> stop{ false }; std::mutex mtx; std::deque<AudioFrame> q;
    std::chrono::steady_clock::time_point epoch; uint64_t basePts = 0; int SR = 48000, CH = 2; DWORD targetPid = 0;
    void push(uint64_t pts, std::vector<uint8_t>&& d) { std::lock_guard<std::mutex> l(mtx); if (q.size() < 256) q.push_back({ pts, std::move(d) }); }
    bool pop(AudioFrame& f) { std::lock_guard<std::mutex> l(mtx); if (q.empty()) return false; f = std::move(q.front()); q.pop_front(); return true; }
    bool empty() { std::lock_guard<std::mutex> l(mtx); return q.empty(); }
    void start(std::chrono::steady_clock::time_point ep, uint64_t base) { epoch = ep; basePts = base; th = std::thread([this] { run(); }); }
    void join() { stop = true; if (th.joinable()) th.join(); }

    // Geraete-Client. Wird bei Geraeteverlust (AUDCLNT_E_DEVICE_INVALIDATED u. a.) und beim
    // Wechsel des Standard-Ausgabegeraets NEU aufgebaut - frueher blieb der Stream nach dem
    // Einstecken eines Headsets bis zum naechsten Quellwechsel stumm. Opus-Encoder, PTS-Achse
    // und Stille-Auffuellung laufen dabei durch (Ton-Track lueckenlos, nur kurz still).
    winrt::com_ptr<IAudioClient> ac; winrt::com_ptr<IAudioCaptureClient> cap; winrt::com_ptr<IMMDeviceEnumerator> en;
    std::wstring devId; int devCH = 2; bool devFloat = true, procMode = false; std::vector<float> mixL, mixR;
    void closeClient() { if (ac) ac->Stop(); cap = nullptr; ac = nullptr; devId.clear(); }
    std::wstring defaultDeviceId() {
        if (!en) return L"";
        winrt::com_ptr<IMMDevice> d; if (FAILED(en->GetDefaultAudioEndpoint(eRender, eConsole, d.put()))) return L"";
        LPWSTR id = nullptr; std::wstring r; if (SUCCEEDED(d->GetId(&id)) && id) { r = id; CoTaskMemFree(id); }
        return r;
    }
    bool openClient(bool quiet) {
        closeClient();
        int devSR = 48000; devCH = 2; devFloat = true; procMode = false; mixL.clear(); mixR.clear();
        if (targetPid) {
            // Prozess-Loopback: NUR der Ton dieses Prozesses (+ Kindprozesse). Virtuelles Geraet ->
            // kein GetMixFormat, festes f32/48k/stereo. Faellt bei Fehler auf System-Ton zurueck.
            WAVEFORMATEX wf{}; wf.wFormatTag = WAVE_FORMAT_IEEE_FLOAT; wf.nChannels = 2; wf.nSamplesPerSec = 48000; wf.wBitsPerSample = 32; wf.nBlockAlign = 8; wf.nAvgBytesPerSec = 48000 * 8;
            AUDIOCLIENT_ACTIVATION_PARAMS ap{};
            ap.ActivationType = AUDIOCLIENT_ACTIVATION_TYPE_PROCESS_LOOPBACK;
            ap.ProcessLoopbackParams.TargetProcessId = targetPid;
            ap.ProcessLoopbackParams.ProcessLoopbackMode = PROCESS_LOOPBACK_MODE_INCLUDE_TARGET_PROCESS_TREE;
            PROPVARIANT pv{}; pv.vt = VT_BLOB; pv.blob.cbSize = sizeof(ap); pv.blob.pBlobData = (BYTE*)&ap;
            auto handler = Microsoft::WRL::Make<ActivateHandler>();
            Microsoft::WRL::ComPtr<IActivateAudioInterfaceAsyncOperation> op;
            HRESULT hr = ActivateAudioInterfaceAsync(VIRTUAL_AUDIO_DEVICE_PROCESS_LOOPBACK, __uuidof(IAudioClient), &pv, handler.Get(), op.GetAddressOf());
            if (SUCCEEDED(hr)) WaitForSingleObject(handler->ev, 3000);
            if (SUCCEEDED(hr) && SUCCEEDED(handler->actHr) && handler->client) {
                handler->client.CopyTo(ac.put());
                if (FAILED(ac->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_LOOPBACK, 2000000, 0, &wf, nullptr))) { printf("AUDIO: Prozess-Loopback-Init fehlgeschlagen -> System-Ton\n"); ac = nullptr; }
                else { procMode = true; printf("AUDIO: Prozess-Loopback (pid %lu, f32/48k/stereo)\n", targetPid); }
            } else printf("AUDIO: Prozess-Loopback-Aktivierung fehlgeschlagen (hr 0x%08lX) -> System-Ton\n", hr);
        }
        if (!ac) {
            // System-Loopback (Standard-Ausgabegeraet, ganzer System-Ton).
            if (!en && FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, __uuidof(IMMDeviceEnumerator), en.put_void()))) { if (!quiet) printf("AUDIO: kein Enumerator\n"); return false; }
            winrt::com_ptr<IMMDevice> mmdev; if (FAILED(en->GetDefaultAudioEndpoint(eRender, eConsole, mmdev.put()))) { if (!quiet) printf("AUDIO: kein Ausgabegeraet\n"); return false; }
            { LPWSTR id = nullptr; if (SUCCEEDED(mmdev->GetId(&id)) && id) { devId = id; CoTaskMemFree(id); } }
            if (FAILED(mmdev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, ac.put_void()))) { if (!quiet) printf("AUDIO: Activate fehlgeschlagen\n"); ac = nullptr; return false; }
            WAVEFORMATEX* mix = nullptr; ac->GetMixFormat(&mix);
            // Mischformat direkt nutzen, wenn 48 kHz UND als f32 oder s16 lesbar. Neu geprueft:
            // WAVE_FORMAT_EXTENSIBLE mit 32 Bit galt frueher pauschal als Float (auch 32-Bit-PCM);
            // 24/32-Bit-PCM laeuft jetzt ueber den AUTOCONVERT-Weg unten statt als Muell.
            bool mixF32 = false, mixS16 = false; DWORD chMask = 0;
            if (mix) {
                if (mix->wFormatTag == WAVE_FORMAT_IEEE_FLOAT && mix->wBitsPerSample == 32) mixF32 = true;
                else if (mix->wFormatTag == WAVE_FORMAT_PCM && mix->wBitsPerSample == 16) mixS16 = true;
                else if (mix->wFormatTag == WAVE_FORMAT_EXTENSIBLE && mix->cbSize >= 22) {
                    auto* wx = (WAVEFORMATEXTENSIBLE*)mix; chMask = wx->dwChannelMask;
                    if (wx->SubFormat == KSDATAFORMAT_SUBTYPE_IEEE_FLOAT && mix->wBitsPerSample == 32) mixF32 = true;
                    else if (wx->SubFormat == KSDATAFORMAT_SUBTYPE_PCM && mix->wBitsPerSample == 16) mixS16 = true;
                }
            }
            bool mix48 = mix && mix->nSamplesPerSec == 48000 && (mixF32 || mixS16) && mix->nChannels >= 1;
            if (mix48) {
                // Standardfall (fast immer): Mischformat ist 48 kHz -> bewaehrter Weg, unveraendert.
                if (FAILED(ac->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_LOOPBACK, 2000000, 0, mix, nullptr))) { if (!quiet) printf("AUDIO: Init fehlgeschlagen\n"); CoTaskMemFree(mix); ac = nullptr; return false; }
                devSR = 48000; devCH = mix->nChannels; devFloat = mixF32;
                if (devCH > 2) { buildDownmix(devCH, chMask, mixL, mixR); printf("AUDIO: %d Kanaele (Maske 0x%lX) -> Downmix nach Stereo (ITU-R BS.775)\n", devCH, chMask); }
                CoTaskMemFree(mix);
            } else {
                // Sonderfall (z.B. 44,1-kHz-DAC/AVR): festes 48k/f32/stereo mit AUTOCONVERTPCM ->
                // WASAPI resampelt selbst, Opus bekommt trotzdem 48 kHz (kein eigener Resampler noetig).
                if (mix) { printf("AUDIO: Geraet %d Hz/%d Bit -> WASAPI-Wandlung auf 48 kHz f32\n", (int)mix->nSamplesPerSec, (int)mix->wBitsPerSample); CoTaskMemFree(mix); }
                WAVEFORMATEX want{}; want.wFormatTag = WAVE_FORMAT_IEEE_FLOAT; want.nChannels = 2; want.nSamplesPerSec = 48000; want.wBitsPerSample = 32; want.nBlockAlign = 8; want.nAvgBytesPerSec = 48000 * 8;
                if (FAILED(ac->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_LOOPBACK | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY, 2000000, 0, &want, nullptr))) { if (!quiet) printf("AUDIO: 48k-AUTOCONVERT fehlgeschlagen -> Ton still (Video laeuft)\n"); ac = nullptr; return false; }
                devSR = 48000; devCH = 2; devFloat = true;
            }
        }
        if (FAILED(ac->GetService(__uuidof(IAudioCaptureClient), cap.put_void()))) { if (!quiet) printf("AUDIO: GetService fehlgeschlagen\n"); ac = nullptr; return false; }
        if (devSR != 48000) { printf("AUDIO: Mischrate %d Hz != 48000 -> Ton still\n", devSR); closeClient(); return false; }
        if (FAILED(ac->Start())) { if (!quiet) printf("AUDIO: Start fehlgeschlagen\n"); closeClient(); return false; }
        printf("AUDIO: %s 48000 Hz/2 ch (dev %d ch, %s) -> Opus 128k (WebRTC-tauglich)\n", procMode ? "Prozess-Loopback" : "System-Loopback", devCH, devFloat ? "f32" : "int");
        return true;
    }

    void run() {
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        runInner();
        en = nullptr;
        CoUninitialize();   // frueher fehlte das Gegenstueck zu CoInitializeEx (COM-Leck je Ton-Neustart)
    }
    void runInner() {
        SR = 48000; CH = 2;
        int oerr = 0; OpusEncoder* enc = opus_encoder_create(SR, CH, OPUS_APPLICATION_AUDIO, &oerr);
        if (!enc || oerr != OPUS_OK) { printf("AUDIO: opus_encoder_create Fehler %d -> kein Ton\n", oerr); return; }   // g_audioActive bleibt false -> PMT ohne Opus
        opus_encoder_ctl(enc, OPUS_SET_BITRATE(128000));
        opus_encoder_ctl(enc, OPUS_SET_SIGNAL(OPUS_SIGNAL_MUSIC));
        opus_encoder_ctl(enc, OPUS_SET_VBR(1));

        const int FR = 960;                                   // 20 ms bei 48 kHz = ein Opus-Frame
        const uint64_t tickPerFrame = (uint64_t)FR * 90000 / SR;   // = 1800
        // Latenz-Regelung (Pruefbericht: Latenz wuchs nur, die Notbremse schnitt 0,5 s hart ab).
        // Liefert die Geraeteuhr minimal schneller als die Wall-Clock, waechst der Vorrat. Ab
        // 100 ms Vorrat werden je Opus-Frame 979 statt 960 Samples linear auf 960 gestaucht (2 %
        // schneller, unhoerbar kurz), bis der Vorrat unter 40 ms faellt. Im Normalbetrieb liegt
        // der Vorrat darunter - dort laeuft der unveraenderte 1:1-Weg. Harter Schnitt nur noch
        // als Notfall ab 2 s (z. B. nach einem Systemhaenger), und dann nur auf 100 ms.
        const size_t HIGH = (size_t)SR / 10, LOW = (size_t)SR / 25, EMERG = (size_t)SR * 2, FR_DRAIN = FR + FR / 50;
        bool draining = false;
        // inFrames auf die gemeinsame Epoche synchronisieren: wird die Ton-Aufnahme mitten im
        // Stream neu gestartet (Quellwechsel Monitor<->Fenster), laufen PTS kontinuierlich
        // weiter statt bei 0 zu beginnen - und die due-Schleife holt nichts rueckwirkend auf.
        uint64_t inFrames = (uint64_t)(std::chrono::duration<double>(std::chrono::steady_clock::now() - epoch).count() * SR / FR);
        uint64_t produced = 0; long long captured = 0;
        bool open = openClient(false);
        if (!open) printf("AUDIO: kein Ton-Geraet nutzbar -> Stille, neuer Versuch alle 2 s\n");
        g_audioActive = true;   // Opus laeuft (bei fehlendem Geraet mit Stille) -> PMT darf Opus ankuendigen
        auto nextRetry = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        auto nextDefCheck = std::chrono::steady_clock::now() + std::chrono::seconds(1);

        std::vector<int16_t> pending; pending.reserve(SR);    // s16-Stereo-Vorrat aus WASAPI
        std::vector<opus_int16> frame(FR * CH);
        std::vector<uint8_t> opkt(4000);
        while (!stop) {
            auto now = std::chrono::steady_clock::now();
            // 0) Geraetezustand: Neuaufbau NIE pro Takt, sondern hoechstens alle 2 s (nach Verlust)
            //    bzw. Standardgeraete-Vergleich 1x/s (nur System-Loopback; billiger ID-Vergleich).
            if (!open && now >= nextRetry) {
                open = openClient(true); nextRetry = now + std::chrono::seconds(2);
                if (open) printf("AUDIO: Ton-Geraet wieder verbunden\n");
            }
            if (open && !procMode && now >= nextDefCheck) {
                nextDefCheck = now + std::chrono::seconds(1);
                std::wstring cur = defaultDeviceId();
                if (!cur.empty() && cur != devId) {
                    printf("AUDIO: Standard-Ausgabegeraet gewechselt -> Ton-Client neu\n");
                    open = openClient(true); nextRetry = now + std::chrono::seconds(2);
                    if (!open) printf("AUDIO: neues Geraet (noch) nicht nutzbar -> Stille, neuer Versuch alle 2 s\n");
                }
            }
            // 1) alle bereitliegenden WASAPI-Pakete abholen -> pending (echtes Audio)
            if (open) {
                UINT32 pkt = 0; HRESULT hr = S_OK;
                while (SUCCEEDED(hr = cap->GetNextPacketSize(&pkt)) && pkt > 0) {
                    BYTE* d = nullptr; UINT32 n = 0; DWORD fl = 0; hr = cap->GetBuffer(&d, &n, &fl, nullptr, nullptr); if (FAILED(hr)) break;
                    if (!(fl & AUDCLNT_BUFFERFLAGS_SILENT)) {
                        if (devCH > 2) {   // Mehrkanal: Downmix (s. buildDownmix); Stereo/Mono unten unveraendert
                            for (UINT32 i = 0; i < n; ++i) {
                                float l = 0, r = 0;
                                for (int c = 0; c < devCH; ++c) {
                                    float v = devFloat ? ((const float*)d)[i * devCH + c] : ((const int16_t*)d)[i * devCH + c] / 32768.0f;
                                    l += mixL[c] * v; r += mixR[c] * v;
                                }
                                if (l > 1) l = 1; if (l < -1) l = -1; if (r > 1) r = 1; if (r < -1) r = -1;
                                pending.push_back((int16_t)(l * 32767)); pending.push_back((int16_t)(r * 32767));
                            }
                        }
                        else if (devFloat) { const float* fp = (const float*)d; for (UINT32 i = 0; i < n; ++i) for (int c = 0; c < 2; ++c) { float v = fp[i * devCH + (c < devCH ? c : 0)]; if (v > 1) v = 1; if (v < -1) v = -1; pending.push_back((int16_t)(v * 32767)); } }
                        else { const int16_t* ip = (const int16_t*)d; for (UINT32 i = 0; i < n; ++i) for (int c = 0; c < 2; ++c) pending.push_back(ip[i * devCH + (c < devCH ? c : 0)]); }
                    } else pending.insert(pending.end(), (size_t)n * 2, 0);
                    cap->ReleaseBuffer(n); captured += n;
                }
                if (FAILED(hr)) {   // u. a. AUDCLNT_E_DEVICE_INVALIDATED (Geraet entfernt/umkonfiguriert)
                    printf("AUDIO: Ton-Geraet verloren (hr 0x%08lX) -> Ton-Client neu\n", (unsigned long)hr);
                    open = openClient(true); nextRetry = now + std::chrono::seconds(2);
                    if (!open) printf("AUDIO: kein Ton-Geraet nutzbar -> Stille, neuer Versuch alle 2 s\n");
                }
            }
            // 2) nach Wall-Clock faellige 960-Sample-Frames LUECKENLOS encodieren (Stille auffuellen).
            uint64_t due = (uint64_t)(std::chrono::duration<double>(std::chrono::steady_clock::now() - epoch).count() * SR / FR);
            while (inFrames < due) {
                std::fill(frame.begin(), frame.end(), (opus_int16)0);
                size_t haveFrames = pending.size() / 2;
                if (haveFrames > HIGH) draining = true; else if (haveFrames < LOW) draining = false;
                if (draining && haveFrames >= FR_DRAIN) {
                    // 979 -> 960 Samples linear interpolieren (s. Latenz-Regelung oben)
                    for (int i = 0; i < FR; ++i) {
                        double pos = (double)i * (FR_DRAIN - 1) / (FR - 1); size_t i0 = (size_t)pos; double fr = pos - i0; size_t i1 = i0 + 1 < FR_DRAIN ? i0 + 1 : i0;
                        for (int c = 0; c < 2; ++c) frame[i * 2 + c] = (opus_int16)lrint(pending[i0 * 2 + c] * (1.0 - fr) + pending[i1 * 2 + c] * fr);
                    }
                    pending.erase(pending.begin(), pending.begin() + FR_DRAIN * 2);
                } else {
                    size_t take = haveFrames < (size_t)FR ? haveFrames : (size_t)FR;
                    if (take > 0) { memcpy(frame.data(), pending.data(), take * 2 * sizeof(int16_t)); pending.erase(pending.begin(), pending.begin() + take * 2); }
                }
                g_mic.mischen(frame.data(), FR);   // ohne Mikrofon: Frame bleibt unveraendert
                int len = opus_encode(enc, frame.data(), FR, opkt.data(), (int)opkt.size());
                uint64_t pts = basePts + inFrames * tickPerFrame; inFrames++;
                if (len > 1) {   // >1 = echtes Paket (1 waere ein DTX-Leerpaket)
                    std::vector<uint8_t> ts; ts.reserve(len + 5);
                    ts.push_back(0x7F); ts.push_back(0xE0);   // Opus-Control-Header: 11-bit-Prefix 0x3FF, keine Trims
                    int sz = len; while (sz >= 255) { ts.push_back(0xFF); sz -= 255; } ts.push_back((uint8_t)sz); // Groesse (255er-Kette)
                    ts.insert(ts.end(), opkt.begin(), opkt.begin() + len);
                    push(pts, std::move(ts)); produced++;
                }
            }
            if (pending.size() / 2 > EMERG) pending.erase(pending.begin(), pending.end() - HIGH * 2); // Notbremse (s.o.)
            std::this_thread::sleep_for(std::chrono::milliseconds(4));
        }
        closeClient(); opus_encoder_destroy(enc);
        printf("AUDIO-ENDE: %lld Samples, %llu Opus-Frames\n", captured, (unsigned long long)produced);
    }
};

// =============== HDR: Erkennung + Tonemap-Shader (scRGB FP16 -> SDR BGRA) ===============
// Portiert aus dem C#-Helfer: HDR-Quelle wird als FP16 (scRGB linear) erfasst; ein eigener
// Pixel-Shader komprimiert die Highlights (ACES/Hable/Reinhard/Linear) und skaliert zugleich
// auf die Zielgroesse (der VideoProcessor kann kein FP16). Kurve + Helligkeit live justierbar.
// HDR JE ERFASSTEM MONITOR (Pruefbericht): frueher "irgendein Ausgang des Encoder-Adapters
// ist HDR" - ein HDR-Zweitmonitor machte die SDR-Aufnahme dunkel/verfaelscht, und auf Hybrid-
// Laptops (Bildschirm haengt an der iGPU, Encoder auf der dGPU) griff HDR nie. Jetzt: den
// DXGI-Ausgang suchen, dessen Monitor-Handle (DXGI_OUTPUT_DESC.Monitor) der Quelle entspricht -
// ueber ALLE Adapter. Nicht gefunden -> SDR (bisheriges Standardverhalten).
static bool detectHdrForMonitor(HMONITOR hm) {
    if (!hm) return false;
    winrt::com_ptr<IDXGIFactory1> fac; if (FAILED(CreateDXGIFactory1(winrt::guid_of<IDXGIFactory1>(), fac.put_void()))) return false;
    for (UINT ai = 0; ; ++ai) {
        winrt::com_ptr<IDXGIAdapter1> a; if (fac->EnumAdapters1(ai, a.put()) == DXGI_ERROR_NOT_FOUND) break;
        for (UINT oi = 0; ; ++oi) {
            winrt::com_ptr<IDXGIOutput> o; if (a->EnumOutputs(oi, o.put()) == DXGI_ERROR_NOT_FOUND) break;
            DXGI_OUTPUT_DESC d{}; if (FAILED(o->GetDesc(&d)) || d.Monitor != hm) continue;
            auto o6 = o.try_as<IDXGIOutput6>(); DXGI_OUTPUT_DESC1 d1{};
            return o6 && SUCCEEDED(o6->GetDesc1(&d1)) && d1.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;
        }
    }
    return false;
}
static const char* TONEMAP_HLSL = R"(
cbuffer Params : register(b0) { int uMode; float uExposure; float uP1; float uP2; };
Texture2D tex : register(t0);
SamplerState samp : register(s0);
void vsmain(uint id : SV_VertexID, out float4 pos : SV_Position, out float2 uv : TEXCOORD0) {
    uv = float2((id << 1) & 2, id & 2);
    pos = float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
}
float3 tmACES(float3 x)     { return saturate((x * (2.51 * x + 0.03)) / (x * (2.43 * x + 0.59) + 0.14)); }
float3 hableU(float3 x)     { float A=0.15,B=0.50,C=0.10,D=0.20,E=0.02,F=0.30; return ((x*(A*x+C*B)+D*E)/(x*(A*x+B)+D*F))-E/F; }
float3 tmHable(float3 x)    { return saturate(hableU(x) / hableU(11.2)); }
float3 tmReinhard(float3 x) { float L=4.0; return saturate(x * (1.0 + x/(L*L)) / (1.0 + x)); }
float4 psmain(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target {
    float3 c = max(tex.Sample(samp, uv).rgb, 0.0) * uExposure;
    float3 x;
    if (uMode == 1)      x = tmHable(c);
    else if (uMode == 2) x = tmReinhard(c);
    else if (uMode == 3) x = saturate(c);
    else                 x = tmACES(c);
    x = pow(x, 1.0 / 2.2);
    return float4(x, 1.0);
}
)";
struct TonemapStage {
    winrt::com_ptr<ID3D11VertexShader> vs; winrt::com_ptr<ID3D11PixelShader> ps;
    winrt::com_ptr<ID3D11SamplerState> samp; winrt::com_ptr<ID3D11Texture2D> srcCopy, sdrTex;
    winrt::com_ptr<ID3D11ShaderResourceView> srv; winrt::com_ptr<ID3D11RenderTargetView> rtv; winrt::com_ptr<ID3D11Buffer> cb;
    int W = 0, H = 0, outW = 0, outH = 0, mode = 0, ctlCtr = 0; float exposure = 1.0f;
    int lbX = 0, lbY = 0, lbW = 0, lbH = 0;   // Letterbox-Zielrechteck in sdrTex (Aspect-Erhalt beim Quellwechsel)
    std::wstring ctlPath; uint64_t ctlMtime = ~0ull;

    // Eingangsseite (FP16-Kopie der Quelle) neu aufbauen - beim Start UND bei Quellwechsel/Resize.
    bool reinitInput(ID3D11Device* dev, int w, int h) {
        W = w; H = h; srcCopy = nullptr; srv = nullptr;
        D3D11_TEXTURE2D_DESC td{}; td.Width = W; td.Height = H; td.MipLevels = 1; td.ArraySize = 1; td.Format = DXGI_FORMAT_R16G16B16A16_FLOAT; td.SampleDesc.Count = 1; td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        if (FAILED(dev->CreateTexture2D(&td, nullptr, srcCopy.put()))) return false;
        return SUCCEEDED(dev->CreateShaderResourceView(srcCopy.get(), nullptr, srv.put()));
    }
    void setViewport(int x, int y, int w, int h) { lbX = x; lbY = y; lbW = w; lbH = h; }   // Letterbox-Ziel im sdrTex
    bool init(ID3D11Device* dev, int w, int h, int ow, int oh) {
        outW = ow; outH = oh; lbX = 0; lbY = 0; lbW = ow; lbH = oh;
        winrt::com_ptr<ID3DBlob> vsb, psb, err;
        if (FAILED(D3DCompile(TONEMAP_HLSL, strlen(TONEMAP_HLSL), nullptr, nullptr, nullptr, "vsmain", "vs_5_0", 0, 0, vsb.put(), err.put()))) return false;
        if (FAILED(D3DCompile(TONEMAP_HLSL, strlen(TONEMAP_HLSL), nullptr, nullptr, nullptr, "psmain", "ps_5_0", 0, 0, psb.put(), err.put()))) return false;
        if (FAILED(dev->CreateVertexShader(vsb->GetBufferPointer(), vsb->GetBufferSize(), nullptr, vs.put()))) return false;
        if (FAILED(dev->CreatePixelShader(psb->GetBufferPointer(), psb->GetBufferSize(), nullptr, ps.put()))) return false;
        D3D11_SAMPLER_DESC sd{}; sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR; sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        dev->CreateSamplerState(&sd, samp.put());
        if (!reinitInput(dev, w, h)) return false;
        D3D11_TEXTURE2D_DESC od{}; od.Width = outW; od.Height = outH; od.MipLevels = 1; od.ArraySize = 1; od.Format = DXGI_FORMAT_B8G8R8A8_UNORM; od.SampleDesc.Count = 1; od.Usage = D3D11_USAGE_DEFAULT; od.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        if (FAILED(dev->CreateTexture2D(&od, nullptr, sdrTex.put()))) return false;
        if (FAILED(dev->CreateRenderTargetView(sdrTex.get(), nullptr, rtv.put()))) return false;
        D3D11_BUFFER_DESC bd{}; bd.ByteWidth = 16; bd.Usage = D3D11_USAGE_DYNAMIC; bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER; bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        if (FAILED(dev->CreateBuffer(&bd, nullptr, cb.put()))) return false;
        ctlPath = tempPathW(L"k-toolz-hdr.txt");
        return true;
    }
    void updateBuffer(ID3D11DeviceContext* ctx) {
        D3D11_MAPPED_SUBRESOURCE m; if (SUCCEEDED(ctx->Map(cb.get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
            struct { int mode; float exp; float p1, p2; } p{ mode, exposure, 0, 0 };
            memcpy(m.pData, &p, sizeof(p)); ctx->Unmap(cb.get(), 0);
        }
    }
    // Steuerdatei %TEMP%\k-toolz-hdr.txt ("<mode> <exposure>") live einlesen (alle 15 Frames).
    void readControl(ID3D11DeviceContext* ctx, bool force) {
        if (!force && (++ctlCtr % 15) != 0) return;
        std::string c;
        if (pollCtlFile(ctlPath, ctlMtime, c)) { int m = 0; float e = 1; int n = sscanf_s(c.c_str(), "%d %f", &m, &e); if (n >= 1) mode = m; if (n >= 2 && e > 0.01f && e < 20.0f) exposure = e; printf("HDR-TM mode=%d exp=%.2f\n", mode, exposure); }
        else if (!force) return;
        updateBuffer(ctx);
    }
    // Neuen WGC-Frame uebernehmen (getrennt vom Rendern: beim Frame-Pacing wird der letzte
    // Frame aus srcCopy erneut gerendert, wenn WGC bei ruhigem Bild nichts Neues liefert).
    void update(ID3D11DeviceContext* ctx, ID3D11Texture2D* srcFp16) { ctx->CopyResource(srcCopy.get(), srcFp16); }
    // srcCopy tonemappen + auf Zielgroesse rendern -> sdrTex (BGRA, SDR).
    void render(ID3D11DeviceContext* ctx) {
        readControl(ctx, false);
        ctx->VSSetShader(vs.get(), nullptr, 0); ctx->PSSetShader(ps.get(), nullptr, 0);
        ID3D11ShaderResourceView* s = srv.get(); ctx->PSSetShaderResources(0, 1, &s);
        ID3D11SamplerState* sm = samp.get(); ctx->PSSetSamplers(0, 1, &sm);
        ID3D11Buffer* c = cb.get(); ctx->PSSetConstantBuffers(0, 1, &c);
        ID3D11RenderTargetView* r = rtv.get(); ctx->OMSetRenderTargets(1, &r, nullptr);
        const float black[4] = { 0, 0, 0, 1 }; ctx->ClearRenderTargetView(rtv.get(), black);   // Letterbox-Raender schwarz
        D3D11_VIEWPORT vp{ (float)lbX, (float)lbY, (float)lbW, (float)lbH, 0, 1 }; ctx->RSSetViewports(1, &vp);
        ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ctx->Draw(3, 0);
        ID3D11RenderTargetView* nullr = nullptr; ctx->OMSetRenderTargets(1, &nullr, nullptr); // RTV loesen fuer den folgenden VideoProcessor-Input
    }
};

// =============== Lokale Vorschau: kleines JPEG-Standbild statt WebRTC-Decode ===============
// Die Oberflaeche zeigte die Vorschau bisher als eigene WHEP-Session: WebView2 dekodierte den
// kompletten 4K60-Stream in Hardware - auf einer iGPU 59-60 % der Video-Engine, so viel wie
// der Encoder selbst (gemessen 2026-10-27, Ryzen 7 6800H). Encode + Vorschau-Decode zusammen
// 91 %; ein dritter Verbraucher (YouTube-Decode) kippte den Encoder in AMF_INPUT_FULL.
// Jetzt: der Helfer skaliert die ohnehin vorhandene BGRA-Quelle per VideoProcessor auf
// 640 px Breite (3D-Engine, winzig), liest sie ueber eine Staging-Textur OHNE GPU-Stillstand
// aus (DO_NOT_WAIT, Abholung im naechsten Tick) und schreibt 5x/s ein JPEG atomar nach
// %TEMP%\k-toolz-preview.jpg. Nur solange die Shell Interesse meldet: sie schreibt bei jeder
// Bildabfrage %TEMP%\k-toolz-preview-want.txt; ist die Datei aelter als 3 s, passiert nichts.
struct PreviewSnap {
    winrt::com_ptr<ID3D11VideoProcessorEnumerator> venum; winrt::com_ptr<ID3D11VideoProcessor> vproc;
    winrt::com_ptr<ID3D11VideoProcessorOutputView> outView; winrt::com_ptr<ID3D11Texture2D> smallTex, staging;   // "small" ist ein Win-Makro (s. iconBase64)
    int inW = 0, inH = 0, pw = 0, ph = 0, every = 12; uint64_t tick = 0; bool pending = false;
    std::wstring jpgPath, tmpPath, wantPath; CLSID jpegClsid{}; bool haveClsid = false; ULONG_PTR gdiToken = 0;
    bool wantedCached = false; uint64_t wantCheckTick = 0; uint64_t written = 0;
    ~PreviewSnap() { if (gdiToken) Gdiplus::GdiplusShutdown(gdiToken); }
    // Einmalig: Pfade, GDI+, JPEG-Encoder. fps bestimmt den Takt (5 Bilder/s).
    void setup(int fps) {
        jpgPath = tempPathW(L"k-toolz-preview.jpg"); tmpPath = tempPathW(L"k-toolz-preview.tmp"); wantPath = tempPathW(L"k-toolz-preview-want.txt");
        every = fps / 5 > 0 ? fps / 5 : 1;
        Gdiplus::GdiplusStartupInput gsi; if (Gdiplus::GdiplusStartup(&gdiToken, &gsi, nullptr) != Gdiplus::Ok) gdiToken = 0;
        UINT num = 0, size = 0; Gdiplus::GetImageEncodersSize(&num, &size);
        if (size) { std::vector<uint8_t> buf(size); auto* codecs = (Gdiplus::ImageCodecInfo*)buf.data(); Gdiplus::GetImageEncoders(num, size, codecs);
            for (UINT i = 0; i < num; ++i) if (wcscmp(codecs[i].MimeType, L"image/jpeg") == 0) { jpegClsid = codecs[i].Clsid; haveClsid = true; break; } }
        if (!haveClsid) printf("VORSCHAU: kein JPEG-Encoder (GDI+) - Standbild aus\n");
    }
    // Skalierer fuer die aktuelle Eingangsgroesse (BGRA) aufbauen - beim Start und bei jedem Quellwechsel/Resize.
    bool rebuild(ID3D11Device* dev, ID3D11VideoDevice* vdev, int w, int h, int fps) {
        venum = nullptr; vproc = nullptr; outView = nullptr; smallTex = nullptr; staging = nullptr; pending = false;
        inW = w; inH = h; pw = 640; ph = (w > 0) ? (int)(((long long)pw * h / w)) & ~1 : 360;
        if (w < pw) { pw = w & ~1; ph = h & ~1; }   // kleine Quellen nicht hochskalieren
        if (pw < 2 || ph < 2) return false;
        D3D11_VIDEO_PROCESSOR_CONTENT_DESC cd{}; cd.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE; cd.InputWidth = w; cd.InputHeight = h; cd.OutputWidth = pw; cd.OutputHeight = ph; cd.InputFrameRate = { (UINT)fps, 1 }; cd.OutputFrameRate = { 5, 1 }; cd.Usage = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;
        if (FAILED(vdev->CreateVideoProcessorEnumerator(&cd, venum.put()))) return false;
        if (FAILED(vdev->CreateVideoProcessor(venum.get(), 0, vproc.put()))) return false;
        D3D11_TEXTURE2D_DESC td{}; td.Width = pw; td.Height = ph; td.MipLevels = 1; td.ArraySize = 1; td.Format = DXGI_FORMAT_B8G8R8A8_UNORM; td.SampleDesc.Count = 1; td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_RENDER_TARGET;
        if (FAILED(dev->CreateTexture2D(&td, nullptr, smallTex.put()))) return false;
        td.Usage = D3D11_USAGE_STAGING; td.BindFlags = 0; td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        if (FAILED(dev->CreateTexture2D(&td, nullptr, staging.put()))) return false;
        D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC ovd{}; ovd.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
        return SUCCEEDED(vdev->CreateVideoProcessorOutputView(smallTex.get(), venum.get(), &ovd, outView.put()));
    }
    // Interesse der Shell: want-Datei juenger als 3 s. Nur 1x/s pruefen (Datei-Attribut, kein Lesen).
    bool wanted(int fps) {
        if (wantCheckTick == 0 || tick - wantCheckTick >= (uint64_t)fps) {
            wantCheckTick = tick; wantedCached = false;
            WIN32_FILE_ATTRIBUTE_DATA fa{};
            if (GetFileAttributesExW(wantPath.c_str(), GetFileExInfoStandard, &fa)) {
                FILETIME now; GetSystemTimeAsFileTime(&now);
                uint64_t n = ((uint64_t)now.dwHighDateTime << 32) | now.dwLowDateTime, m = ((uint64_t)fa.ftLastWriteTime.dwHighDateTime << 32) | fa.ftLastWriteTime.dwLowDateTime;
                wantedCached = (n >= m) && (n - m) < 30000000ull;   // 3 s in 100-ns-Einheiten
            }
        }
        return wantedCached;
    }
    // Pro Encode-Tick aufrufen. src = aktuelle BGRA-Quelle in inW x inH.
    void onTick(ID3D11DeviceContext* ctx, ID3D11VideoDevice* vdev, ID3D11VideoContext* vctx, ID3D11Texture2D* src, int fps) {
        tick++;
        if (pending) { pending = false; grab(ctx); }   // Abholung des Bildes vom VORIGEN Tick (GPU ist damit fertig)
        if (!vproc || !haveClsid || (tick % (uint64_t)every) != 0 || !wanted(fps)) return;
        D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC ivd{}; ivd.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
        winrt::com_ptr<ID3D11VideoProcessorInputView> iv; if (FAILED(vdev->CreateVideoProcessorInputView(src, venum.get(), &ivd, iv.put()))) return;
        D3D11_VIDEO_PROCESSOR_STREAM st{}; st.Enable = TRUE; st.pInputSurface = iv.get();
        if (FAILED(vctx->VideoProcessorBlt(vproc.get(), outView.get(), 0, 1, &st))) return;
        ctx->CopyResource(staging.get(), smallTex.get());
        pending = true;
    }
    void grab(ID3D11DeviceContext* ctx) {
        D3D11_MAPPED_SUBRESOURCE m{};
        HRESULT hr = ctx->Map(staging.get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &m);
        if (hr == DXGI_ERROR_WAS_STILL_DRAWING) { pending = true; return; }   // naechster Tick, kein Stillstand
        if (FAILED(hr)) return;
        {
            Gdiplus::Bitmap bmp(pw, ph, (INT)m.RowPitch, PixelFormat32bppRGB, (BYTE*)m.pData);
            IStream* stm = nullptr;
            if (SUCCEEDED(CreateStreamOnHGlobal(nullptr, TRUE, &stm))) {
                ULONG q = 70; Gdiplus::EncoderParameters ep{}; ep.Count = 1; ep.Parameter[0].Guid = Gdiplus::EncoderQuality; ep.Parameter[0].Type = Gdiplus::EncoderParameterValueTypeLong; ep.Parameter[0].NumberOfValues = 1; ep.Parameter[0].Value = &q;
                if (bmp.Save(stm, &jpegClsid, &ep) == Gdiplus::Ok) {
                    STATSTG ss{}; HGLOBAL hg = nullptr;
                    if (SUCCEEDED(stm->Stat(&ss, STATFLAG_NONAME)) && SUCCEEDED(GetHGlobalFromStream(stm, &hg)) && hg) {
                        void* p = GlobalLock(hg);   // GlobalSize() waere die Reservierung, Stat() die echte JPEG-Laenge
                        if (p) { writeAtomic(p, (size_t)ss.cbSize.QuadPart); GlobalUnlock(hg); }
                    }
                }
                stm->Release();
            }
        }
        ctx->Unmap(staging.get(), 0);
    }
    // Erst .tmp schreiben, dann per MoveFileEx ersetzen: die Shell liest nie ein halbes JPEG.
    void writeAtomic(const void* p, size_t n) {
        HANDLE h = CreateFileW(tmpPath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE) return;
        DWORD w = 0; BOOL ok = WriteFile(h, p, (DWORD)n, &w, nullptr); CloseHandle(h);
        if (ok && w == n && MoveFileExW(tmpPath.c_str(), jpgPath.c_str(), MOVEFILE_REPLACE_EXISTING)) {
            if (written++ == 0) printf("VORSCHAU: Standbild %dx%d aktiv (%u Bytes, 5/s)\n", pw, ph, (unsigned)n);
        }
    }
};

// =============== Fensterliste (--list) + HDR-Status (--hdr-check) fuer die UI ===============
// Die Shell ruft "k-toolz-capture --list" und erwartet je sichtbarem Fenster: HWND \t Titel \t
// Icon-PNG-Base64 (UTF-8). Ohne diese Ausgabe bliebe die Fensterauswahl in der App leer.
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
static int pngEncoderClsid(CLSID* clsid) {
    UINT num = 0, size = 0; Gdiplus::GetImageEncodersSize(&num, &size); if (size == 0) return -1;
    std::vector<uint8_t> buf(size); auto* codecs = (Gdiplus::ImageCodecInfo*)buf.data();
    Gdiplus::GetImageEncoders(num, size, codecs);
    for (UINT i = 0; i < num; ++i) if (wcscmp(codecs[i].MimeType, L"image/png") == 0) { *clsid = codecs[i].Clsid; return 0; }
    return -1;
}
static std::string iconBase64(HWND hwnd) {
    HICON hIcon = nullptr; DWORD_PTR r = 0;
    SendMessageTimeoutW(hwnd, WM_GETICON, ICON_BIG, 0, SMTO_ABORTIFHUNG, 200, &r); hIcon = (HICON)r;
    if (!hIcon) { SendMessageTimeoutW(hwnd, WM_GETICON, 2 /*ICON_SMALL2*/, 0, SMTO_ABORTIFHUNG, 200, &r); hIcon = (HICON)r; }
    if (!hIcon) hIcon = (HICON)GetClassLongPtrW(hwnd, GCLP_HICON);
    if (!hIcon) hIcon = (HICON)GetClassLongPtrW(hwnd, GCLP_HICONSM);
    if (!hIcon) return "";
    Gdiplus::Bitmap* ico = Gdiplus::Bitmap::FromHICON(hIcon); if (!ico) return "";
    std::string out;
    Gdiplus::Bitmap sm24(24, 24, PixelFormat32bppARGB);   // Anzeigegroesse -> kleine Base64 ('small' ist ein Win-Makro!)
    { Gdiplus::Graphics g(&sm24); g.SetInterpolationMode(Gdiplus::InterpolationModeHighQualityBicubic); g.DrawImage(ico, 0, 0, 24, 24); }
    CLSID clsid; IStream* stm = nullptr;
    if (pngEncoderClsid(&clsid) == 0 && SUCCEEDED(CreateStreamOnHGlobal(nullptr, TRUE, &stm))) {
        if (sm24.Save(stm, &clsid, nullptr) == Gdiplus::Ok) {
            // Echte PNG-Laenge aus Stat() - GlobalSize() ist die (groessere) Reservierung, die
            // Base64 enthielt dadurch Muellbytes hinter dem PNG (wie bei PreviewSnap::grab).
            STATSTG ss{}; HGLOBAL hg = nullptr;
            if (SUCCEEDED(stm->Stat(&ss, STATFLAG_NONAME)) && SUCCEEDED(GetHGlobalFromStream(stm, &hg)) && hg) {
                SIZE_T sz = (SIZE_T)ss.cbSize.QuadPart; if (sz > GlobalSize(hg)) sz = GlobalSize(hg);
                void* p = GlobalLock(hg); if (p) { out = b64encode((uint8_t*)p, sz); GlobalUnlock(hg); }
            }
        }
        stm->Release();
    }
    delete ico;
    return out;
}
static std::string wideToUtf8(const std::wstring& w) {
    if (w.empty()) return "";
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n, 0); WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), &s[0], n, nullptr, nullptr);
    return s;
}
static int listWindows() {
    Gdiplus::GdiplusStartupInput gsi; ULONG_PTR gtoken = 0; Gdiplus::GdiplusStartup(&gtoken, &gsi, nullptr);
    EnumWindows([](HWND h, LPARAM) -> BOOL {
        if (!IsWindowVisible(h)) return TRUE;
        int len = GetWindowTextLengthW(h); if (len == 0) return TRUE;
        std::wstring title(len + 1, 0); GetWindowTextW(h, &title[0], len + 1); title.resize(wcslen(title.c_str()));
        size_t a = title.find_first_not_of(L" \t\r\n"); if (a == std::wstring::npos) return TRUE;
        title = title.substr(a, title.find_last_not_of(L" \t\r\n") - a + 1);
        // Steuerzeichen (Tab, Zeilenumbruch ...) IM Titel durch Leerzeichen ersetzen: Tab trennt
        // die Felder, Zeilenumbruch die Eintraege - sonst zerbricht das Format in der Shell.
        for (auto& ch : title) if (ch < 0x20 || ch == 0x7F) ch = L' ';
        int cloaked = 0; DwmGetWindowAttribute(h, 14 /*DWMWA_CLOAKED*/, &cloaked, sizeof(cloaked)); if (cloaked) return TRUE;
        std::string line = std::to_string((long long)(intptr_t)h) + "\t" + wideToUtf8(title) + "\t" + iconBase64(h) + "\n";
        fwrite(line.data(), 1, line.size(), stdout);
        return TRUE;
    }, 0);
    Gdiplus::GdiplusShutdown(gtoken);
    return 0;
}
static int hdrCheck() {   // pro Monitor "1" (HDR/PQ aktiv) oder "0"
    winrt::com_ptr<IDXGIFactory1> fac; if (FAILED(CreateDXGIFactory1(winrt::guid_of<IDXGIFactory1>(), fac.put_void()))) return 1;
    for (UINT ai = 0; ; ++ai) {
        winrt::com_ptr<IDXGIAdapter1> a; if (fac->EnumAdapters1(ai, a.put()) == DXGI_ERROR_NOT_FOUND) break;
        for (UINT oi = 0; ; ++oi) {
            winrt::com_ptr<IDXGIOutput> o; if (a->EnumOutputs(oi, o.put()) == DXGI_ERROR_NOT_FOUND) break;
            auto o6 = o.try_as<IDXGIOutput6>(); DXGI_OUTPUT_DESC1 d1{};
            printf("%d\n", (o6 && SUCCEEDED(o6->GetDesc1(&d1)) && d1.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020) ? 1 : 0);
        }
    }
    return 0;
}

// HMONITOR des idx-ten Bildschirms (EnumDisplayMonitors-Reihenfolge - GLEICH wie die
// list-sources-Auswahl in der Shell). Fallback Hauptmonitor, falls idx nicht existiert.
struct MonPick { int want; int cur; HMONITOR hm; };
static BOOL CALLBACK monPickProc(HMONITOR hm, HDC, LPRECT, LPARAM lp) {
    auto* p = (MonPick*)lp; if (p->cur++ == p->want) { p->hm = hm; return FALSE; } return TRUE;
}
static HMONITOR monitorByIndex(int idx) {
    MonPick p{ idx, 0, nullptr };
    EnumDisplayMonitors(nullptr, nullptr, monPickProc, (LPARAM)&p);
    return p.hm ? p.hm : MonitorFromPoint({ 0,0 }, MONITOR_DEFAULTTOPRIMARY);
}
// Dauerhafte Kennung eines Bildschirms (Geraeteschnittstelle, sonst Anzeigename). Der Index taugt nicht
// zum Wiederfinden: nach dem Abstecken ruecken die uebrigen Bildschirme nach.
static std::wstring monitorKennung(HMONITOR hm) {
    MONITORINFOEXW mi{}; mi.cbSize = sizeof(mi);
    if (!hm || !GetMonitorInfoW(hm, &mi)) return L"";
    DISPLAY_DEVICEW dd{}; dd.cb = sizeof(dd);
    if (EnumDisplayDevicesW(mi.szDevice, 0, &dd, EDD_GET_DEVICE_INTERFACE_NAME) && dd.DeviceID[0]) return dd.DeviceID;
    return mi.szDevice;
}
struct MonSuche { const std::wstring* k; HMONITOR hm; };
static BOOL CALLBACK monSucheProc(HMONITOR hm, HDC, LPRECT, LPARAM lp) {
    auto* p = (MonSuche*)lp; if (monitorKennung(hm) == *p->k) { p->hm = hm; return FALSE; } return TRUE;
}
// Merkmale eines Fensters, um es nach einem Neuaufbau durch dasselbe Programm wiederzuerkennen.
static void fensterMerkmale(HWND h, std::wstring& titel, std::wstring& klasse, std::wstring& exe) {
    wchar_t t[256] = {}, k[256] = {}, e[1024] = {}; DWORD pid = 0, n = 1024;
    GetWindowTextW(h, t, 256); GetClassNameW(h, k, 256); GetWindowThreadProcessId(h, &pid);
    if (HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid)) { if (!QueryFullProcessImageNameW(p, 0, e, &n)) e[0] = 0; CloseHandle(p); }
    titel = t; klasse = k; exe = e;
}
// Nur bei voller Uebereinstimmung (Programm, Fensterklasse UND Titel): ein anderes Fenster desselben
// Programms - etwa ein zweites Browserfenster - hat der Nutzer nicht freigegeben.
static HWND fensterWiederfinden(const std::wstring& titel, const std::wstring& klasse, const std::wstring& exe) {
    if (titel.empty() || klasse.empty() || exe.empty()) return nullptr;
    HWND h = nullptr;
    while ((h = FindWindowExW(nullptr, h, klasse.c_str(), titel.c_str())) != nullptr) {
        if (!IsWindowVisible(h)) continue;
        std::wstring t, k, e; fensterMerkmale(h, t, k, e);
        if (t == titel && _wcsicmp(e.c_str(), exe.c_str()) == 0) return h;
    }
    return nullptr;
}
static HMONITOR monitorByKennung(const std::wstring& k) {
    if (k.empty()) return nullptr;
    MonSuche s{ &k, nullptr }; EnumDisplayMonitors(nullptr, nullptr, monSucheProc, (LPARAM)&s); return s.hm;
}
// Exit-Codes (die Shell startet den Helfer nach JEDEM ungewollten Ende neu, s. lumora-shell
// bcNativeExitWatch; ein gewolltes Ende erzwingt sie selbst per TerminateProcess(..., 0)):
//   0 = normales Ende (--frames erreicht bzw. 60 s ohne erstes Bild)
//   1 = WGC/Adapter/Capture-Start fehlgeschlagen   2 = Encoder-Init beim Start fehlgeschlagen
//   3 = Scaler/HDR/Textur-Init beim Start          4 = Grafikgeraet entfernt/zurueckgesetzt (TDR)
//   5 = Video-Pipeline oder Encoder liefert ueber 5 s nur Fehler (HRESULT/Status in Folge)
//   6 = zur Laufzeit kein Encoder mehr lauffaehig (Resize/Quellwechsel)
// 4-6 sind neu (Pruefbericht 05.12.): vorher lief der Helfer in diesen Faellen still ohne Bild
// weiter und wurde nie neu gestartet. Ausbleibende Quell-Frames (ruhiges Bild) zaehlen NIE.
//   7 = unbekannte Angabe auf der Kommandozeile
enum { EXIT_TDR = 4, EXIT_DAUERFEHLER = 5, EXIT_KEIN_ENCODER = 6, EXIT_ARGUMENT = 7 };
int main(int argc, char** argv) {
    setvbuf(stdout, nullptr, _IONBF, 0);
    for (int i = 1; i < argc; ++i) { std::string a = argv[i]; if (a == "--list") return listWindows(); if (a == "--hdr-check") return hdrCheck();
        if (a == "--mic-list") return MicCapture::liste(); if (a == "--mic-test") return MicCapture::test(); if (a == "--mic-selbsttest") return micSelbsttest();
        if (a == "--umrechnen") return umrechnen(argc, argv); }   // OBS-Bild mit kleinerer Bitrate neu kodieren - keine Aufnahme
    int fps = 60, mbit = 20, port = 9998, maxFrames = 0, scaleH = 0, monIdx = 0; std::string host = "127.0.0.1", tsout, encName = "auto", codecName = "auto";
    HWND targetHwnd = nullptr; bool findWindow = false, forceHdr = false; DWORD audioPid = 0;
    int testWegVon = 0, testWegBis = 0;   // Selbsttest: Bildschirm gilt von..bis Sekunde als getrennt
    for (int i = 1; i < argc; ++i) { std::string a = argv[i];
        if (a == "--fps" && i + 1 < argc) fps = atoi(argv[++i]); else if (a == "--bitrate" && i + 1 < argc) mbit = atoi(argv[++i]);
        else if (a == "--mtx-host" && i + 1 < argc) host = argv[++i]; else if (a == "--mtx-port" && i + 1 < argc) port = atoi(argv[++i]);
        else if (a == "--frames" && i + 1 < argc) maxFrames = atoi(argv[++i]); else if (a == "--tsout" && i + 1 < argc) tsout = argv[++i];
        else if (a == "--encoder" && i + 1 < argc) encName = argv[++i];
        else if (a == "--codec" && i + 1 < argc) codecName = argv[++i];   // auto|h264|av1: av1/auto = AV1 zusaetzlich zu H.264 (Doppel-Encode, Fallback pro Zuschauer)
        else if (a == "--hwnd" && i + 1 < argc) targetHwnd = (HWND)(uintptr_t)strtoull(argv[++i], nullptr, 0);
        else if (a == "--window") findWindow = true;
        else if (a == "--scale" && i + 1 < argc) scaleH = atoi(argv[++i]);
        else if (a == "--monitor" && i + 1 < argc) monIdx = atoi(argv[++i]);   // Bildschirm-Index (EnumDisplayMonitors-Reihenfolge wie die UI-Quellenliste)
        else if (a == "--test-monitor-weg" && i + 2 < argc) { testWegVon = atoi(argv[++i]); testWegBis = atoi(argv[++i]); }
        else if (a == "--hdr-force") forceHdr = true;   // Diagnose: HDR-Pfad (FP16+Tonemap) auch ohne aktives HDR erzwingen
        else if (a == "--audio-pid" && i + 1 < argc) { audioPid = (DWORD)strtoul(argv[++i], nullptr, 0); g_withAudio = true; }
        else if (a == "--audio") g_withAudio = true;
        else if (a == "--mic-pruefton") g_mic.pruefton = true;   // Selbsttest: 440 Hz statt der Mikrofondaten
        else if (a == "--audio-nobytes") { g_withAudio = true; g_audioNoBytes = true; }
        // Unbekannte Angabe: NIE ersatzweise den Bildschirm aufnehmen (passiert mit einem neuen Kurzaufruf an einer aelteren Fassung)
        else if (a.rfind("--", 0) == 0) { printf("FEHLER: unbekannte Angabe %s\n", a.c_str()); return EXIT_ARGUMENT; } }
    // Argumente absichern, BEVOR sie irgendwo als Divisor/Modulo dienen. fps==0 (aus
    // "--fps 0", nicht-numerischem atoi oder einem Settings-Fehler in der Shell) liess
    // "frameTick % fps" (weiter unten) hart abstuerzen - eine Stelle war gegen fps==0
    // geschuetzt, die andere nicht. Zentral klemmen statt an jeder Nutzungsstelle einzeln.
    if (fps < 1 || fps > 480) { printf("fps %d ungueltig -> 60\n", fps); fps = 60; }
    if (mbit < 1) { printf("bitrate %d ungueltig -> 20\n", mbit); mbit = 20; }
    if (scaleH < 0) scaleH = 0;   // 0 = keine Skalierung
    if (findWindow && !targetHwnd) { FindCtx fc; fc.self = GetConsoleWindow(); EnumWindows(enumProc, (LPARAM)&fc); targetHwnd = fc.best; }

    winrt::init_apartment(winrt::apartment_type::multi_threaded);
    if (!wg::GraphicsCaptureSession::IsSupported()) { printf("WGC nicht unterstuetzt\n"); return 1; }

    // GPU/Encoder-Auswahl: passenden Adapter finden (NVENC->NVIDIA, AMF->AMD)
    winrt::com_ptr<IDXGIFactory1> fac; CreateDXGIFactory1(winrt::guid_of<IDXGIFactory1>(), fac.put_void());
    winrt::com_ptr<IDXGIAdapter1> nvA, amdA, intelA; for (UINT ai = 0;; ++ai) { winrt::com_ptr<IDXGIAdapter1> a; if (fac->EnumAdapters1(ai, a.put()) == DXGI_ERROR_NOT_FOUND) break; DXGI_ADAPTER_DESC1 d; a->GetDesc1(&d); if (d.VendorId == 0x10DE && !nvA) nvA = a; else if (d.VendorId == 0x1002 && !amdA) amdA = a; else if (d.VendorId == 0x8086 && !intelA) intelA = a; }
    // Encoder-Wahl: explizit oder auto (Vorrang NVIDIA > AMD > Intel).
    bool useQsv = (encName == "qsv") || (encName == "auto" && !nvA && !amdA && intelA);
    bool useAmf = (encName == "amf") || (encName == "auto" && !nvA && amdA);
    winrt::com_ptr<IDXGIAdapter1> pick = useQsv ? intelA : (useAmf ? amdA : nvA);
    if (!pick) { printf("FEHLER: kein passender GPU-Adapter fuer '%s'\n", encName.c_str()); return 1; }

    winrt::com_ptr<ID3D11Device> dev; winrt::com_ptr<ID3D11DeviceContext> ctx; D3D_FEATURE_LEVEL fl;
    if (FAILED(D3D11CreateDevice(pick.get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0, D3D11_SDK_VERSION, dev.put(), &fl, ctx.put()))) { printf("D3D11CreateDevice fehlgeschlagen\n"); return 1; }
    auto dxgiDev = dev.as<IDXGIDevice>(); wg::IDirect3DDevice d3dDevice{ nullptr };
    CreateDirect3D11DeviceFromDXGIDevice(dxgiDev.get(), reinterpret_cast<::IInspectable**>(winrt::put_abi(d3dDevice)));
    auto interop = winrt::get_activation_factory<wg::GraphicsCaptureItem>().as<IGraphicsCaptureItemInterop>();
    auto vdev = dev.as<ID3D11VideoDevice>(); auto vctx = ctx.as<ID3D11VideoContext>();
    // HDR-Quelle -> per FP16 (scRGB linear) erfassen und im eigenen Shader tonemappen (VP kann kein FP16).
    // hdr/capFmt gelten je ERFASSTER Quelle und werden in setupSource bei jedem Quellwechsel neu
    // bewertet (detectHdrForMonitor auf den Monitor der Quelle, s. dort).
    bool hdr = forceHdr;
    auto capFmt = wg::DirectXPixelFormat::B8G8R8A8UIntNormalized;
    // Gelben WGC-Aufnahme-Rahmen abschalten (einmalig; gilt fuer alle folgenden Sessions).
    try { wg::GraphicsCaptureAccess::RequestAccessAsync(wg::GraphicsCaptureAccessKind::Borderless).get(); } catch (...) {}

    auto newEncoder = [&]() -> Encoder* { return useQsv ? (Encoder*)new QsvEncoder() : (useAmf ? (Encoder*)new AmfEncoder() : (Encoder*)new NvencEncoder()); };
    // OBERGRENZE DER AUSGABEGROESSE (Pruefbericht): ein 5120x1440-Monitor ohne Skalierung liess
    // den H.264-Encoder scheitern -> Exit 2 -> endlose Neustart-Schleife. Grenze vom Treiber
    // (NVENC: NV_ENC_CAPS_WIDTH_MAX/HEIGHT_MAX, AMF: AMFIOCaps::GetWidth/HeightRange); ohne
    // Abfragemoeglichkeit (QSV) 4096x4096 = H.264-Grenze von NVENC und Intel laut Hersteller-
    // Doku. Uebliche Aufloesungen (1080p, 1440p, 3840x2160) liegen darunter und bleiben unberuehrt.
    int maxEncW = 4096, maxEncH = 4096;
    { Encoder* q = newEncoder(); int mw = 0, mh = 0;
      if (q->maxSize(dev.get(), mw, mh)) { maxEncW = mw; maxEncH = mh; printf("Encoder-Grenze H.264: %dx%d (laut Treiber)\n", maxEncW, maxEncH); }
      delete q; }

    // ======= DYNAMISCHE QUELLE: Capture-Seite ist zur Laufzeit austauschbar =======
    // Encoder, Muxer, Zeitachse, Ton und UDP laufen beim Quellwechsel/Resize WEITER -
    // nur Capture-Item/FramePool/Scaler werden neu aufgebaut. Fuer den Zuschauer ist
    // ein Wechsel damit ein nahtloser Schnitt (kein Reconnect, kein Freeze).
    wg::GraphicsCaptureItem item{ nullptr };
    wg::Direct3D11CaptureFramePool framePool{ nullptr };
    wg::GraphicsCaptureSession session{ nullptr };
    // GraphicsCaptureItem.Closed (Fenster geschlossen, Monitor abgesteckt): der Handler laeuft
    // auf einem fremden Thread und setzt nur die Generation; die Hauptschleife faellt dann auf
    // den Monitor zurueck. Die Generation verhindert, dass ein spaetes Closed der VORIGEN
    // Quelle die aktuelle umschaltet.
    wg::GraphicsCaptureItem::Closed_revoker closedRev; std::atomic<int> closedGen{ -1 }; int srcGen = 0;
    winrt::com_ptr<ID3D11VideoProcessorEnumerator> venum; winrt::com_ptr<ID3D11VideoProcessor> vproc;
    winrt::com_ptr<ID3D11VideoProcessorOutputView> outView; winrt::com_ptr<ID3D11Texture2D> nv12, bgraIn;
    TonemapStage tonemap; bool tonemapReady = false;
    PreviewSnap preview; preview.setup(fps);   // lokale Vorschau als JPEG-Standbild (s. struct PreviewSnap)
    HWND curHwnd = nullptr; int W = 0, H = 0, outW = 0, outH = 0;
    std::wstring monKennung;        // aktuell aufgenommener Bildschirm
    HMONITOR monSoll = nullptr;     // gesetzt: genau diesen Bildschirm aufnehmen (Rueckkehr), sonst per Index
    bool monWeg = false;            // Bildschirm getrennt: Schwarzbild, warten bis er wiederkommt
    bool fensterWeg = false;        // Fenster geschlossen: Schwarzbild, bis der Nutzer eine Quelle waehlt
    std::wstring fTitel, fKlasse, fExe;   // Merkmale des aufgenommenen Fensters (Titel wird laufend nachgefuehrt)
    // Eingangstextur wurde leer neu angelegt, die Quelle laeuft aber weiter. WGC liefert nur bei
    // Bildaenderung - ein stehendes Bild bliebe fuer die Zuschauer schwarz. Eine neue Sitzung liefert
    // immer ein erstes Bild; die Hauptschleife stoesst sie an.
    bool bildNeuHolen = false;

    // Scaler-Kette (VideoProcessor + Eingangstexturen) fuer die AKTUELLE Quellgroesse W x H
    // aufbauen; Ausgabe bleibt konstant outW x outH. Letterbox erhaelt das Seitenverhaeltnis.
    auto rebuildScaler = [&]() -> bool {
        int lw = outW, lh = W ? (int)(((long long)outW * H / W)) & ~1 : outH;
        if (lh > outH) { lh = outH; lw = H ? (int)(((long long)outH * W / H)) & ~1 : outW; }
        int lx = ((outW - lw) / 2) & ~1, ly = ((outH - lh) / 2) & ~1;
        venum = nullptr; vproc = nullptr; outView = nullptr; bgraIn = nullptr;
        // Bei HDR liefert der Tonemap-Shader BGRA-SDR bereits in Zielgroesse (inkl. Letterbox) -> VP nur BGRA->NV12 1:1.
        D3D11_VIDEO_PROCESSOR_CONTENT_DESC cd{}; cd.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE; cd.InputWidth = hdr ? outW : W; cd.InputHeight = hdr ? outH : H; cd.OutputWidth = outW; cd.OutputHeight = outH; cd.InputFrameRate = { (UINT)fps,1 }; cd.OutputFrameRate = { (UINT)fps,1 }; cd.Usage = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;
        if (FAILED(vdev->CreateVideoProcessorEnumerator(&cd, venum.put()))) return false;
        if (FAILED(vdev->CreateVideoProcessor(venum.get(), 0, vproc.put()))) return false;
        D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC ovd{}; ovd.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
        if (FAILED(vdev->CreateVideoProcessorOutputView(nv12.get(), venum.get(), &ovd, outView.put()))) return false;
        if (hdr) {
            if (!tonemap.reinitInput(dev.get(), W, H)) return false;
            tonemap.setViewport(lx, ly, lw, lh);
        } else {
            // Eigene BGRA-Textur EXAKT in FramePool-Groesse (CopyResource braucht identische Masse).
            D3D11_TEXTURE2D_DESC bd{}; bd.Width = W; bd.Height = H; bd.MipLevels = 1; bd.ArraySize = 1; bd.Format = DXGI_FORMAT_B8G8R8A8_UNORM; bd.SampleDesc.Count = 1; bd.Usage = D3D11_USAGE_DEFAULT; bd.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
            if (FAILED(dev->CreateTexture2D(&bd, nullptr, bgraIn.put()))) return false;
            // Letterbox im VP: Quelle aspect-erhaltend in outW x outH, Raender schwarz.
            RECT dr{ lx, ly, lx + lw, ly + lh };
            vctx->VideoProcessorSetStreamDestRect(vproc.get(), 0, TRUE, &dr);
            D3D11_VIDEO_COLOR black{}; black.RGBA = { 0, 0, 0, 1 };
            vctx->VideoProcessorSetOutputBackgroundColor(vproc.get(), FALSE, &black);
        }
        printf("SOURCE: %dx%d -> %dx%d (Bild %dx%d @ %d,%d)\n", W, H, outW, outH, lw, lh, lx, ly);
        // Vorschau-Skalierer auf dieselbe BGRA-Quelle wie der Haupt-VP (HDR: sdrTex in outW x outH, sonst bgraIn in W x H).
        if (!preview.rebuild(dev.get(), vdev.get(), hdr ? outW : W, hdr ? outH : H, fps)) printf("VORSCHAU: Skalierer-Init fehlgeschlagen - Standbild aus\n");
        return true;
    };
    // Capture-Quelle (Monitor oder Fenster) neu aufsetzen. initial=true beim Programmstart.
    // TRANSAKTIONAL (Pruefbericht): neue Quelle komplett aufbauen, ERST danach die alte schliessen.
    // Frueher wurden Session/FramePool vorab geschlossen; scheiterte der neue Aufbau (oder warf
    // eine WinRT-Methode), lief die Hauptschleife mit einem Null-FramePool weiter -> Absturz.
    // Alle WinRT-Aufrufe stehen in try/catch(winrt::hresult_error); bei Fehlschlag bleibt die
    // bisherige Quelle unveraendert aktiv.
    auto setupSource = [&](HWND hw, bool initial) -> bool {
        wg::GraphicsCaptureItem nItem{ nullptr }; HMONITOR hmon = nullptr;
        wg::Direct3D11CaptureFramePool nPool{ nullptr }; wg::GraphicsCaptureSession nSess{ nullptr };
        wg::SizeInt32 s2{};
        try {
            if (hw) {
                if (FAILED(interop->CreateForWindow(hw, winrt::guid_of<wg::GraphicsCaptureItem>(), winrt::put_abi(nItem))) || !nItem) { printf("SOURCE: Fenster-Capture fehlgeschlagen (HWND ungueltig?)\n"); return false; }
                hmon = MonitorFromWindow(hw, MONITOR_DEFAULTTONEAREST);
            } else {
                hmon = monSoll ? monSoll : monitorByIndex(monIdx);   // gewaehlter Bildschirm (nicht mehr fest Hauptmonitor)
                if (FAILED(interop->CreateForMonitor(hmon, winrt::guid_of<wg::GraphicsCaptureItem>(), winrt::put_abi(nItem))) || !nItem) { printf("SOURCE: Monitor-Capture fehlgeschlagen\n"); return false; }
            }
            s2 = nItem.Size();
        } catch (winrt::hresult_error const& e) { printf("SOURCE: Capture-Item fehlgeschlagen (0x%08X)\n", (unsigned)e.code()); return false; }
        // HDR je erfasstem Monitor (Fenster: Monitor, auf dem das Fenster ueberwiegend liegt).
        bool nHdr = forceHdr || detectHdrForMonitor(hmon);
        auto nFmt = nHdr ? wg::DirectXPixelFormat::R16G16B16A16Float : wg::DirectXPixelFormat::B8G8R8A8UIntNormalized;
        // War das Fenster MINIMIERT, liefert WGC hier eine falsche Platzhaltergroesse (real
        // 219x30 statt der echten Fensterinhaltsgroesse) - outW/outH werden aus GENAU DIESER
        // ersten Groesse fuer die ganze Session fest verdrahtet (rebuildScaler passt bei einem
        // spaeteren "Groessenwechsel" nur die Letterbox INNERHALB von outW/outH an, der Encoder
        // selbst bleibt auf der falschen Aufloesung stehen - real reproduziert: Firefox minimiert
        // vor Stream-Start -> Stream haengt dauerhaft in winzigem 1046x144-Letterbox fest).
        // Fix OHNE das Fenster anzufassen (kein ShowWindow/SetWindowPos - das Fenster bleibt
        // exakt wie der Nutzer es hingelegt hat): GetWindowPlacement liefert die "normale"
        // (wiederhergestellte) Groesse auch waehrend das Fenster minimiert bleibt - damit outW/
        // outH korrekt vorbelegen. (Bild liefert WGC fuer ein minimiertes Fenster trotzdem nicht,
        // s. "KEIN BILD VON DER QUELLE" unten.)
        if (hw && IsIconic(hw)) {
            WINDOWPLACEMENT wp{ sizeof(wp) };
            if (GetWindowPlacement(hw, &wp)) {
                int nw = wp.rcNormalPosition.right - wp.rcNormalPosition.left;
                int nh = wp.rcNormalPosition.bottom - wp.rcNormalPosition.top;
                if (nw > 0 && nh > 0) { s2.Width = nw; s2.Height = nh; }
            }
        }
        try {
            nPool = wg::Direct3D11CaptureFramePool::CreateFreeThreaded(d3dDevice, nFmt, 3, s2);
            nSess = nPool.CreateCaptureSession(nItem);
            try { nSess.IsBorderRequired(false); } catch (...) {}
        } catch (winrt::hresult_error const& e) {
            printf("SOURCE: FramePool/Session fehlgeschlagen (0x%08X)\n", (unsigned)e.code());
            if (nPool) { try { nPool.Close(); } catch (...) {} }
            return false;
        }
        int oW = W, oH = H; bool oHdr = hdr; auto oFmt = capFmt;
        W = s2.Width; H = s2.Height; hdr = nHdr; capFmt = nFmt;
        auto rollback = [&]() {
            W = oW; H = oH; hdr = oHdr; capFmt = oFmt;
            if (!initial) { rebuildScaler(); bildNeuHolen = true; }   // Scaler wieder auf die weiterlaufende alte Quelle
            try { nSess.Close(); } catch (...) {}
            try { nPool.Close(); } catch (...) {}
        };
        if (!initial) {   // beim Start folgt rebuildScaler nach outW/outH-Berechnung
            bool ok = true;
            // Tonemap-Stufe neu, wenn sie fehlt oder noch in einer alten Ausgabegroesse steht (SDR->HDR-Wechsel nach Resize)
            if (hdr && (!tonemapReady || tonemap.outW != outW || tonemap.outH != outH)) { ok = tonemap.init(dev.get(), W, H, outW, outH); if (ok) { tonemap.readControl(ctx.get(), true); tonemapReady = true; } }
            if (ok) ok = rebuildScaler();
            if (!ok) { printf("SOURCE: Scaler fuer neue Quelle fehlgeschlagen\n"); rollback(); return false; }
        }
        try { nSess.StartCapture(); }
        catch (winrt::hresult_error const& e) { printf("SOURCE: StartCapture fehlgeschlagen (0x%08X)\n", (unsigned)e.code()); rollback(); return false; }
        // Erfolg: jetzt erst die alte Quelle schliessen und umhaengen.
        closedRev.revoke();
        if (session) { try { session.Close(); } catch (...) {} }
        if (framePool) { try { framePool.Close(); } catch (...) {} }
        item = nItem; framePool = nPool; session = nSess; curHwnd = hw;
        bildNeuHolen = false; monWeg = false; fensterWeg = false;
        if (hw) fensterMerkmale(hw, fTitel, fKlasse, fExe);
        if (!hw) monKennung = monitorKennung(hmon);
        int gen = ++srcGen;
        try { closedRev = item.Closed(winrt::auto_revoke, [&closedGen, gen](auto&&, auto&&) { closedGen = gen; }); } catch (...) {}
        if (hw) { wchar_t t[128] = {}; GetWindowTextW(hw, t, 127); printf("Quelle: Fenster \"%ls\"\n", t); }
        else printf("Quelle: Bildschirm %d\n", monIdx);
        if (!initial && hdr != oHdr) printf("HDR: neue Quelle ist %s -> %s\n", hdr ? "HDR" : "SDR", hdr ? "HDR->SDR (Tonemap)" : "SDR-Pfad");
        return true;
    };

    // Zielaufloesung aus einer Quellgroesse ableiten (--scale N = Hoehe, gerade Kanten) +
    // Mindest-Encodergroesse (HW-Encoder scheitern an winzigen Quellen, s.u.). Eigene Funktion,
    // weil sowohl der Start als auch ein spaeterer Resize-Neuaufbau (s.u.) sie brauchen.
    auto computeOutSize = [&](int w, int h, int& ow, int& oh) {
        ow = w & ~1; oh = h & ~1;
        if (scaleH > 0 && scaleH < h) { oh = scaleH & ~1; ow = ((w * oh / h) + 1) & ~1; }
        // Obergrenze (s. maxEncW oben): seitenverhaeltnis-erhaltend verkleinern, abrunden.
        if (ow > maxEncW || oh > maxEncH) {
            double sc = (double)maxEncW / ow; double sy = (double)maxEncH / oh; if (sy < sc) sc = sy;
            int nw = ((int)(ow * sc)) & ~1, nh = ((int)(oh * sc)) & ~1;
            printf("HINWEIS: Ausgabe %dx%d -> %dx%d (Encoder-Grenze %dx%d)\n", ow, oh, nw, nh, maxEncW, maxEncH);
            ow = nw; oh = nh;
        }
        // Mindest-Encodergroesse: HW-Encoder (AMF/QSV, teils NVENC) scheitern an winzigen Quellen -
        // ein 218x28-Fenster loeste auf AMD/Intel "Encoder-Init fehlgeschlagen" + Restart-Schleife
        // aus (mtx-Timeout). Ausgabe seitenverhaeltnis-erhaltend auf ein gueltiges Minimum ziehen
        // (kein Verzerren; bei normalem Seitenverhaeltnis fuellt die Quelle den Rahmen randlos).
        const int MIN_W = 256, MIN_H = 144;
        if (ow < MIN_W || oh < MIN_H) {
            double sc = (double)MIN_W / (ow > 0 ? ow : 1); double sy = (double)MIN_H / (oh > 0 ? oh : 1); if (sy > sc) sc = sy;
            ow = ((int)(ow * sc + 0.5)) & ~1; oh = ((int)(oh * sc + 0.5)) & ~1;
            if (ow < MIN_W) ow = MIN_W; if (oh < MIN_H) oh = MIN_H;   // Rundungs-Rest
            if (ow > maxEncW) ow = maxEncW & ~1; if (oh > maxEncH) oh = maxEncH & ~1;   // extremes Seitenverhaeltnis: Grenze hat Vorrang
            printf("HINWEIS: Quelle %dx%d zu klein -> Ausgabe %dx%d (Encoder-Mindestgroesse)\n", w, h, ow, oh);
        }
    };
    auto createNv12 = [&]() -> bool {
        nv12 = nullptr;
        D3D11_TEXTURE2D_DESC nd{}; nd.Width = outW; nd.Height = outH; nd.MipLevels = 1; nd.ArraySize = 1; nd.Format = DXGI_FORMAT_NV12; nd.SampleDesc.Count = 1; nd.Usage = D3D11_USAGE_DEFAULT; nd.BindFlags = D3D11_BIND_RENDER_TARGET;
        return SUCCEEDED(dev->CreateTexture2D(&nd, nullptr, nv12.put()));
    };

    // Neustart des Helfers, waehrend das Fenster schon zu ist: schwarz weiterlaufen statt abzubrechen
    const bool startOhneFenster = targetHwnd && !IsWindow(targetHwnd);
    if (startOhneFenster) { W = 1920; H = 1080; curHwnd = targetHwnd; }
    else if (!setupSource(targetHwnd, true)) { printf("FEHLER: Capture-Start fehlgeschlagen\n"); return 1; }
    computeOutSize(W, H, outW, outH);
    if (!createNv12()) { printf("FEHLER: NV12-Textur %dx%d fehlgeschlagen\n", outW, outH); return 3; }
    if (hdr) { if (!tonemap.init(dev.get(), W, H, outW, outH)) { printf("FEHLER: HDR-Tonemap-Init fehlgeschlagen\n"); return 3; } tonemap.readControl(ctx.get(), true); tonemapReady = true; }
    if (!rebuildScaler()) { printf("FEHLER: Scaler-Init fehlgeschlagen\n"); return 3; }

    // AV1 bekommt die EINGESTELLTE Bitrate, nicht mehr die halbe. Die alte Halbierung
    // unterstellte die aus Software-Encodern bekannte ~50%-Ersparnis; beim Echtzeit-
    // Encoding auf der GPU sind es real eher 20-30%, bei schnellem Material (Rennspiel)
    // noch weniger. Sie deckelte AV1 zudem unbeabsichtigt bei 25 Mbit, weil die Auswahl
    // bei 50 endet. Wer sparen will, waehlt jetzt bewusst einen kleineren Wert.
    auto av1Kbit = [&](int kbit) { return kbit < 500 ? 500 : kbit; };
    Encoder* encoder = nullptr;      // H.264 (PID_VIDEO) - bedarfsgesteuert, aber Warm-Default
    Encoder* encoderAv1 = nullptr;   // AV1 (PID_VIDEO_AV1) - nur wenn ein AV1-Zuschauer verbunden ist
    // Bedarfsgesteuertes Encoding: Der Relay meldet der Shell, welche Codecs die aktuellen
    // Zuschauer brauchen; die Shell schreibt die Zielmenge nach %TEMP%\k-toolz-codec.txt.
    // Doppel-Encode (H.264 + AV1) laeuft nur im echten Mischfall. av1Capable = HW kann AV1
    // ueberhaupt (NVENC ab RTX 40, AMF ab RX 7000, QSV ab Arc/Xe) - sonst bleibt es bei H.264.
    bool av1Capable = false;
    { Encoder* probe = newEncoder();   // einmalige Faehigkeitspruefung: AV1-Init versuchen
      if (probe->init(dev.get(), outW, outH, fps, (mbit + 1) / 2 > 0 ? (mbit + 1) / 2 : 1, true)) { av1Capable = true; delete probe; }
      else { delete probe; if (codecName == "av1") printf("HINWEIS: AV1 angefordert, aber Encoder ohne AV1-Support -> nur H.264\n"); } }
    // Soll-Menge (zuletzt angefordert, nach Faehigkeits-Filter). Weicht die Ist-Menge ab (Aufbau
    // gescheitert, z. B. NVENC-Sitzungslimit), versucht die Hauptschleife es mit wachsendem
    // Abstand erneut (5 s, 10 s ... max. 60 s) - nie pro Takt.
    bool wantedH264 = true, wantedAv1 = false; int retrySec = 5; auto nextEncRetry = std::chrono::steady_clock::now();
    // Encoder-Menge auf einen Sollzustand bringen (zwischen zwei Frames aufgerufen -> sicher).
    // curKbit traegt die aktuelle Bitrate; wird weiter unten initialisiert - hier lokal gehalten.
    auto reconcile = [&](bool wantH264, bool wantAv1, int kbit) {
        // REIHENFOLGE ENTSCHEIDEND (Blackout-Bug, real auf AMD ohne AV1-Support): erst die
        // Faehigkeit anwenden, DANN die "nie beide aus"-Sicherung. Andersherum passierte bei
        // codec-bedarf "av1" auf av1Capable=false-Hardware: Sicherung sah wantAv1=true und
        // griff nicht, danach strich der Faehigkeits-Filter AV1 -> BEIDE Encoder aus, der
        // Helfer lief leer weiter (Frames-live-Zaehler ohne Codec-Label, nur noch Ton im TS,
        // vAU-Zaehler im Relay eingefroren - Log-belegt 2026-07-23 10:36).
        if (!av1Capable) wantAv1 = false;
        if (!wantH264 && !wantAv1) wantH264 = true;   // Sicherung: nie beide aus
        if (wantH264 != wantedH264 || wantAv1 != wantedAv1) retrySec = 5;   // neue Soll-Menge: Nachversuch-Abstand zuruecksetzen
        wantedH264 = wantH264; wantedAv1 = wantAv1;
        // ERST aufbauen, DANN abbauen (Pruefbericht): frueher wurde AV1 auch dann abgebaut, wenn
        // der Aufbau von H.264 gerade gescheitert war (NVENC-Sitzungslimit, z. B. OBS parallel) -
        // danach lief gar kein Video mehr, der Prozess blieb trotzdem aktiv.
        if (wantH264 && !encoder) { Encoder* e = newEncoder(); if (e->init(dev.get(), outW, outH, fps, kbit / 1000 > 0 ? kbit / 1000 : 1)) { encoder = e; printf("codec: H.264 dazu\n"); } else { delete e; printf("codec: H.264-Aufbau fehlgeschlagen\n"); } }
        if (wantAv1 && !encoderAv1) { Encoder* e = newEncoder(); int am = av1Kbit(kbit) / 1000; if (am < 1) am = 1; if (e->init(dev.get(), outW, outH, fps, am, true)) { encoderAv1 = e; printf("codec: AV1 dazu\n"); } else { delete e; printf("codec: AV1-Aufbau fehlgeschlagen\n"); } }
        // Abbau nur, wenn danach noch ein anderer Encoder laeuft (sonst den vorhandenen behalten).
        if (!wantH264 && encoder) { if (encoderAv1) { delete encoder; encoder = nullptr; printf("codec: H.264 weg\n"); } else printf("codec: H.264 bleibt (AV1 nicht verfuegbar)\n"); }
        if (!wantAv1 && encoderAv1) { if (encoder) { delete encoderAv1; encoderAv1 = nullptr; printf("codec: AV1 weg\n"); } else printf("codec: AV1 bleibt (H.264 nicht verfuegbar)\n"); }
        // Flags aus der TATSAECHLICHEN Encoder-Praesenz ableiten (nicht nur bei Uebergaengen) -
        // sonst bleibt g_h264 auf dem Startwert true, obwohl gar kein H.264-Encoder existiert.
        g_h264 = (encoder != nullptr); g_av1 = (encoderAv1 != nullptr);
        if ((!wantH264 || encoder) && (!wantAv1 || encoderAv1)) retrySec = 5;   // Soll erreicht
        nextEncRetry = std::chrono::steady_clock::now() + std::chrono::seconds(retrySec);
    };
    // Startmenge: aus k-toolz-codec.txt, falls die Shell sie schon geschrieben hat; sonst aus
    // --codec (Standalone-Test: auto/av1 -> beide, h264 -> nur H.264). H.264 immer warm.
    std::wstring codecPath = tempPathW(L"k-toolz-codec.txt");
    bool wantH264 = true, wantAv1 = (codecName == "av1" || codecName == "auto") && av1Capable;
    { uint64_t mt0 = 0; std::string cs; if (pollCtlFile(codecPath, mt0, cs)) { wantH264 = cs.find("h264") != std::string::npos; wantAv1 = av1Capable && cs.find("av1") != std::string::npos; if (!wantH264 && !wantAv1) wantH264 = true; } }
    reconcile(wantH264, wantAv1, mbit * 1000);
    if (!encoder && !encoderAv1) { printf("FEHLER: Encoder-Init fehlgeschlagen\n"); return 2; }
    printf("codec=%s\n", av1Capable ? "av1" : "h264");   // Faehigkeit fuer die Shell (Status/OSD)
    uint64_t codecMtime = 0;

    WSADATA wsa; WSAStartup(MAKEWORD(2, 2), &wsa); SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    sockaddr_in dst{}; dst.sin_family = AF_INET; dst.sin_port = htons((u_short)port); inet_pton(AF_INET, host.c_str(), &dst.sin_addr);
    DXGI_ADAPTER_DESC1 gd; pick->GetDesc1(&gd);
    printf("k-toolz-capture: Aufnahme %dx%d -> Ausgabe %dx%d @ %dfps, %d Mbit | %s | Encoder %s auf %ls -> mediamtx %s:%d (ohne FFmpeg)\n", W, H, outW, outH, fps, mbit, hdr ? "HDR->SDR (Tonemap)" : "SDR", encoder ? encoder->name() : (encoderAv1 ? encoderAv1->name() : "-"), gd.Description, host.c_str(), port);

    static const uint8_t AUD[6] = { 0,0,0,1, 0x09, 0xF0 };
    FILE* tsf = nullptr; if (!tsout.empty()) fopen_s(&tsf, tsout.c_str(), "wb");
    const uint64_t basePts = 90000;                            // 1 s Vorlauf, gemeinsame Zeitbasis fuer Bild + Ton
    // Live-Bitrate: die Shell schreibt die Ziel-kbit in %TEMP%\k-toolz-bitrate.txt; der Helfer stellt
    // den Encoder ohne Neustart um (nahtlos, kein Stream-Abriss bei adaptiver Bitrate).
    std::wstring brPath = tempPathW(L"k-toolz-bitrate.txt");
    uint64_t brMtime = ~0ull; int curKbit = mbit * 1000;
    uint64_t inFrame = 0, outFrame = 0, frameTick = 0; auto t0 = std::chrono::steady_clock::now();
    // Ton als Pointer: beim Quellwechsel (Monitor<->Fenster) wird die Aufnahme-Seite neu
    // gestartet (System- vs. Prozess-Loopback); die PTS laufen dank Epoch-Sync nahtlos weiter.
    AudioCapture* audio = new AudioCapture();
    auto audioPidFor = [&](HWND hw) -> DWORD { if (audioPid) return audioPid; DWORD p = 0; if (hw) GetWindowThreadProcessId(hw, &p); return p; };
    if (g_withAudio) {
        g_mic.start();
        audio->targetPid = audioPidFor(targetHwnd);   // Fenster-Modus: nur der Ton dieses Prozesses
        audio->start(t0, basePts);
        // Auf die erste Ton-Probe warten, BEVOR wir Video-Pakete senden: sonst sieht mediamtx
        // anfangs nur Video, puffert den deklarierten (noch leeren) Ton-Track und sprengt sein
        // Limit ("max recorded size exceeded"). Timeout, falls kein Audiogeraet. Bild und Ton
        // teilen dieselbe Epoche t0 -> der Warte-Versatz steckt in beiden PTS, bleibt synchron.
        for (int w = 0; w < 400 && audio->empty(); ++w) std::this_thread::sleep_for(std::chrono::milliseconds(10));
        if (audio->empty()) printf("AUDIO: keine Ton-Probe nach 4s - starte trotzdem (Stream evtl. ohne Ton)\n");
    }
    // Quellwechsel-Steuerdatei: "monitor" oder "hwnd <id>". Beim Start nur den Stand merken
    // (NICHT anwenden - ein alter Eintrag darf die per Argument gewaehlte Quelle nicht kippen).
    std::wstring srcPath = tempPathW(L"k-toolz-source.txt");
    uint64_t srcMtime = fileMtime(srcPath);
    // Deutliche Groessenaenderung (z.B. kleines Video -> Vollbild, oder ein minimiert
    // gestartetes Fenster wird nachtraeglich wiederhergestellt): rebuildScaler() passt
    // nur die Letterbox INNERHALB der bestehenden outW/outH an - der Encoder selbst bliebe
    // auf der ALTEN Aufloesung stehen (dauerhaft unscharf/falsch, s. Audit-Befund im
    // FFmpeg-Pfad, main.js bcStartWindowCapture). Dort loest man das durch einen kompletten
    // Prozess-Neustart bei Flaechenverhaeltnis >=1.5x/<=0.67x, 3s stabil; hier (ein einziger
    // Prozess, kein Neustart moeglich) stattdessen Encoder+D3D11-Pipeline in-process neu
    // aufsetzen, sobald diese Bedingung erfuellt ist.
    int srcBaseW = W, srcBaseH = H;   // Quellgroesse, aus der die AKTUELLEN outW/outH/der Encoder stammen
    bool resizePending = false; std::chrono::steady_clock::time_point resizePendingAt;
    int exitCode = 0;
    auto fatal = [&](int code, const char* what, HRESULT hr) {
        printf("FEHLER: %s (0x%08lX) -> Prozessende mit Code %d (Shell startet neu)\n", what, (unsigned long)hr, code);
        exitCode = code;
    };
    // Grafiktreiber-Reset/Geraeteverlust (TDR): GetDeviceRemovedReason ist im Normalbetrieb S_OK.
    auto deviceGone = [&](HRESULT hr) -> bool {
        HRESULT rr = dev->GetDeviceRemovedReason();
        if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET || FAILED(rr)) { fatal(EXIT_TDR, "Grafikgeraet entfernt/zurueckgesetzt", FAILED(rr) ? rr : hr); return true; }
        return false;
    };
    // Encoder+D3D11-Pipeline in neuer Ausgabegroesse aufsetzen (Resize UND Quellwechsel).
    // Scheitert die neue Groesse, zurueck auf die bisherige; scheitert auch das -> false.
    auto reinitPipeline = [&](int nW, int nH) -> bool {
        bool hadH264 = (encoder != nullptr), hadAv1 = (encoderAv1 != nullptr);
        if (!hadH264 && !hadAv1) { hadH264 = wantedH264; hadAv1 = wantedAv1; }
        int oW = outW, oH = outH;
        auto build = [&](int w, int h) -> bool {
            if (encoder) { delete encoder; encoder = nullptr; }
            if (encoderAv1) { delete encoderAv1; encoderAv1 = nullptr; }
            g_h264 = false; g_av1 = false;
            outW = w; outH = h;
            if (!createNv12()) { printf("SOURCE: NV12-Textur %dx%d fehlgeschlagen\n", w, h); return false; }
            if (hdr) { if (!tonemap.init(dev.get(), W, H, outW, outH)) return false; tonemap.readControl(ctx.get(), true); tonemapReady = true; }
            if (!rebuildScaler()) return false;
            reconcile(hadH264, hadAv1, curKbit);   // gleiche Codec-Menge in neuer Aufloesung
            return encoder != nullptr || encoderAv1 != nullptr;
        };
        bildNeuHolen = true;   // Eingangstextur ist jetzt leer
        if (build(nW, nH)) { srcBaseW = W; srcBaseH = H; return true; }
        printf("SOURCE: Neuaufbau in %dx%d fehlgeschlagen -> zurueck auf %dx%d\n", nW, nH, oW, oH);
        return build(oW, oH);
    };
    // Quelle live wechseln: Capture+Scaler neu, Ton-Seite passend neu - Encoder/Muxer laufen durch.
    // Scheitert der Wechsel, laeuft die bisherige Quelle unveraendert weiter (setupSource ist
    // transaktional). Weicht die neue Quellgroesse deutlich ab (gleiche Schwelle wie beim Resize),
    // wird der Encoder sofort auf die neue Groesse gebracht (Pruefbericht: Start mit 800x600-
    // Fenster, dann 4K-Monitor -> blieb frueher dauerhaft eine kleine Letterbox, weil srcBaseW/H
    // beim Wechsel nie verglichen/nachgefuehrt wurde).
    std::function<void()> fensterVerloren;   // unten definiert (braucht den Zustand der Hauptschleife)
    auto switchSource = [&](HWND hw) -> bool {
        bool ok = setupSource(hw, false);
        // Gewaehltes Fenster nicht (mehr) aufnehmbar: nie ersatzweise den ganzen Bildschirm zeigen
        if (!ok && hw && !IsWindow(hw)) { curHwnd = hw; fTitel.clear(); fKlasse.clear(); fExe.clear(); fensterVerloren(); return false; }
        if (!ok) { printf("SOURCE: Wechsel fehlgeschlagen -> bisherige Quelle bleibt\n"); return false; }
        resizePending = false;   // ein Resize-Auftrag der VORIGEN Quelle ist hinfaellig
        double ratio = ((double)W * H) / ((double)srcBaseW * srcBaseH);
        if (ratio >= 1.5 || ratio <= 0.67) {
            int nW, nH; computeOutSize(W, H, nW, nH);
            if (nW != outW || nH != outH) {
                printf("SOURCE: neue Quelle %dx%d -> Encoder wird auf %dx%d neu aufgesetzt\n", W, H, nW, nH);
                if (!reinitPipeline(nW, nH)) fatal(EXIT_KEIN_ENCODER, "kein Encoder nach Quellwechsel lauffaehig", E_FAIL);
            } else { srcBaseW = W; srcBaseH = H; }
        }
        bildNeuHolen = false;   // die Sitzung ist gerade neu, ihr erstes Bild steht noch aus
        if (g_withAudio) { audio->join(); delete audio; audio = new AudioCapture(); audio->targetPid = audioPidFor(curHwnd); audio->start(t0, basePts); }
        return true;
    };
    // FRAME-PACING (fester fps-Takt): WGC liefert nur bei BILDAENDERUNG einen Frame - bei
    // ruhigem Desktop kommen Frames unregelmaessig (30-60 schwankend) -> Ruckeln beim
    // Zuschauer (real gemeldet; beim 25fps-Video passt es zufaellig). Darum entkoppelt:
    // neue WGC-Frames werden uebernommen, WANN IMMER sie kommen; encodiert wird strikt im
    // Wall-Clock-Takt (fps) - bei Stillstand wird der letzte Frame wiederholt (wie ddagrab).
    bool haveFrame = false; uint64_t frameIdx = 0;
    // KEIN BILD VON DER QUELLE: WGC liefert fuer ein minimiertes Fenster keine Frames (gemessen
    // 31.10.2026, Chrome-Fenster minimiert; der Kommentar bei setupSource hatte das Gegenteil
    // angenommen). Bis 4.0.1 wartete der Helfer ~6 s auf den ersten Frame, beendete sich, die
    // Shell startete ihn neu - alle 8 s im Kreis, ohne ein einziges Keyframe: ein neuer Zuschauer
    // hing in "WARTET-AUF-KEYFRAME", bis der Nutzer das Fenster wiederherstellte. Jetzt: nach 1 s
    // ohne Frame laeuft ein Schwarzbild im Takt (Keyframes kommen, Zuschauer verbinden sofort),
    // der Zustand geht als "SOURCE: kein Bild ..." an die Shell (Hinweis im Stream-Tab), und
    // sobald die Quelle wieder liefert, geht es nahtlos weiter. Faellt die Quelle MITTEN im
    // Stream aus, wird wie bisher das letzte Bild wiederholt - gemeldet wird das aber nur noch,
    // wenn das Fenster minimiert ist (Pruefbericht): WGC liefert auch bei einem RUHIGEN Bild
    // keine neuen Frames, das ist kein Ausfall (frueher kam nach 2 s Standbild "kein Bild").
    // Geschlossene Fenster/abgesteckte Monitore behandelt GraphicsCaptureItem.Closed (Rueckfall).
    auto lastFrameAt = t0; bool noPicture = false; double noPictureSince = 0;
    winrt::com_ptr<ID3D11Texture2D> blackNv12; int blackW = 0, blackH = 0;
    auto fillBlack = [&]() {   // nv12 (Encoder-Eingang) mit Schwarz fuellen: Y=16, UV=128 (limited range)
        if (!blackNv12 || blackW != outW || blackH != outH) {
            blackNv12 = nullptr; blackW = outW; blackH = outH;
            D3D11_TEXTURE2D_DESC sd{}; sd.Width = outW; sd.Height = outH; sd.MipLevels = 1; sd.ArraySize = 1; sd.Format = DXGI_FORMAT_NV12; sd.SampleDesc.Count = 1; sd.Usage = D3D11_USAGE_STAGING; sd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
            if (FAILED(dev->CreateTexture2D(&sd, nullptr, blackNv12.put()))) { blackNv12 = nullptr; return; }
            D3D11_MAPPED_SUBRESOURCE m{};
            if (SUCCEEDED(ctx->Map(blackNv12.get(), 0, D3D11_MAP_WRITE, 0, &m))) {
                uint8_t* p = (uint8_t*)m.pData;
                for (int y = 0; y < outH; ++y) memset(p + (size_t)y * m.RowPitch, 16, outW);
                for (int y = 0; y < outH / 2; ++y) memset(p + (size_t)(outH + y) * m.RowPitch, 128, outW);
                ctx->Unmap(blackNv12.get(), 0);
            }
        }
        if (blackNv12) ctx->CopyResource(nv12.get(), blackNv12.get());
    };
    auto quelleStumm = [&](double seitSek) {
        if (noPicture) return;
        noPicture = true; noPictureSince = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        printf("SOURCE: kein Bild von der Quelle seit %.0f s%s -> %s, warte weiter\n", seitSek,
               (curHwnd && IsIconic(curHwnd)) ? " (Fenster minimiert)" : "", haveFrame ? "letztes Bild wird wiederholt" : "Schwarzbild");
    };
    // Dauerfehler-Erkennung: nur echte Fehlerrueckgaben (HRESULT/Encoder-Status) IN FOLGE ueber
    // 5 s. Ein ruhiges Bild erzeugt keine Fehler (Blt/Encode laufen mit dem wiederholten Frame
    // weiter und gelingen), ebenso wenig das Schwarzbild vor dem ersten Frame.
    const int failLimit = fps * 5; int pipeFail = 0; uint64_t lastWinrtErrLog = 0;
    // Dauerhaft scheiternden Encoder behandeln: laeuft der andere fehlerfrei, nur diesen abbauen
    // (Nachversuch spaeter, s. wantedH264/wantedAv1); sonst Prozessende -> Neustart durch die Shell.
    auto checkEncoder = [&](Encoder*& e, Encoder* other, const char* nm) {
        if (!e || e->failStreak < failLimit || exitCode) return;
        if (deviceGone(S_OK)) return;
        if (other && other->failStreak == 0) {
            printf("codec: %s scheitert seit %d Takten -> abgebaut, anderer Codec laeuft weiter\n", nm, e->failStreak);
            delete e; e = nullptr; g_h264 = (encoder != nullptr); g_av1 = (encoderAv1 != nullptr);
            nextEncRetry = std::chrono::steady_clock::now() + std::chrono::seconds(retrySec);
        } else fatal(EXIT_DAUERFEHLER, nm[0] == 'H' ? "H.264-Encoder liefert dauerhaft Fehler" : "AV1-Encoder liefert dauerhaft Fehler", E_FAIL);
    };
    // Neue Aufnahmesitzung fuer dieselbe Quelle (liefert sofort ein erstes Bild); alte erst danach schliessen.
    auto sitzungNeu = [&]() {
        if (!item || !framePool) return;
        try {
            auto nPool = wg::Direct3D11CaptureFramePool::CreateFreeThreaded(d3dDevice, capFmt, 3, { W, H });
            auto nSess = nPool.CreateCaptureSession(item);
            try { nSess.IsBorderRequired(false); } catch (...) {}
            nSess.StartCapture();
            if (session) { try { session.Close(); } catch (...) {} }
            try { framePool.Close(); } catch (...) {}
            framePool = nPool; session = nSess;
            printf("SOURCE: frisches Bild angefordert\n");
        } catch (winrt::hresult_error const& e) { printf("SOURCE: neue Sitzung fehlgeschlagen (0x%08X)\n", (unsigned)e.code()); }
    };
    bool resizeWartet = false; auto resizeAt = t0;   // nach Groessenwechsel: kommt von selbst ein Bild?
    // Der aufgenommene Bildschirm ist weg: NICHT auf einen anderen wechseln (der Nutzer hat ihn nicht
    // freigegeben), sondern Schwarz senden und auf genau diesen warten.
    auto monitorDa = [&]() -> HMONITOR {
        if (testWegBis) { double t = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count(); if (t >= testWegVon && t < testWegBis) return nullptr; }
        return monitorByKennung(monKennung);
    };
    auto monitorVerloren = [&]() {
        monWeg = true; bildNeuHolen = false; resizePending = false; resizeWartet = false;
        closedRev.revoke();
        if (session) { try { session.Close(); } catch (...) {} session = nullptr; }
        if (framePool) { try { framePool.Close(); } catch (...) {} framePool = nullptr; }
        haveFrame = false; lastFrameAt = std::chrono::steady_clock::now();
        noPicture = true; noPictureSince = std::chrono::duration<double>(lastFrameAt - t0).count();
        printf("SOURCE: kein Bild, Bildschirm getrennt -> Schwarzbild, warte auf ihn\n");
    };
    // Das aufgenommene Fenster ist zu: ebenso Schwarz, nie der ganze Bildschirm. Baut das Programm sein
    // Fenster nur neu auf (Spiele beim Umschalten der Darstellung), geht es damit von selbst weiter.
    fensterVerloren = [&]() {
        fensterWeg = true; bildNeuHolen = false; resizePending = false; resizeWartet = false;
        closedRev.revoke();
        if (session) { try { session.Close(); } catch (...) {} session = nullptr; }
        if (framePool) { try { framePool.Close(); } catch (...) {} framePool = nullptr; }
        haveFrame = false; lastFrameAt = std::chrono::steady_clock::now();
        noPicture = true; noPictureSince = std::chrono::duration<double>(lastFrameAt - t0).count();
        printf("SOURCE: kein Bild, Fenster geschlossen -> Schwarzbild, warte auf neue Auswahl\n");
    };
    if (startOhneFenster) fensterVerloren();
    uint64_t inFrameZuletzt = 0;
    while (maxFrames == 0 || (int)frameTick < maxFrames) {
        if (resizeWartet && std::chrono::steady_clock::now() - resizeAt >= std::chrono::milliseconds(300)) { resizeWartet = false; bildNeuHolen = true; }
        if (bildNeuHolen) {   // bis das frische Bild da ist, nichts kodieren (nach 1 s Schwarzbild)
            bildNeuHolen = false; resizeWartet = false; haveFrame = false; lastFrameAt = std::chrono::steady_clock::now();
            sitzungNeu();
        }
        // 1) alle bereitliegenden WGC-Frames abholen, den NEUESTEN uebernehmen.
        //    WinRT-Aufrufe in try/catch (Pruefbericht): eine Ausnahme beendete frueher den Prozess.
        if (framePool) try {
            for (;;) {
                auto f = framePool.TryGetNextFrame(); if (!f) break;
                // RESIZE (Fenster geaendert / Spiel wechselt Aufloesung): FramePool + Scaler auf die
                // neue Quellgroesse umbauen; Encoder/Muxer laufen unveraendert weiter (Letterbox).
                auto cs = f.ContentSize();
                if (cs.Width != W || cs.Height != H) {
                    if (cs.Width < 16 || cs.Height < 16) continue;   // minimiert/degeneriert -> letzter Frame laeuft weiter
                    printf("SOURCE: Groessenwechsel %dx%d -> %dx%d\n", W, H, cs.Width, cs.Height);
                    framePool.Recreate(d3dDevice, capFmt, 3, cs);
                    W = cs.Width; H = cs.Height; rebuildScaler();
                    resizeWartet = true; resizeAt = std::chrono::steady_clock::now();
                    double ratio = ((double)W * H) / ((double)srcBaseW * srcBaseH);
                    if (ratio >= 1.5 || ratio <= 0.67) { resizePending = true; resizePendingAt = std::chrono::steady_clock::now(); }
                    break;   // diesen (alten) Frame verwerfen; die naechsten kommen in neuer Groesse
                }
                auto access = f.Surface().as<::Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess>();
                winrt::com_ptr<ID3D11Texture2D> ft;
                if (FAILED(access->GetInterface(winrt::guid_of<ID3D11Texture2D>(), ft.put_void())) || !ft) continue;
                // sofort in eigene Textur (WGC recycelt den FramePool-Buffer): HDR -> FP16-Kopie
                // der Tonemap-Stufe, SDR -> bgraIn. Von dort wird beim Takt-Tick gerendert/encodiert.
                if (hdr) tonemap.update(ctx.get(), ft.get()); else ctx->CopyResource(bgraIn.get(), ft.get());
                haveFrame = true; resizeWartet = false; inFrame++; lastFrameAt = std::chrono::steady_clock::now();
                if (noPicture) { noPicture = false; printf("SOURCE: Bild wieder da nach %.0f s\n", std::chrono::duration<double>(lastFrameAt - t0).count() - noPictureSince); }
            }
        } catch (winrt::hresult_error const& e) {
            if (deviceGone(e.code())) break;
            uint64_t now = GetTickCount64() / 1000;
            if (now != lastWinrtErrLog) { lastWinrtErrLog = now; printf("SOURCE: WinRT-Fehler beim Frame-Abholen (0x%08X)\n", (unsigned)e.code()); }
        }
        // Deutliche Groessenaenderung 3s stabil -> Encoder+D3D11-Pipeline in-process neu
        // aufsetzen (kein Prozess-Neustart wie im FFmpeg-Pfad noetig/moeglich). Ein frischer
        // Encoder liefert ab Frame 0 sofort einen IDR - direkt nutzbar fuer alle Zuschauer.
        if (resizePending && std::chrono::steady_clock::now() - resizePendingAt >= std::chrono::milliseconds(3000)) {
            resizePending = false;
            int newOutW, newOutH; computeOutSize(W, H, newOutW, newOutH);
            printf("SOURCE: Fenster deutlich veraendert (%dx%d) -> Encoder wird auf %dx%d neu aufgesetzt\n", W, H, newOutW, newOutH);
            if (!reinitPipeline(newOutW, newOutH)) { fatal(EXIT_KEIN_ENCODER, "kein Encoder nach Groessenwechsel lauffaehig", E_FAIL); break; }
        }
        {   // Quelle stumm? Vor dem ersten Frame: 1 s warten, dann Schwarzbild. Mitten im Stream: nur bei minimiertem Fenster melden.
            double ohne = std::chrono::duration<double>(std::chrono::steady_clock::now() - lastFrameAt).count();
            if (!haveFrame) {
                if (ohne < 1.0) { std::this_thread::sleep_for(std::chrono::milliseconds(2)); continue; }
                quelleStumm(ohne);
                if (ohne > 60.0 && !monWeg && !fensterWeg && !(curHwnd && IsIconic(curHwnd))) { printf("SOURCE: 60 s kein Bild und Fenster nicht minimiert -> Neustart\n"); break; }   // Aufnahme selbst kaputt? Shell startet neu
            } else if (ohne >= 2.0 && curHwnd && IsIconic(curHwnd)) quelleStumm(ohne);
        }
        // 2) faellige Takt-Ticks encodieren (letzter Frame zaehlt - echt oder wiederholt).
        uint64_t due = (uint64_t)(std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count() * fps);
        if (frameIdx + fps < due) frameIdx = due;   // nach Pause/Stau nicht in einem Burst aufholen
        if (frameIdx >= due) { std::this_thread::sleep_for(std::chrono::milliseconds(1)); continue; }
        frameIdx++;
        ID3D11Texture2D* vpIn = nullptr;
        if (haveFrame) {
            if (hdr) { tonemap.render(ctx.get()); vpIn = tonemap.sdrTex.get(); }
            else vpIn = bgraIn.get();
            // Fehler hier wurden frueher still mit continue uebergangen - nach einem Treiber-Reset
            // lief der Helfer so endlos ohne Bild und Ton weiter. Jetzt: Device-Removed -> Exit 4,
            // sonst Fehler in Folge zaehlen (Exit 5 nach 5 s), Erfolg setzt den Zaehler zurueck.
            D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC ivd{}; ivd.FourCC = 0; ivd.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D; ivd.Texture2D.MipSlice = 0;
            winrt::com_ptr<ID3D11VideoProcessorInputView> iv;
            HRESULT hr = vdev->CreateVideoProcessorInputView(vpIn, venum.get(), &ivd, iv.put());
            if (SUCCEEDED(hr)) { D3D11_VIDEO_PROCESSOR_STREAM st{}; st.Enable = TRUE; st.pInputSurface = iv.get(); hr = vctx->VideoProcessorBlt(vproc.get(), outView.get(), 0, 1, &st); }
            if (FAILED(hr)) {
                if (deviceGone(hr)) break;
                if (++pipeFail >= failLimit) { fatal(EXIT_DAUERFEHLER, "VideoProcessor scheitert dauerhaft", hr); break; }
                if (pipeFail == 1 || pipeFail % fps == 0) printf("FEHLER: VideoProcessor (0x%08lX, %d in Folge)\n", (unsigned long)hr, pipeFail);
                continue;
            }
            pipeFail = 0;
        } else fillBlack();   // noch kein Bild von der Quelle: Schwarzbild in den Encoder
        ctx->Flush();
        std::vector<std::vector<uint8_t>> aus; if (encoder) encoder->encode(nv12.get(), aus);
        std::vector<std::vector<uint8_t>> ausAv1; if (encoderAv1) encoderAv1->encode(nv12.get(), ausAv1);
        checkEncoder(encoder, encoderAv1, "H.264"); checkEncoder(encoderAv1, encoder, "AV1");
        if (exitCode) break;
        if (vpIn) preview.onTick(ctx.get(), vdev.get(), vctx.get(), vpIn, fps);   // nach dem Encode-Submit: kostet den Encoder keine Zeit
        frameTick++;
        // --- 1x/s Steuerdateien pollen (Bitrate, Quelle, Codec) - auf TICK-Ebene, nicht am
        //     H.264-AU-Zaehler (bei AV1-only kaeme sonst nie ein Tick durch). ---
        if (frameTick % fps == 0) {
            if (deviceGone(S_OK)) break;   // TDR auch erkennen, wenn gerade kein Blt scheitert
            std::string c;
            if (pollCtlFile(brPath, brMtime, c)) {   // Bitrate
                int k = 0;
                if (sscanf_s(c.c_str(), "%d", &k) == 1 && k >= 500 && k <= 200000 && k != curKbit) {
                    curKbit = k; bool ok = true;
                    if (encoder) ok = encoder->setBitrate(k) && ok;
                    if (encoderAv1) ok = encoderAv1->setBitrate(av1Kbit(k)) && ok;
                    printf("  Bitrate live -> %d kbit%s\n", k, ok ? "" : " (vom Encoder abgelehnt, s. Fehlerzeile)");
                }
            }
            // Codec-Steuerdatei: gewuenschte Encoder-Menge (Shell schreibt "h264"/"av1"/"h264+av1")
            if (pollCtlFile(codecPath, codecMtime, c)) reconcile(c.find("h264") != std::string::npos, c.find("av1") != std::string::npos, curKbit);
            else if (((wantedH264 && !encoder) || (wantedAv1 && !encoderAv1)) && std::chrono::steady_clock::now() >= nextEncRetry) {
                printf("codec: Nachversuch fuer fehlenden Encoder\n");
                retrySec = retrySec * 2 > 60 ? 60 : retrySec * 2;
                reconcile(wantedH264, wantedAv1, curKbit);
            }
            if (!encoder && !encoderAv1) { fatal(EXIT_KEIN_ENCODER, "kein Encoder mehr lauffaehig", E_FAIL); break; }
            // Quellwechsel-Steuerdatei ("monitor" | "hwnd <id>")
            if (pollCtlFile(srcPath, srcMtime, c)) {
                char what[16] = { 0 }; unsigned long long id = 0; int n = sscanf_s(c.c_str(), "%15s %llu", what, (unsigned)_countof(what), &id);
                if (n >= 1 && _stricmp(what, "monitor") == 0) { int newIdx = (n >= 2) ? (int)id : 0; if (curHwnd != nullptr || newIdx != monIdx || monWeg) { int oldIdx = monIdx; monIdx = newIdx; printf("SOURCE: Wechsel -> Bildschirm %d\n", monIdx); if (!switchSource(nullptr)) monIdx = oldIdx; } }
                else { HWND want = (n >= 2 && _stricmp(what, "hwnd") == 0) ? (HWND)(uintptr_t)id : nullptr; if (n >= 1 && want != curHwnd) { printf("SOURCE: Wechsel angefordert\n"); switchSource(want); } }
            }
            if (curHwnd && fensterWeg) {
                if (HWND neu = fensterWiederfinden(fTitel, fKlasse, fExe)) { printf("SOURCE: Fenster ist wieder da\n"); switchSource(neu); }
            }
            else if (curHwnd && (!IsWindow(curHwnd) || closedGen.load() == srcGen)) fensterVerloren();
            else if (curHwnd) { wchar_t t[256] = {}; if (GetWindowTextW(curHwnd, t, 256) > 0) fTitel = t; }
            else if (!curHwnd && !monWeg && (closedGen.load() == srcGen || !monitorDa())) monitorVerloren();
            else if (monWeg) {
                if (HMONITOR hm = monitorDa()) { printf("SOURCE: Bildschirm ist wieder da\n"); monSoll = hm; switchSource(nullptr); monSoll = nullptr; }
            }
            if (exitCode) break;
            unsigned neueBilder = (unsigned)((uint64_t)inFrame - inFrameZuletzt); inFrameZuletzt = (uint64_t)inFrame;
            printf("  %llu Frames live (%.1fs, %s%s%s)%s Quelle=%u/s\n", (unsigned long long)frameTick, std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count(), g_h264 ? "H264" : "", (g_h264 && g_av1) ? "+" : "", g_av1 ? "AV1" : "", g_withAudio ? " +Ton" : "", neueBilder);
        }
        // --- PSI (PAT/PMT) periodisch, codec-unabhaengig als eigene Pakete ---
        if (frameTick % (fps / 2 ? fps / 2 : 30) == 0) {
            std::vector<uint8_t> psi; buildPAT(psi); buildPMT(psi);
            sendto(s, (const char*)psi.data(), (int)psi.size(), 0, (sockaddr*)&dst, sizeof(dst));
            if (tsf) fwrite(psi.data(), 1, psi.size(), tsf);
        }
        // Bild-PTS aus der gemeinsamen Wall-Clock (nicht dem Frame-Zaehler): haelt Bild
        // und Ton synchron, auch wenn WGC mal einen Frame auslaesst. EINMAL pro Tick lesen:
        // AMF kann pro SubmitInput 0..N AUs liefern (Pipeline-Puffer, real auf AMD beobachtet
        // - 1 Tick 0 AUs, naechster Tick 2 AUs). Wuerde man now() je AU neu lesen, bekaemen
        // beide AUs praktisch denselben PTS (die Schleife braucht ~0ms) -> nicht-monotone
        // PTS, die den WHEP-Decoder nach ein paar Sekunden auf schwarz kippen lassen.
        // Darum: EIN Tick-PTS, AUs im Batch rueckwaerts im Frame-Abstand verteilt, dazu
        // Clamp gegen den zuletzt gesendeten PTS fuer garantierte Monotonie ueber Ticks hinweg.
        static uint64_t lastVideoPts = 0; const uint64_t frameDur = 90000 / (fps > 0 ? fps : 60);
        uint64_t tickPts = basePts + (uint64_t)(std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count() * 90000);
        uint64_t startPts = (aus.size() > 1) ? tickPts - (uint64_t)(aus.size() - 1) * frameDur : tickPts;
        for (size_t auIdx = 0; auIdx < aus.size(); ++auIdx) {
            auto& au = aus[auIdx];
            uint64_t pts = startPts + auIdx * frameDur;
            if (pts <= lastVideoPts) pts = lastVideoPts + frameDur;
            lastVideoPts = pts;
            std::vector<uint8_t> ts;
            std::vector<uint8_t> pes; pes.push_back(0); pes.push_back(0); pes.push_back(1); pes.push_back(0xE0); pes.push_back(0); pes.push_back(0); pes.push_back(0x80); pes.push_back(0x80); pes.push_back(5); writePTS(pes, 0x2, pts);
            pes.insert(pes.end(), AUD, AUD + 6); pes.insert(pes.end(), au.begin(), au.end());
            writeTS(ts, PID_VIDEO, true, g_ccVideo, pes.data(), (int)pes.size(), true, pts * 300);   // H.264 aktiv = PCR-Traeger
            for (size_t o = 0; o < ts.size(); o += 1316) { int len = (int)((ts.size() - o) < 1316 ? (ts.size() - o) : 1316); sendto(s, (const char*)ts.data() + o, len, 0, (sockaddr*)&dst, sizeof(dst)); }
            if (tsf) fwrite(ts.data(), 1, ts.size(), tsf);
            outFrame++;
        }
        // AV1-AUs (Temporal Units) auf eigenem PID einmuxen - ohne AUD (gibt es bei AV1 nicht).
        // PCR nur, wenn KEIN H.264 laeuft (dann ist AV1 der primaere Takttraeger).
        static uint64_t lastAv1Pts = 0;
        bool av1CarriesPcr = !g_h264;
        uint64_t startPtsAv1 = (ausAv1.size() > 1) ? tickPts - (uint64_t)(ausAv1.size() - 1) * frameDur : tickPts;
        for (size_t ai = 0; ai < ausAv1.size(); ++ai) {
            auto& au = ausAv1[ai];
            uint64_t pts = startPtsAv1 + ai * frameDur;
            if (pts <= lastAv1Pts) pts = lastAv1Pts + frameDur;
            lastAv1Pts = pts;
            std::vector<uint8_t> ts;
            std::vector<uint8_t> pes; pes.push_back(0); pes.push_back(0); pes.push_back(1); pes.push_back(0xE0); pes.push_back(0); pes.push_back(0); pes.push_back(0x80); pes.push_back(0x80); pes.push_back(5); writePTS(pes, 0x2, pts);
            pes.insert(pes.end(), au.begin(), au.end());
            writeTS(ts, PID_VIDEO_AV1, true, g_ccVideoAv1, pes.data(), (int)pes.size(), av1CarriesPcr, pts * 300);
            for (size_t o = 0; o < ts.size(); o += 1316) { int len = (int)((ts.size() - o) < 1316 ? (ts.size() - o) : 1316); sendto(s, (const char*)ts.data() + o, len, 0, (sockaddr*)&dst, sizeof(dst)); }
            if (tsf) fwrite(ts.data(), 1, ts.size(), tsf);
        }
        // Fertige Ton-Frames (Opus) einmuxen (PID 0x101, PES stream_id 0xBD = private_stream_1).
        if (g_withAudio && !g_audioNoBytes) { AudioFrame af;
            while (audio->pop(af)) { g_audioMuxed++;
                std::vector<uint8_t> ts; int plen = 8 + (int)af.data.size(); std::vector<uint8_t> pes;
                pes.push_back(0); pes.push_back(0); pes.push_back(1); pes.push_back(0xBD); pes.push_back((plen >> 8) & 0xFF); pes.push_back(plen & 0xFF);
                pes.push_back(0x80); pes.push_back(0x80); pes.push_back(5); writePTS(pes, 0x2, af.pts);
                pes.insert(pes.end(), af.data.begin(), af.data.end());
                writeTS(ts, PID_AUDIO, true, g_ccAudio, pes.data(), (int)pes.size(), false, 0);
                for (size_t o = 0; o < ts.size(); o += 1316) { int len = (int)((ts.size() - o) < 1316 ? (ts.size() - o) : 1316); sendto(s, (const char*)ts.data() + o, len, 0, (sockaddr*)&dst, sizeof(dst)); }
                if (tsf) fwrite(ts.data(), 1, ts.size(), tsf);
            }
        }
    }
    if (g_withAudio) { audio->join(); g_mic.join(); printf("AUDIO-MUX: %llu Ton-Frames eingemuxt\n", (unsigned long long)g_audioMuxed); }
    if (tsf) fclose(tsf);
    printf("Ende: %llu in / %llu out Frames (%s).\n", (unsigned long long)inFrame, (unsigned long long)outFrame, encoder ? encoder->name() : (encoderAv1 ? encoderAv1->name() : "-"));
    closedRev.revoke();
    if (session) { try { session.Close(); } catch (...) {} }
    if (framePool) { try { framePool.Close(); } catch (...) {} }
    closesocket(s); WSACleanup(); return exitCode;
}
