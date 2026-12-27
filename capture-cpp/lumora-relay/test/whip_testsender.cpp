// Testsender fuer den OBS-Eingang: baut Verbindung, Spuren und Sendekette so auf wie die
// WHIP-Ausgabe von OBS 33.0.1 (Spur "0" = Opus/111, Spur "1" = H.264/96 mit MID-Erweiterung,
// 1200 Byte je Paket, 4000 Pakete Wiederholvorrat, Ausgabetakt 10 x Bitrate alle 5 ms, keine Kandidaten im
// Angebot, keine Reaktion auf Vollbild-Anfragen). Eigene Umsetzung, kein OBS-Code.
// Aufruf: whip_testsender <port> <schluessel> <h264-datei mit AUD> <fps> <kbit> <sekunden> [codec] [piep]   (piep = Ton nur in den ersten 100 ms jeder zweiten Sekunde)
#include "rtc/rtc.hpp"
#include <windows.h>
#include <winhttp.h>
#include <mmsystem.h>
#include <opus.h>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <thread>
using namespace std;

static int http(const wchar_t* verb, int port, const string& pfad, const string& token, const string& body, string& antwort, string& ort) {
    HINTERNET s = WinHttpOpen(L"whip-testsender", WINHTTP_ACCESS_TYPE_NO_PROXY, nullptr, nullptr, 0);
    HINTERNET c = WinHttpConnect(s, L"127.0.0.1", (INTERNET_PORT)port, 0);
    HINTERNET r = WinHttpOpenRequest(c, verb, wstring(pfad.begin(), pfad.end()).c_str(), nullptr, nullptr, nullptr, 0);
    string h = "Content-Type: application/sdp\r\nAuthorization: Bearer " + token; wstring wh(h.begin(), h.end());
    DWORD status = 0, n = sizeof(status);
    if (WinHttpSendRequest(r, wh.c_str(), (DWORD)-1, (void*)body.data(), (DWORD)body.size(), (DWORD)body.size(), 0) && WinHttpReceiveResponse(r, nullptr)) {
        WinHttpQueryHeaders(r, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, nullptr, &status, &n, nullptr);
        wchar_t loc[256] = L""; n = sizeof(loc); WinHttpQueryHeaders(r, WINHTTP_QUERY_LOCATION, nullptr, loc, &n, nullptr);
        for (wchar_t* p = loc; *p; ++p) ort += (char)*p;
        char b[4096]; DWORD g; while (WinHttpReadData(r, b, sizeof(b), &g) && g) antwort.append(b, g);
    }
    WinHttpCloseHandle(r); WinHttpCloseHandle(c); WinHttpCloseHandle(s);
    return (int)status;
}

