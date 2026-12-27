// Betriebsart "--umrechnen": fertiges H.264 (aus OBS) entpacken und mit kleinerer Bitrate neu kodieren.
// Nimmt NICHTS auf. Das Relay startet diesen Prozess nur, solange ein Zuschauer schwachen Empfang hat, und
// redet ueber Pipes mit ihm (kein Port): stdin = Bilder/Befehle, stdout = Bilder, stderr = Meldungen.
//   Kopf je Eintrag: u32 laenge, u32 marke, u64 pts (90 kHz), dann die Daten (Annex-B-Zugriffseinheit)
//   Eingang: marke 1 = dieses Bild als Vollbild ausgeben, marke 2 = Befehl "neue Bitrate" (pts = kbit, ohne Daten)
//   Ausgang: zuerst "KTUMRE01", danach Eintraege; marke 1 = Vollbild
// Entpackt wird mit dem H.264-Decoder von Windows (Media Foundation) auf derselben Grafikkarte wie der Encoder.
// mfplat.dll wird erst hier geladen: Windows ohne Medienfunktionen ("N") hat sie nicht, die normale Aufnahme braucht sie nie.
#pragma once
#include <mfapi.h>
#include <mfidl.h>
#include <mftransform.h>
#include <mferror.h>
#include <codecapi.h>
#include <wmcodecdsp.h>
#include <strmif.h>
#include <io.h>
#include <fcntl.h>
#include <map>
#pragma comment(lib, "mfuuid.lib")
#pragma comment(lib, "strmiids.lib")

struct UmKopf { uint32_t laenge, marke; uint64_t pts; };
static_assert(sizeof(UmKopf) == 16, "Kopf muss 16 Byte haben (Gegenstueck: lumora-relay/umrechner.cpp)");

static bool umLesen(HANDLE h, void* z, size_t n) {
    uint8_t* p = (uint8_t*)z; while (n) { DWORD g = 0; if (!ReadFile(h, p, (DWORD)n, &g, nullptr) || !g) return false; p += g; n -= g; } return true;
}
static bool umSchreiben(HANDLE h, const void* q, size_t n) {
    const uint8_t* p = (const uint8_t*)q; while (n) { DWORD g = 0; if (!WriteFile(h, p, (DWORD)n, &g, nullptr) || !g) return false; p += g; n -= g; } return true;
}