int main(int argc, char** argv) {
    setvbuf(stdout, nullptr, _IONBF, 0);
    if (argc < 7) return 2;
    const int port = atoi(argv[1]), fps = atoi(argv[4]), kbit = atoi(argv[5]), sek = atoi(argv[6]);
    const string token = argv[2], codec = argc > 7 ? argv[7] : "h264"; const bool piep = argc > 8;
    ifstream f(argv[3], ios::binary); vector<char> d((istreambuf_iterator<char>(f)), {});
    vector<size_t> au;   // Bildanfaenge an den Access-Unit-Trennern (NAL 9)
    for (size_t i = 0; i + 4 < d.size(); ++i) if (!d[i] && !d[i + 1] && !d[i + 2] && d[i + 3] == 1 && (d[i + 4] & 0x1F) == 9) au.push_back(i);
    if (au.size() < 10) { printf("sender: zu wenige Bilder\n"); return 2; }
    au.push_back(d.size());

    rtc::Configuration cfg; cfg.disableAutoGathering = true;
    auto pc = make_shared<rtc::PeerConnection>(cfg);
    atomic<int> zustand{ 0 };
    pc->onStateChange([&](rtc::PeerConnection::State s) { zustand = (int)s; });
    const uint32_t ssrc = 0x5150;
    rtc::Description::Audio ad("0", rtc::Description::Direction::SendOnly); ad.addOpusCodec(111); ad.addSSRC(ssrc, "cn", "ms", "ms-audio");
    auto at = pc->addTrack(ad);
    auto ac = make_shared<rtc::RtpPacketizationConfig>(ssrc, "cn", (uint8_t)111, rtc::OpusRtpPacketizer::DefaultClockRate);
    auto ap = make_shared<rtc::OpusRtpPacketizer>(ac); ap->addToChain(make_shared<rtc::RtcpSrReporter>(ac)); ap->addToChain(make_shared<rtc::RtcpNackResponder>()); at->setMediaHandler(ap);
    rtc::Description::Video vd("1", rtc::Description::Direction::SendOnly); vd.addSSRC(ssrc + 1, "cn", "ms", "ms-video");
    vd.addExtMap(rtc::Description::Entry::ExtMap(1, "urn:ietf:params:rtp-hdrext:sdes:mid")); vd.addExtMap(rtc::Description::Entry::ExtMap(2, "urn:ietf:params:rtp-hdrext:sdes:rtp-stream-id"));
    if (codec == "av1") vd.addAV1Codec(96); else vd.addH264Codec(96);
    auto vc = make_shared<rtc::RtpPacketizationConfig>(ssrc + 1, "cn", (uint8_t)96, rtc::H264RtpPacketizer::ClockRate); vc->midId = 1; vc->ridId = 2; vc->mid = "1"; vc->rid = "0";
    auto vp = make_shared<rtc::H264RtpPacketizer>(rtc::NalUnit::Separator::StartSequence, vc, 1200);
    vp->addToChain(make_shared<rtc::RtcpSrReporter>(vc)); vp->addToChain(make_shared<rtc::RtcpNackResponder>(4000));
    vp->addToChain(make_shared<rtc::PacingHandler>((double)kbit * 10000, chrono::milliseconds(5)));
    auto vt = pc->addTrack(vd); vt->setMediaHandler(vp);
    pc->setLocalDescription();
    string antwort, ort; const int st = http(L"POST", port, "/whip", token, string(*pc->localDescription()), antwort, ort);
    printf("sender: POST %d\n", st);
    if (st != 201) return 3;
    pc->setRemoteDescription(rtc::Description(antwort, "answer")); pc->gatherLocalCandidates();
    for (int i = 0; i < 500 && zustand != (int)rtc::PeerConnection::State::Connected; ++i) this_thread::sleep_for(chrono::milliseconds(10));
    if (zustand != (int)rtc::PeerConnection::State::Connected) { printf("sender: keine Verbindung (Zustand %d)\n", zustand.load()); return 4; }
    printf("sender: verbunden\n");

    timeBeginPeriod(1);
    int e; OpusEncoder* oe = opus_encoder_create(48000, 2, OPUS_APPLICATION_AUDIO, &e); opus_encoder_ctl(oe, OPUS_SET_BITRATE(160000));
    const auto t0 = chrono::steady_clock::now(); size_t bild = 0, ton = 0; vector<float> pcm(1920); unsigned char o[4000];
    while (true) {
        const double t = chrono::duration<double>(chrono::steady_clock::now() - t0).count(); if (t > sek) break;
        if (t < 0.0) break;
        while (bild < t * fps) {
            const size_t i = bild % (au.size() - 1); vc->timestamp = (uint32_t)(bild * 90000 / fps);
            if (vt->isOpen()) vt->send(reinterpret_cast<const byte*>(d.data() + au[i]), au[i + 1] - au[i]); ++bild;
        }
        while (ton * 0.02 < t) {
            for (int i = 0; i < 960; ++i) pcm[2 * i] = pcm[2 * i + 1] = (piep && ton % 100 >= 5 ? 0.0f : 0.3f) * (float)sin(2 * 3.14159265358979 * 440 * (double)(ton * 960 + i) / 48000);
            const int n = opus_encode_float(oe, pcm.data(), 960, o, sizeof(o)); ac->timestamp = (uint32_t)(ton * 960);
            if (n > 0 && at->isOpen()) at->send(reinterpret_cast<const byte*>(o), (size_t)n); ++ton;
        }
        if (zustand != (int)rtc::PeerConnection::State::Connected) { printf("sender: getrennt nach %.1f s\n", t); break; }
        this_thread::sleep_for(chrono::milliseconds(1));
    }
    timeEndPeriod(1);
    printf("sender: gesendet %zu Bilder, %zu Tonpakete\n", bild, ton);
    pc->close(); string x, y; printf("sender: DELETE %d\n", http(L"DELETE", port, ort, token, "", x, y));
    return 0;
}