struct UmDecoder {
    decltype(&MFStartup) pStart = nullptr; decltype(&MFCreateDXGIDeviceManager) pMgr = nullptr; decltype(&MFCreateMediaType) pTyp = nullptr;
    decltype(&MFCreateSample) pSample = nullptr; decltype(&MFCreateMemoryBuffer) pBuf = nullptr;
    winrt::com_ptr<IMFTransform> mft; winrt::com_ptr<IMFDXGIDeviceManager> mgr; int w = 0, h = 0; bool eigene = false; std::string fehler;
    bool f(const char* wo, HRESULT hr) { char b[96]; snprintf(b, sizeof(b), "%s 0x%08lx", wo, (unsigned long)hr); fehler = b; return false; }
    bool init(ID3D11Device* dev) {
        HMODULE l = LoadLibraryExW(L"mfplat.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32); if (!l) return f("mfplat.dll fehlt", HRESULT_FROM_WIN32(GetLastError()));
        pStart = (decltype(pStart))GetProcAddress(l, "MFStartup"); pMgr = (decltype(pMgr))GetProcAddress(l, "MFCreateDXGIDeviceManager"); pTyp = (decltype(pTyp))GetProcAddress(l, "MFCreateMediaType");
        pSample = (decltype(pSample))GetProcAddress(l, "MFCreateSample"); pBuf = (decltype(pBuf))GetProcAddress(l, "MFCreateMemoryBuffer");
        if (!pStart || !pMgr || !pTyp || !pSample || !pBuf) return f("mfplat.dll unvollstaendig", E_FAIL);
        HRESULT hr = pStart(MF_VERSION, MFSTARTUP_LITE); if (FAILED(hr)) return f("MFStartup", hr);
        hr = CoCreateInstance(__uuidof(CMSH264DecoderMFT), nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(mft.put())); if (FAILED(hr)) return f("H.264-Decoder", hr);
        winrt::com_ptr<IMFAttributes> at; hr = mft->GetAttributes(at.put()); if (FAILED(hr)) return f("Attribute", hr);
        UINT32 d3d = 0; at->GetUINT32(MF_SA_D3D11_AWARE, &d3d); if (!d3d) return f("Decoder ohne D3D11", E_NOTIMPL);
        at->SetUINT32(CODECAPI_AVLowLatencyMode, TRUE);
        UINT tok = 0; hr = pMgr(&tok, mgr.put()); if (FAILED(hr)) return f("DeviceManager", hr);
        hr = mgr->ResetDevice(dev, tok); if (FAILED(hr)) return f("ResetDevice", hr);
        hr = mft->ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER, (ULONG_PTR)mgr.get()); if (FAILED(hr)) return f("SET_D3D_MANAGER", hr);
        winrt::com_ptr<IMFMediaType> t; hr = pTyp(t.put()); if (FAILED(hr)) return f("MediaType", hr);
        t->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video); t->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264); t->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_MixedInterlaceOrProgressive);
        hr = mft->SetInputType(0, t.get(), 0); if (FAILED(hr)) return f("SetInputType", hr);
        if (!ausgang()) return false;
        mft->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0); mft->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
        return true;
    }
    bool ausgang() {
        for (DWORD i = 0;; ++i) {
            winrt::com_ptr<IMFMediaType> t; HRESULT hr = mft->GetOutputAvailableType(0, i, t.put()); if (FAILED(hr)) return f("kein NV12-Ausgang", hr);
            GUID s{}; t->GetGUID(MF_MT_SUBTYPE, &s); if (s != MFVideoFormat_NV12) continue;
            hr = mft->SetOutputType(0, t.get(), 0); if (FAILED(hr)) return f("SetOutputType", hr);
            UINT32 bw = 0, bh = 0; MFGetAttributeSize(t.get(), MF_MT_FRAME_SIZE, &bw, &bh);
            MFVideoArea a{}; UINT32 g = 0;   // sichtbarer Ausschnitt: 1080 Zeilen liegen in 1088 kodierten
            if (SUCCEEDED(t->GetBlob(MF_MT_MINIMUM_DISPLAY_APERTURE, (UINT8*)&a, sizeof(a), &g)) && a.Area.cx > 0 && a.Area.cy > 0) { bw = a.Area.cx; bh = a.Area.cy; }
            w = (int)(bw & ~1u); h = (int)(bh & ~1u);
            MFT_OUTPUT_STREAM_INFO si{}; mft->GetOutputStreamInfo(0, &si); eigene = (si.dwFlags & (MFT_OUTPUT_STREAM_PROVIDES_SAMPLES | MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES)) != 0;
            return true;
        }
    }
    // Bild hinein; fuer jedes fertige Bild kommt aus(textur, ebene, zeit). false = Abbruch (fehler gesetzt)
    template <class F> bool rein(const uint8_t* d, size_t n, LONGLONG zeit, F&& aus) {
        winrt::com_ptr<IMFMediaBuffer> b; HRESULT hr = pBuf((DWORD)n, b.put()); if (FAILED(hr)) return f("Puffer", hr);
        BYTE* z = nullptr; hr = b->Lock(&z, nullptr, nullptr); if (FAILED(hr)) return f("Lock", hr); memcpy(z, d, n); b->Unlock(); b->SetCurrentLength((DWORD)n);
        winrt::com_ptr<IMFSample> s; hr = pSample(s.put()); if (FAILED(hr)) return f("Sample", hr); s->AddBuffer(b.get()); s->SetSampleTime(zeit);
        for (int versuch = 0; versuch < 2; ++versuch) {
            hr = mft->ProcessInput(0, s.get(), 0);
            if (hr != MF_E_NOTACCEPTING) break;
            if (!raus(aus)) return false;
        }
        if (FAILED(hr)) return f("ProcessInput", hr);
        return raus(aus);
    }
    template <class F> bool raus(F&& aus) {
        for (;;) {
            if (!eigene) return f("Decoder liefert keine Grafikspeicher-Bilder", E_NOTIMPL);
            MFT_OUTPUT_DATA_BUFFER o{}; DWORD st = 0; HRESULT hr = mft->ProcessOutput(0, 1, &o, &st);
            winrt::com_ptr<IMFSample> s; s.attach(o.pSample); if (o.pEvents) o.pEvents->Release();
            if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) return true;
            if (hr == MF_E_TRANSFORM_STREAM_CHANGE) { if (!ausgang()) return false; continue; }
            if (FAILED(hr)) return f("ProcessOutput", hr);
            if (!s) continue;
            LONGLONG t = 0; s->GetSampleTime(&t);
            winrt::com_ptr<IMFMediaBuffer> b; hr = s->GetBufferByIndex(0, b.put()); if (FAILED(hr)) return f("GetBuffer", hr);
            auto dx = b.try_as<IMFDXGIBuffer>(); if (!dx) return f("Bild liegt nicht im Grafikspeicher", E_NOINTERFACE);
            winrt::com_ptr<ID3D11Texture2D> tex; UINT sub = 0; hr = dx->GetResource(IID_PPV_ARGS(tex.put())); if (FAILED(hr)) return f("GetResource", hr); dx->GetSubresourceIndex(&sub);
            if (!aus(tex.get(), sub, t)) return false;
        }
    }
};

static int umrechnen(int argc, char** argv) {
    int fps = 60, kbit = 6000; std::string enc = "auto";
    for (int i = 1; i + 1 < argc; ++i) { std::string a = argv[i]; if (a == "--fps") fps = atoi(argv[++i]); else if (a == "--kbit") kbit = atoi(argv[++i]); else if (a == "--encoder") enc = argv[++i]; }
    if (fps < 1 || fps > 480) fps = 60; if (kbit < 500) kbit = 500; if (kbit > 200000) kbit = 200000;
    // Der echte stdout traegt nur Bilddaten; alles, was sonst nach stdout schreibt (Encoder-Meldungen), geht nach stderr
    HANDLE ein = GetStdHandle(STD_INPUT_HANDLE), raus = nullptr;
    DuplicateHandle(GetCurrentProcess(), GetStdHandle(STD_OUTPUT_HANDLE), GetCurrentProcess(), &raus, 0, FALSE, DUPLICATE_SAME_ACCESS);
    _dup2(_fileno(stderr), _fileno(stdout)); setvbuf(stdout, nullptr, _IONBF, 0);
    if (!raus || !umSchreiben(raus, "KTUMRE01", 8)) return 10;
    winrt::init_apartment(winrt::apartment_type::multi_threaded);
    winrt::com_ptr<IDXGIFactory1> fac; CreateDXGIFactory1(winrt::guid_of<IDXGIFactory1>(), fac.put_void());
    winrt::com_ptr<IDXGIAdapter1> nvA, amdA, intelA;
    for (UINT i = 0; fac; ++i) { winrt::com_ptr<IDXGIAdapter1> a; if (fac->EnumAdapters1(i, a.put()) != S_OK) break; DXGI_ADAPTER_DESC1 d; a->GetDesc1(&d); auto& z = d.VendorId == 0x10DE ? nvA : d.VendorId == 0x1002 ? amdA : intelA; if (!z && (d.VendorId == 0x10DE || d.VendorId == 0x1002 || d.VendorId == 0x8086)) z = a; }
    const bool qsv = enc == "qsv" || (enc == "auto" && !nvA && !amdA && intelA), amf = enc == "amf" || (enc == "auto" && !nvA && amdA);
    auto pick = qsv ? intelA : amf ? amdA : nvA; if (!pick) { printf("umrechnen: kein passender Grafikadapter\n"); return 11; }
    winrt::com_ptr<ID3D11Device> dev; winrt::com_ptr<ID3D11DeviceContext> ctx; D3D_FEATURE_LEVEL fl;
    HRESULT hr = D3D11CreateDevice(pick.get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT, nullptr, 0, D3D11_SDK_VERSION, dev.put(), &fl, ctx.put());
    if (FAILED(hr)) { printf("umrechnen: D3D11 0x%08lx\n", (unsigned long)hr); return 12; }
    { winrt::com_ptr<ID3D10Multithread> mt; if (SUCCEEDED(dev->QueryInterface(IID_PPV_ARGS(mt.put())))) mt->SetMultithreadProtected(TRUE); }   // Media Foundation verlangt das
    UmDecoder dec; if (!dec.init(dev.get())) { printf("umrechnen: %s\n", dec.fehler.c_str()); return 13; }
    std::unique_ptr<Encoder> e; winrt::com_ptr<ID3D11Texture2D> nv12; int W = 0, H = 0; bool encTot = false;
    struct Bild { uint64_t pts; bool voll; }; std::map<LONGLONG, Bild> unterwegs; std::deque<uint64_t> imEncoder;
    std::vector<uint8_t> daten, aus; std::vector<std::vector<uint8_t>> fertig;
    LARGE_INTEGER qf, q0, q1; QueryPerformanceFrequency(&qf); double summe = 0, spitze = 0; uint64_t bilder = 0, stand = 0;
    auto zeile = [&](const char* art) { if (bilder > stand) printf("umrechnen: %s %dx%d@%d %d kbit, %llu Bilder, je Bild %.1f ms (hoechstens %.1f)\n", art, W, H, fps, kbit, (unsigned long long)bilder, summe / (double)(bilder - stand), spitze); summe = spitze = 0; stand = bilder; };
    UmKopf k;
    while (umLesen(ein, &k, sizeof(k))) {
        if (k.marke & 2) { const int neu = (int)k.pts; if (neu >= 500 && neu <= 200000 && neu != kbit) { zeile("bisher"); kbit = neu; if (e && !e->setBitrate(kbit)) printf("umrechnen: Bitrate %d abgelehnt\n", kbit); } continue; }
        if (!k.laenge || k.laenge > 32u * 1024 * 1024) { printf("umrechnen: Eingang unlesbar\n"); return 14; }
        daten.resize(k.laenge); if (!umLesen(ein, daten.data(), daten.size())) break;
        QueryPerformanceCounter(&q0);
        const LONGLONG zeit = (LONGLONG)(k.pts * 1000 / 9); unterwegs[zeit] = { k.pts, (k.marke & 1) != 0 };
        while (unterwegs.size() > 64) unterwegs.erase(unterwegs.begin());
        const bool ok = dec.rein(daten.data(), daten.size(), zeit, [&](ID3D11Texture2D* t, UINT sub, LONGLONG z) -> bool {
            auto it = unterwegs.find(z); if (it == unterwegs.end()) return true;
            const Bild b = it->second; unterwegs.erase(unterwegs.begin(), std::next(it));   // aeltere sind ausgefallen
            if (!e || dec.w != W || dec.h != H) {
                W = dec.w; H = dec.h; e.reset(); nv12 = nullptr; imEncoder.clear();
                D3D11_TEXTURE2D_DESC nd{}; nd.Width = W; nd.Height = H; nd.MipLevels = 1; nd.ArraySize = 1; nd.Format = DXGI_FORMAT_NV12; nd.SampleDesc.Count = 1; nd.Usage = D3D11_USAGE_DEFAULT; nd.BindFlags = D3D11_BIND_RENDER_TARGET;
                if (FAILED(dev->CreateTexture2D(&nd, nullptr, nv12.put()))) { printf("umrechnen: Textur %dx%d\n", W, H); encTot = true; return false; }
                e.reset(qsv ? (Encoder*)new QsvEncoder() : amf ? (Encoder*)new AmfEncoder() : (Encoder*)new NvencEncoder());
                if (!e->init(dev.get(), W, H, fps, (std::max)(1, kbit / 1000)) || !e->setBitrate(kbit)) { printf("umrechnen: Encoder %s startet nicht (%dx%d)\n", e->name(), W, H); encTot = true; return false; }
                printf("umrechnen: bereit, %s %dx%d@%d %d kbit\n", e->name(), W, H, fps, kbit);
            }
            D3D11_BOX box{ 0, 0, 0, (UINT)W, (UINT)H, 1 }; ctx->CopySubresourceRegion(nv12.get(), 0, 0, 0, 0, t, sub, &box);
            if (b.voll) e->vollbild = true;
            const int vorher = e->failStreak; imEncoder.push_back(b.pts); fertig.clear(); e->encode(nv12.get(), fertig);
            if (e->failStreak > vorher && !imEncoder.empty()) imEncoder.pop_back();
            if (e->failStreak > fps) { printf("umrechnen: Encoder scheitert dauerhaft\n"); encTot = true; return false; }
            for (auto& au : fertig) {
                if (imEncoder.empty()) break;
                UmKopf a{ (uint32_t)au.size(), 0, imEncoder.front() }; imEncoder.pop_front();
                for (size_t i = 0; i + 3 < au.size(); ++i) if (!au[i] && !au[i + 1] && au[i + 2] == 1) { const int typ = au[i + 3] & 0x1F; if (typ == 5) a.marke = 1; if (typ == 5 || typ == 1) break; }
                aus.resize(sizeof(a) + au.size()); memcpy(aus.data(), &a, sizeof(a)); memcpy(aus.data() + sizeof(a), au.data(), au.size());
                if (!umSchreiben(raus, aus.data(), aus.size())) return false;
            }
            return true;
        });
        if (!ok) { if (encTot) return 16; if (!dec.fehler.empty()) { printf("umrechnen: %s\n", dec.fehler.c_str()); return 15; } break; }
        QueryPerformanceCounter(&q1); const double ms = (double)(q1.QuadPart - q0.QuadPart) * 1000 / (double)qf.QuadPart; ++bilder; summe += ms; if (ms > spitze) spitze = ms;
        if (bilder - stand >= (uint64_t)fps * 30) zeile("laeuft");
    }
    zeile("Ende"); return 0;
}
