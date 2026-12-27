#include "relay_core.h"
#include "nachliefern.h"
#include "rtc/rtc.hpp"
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <random>
#include <atomic>
#include <cstdio>

using std::string;
using std::vector;
using std::shared_ptr;
using std::make_shared;

static int64_t nowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

static string randomId() {
    static const char* hex = "0123456789abcdef";
    std::random_device rd; string s; s.reserve(32);
    for (int i = 0; i < 32; ++i) s += hex[rd() % 16];
    return s;
}

// Groesste RTP-Nutzlast je Paket. libdatachannel rechnet mit 1280 - 12 (RTP) - 8 (UDP) -
// 40 (IPv6) = 1220 (rtc.h RTC_DEFAULT_MAX_FRAGMENT_SIZE), vergisst aber die MID-Header-
// Extension (rtppacketizer.cpp: 4 + 1 + mid, auf 4 gerundet = 8 Byte) und den SRTP-Auth-Tag
// (AES128_CM_HMAC_SHA1_80: 10 Byte, dtlssrtptransport.cpp). Real: 12+8+1220+10+8+40 = 1298
// > 1280 = IPv6-Mindest-MTU (RFC 8200 §5) -> auf solchen Pfaden gehen grosse Pakete verloren.
// 1180: 1180+12+8+10+8+40 = 1258, Reserve 22 Byte (laengere MID, TURN-ChannelData 4 Byte).
static constexpr size_t kMaxRtpPayload = 1180;
// NACK-Verlauf (Pakete) fuer Video. Standard 512 (rtcpnackresponder.hpp) = bei 25 Mbit/s und
// ~1180-Byte-Paketen nur ~190 ms (25e6/8/1180 = ~2650 Pakete/s) - kuerzer als die RTT plus
// NACK-Verzoegerung typischer Internet-Zuschauer. 4096 = ~1,5 s bei 25 Mbit/s, ~0,8 s beim
// UI-Maximum 50 Mbit/s (index.html, dann LAN). Speicher ~5 MB je Video-Session.
static constexpr size_t kNackHistory = 4096;

// H.264-PT aus dem Offer waehlen: NUR packetization-mode=1. libdatachannels H264RtpPacketizer
// zerlegt grosse NAL-Units per FU-A; im Single-NAL-Modus (mode 0, Default ohne fmtp) sind
// FU-A laut RFC 6184 §6.2 verboten. Gibt es keinen mode-1-Eintrag, ist H.264 fuer diesen
// Zuschauer nicht moeglich (-1). Reihenfolge des Offers bleibt die Praeferenz (wie bisher).
static int pickH264Pt(const rtc::Description::Media* m) {
    for (int pt : m->payloadTypes()) {
        const auto* map = m->rtpMap(pt);
        if (!map || map->format != "H264") continue;
        for (const auto& f : map->fmtps)
            if (f.find("packetization-mode=1") != string::npos) return pt;
    }
    return -1;
}
// H.264-Keyframe-Schnelltest fuer die Sende-Queue: NAL-Typen bis zur ersten Slice pruefen
// (AUD/SPS/PPS/SEI stehen davor und sind klein) - IDR (5) = Keyframe, Nicht-IDR-Slice (1) = nein.
static bool h264IsIdrQuick(const uint8_t* d, size_t n) {
    for (size_t i = 0; i + 3 < n; ++i) {
        if (d[i] == 0 && d[i + 1] == 0 && d[i + 2] == 1) {
            int t = d[i + 3] & 0x1F;
            if (t == 5) return true;
            if (t == 1) return false;
            i += 2;
        }
    }
    return false;
}
// AV1-PT aus dem Offer waehlen (Chrome/Firefox/Edge bieten AV1 an, Safari nicht)
static int pickAv1Pt(const rtc::Description::Media* m) {
    for (int pt : m->payloadTypes()) {
        const auto* map = m->rtpMap(pt);
        if (map && map->format == "AV1") return pt;
    }
    return -1;
}
static int pickOpusPt(const rtc::Description::Media* m) {
    for (int pt : m->payloadTypes()) {
        const auto* map = m->rtpMap(pt);
        if (map && map->format == "opus") return pt;
    }
    return -1;
}

struct RelayCore::Session {
    string id, userAgent, query;
    int64_t createdMs = 0;
    shared_ptr<rtc::PeerConnection> pc;
    shared_ptr<rtc::Track> video, audio;
    shared_ptr<Nachlieferung> nach;   // Wiederholung verlorener Bildpakete, begrenzt
    shared_ptr<rtc::RtpPacketizationConfig> vCfg, aCfg;
    bool vFirst = true;             // erst ab erstem Keyframe senden (H.264: SPS/PPS+IDR; AV1: SeqHdr+Key)
    bool vAv1 = false;              // dieser Zuschauer bekommt den AV1-Zweig (SDP-Offer konnte AV1)
    // RTP-Timestamps laufen relativ weiter: bei PTS-Sprung (Capture-Neustart = neue Zeitbasis)
    // laeuft der Zeitstempel um die WIRKLICH vergangene Zeit weiter (seitSprung). Frueher war es
    // nur ein Frame-Schritt: nach gut 1 s Pause hielt der Browser den Ton dann fuer verspaetet und
    // puffert ihn bis zu 1 s - Ton hinter dem Bild fuer rund 25 s (gemessen, _testlab/obs).
    uint64_t vLastPts = 0, aLastPts = 0; bool vTsSet = false, aTsSet = false;
    int64_t vLastMs = 0, aLastMs = 0;
    uint32_t vTs = 0, aTs = 0;
    uint64_t bytesSent = 0;         // selbst gezaehlt (pc->bytesSent() zaehlt nur Data-Channels)
    // Diagnose je Zuschauer. Bisher war von aussen NICHT erkennbar, ob ein Zuschauer
    // ueberhaupt jemals sein erstes Keyframe bekommt (vFirst-Tor) oder ob Senden fehlschlaegt:
    // der Rueckgabewert von send() wurde nur fuer bytesSent benutzt, Exceptions verschluckte
    // ein leeres catch. Genau das kostete uns die Fehlersuche "Verbindung steht, kein Bild".
    uint64_t sendOk = 0, sendFail = 0, sendEx = 0;
    bool gateLogged = false;        // "erstes Keyframe durchgelassen" schon gemeldet?
    int64_t openedMs = 0;           // wann das Tor aufging (0 = nie)
    // AV1-Waechter (Lehre aus dem Schwarzbild mit neuen NVIDIA-Treibern, 2026-10): der
    // Browser EMPFING damals jedes Bild, konnte aber keines dekodieren und forderte per
    // PLI pausenlos neue Keyframes - fuer uns unsichtbar, die Verbindung "lief". Jetzt
    // zaehlen wir die PLIs aus dem RTCP-Rueckkanal: wer trotz mehrerer zugestellter
    // Keyframes weiter nur Keyframes anfordert, dekodiert nichts -> auf H.264 umschalten.
    // Letzter Empfangsbericht zum Bild: oben die hoechste erhaltene Folgenummer (mit Umlaeufen), unten die Summe der
    // verlorenen Pakete. Kommt mit dem RTCP-Rueckkanal an, auch wenn die HTTP-Meldungen des Players im Stau stecken.
    std::atomic<uint64_t> rr{ 0 }; std::atomic<bool> rrDa{ false }; uint16_t vSeqStart = 0;   // vSeqStart = erste gesendete Folgenummer
    int h264Pt = -1;                // H.264-PT aus dem Offer (Fallback-Ziel; -1 = Browser kann kein H.264)
    std::atomic<uint32_t> pli{ 0 }; // PLI/FIR-Anfragen des Zuschauers (libdatachannel-Thread)
    uint32_t keySent = 0;           // Keyframes seit Toroeffnung
    uint32_t pliAtKey = 0;          // PLI-Stand beim letzten Keyframe
    uint32_t pliStreak = 0;         // Keyframe-Abstaende in Folge, in denen der Zuschauer ein Keyframe angefordert hat
    bool fallback = false;          // bereits von AV1 auf H.264 umgeschaltet
    uint32_t pliLogged = 0;         // letzter gemeldeter PLI-Stand (Diagnosezeile 1x je Anstieg)
    std::atomic<bool> connected{ false };   // PeerConnection war mindestens einmal "connected"
};

// RTCP-Verbundpaket nach Keyframe-Anfragen durchsuchen: PSFB (PT 206) mit FMT 1 = PLI,
// FMT 4 = FIR. Alles andere (RR, NACK, REMB, SDES) zaehlt nicht.
static uint32_t countKeyframeRequests(const rtc::binary& b) {
    uint32_t n = 0; size_t i = 0;
    while (i + 4 <= b.size()) {
        uint8_t b0 = (uint8_t)b[i], pt = (uint8_t)b[i + 1];
        size_t words = ((size_t)(uint8_t)b[i + 2] << 8) | (uint8_t)b[i + 3];
        if ((b0 >> 6) != 2) break;                                    // kein RTCP v2
        if (pt == 206 && ((b0 & 0x1F) == 1 || (b0 & 0x1F) == 4)) ++n;
        i += (words + 1) * 4;
    }
    return n;
}

// Empfangsbericht (SR/RR, PT 200/201) zur Bildspur suchen.
static bool leseEmpfangsbericht(const rtc::binary& b, uint32_t ssrc, uint64_t& aus) {
    auto u32 = [&](size_t p) { return ((uint32_t)(uint8_t)b[p] << 24) | ((uint32_t)(uint8_t)b[p + 1] << 16) | ((uint32_t)(uint8_t)b[p + 2] << 8) | (uint32_t)(uint8_t)b[p + 3]; };
    bool da = false; size_t i = 0;
    while (i + 4 <= b.size()) {
        const uint8_t b0 = (uint8_t)b[i], pt = (uint8_t)b[i + 1];
        if ((b0 >> 6) != 2) break;
        const size_t ende = i + ((((size_t)(uint8_t)b[i + 2] << 8) | (uint8_t)b[i + 3]) + 1) * 4;
        if (ende > b.size()) break;
        if (pt == 200 || pt == 201) {
            size_t p = i + (pt == 200 ? 28 : 8);
            for (int n = b0 & 0x1F; n > 0 && p + 24 <= ende; --n, p += 24) if (u32(p) == ssrc) { aus = ((uint64_t)u32(p + 8) << 32) | (u32(p + 4) & 0xFFFFFF); da = true; }
        }
        i = ende;
    }
    return da;
}

// Verworfene Pakete SICHTBAR machen. libjuice meldet einen vollen Sendepuffer nur mit
// JLOG_INFO("Send failed, buffer is full") - auf Log-Level Warning war das unsichtbar,
// obwohl genau dort Pakete im EIGENEN Prozess verloren gehen (nicht blockierender
// Socket: was nicht in den Puffer passt, ist weg). Wir hoeren jetzt auf Info, geben
// aber nicht die volle Flut aus, sondern zaehlen nur diesen Fall und melden ihn 1x/s.
std::atomic<uint64_t> g_sendBufFull{ 0 };
static void relayLogFilter(rtc::LogLevel lev, std::string msg) {
    if (msg.find("buffer is full") != std::string::npos) {
        uint64_t n = ++g_sendBufFull;
        static std::atomic<uint64_t> lastReport{ 0 };
        uint64_t now = (uint64_t)std::chrono::duration_cast<std::chrono::seconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
        uint64_t prev = lastReport.load();
        if (now != prev && lastReport.compare_exchange_strong(prev, now))
            printf("relay: SENDEPUFFER VOLL - %llu Pakete im eigenen Prozess verworfen\n",
                   (unsigned long long)n);
        return;
    }
    if (lev <= rtc::LogLevel::Warning) printf("relay: %s\n", msg.c_str());
}
RelayCore::RelayCore(const RelayConfig& cfg) : cfg_(cfg) {
    rtc::InitLogger(rtc::LogLevel::Info, relayLogFilter);
    sender_ = std::thread([this] { sendLoop(); });   // Sende-Thread (s. pushVideoAU im Header)
}
RelayCore::~RelayCore() {
    qRun_ = false; qcv_.notify_all();
    if (sender_.joinable()) sender_.join();
    std::lock_guard<std::mutex> lk(mx_);
    sessions_.clear();
}

// Ingest-seitige Enqueue-Stubs + Sende-Thread (Entkopplung, s. Header). Queue-Limit 240
// Eintraege (~2s Video + Ton bei 60fps): laeuft der Sende-Thread dauerhaft hinterher
// (langsamer Zuschauer), fliegt das AELTESTE raus - der Ingest blockiert NIE.
// Verlustbehandlung (Pruefbericht "Verluste im Relay werden blind weitergereicht"): faellt
// ein Video-Eintrag heraus, sind alle folgenden Bilder desselben Codecs bis zum naechsten
// Keyframe nicht dekodierbar (sie referenzieren das verlorene). Statt sie trotzdem zu senden
// (Artefakte bis zum naechsten Keyframe), werden sie verworfen; das naechste Keyframe kommt
// spaetestens nach 1 s (GOP im Capture: NVENC idrPeriod = fps, AMF erzwingt je Sekunde ein
// IDR/Key-Frame, QSV GopPicSize = fps mit IdrInterval 0 - lumora-capture/main.cpp).
static bool av1HasSeqHdr(const uint8_t* d, size_t n);
static bool queueItemIsKey(int kind, const uint8_t* d, size_t n) {
    return kind == 0 ? h264IsIdrQuick(d, n) : kind == 1 ? av1HasSeqHdr(d, n) : true;
}
void RelayCore::dropOldestLocked() {
    QItem old = std::move(q_.front()); q_.pop_front(); ++qDropped_;
    if (old.kind > 1) return;                         // Ton: einzelner Opus-Frame, unabhaengig
    // Abhaengige Bilder desselben Codecs bis zum naechsten Keyframe in der Queue mit verwerfen
    bool keyFound = false;
    for (auto it = q_.begin(); it != q_.end();) {
        if (it->kind != old.kind) { ++it; continue; }
        if (it->key) { keyFound = true; break; }
        it = q_.erase(it); ++qDropped_;
    }
    if (!keyFound) { waitKey_[old.kind] = true; waitKeySince_[old.kind] = nowMs(); }
}
void RelayCore::pushVideo(int kind, const uint8_t* d, size_t len, uint64_t pts90k) {
    bool key = queueItemIsKey(kind, d, len);
    std::lock_guard<std::mutex> lk(qmx_);
    if (waitKey_[kind]) {
        if (!key && nowMs() - waitKeySince_[kind] < kWaitKeyMaxMs) { ++qDropped_; return; }
        waitKey_[kind] = false;
    }
    if (q_.size() >= 240) dropOldestLocked();
    q_.push_back({ kind, std::vector<uint8_t>(d, d + len), pts90k, key });
    qcv_.notify_one();
}
void RelayCore::pushVideoAU(const uint8_t* au, size_t len, uint64_t pts90k) { pushVideo(0, au, len, pts90k); }
void RelayCore::pushVideoAuAv1(const uint8_t* tu, size_t len, uint64_t pts90k) { pushVideo(1, tu, len, pts90k); }
void RelayCore::pushAudioFrame(const uint8_t* pkt, size_t len, uint64_t pts90k) {
    std::lock_guard<std::mutex> lk(qmx_);
    if (q_.size() >= 240) dropOldestLocked();
    q_.push_back({ 2, std::vector<uint8_t>(pkt, pkt + len), pts90k, true });
    qcv_.notify_one();
}
void RelayCore::videoLoss(bool av1) {
    std::lock_guard<std::mutex> lk(qmx_);
    int k = av1 ? 1 : 0;
    waitKey_[k] = true; waitKeySince_[k] = nowMs();
}
void RelayCore::sendLoop() {
    for (;;) {
        QItem it;
        {
            std::unique_lock<std::mutex> lk(qmx_);
            qcv_.wait(lk, [this] { return !q_.empty() || !qRun_; });
            if (!qRun_ && q_.empty()) return;
            it = std::move(q_.front()); q_.pop_front();
        }
        if (it.kind == 0) sendVideoAU(it.data.data(), it.data.size(), it.pts);
        else if (it.kind == 1) sendVideoAuAv1(it.data.data(), it.data.size(), it.pts);
        else sendAudioFrame(it.data.data(), it.data.size(), it.pts);
    }
}

void RelayCore::setIceConfig(vector<string> hosts, vector<RelayIceServer> servers) {
    std::lock_guard<std::mutex> lk(mx_);
    cfg_.additionalHosts = std::move(hosts);
    cfg_.iceServers = std::move(servers);
}

void RelayCore::setCodecMode(const string& mode) {
    std::lock_guard<std::mutex> lk(mx_);
    codecMode_ = (mode == "h264" || mode == "av1") ? mode : "auto";
    printf("relay: codec-mode -> %s\n", codecMode_.c_str());
}

void RelayCore::codecDemand(bool& needH264, bool& needAv1) {
    needH264 = false; needAv1 = false;
    std::lock_guard<std::mutex> lk(mx_);
    dropClosed();
    // Ueber ALLE offenen Sessions inkl. lokaler Host-Vorschau: die Vorschau ist AV1-faehig
    // und traegt unter auto/av1 zum AV1-Bedarf bei - sie allein loest also KEINEN Doppel-Encode
    // aus (nur einen AV1-Encoder). Erst ein echter H.264-Zuschauer setzt needH264.
    // Nie verbundene Sessions (z. B. aufgegebene Aufbauten) treiben den Bedarf nur waehrend
    // kDemandGraceMs - sonst lief bis zum ICE-Timeout ggf. ein zweiter Encoder umsonst.
    const int64_t now = nowMs();
    for (auto& s : sessions_) {
        if (!s->video) continue;
        if (!s->connected.load() && now - s->createdMs > kDemandGraceMs) continue;
        if (s->vAv1) needAv1 = true; else needH264 = true;
    }
}

string RelayCore::createSession(const string& offerSdp, const string& userAgent,
                                const string& query, string& outSessionId, string& outError) {
    RelayConfig cfg; string codecMode;
    {
        std::lock_guard<std::mutex> lk(mx_);
        dropClosed();
        // Obergrenze (Pruefbericht "Keine Obergrenze fuer Sessions"): Aufbauten im Gange zaehlen
        // mit, sonst koennten parallele Requests die Grenze gemeinsam ueberschreiten.
        if (sessions_.size() + pending_ >= kMaxSessions) {
            printf("relay: Session abgelehnt - Obergrenze %zu erreicht\n", kMaxSessions);
            outError = "limit"; return "";
        }
        ++pending_;
        cfg = cfg_; codecMode = codecMode_;
    }
    // Reservierung in JEDEM Rueckkehrpfad freigeben
    struct PendingGuard { RelayCore* c; ~PendingGuard() { std::lock_guard<std::mutex> lk(c->mx_); --c->pending_; } } pendingGuard{ this };
    outError = "invalid";
    bool allowAv1 = (codecMode != "h264");

    rtc::Configuration rc;
    rc.portRangeBegin = rc.portRangeEnd = cfg.icePort;
    rc.enableIceUdpMux = true;                 // alle Sessions teilen sich den einen UDP-Port
    for (const auto& s : cfg.iceServers) {
        // ctrl_server.cpp prueft die URL schon; hier trotzdem im try, damit ein einzelner
        // kaputter Eintrag nie mehr JEDE Session mit HTTP 500 lahmlegt (Pruefbericht).
        try {
            rtc::IceServer is(s.url);
            if (!s.user.empty()) { is.username = s.user; is.password = s.pass; }
            rc.iceServers.push_back(std::move(is));
        } catch (...) { printf("relay: ICE-Server verworfen (ungueltige URL)\n"); }
    }

    auto sess = make_shared<Session>();
    sess->id = randomId(); sess->userAgent = userAgent; sess->query = query;
    sess->createdMs = nowMs();
    sess->pc = make_shared<rtc::PeerConnection>(rc);
    {   // "war verbunden" merken: nie verbundene Sessions laufen ab (dropClosed) und zaehlen
        // nicht unbegrenzt zum Codec-Bedarf (codecDemand). weak_ptr: kein Zyklus pc <-> Session.
        std::weak_ptr<Session> w = sess;
        sess->pc->onStateChange([w](rtc::PeerConnection::State st) {
            if (st == rtc::PeerConnection::State::Connected) if (auto s = w.lock()) s->connected = true;
        });
    }

    // Tracks entstehen aus den m-Lines des Offers (Client bietet recvonly an -> wir senden)
    std::weak_ptr<Session> wsess = sess;
    sess->pc->onTrack([this, wsess, allowAv1](shared_ptr<rtc::Track> track) {
        auto s = wsess.lock(); if (!s) return;
        auto desc = track->description();
        const string type = desc.type();
        // MID-Header-Extension setzen: Chrome ordnet BUNDLE-Pakete ohne signalisierte SSRC
        // NUR ueber die MID-Extension der richtigen m-Line zu (sonst: stiller Discard).
        auto findMidId = [](rtc::Description::Media* m) -> uint8_t {
            for (int id : m->extIds()) {
                const auto* em = m->extMap(id);
                if (em && em->uri == "urn:ietf:params:rtp-hdrext:sdes:mid") return (uint8_t)id;
            }
            return 0;
        };
        if (type == "video") {
            // Codec pro Zuschauer: AV1, wenn der Modus es erlaubt (auto/av1) UND der Browser es
            // anbietet - NICHT an av1Active_ gekoppelt (das waere ein Bootstrapping-Deadlock:
            // kein AV1-Ingest -> H.264 gewaehlt -> kein AV1-Bedarf -> AV1 startet nie). Die
            // AV1-Frames kommen, sobald der Capture AV1 hochgefahren hat (~1-2s beim Erst-AV1-
            // Zuschauer). Sonst H.264-Fallback (Safari, aeltere Geraete).
            int av1Pt = allowAv1 ? pickAv1Pt(&desc) : -1;
            if (av1Pt >= 0) {
                s->vAv1 = true;
                s->vCfg = make_shared<rtc::RtpPacketizationConfig>(
                    (rtc::SSRC)0x4C4D5257, "k-toolz-video", (uint8_t)av1Pt, rtc::AV1RtpPacketizer::ClockRate);
                s->vCfg->midId = findMidId(&desc); s->vCfg->mid = desc.mid(); s->vSeqStart = s->vCfg->sequenceNumber;
                // Sende-SSRC signalisieren: nur dann ordnet libdatachannel eingehendes
                // RTCP (NACK/PLI/RR) unserem Track zu - sonst wird es verworfen und es
                // findet KEINE Paketwiederholung statt (jeder Verlust bleibt sichtbar).
                desc.addSSRC((uint32_t)0x4C4D5257, "k-toolz-video");
                track->setDescription(desc);
                auto pk = make_shared<rtc::AV1RtpPacketizer>(rtc::AV1RtpPacketizer::Packetization::TemporalUnit, s->vCfg, kMaxRtpPayload);
                pk->addToChain(make_shared<rtc::RtcpSrReporter>(s->vCfg));
                pk->addToChain(s->nach = make_shared<Nachlieferung>(kNackHistory));
                track->setMediaHandler(pk);
                s->h264Pt = pickH264Pt(&desc);                  // Fallback-Ziel fuer den AV1-Waechter
                std::weak_ptr<Session> w = s;                   // RTCP-Rueckkanal: Keyframe-Anfragen zaehlen
                track->onMessage([w](rtc::binary b) { if (auto ss = w.lock()) { ss->pli += countKeyframeRequests(b); uint64_t r; if (leseEmpfangsbericht(b, 0x4C4D5257, r)) { ss->rr = r; ss->rrDa = true; } } }, nullptr);
                s->video = track;
                return;
            }
            int pt = pickH264Pt(&desc); if (pt < 0) return;
            s->vCfg = make_shared<rtc::RtpPacketizationConfig>(
                (rtc::SSRC)0x4C4D5256, "k-toolz-video", (uint8_t)pt, rtc::H264RtpPacketizer::ClockRate);
            s->vCfg->midId = findMidId(&desc); s->vCfg->mid = desc.mid(); s->vSeqStart = s->vCfg->sequenceNumber;
            desc.addSSRC((uint32_t)0x4C4D5256, "k-toolz-video");   // s.o. - ohne SSRC kein NACK
            track->setDescription(desc);
            auto pk = make_shared<rtc::H264RtpPacketizer>(rtc::NalUnit::Separator::StartSequence, s->vCfg, kMaxRtpPayload);
            pk->addToChain(make_shared<rtc::RtcpSrReporter>(s->vCfg));
            pk->addToChain(s->nach = make_shared<Nachlieferung>(kNackHistory));
            track->setMediaHandler(pk);
            std::weak_ptr<Session> w = s;                       // PLIs nur zaehlen (Diagnose), kein weiterer Fallback
            track->onMessage([w](rtc::binary b) { if (auto ss = w.lock()) { ss->pli += countKeyframeRequests(b); uint64_t r; if (leseEmpfangsbericht(b, 0x4C4D5256, r)) { ss->rr = r; ss->rrDa = true; } } }, nullptr);
            s->video = track;
        } else if (type == "audio") {
            int pt = pickOpusPt(&desc); if (pt < 0) return;
            s->aCfg = make_shared<rtc::RtpPacketizationConfig>(
                (rtc::SSRC)0x4C4D5241, "k-toolz-audio", (uint8_t)pt, rtc::OpusRtpPacketizer::DefaultClockRate);
            s->aCfg->midId = findMidId(&desc); s->aCfg->mid = desc.mid();
            auto pk = make_shared<rtc::OpusRtpPacketizer>(s->aCfg);
            pk->addToChain(make_shared<rtc::RtcpSrReporter>(s->aCfg));
            pk->addToChain(make_shared<rtc::RtcpNackResponder>());
            track->setMediaHandler(pk);
            track->onMessage([](rtc::binary) {}, nullptr);
            s->audio = track;
        }
    });

    // Gathering synchron abwarten (lokale Host-Kandidaten auf festem Port: schnell; TURN: bis ~3s).
    // Zustand als shared_ptr, NICHT als Referenz auf lokale Variablen: das Abmelden des
    // Callbacks unten wartet nicht auf einen GERADE LAUFENDEN Aufruf - der haette nach dem
    // Timeout-Return dieser Funktion in freigegebene Stack-Variablen geschrieben.
    struct Gather { std::mutex m; std::condition_variable cv; bool done = false; };
    auto gs = std::make_shared<Gather>();
    sess->pc->onGatheringStateChange([gs](rtc::PeerConnection::GatheringState st) {
        if (st == rtc::PeerConnection::GatheringState::Complete) {
            std::lock_guard<std::mutex> lk(gs->m); gs->done = true; gs->cv.notify_all();
        }
    });

    try {
        // setRemoteDescription(Offer) erzeugt die Answer AUTOMATISCH (Auto-Negotiation).
        // KEIN zusaetzliches setLocalDescription() - das wuerde die fertige Answer durch
        // ein neues Offer ersetzen (a=setup:actpass -> Browser lehnt ab).
        sess->pc->setRemoteDescription(rtc::Description(offerSdp, "offer"));
    } catch (const std::exception&) { try { sess->pc->close(); } catch (...) {} return ""; }
    // onTrack laeuft SYNCHRON in setRemoteDescription (impl/peerconnection.cpp:
    // processLocalDescription -> triggerTrack -> triggerPendingTracks). Ohne Video-Track
    // (Offer ohne Video, kein AV1 und kein H.264 mit packetization-mode=1) bekaeme der
    // Zuschauer nie ein Bild - Fehler statt 201 (Pruefbericht "Session ohne Video").
    if (!sess->video) {
        printf("relay: Session abgelehnt - Offer ohne nutzbaren Video-Codec\n");
        try { sess->pc->close(); } catch (...) {}
        outError = "no-video"; return "";
    }

    {
        std::unique_lock<std::mutex> lk(gs->m);
        gs->cv.wait_for(lk, std::chrono::milliseconds(3000), [&] { return gs->done; });
    }
    // Callback abmelden (best effort); ein nachlaufender Aufruf schreibt dank shared_ptr
    // nur noch in den gemeinsamen Gather-Zustand, nie in freigegebenen Stack.
    sess->pc->onGatheringStateChange(nullptr);
    auto local = sess->pc->localDescription();
    if (!local) { try { sess->pc->close(); } catch (...) {} return ""; }
    string sdp = string(*local);

    // Oeffentliche Hosts (Router-IP/IPv6) als zusaetzliche Host-Kandidaten eintragen -
    // Ersatz fuer mediamtx' webrtcAdditionalHosts (libdatachannel kennt das Konzept nicht).
    if (!cfg.additionalHosts.empty()) {
        string extra;
        uint32_t prio = 1686052607u;   // knapp unter typischer srflx-Prioritaet
        int foundation = 900;
        for (const auto& h : cfg.additionalHosts) {
            extra += "a=candidate:" + std::to_string(foundation++) + " 1 UDP " +
                     std::to_string(prio--) + " " + h + " " + std::to_string(cfg.icePort) +
                     " typ host\r\n";
        }
        // Vor "a=end-of-candidates", sonst ans Ende der ERSTEN Media-Section: libdatachannel
        // schreibt Kandidaten nur dort (description.cpp generateSdp, BUNDLE). Frueher landeten
        // sie ohne end-of-candidates (Gathering nicht fertig) am SDP-Ende = letzte m-Section.
        size_t pos = sdp.find("a=end-of-candidates");
        if (pos == string::npos) {
            size_t m1 = sdp.find("\r\nm=");
            size_t m2 = m1 == string::npos ? string::npos : sdp.find("\r\nm=", m1 + 2);
            pos = m2 == string::npos ? sdp.size() : m2 + 2;
        }
        sdp.insert(pos, extra);
    }

    {
        std::lock_guard<std::mutex> lk(mx_);
        dropClosed();
        sessions_.push_back(sess);
    }
    // Codec-Zuteilung sichtbar machen (Beweis fuer die Reihenfolge Push vs. Connect im Log)
    printf("relay: %s Session neu -> %s (Modus %s)\n", sess->id.substr(0, 6).c_str(),
           sess->vAv1 ? "AV1" : (sess->video ? "H264" : "ohne Video"), codecMode.c_str());
    outSessionId = sess->id;
    outError.clear();
    return sdp;
}

bool RelayCore::deleteSession(const string& id) {
    std::lock_guard<std::mutex> lk(mx_);
    for (auto it = sessions_.begin(); it != sessions_.end(); ++it) {
        if ((*it)->id == id) {
            try { (*it)->pc->close(); } catch (...) {}
            sessions_.erase(it);
            return true;
        }
    }
    return false;
}

vector<RelaySessionInfo> RelayCore::listSessions() {
    std::lock_guard<std::mutex> lk(mx_);
    dropClosed();
    vector<RelaySessionInfo> out;
    for (auto& s : sessions_) {
        RelaySessionInfo i;
        i.id = s->id; i.userAgent = s->userAgent; i.query = s->query; i.createdMs = s->createdMs;
        i.bytesSent = s->bytesSent;
        i.rrDa = s->rrDa.load(); const uint64_t rr = s->rr.load(); i.rrHoechste = (uint32_t)(rr >> 32) - s->vSeqStart;   // Pakete seit Beginn
        if (i.rrHoechste >> 31) i.rrHoechste += 65536;      // erstes erhaltenes Paket lag schon hinter dem Umlauf
        i.rrVerloren = (int32_t)((uint32_t)rr << 8) >> 8;   // 24 Bit mit Vorzeichen (nachgelieferte Pakete zaehlen zurueck)
        rtc::Candidate loc, rem;
        if (s->pc->getSelectedCandidatePair(&loc, &rem)) {
            // Format wie mediamtx: "typ/proto/ip/port" (Shell parst IP als vorletztes Segment)
            const char* typ = "host";
            switch (rem.type()) {
                case rtc::Candidate::Type::ServerReflexive: typ = "srflx"; break;
                case rtc::Candidate::Type::PeerReflexive:   typ = "prflx"; break;
                case rtc::Candidate::Type::Relayed:         typ = "relay"; break;
                default: break;
            }
            string ip = rem.address().value_or("");
            int port = rem.port().value_or(0);
            i.remoteCandidate = string(typ) + "/udp/" + ip + "/" + std::to_string(port);
        }
        out.push_back(std::move(i));
    }
    return out;
}

void RelayCore::dropClosed() {   // mx_ muss gehalten sein
    const int64_t now = nowMs();
    for (auto it = sessions_.begin(); it != sessions_.end();) {
        auto st = (*it)->pc->state();
        if (st == rtc::PeerConnection::State::Closed || st == rtc::PeerConnection::State::Failed) {
            it = sessions_.erase(it);
        } else if (!(*it)->connected.load() && now - (*it)->createdMs > kConnectDeadlineMs) {
            // Nie verbunden (aufgegebener Aufbau, Angreifer-Offer): frei machen
            printf("relay: %s Session verworfen - nach %lld s nie verbunden\n", (*it)->id.substr(0, 6).c_str(), (long long)(kConnectDeadlineMs / 1000));
            try { (*it)->pc->close(); } catch (...) {}
            it = sessions_.erase(it);
        } else ++it;
    }
}

// Annex-B nach NAL-Typen scannen (SPS=7, PPS=8, IDR=5)
static void scanAnnexB(const uint8_t* d, size_t n, bool& hasIdr, size_t& spsPpsEnd) {
    hasIdr = false; spsPpsEnd = 0;
    size_t i = 0;
    while (i + 4 < n) {
        size_t sc = 0;
        if (d[i] == 0 && d[i+1] == 0 && d[i+2] == 1) sc = 3;
        else if (d[i] == 0 && d[i+1] == 0 && d[i+2] == 0 && d[i+3] == 1) sc = 4;
        if (!sc) { ++i; continue; }
        size_t nalStart = i + sc;
        if (nalStart >= n) break;
        int type = d[nalStart] & 0x1F;
        if (type == 5) hasIdr = true;
        // Ende dieses NALs suchen (naechster Startcode)
        size_t j = nalStart;
        while (j + 3 < n && !(d[j] == 0 && d[j+1] == 0 && (d[j+2] == 1 || (d[j+2] == 0 && j + 4 < n && d[j+3] == 1)))) ++j;
        size_t nalEnd = (j + 3 < n) ? j : n;
        if (type == 7 || type == 8) spsPpsEnd = nalEnd;
        i = nalEnd;
    }
}

// Neue Zeitbasis der Quelle: vergangene Zeit seit dem letzten Paket in 90 kHz, auf ganze Schritte gerundet
static int64_t seitSprung(int64_t letzteMs, int64_t schritt) {
    const int64_t n = ((nowMs() - letzteMs) * 90 + schritt / 2) / schritt;
    return (n < 1 ? 1 : n) * schritt;
}

void RelayCore::sendVideoAU(const uint8_t* au, size_t len, uint64_t pts90k) {
    bool hasIdr; size_t spsPpsEnd;
    scanAnnexB(au, len, hasIdr, spsPpsEnd);

    std::lock_guard<std::mutex> lk(mx_);
    ++framesIn_; bytesIn_ += len; lastIngestMs_ = nowMs();
    if (spsPpsEnd > 0) lastSpsPps_.assign(au, au + spsPpsEnd);   // fuer spaeter (derzeit: Encoder sendet SPS/PPS vor jedem IDR)

    for (auto& s : sessions_) {
        if (!s->video || !s->video->isOpen() || !s->vCfg || s->vAv1) continue;
        if (s->vFirst) { if (!hasIdr) continue; s->vFirst = false; s->openedMs = nowMs(); }   // sauberer Einstieg am IDR
        if (!s->gateLogged) { s->gateLogged = true; printf("relay: %s H264 erstes IDR durchgelassen (%zu Bytes)\n", s->id.substr(0, 6).c_str(), len); }
        if (!s->vTsSet) { s->vTs = s->vCfg->startTimestamp; s->vTsSet = true; }
        else {
            int64_t d = (int64_t)pts90k - (int64_t)s->vLastPts;
            if (d < 0 || d > 90000 * 10) d = seitSprung(s->vLastMs, 3000);   // Diskontinuitaet (Capture-Neustart)
            s->vTs += (uint32_t)d;
        }
        s->vLastPts = pts90k; s->vLastMs = nowMs();
        s->vCfg->timestamp = s->vTs;
        try {
            if (s->video->send(reinterpret_cast<const std::byte*>(au), len)) { s->bytesSent += len; ++s->sendOk; }
            else ++s->sendFail;
        } catch (...) { ++s->sendEx; }
    }
}

// AV1-Temporal-Unit (low-overhead OBU-Format) nach OBU_SEQUENCE_HEADER (Typ 1) scannen:
// der Encoder wiederholt den Sequence Header bei jedem Keyframe (repeatSeqHdr bzw.
// KEY_FRAME_ALIGNED) -> sein Vorhandensein ist unser Keyframe-Signal fuer den Einstieg.
static size_t av1SplitBeforeTileData(const uint8_t* d, size_t n);   // Definition unten (Selbsttest)
static bool av1HasSeqHdr(const uint8_t* d, size_t n) {
    size_t i = 0;
    while (i < n) {
        uint8_t hdr = d[i];
        if (hdr & 0x80) return false;                    // forbidden bit -> kein gueltiges OBU
        int type = (hdr >> 3) & 0x0F;
        bool ext = (hdr & 0x04) != 0, hasSize = (hdr & 0x02) != 0;
        if (type == 1) return true;                      // OBU_SEQUENCE_HEADER
        size_t j = i + 1 + (ext ? 1 : 0);
        if (!hasSize) return false;                      // low-overhead ohne Size: Rest = letztes OBU
        uint64_t sz = 0; int shift = 0;                  // leb128
        // leb128 (AV1-Spec 4.10.5): hoechstens 8 Byte, Wert <= 2^32-1; Laenge nie ueber das Ende
        while (j < n) { uint8_t b = d[j++]; sz |= (uint64_t)(b & 0x7F) << shift; if (!(b & 0x80)) break; shift += 7; if (shift > 49) return false; }
        if (sz > 0xFFFFFFFFull || sz > n - j) return false;
        i = j + (size_t)sz;
    }
    return false;
}

static const uint32_t kWaechterFolge = 5;   // so viele Keyframe-Abstaende in Folge mit Keyframe-Anfrage -> H.264
void RelayCore::sendVideoAuAv1(const uint8_t* tu, size_t len, uint64_t pts90k) {
    bool key = av1HasSeqHdr(tu, len);
    std::lock_guard<std::mutex> lk(mx_);
    av1Active_.store(true);
    bytesIn_ += len; lastIngestMs_ = nowMs();
    // Selbsttest-Sabotage (s. setSelftestCorruptAv1): den Original-Fehler von 2026-10 exakt
    // nachstellen - die TU wird VOR den Bilddaten (TILE_GROUP/FRAME) in zwei getrennte
    // Sendungen = zwei RTP-Paketketten zerlegt. libwebrtc sieht ein "Bild" ohne Bilddaten
    // und eines ohne Kopf, verwirft beide und feuert PLIs. (Nutzdaten zu verwuerfeln reicht
    // NICHT: der Hardware-Decoder dekodiert Muell klaglos, 0 PLIs - gemessen.)
    std::vector<uint8_t> teil2;
    if (corruptAv1_) {
        size_t split = av1SplitBeforeTileData(tu, len);
        if (split > 2) {
            teil2 = { 0x12, 0x00 }; teil2.insert(teil2.end(), tu + split, tu + len);
            len = split;   // Teil 1 = TD + Kopf-OBUs; Teil 2 folgt unten mit gleichem Zeitstempel
        }
    }
    for (auto& s : sessions_) {
        if (!s->vAv1 || !s->video || !s->video->isOpen() || !s->vCfg) continue;
        if (s->vFirst) { if (!key) continue; s->vFirst = false; s->openedMs = nowMs(); s->keySent = 0; s->pliStreak = 0; s->pliAtKey = s->pli.load(); }   // sauberer Einstieg am Keyframe
        if (!s->gateLogged) { s->gateLogged = true; printf("relay: %s AV1 erstes Keyframe durchgelassen (%zu Bytes)\n", s->id.substr(0, 6).c_str(), len); }
        // AV1-Waechter: Wer diesen AV1-Strom nicht dekodieren kann, fordert PAUSENLOS Keyframes an -
        // also in jedem Keyframe-Abstand aufs Neue. Darum zaehlt die ununterbrochene Folge solcher
        // Abstaende (kWaechterFolge), nicht die Summe der Anfragen. Die Summe war falsch (Protokoll
        // 25.12.2026): Anfragen werden hier nur gezaehlt, nicht beantwortet; der Browser wiederholt sie
        // bis zum naechsten regulaeren Keyframe mehrmals je Sekunde. Ein Decoder-Anlauf (4 Anfragen in
        // einer Sekunde) und zwei Verlustschuebe Sekunden spaeter ergaben 6 - bei einem Zuschauer, der
        // dazwischen 45-60 Bilder/s dekodierte. Solche Vorfaelle haben Pausen, ein defekter Decoder nicht.
        uint32_t pli = s->pli.load();
        if (key) {
            ++s->keySent;
            if (s->keySent > 1) s->pliStreak = pli > s->pliAtKey ? s->pliStreak + 1 : 0;
            s->pliAtKey = pli;
        }
        if (!s->fallback && s->h264Pt >= 0 && s->pliStreak >= kWaechterFolge && nowMs() - s->openedMs <= 15000) {
            fallbackToH264(*s);
            continue;
        }
        if (!s->vTsSet) { s->vTs = s->vCfg->startTimestamp; s->vTsSet = true; }
        else {
            int64_t d = (int64_t)pts90k - (int64_t)s->vLastPts;
            if (d < 0 || d > 90000 * 10) d = seitSprung(s->vLastMs, 3000);   // Diskontinuitaet (Capture-Neustart)
            s->vTs += (uint32_t)d;
        }
        s->vLastPts = pts90k; s->vLastMs = nowMs();
        s->vCfg->timestamp = s->vTs;
        try {
            if (s->video->send(reinterpret_cast<const std::byte*>(tu), len)) { s->bytesSent += len; ++s->sendOk; }
            else ++s->sendFail;
            if (!teil2.empty()) s->video->send(reinterpret_cast<const std::byte*>(teil2.data()), teil2.size());   // Sabotage, s.o.
        } catch (...) { ++s->sendEx; }
    }
}

// Offset des ersten OBUs mit Bilddaten (TILE_GROUP=4 oder FRAME=6) in einer Temporal Unit,
// 0 wenn keines gefunden. Nur fuer die Selbsttest-Sabotage oben.
static size_t av1SplitBeforeTileData(const uint8_t* d, size_t n) {
    size_t i = 0;
    while (i < n) {
        uint8_t hdr = d[i];
        if (hdr & 0x80) return 0;
        int type = (hdr >> 3) & 0x0F;
        bool ext = (hdr & 0x04) != 0, hasSize = (hdr & 0x02) != 0;
        if (type == 4 || type == 6) return i;
        if (!hasSize) return 0;
        size_t j = i + 1 + (ext ? 1 : 0);
        uint64_t sz = 0; int shift = 0;
        while (j < n) { uint8_t b = d[j++]; sz |= (uint64_t)(b & 0x7F) << shift; if (!(b & 0x80)) break; shift += 7; if (shift > 49) return 0; }
        if (sz > 0xFFFFFFFFull || sz > n - j) return 0;
        i = j + (size_t)sz;
    }
    return 0;
}

// Zuschauer von AV1 auf H.264 umschalten, OHNE die Verbindung neu auszuhandeln: der Browser
// hat im Offer beide Codecs angeboten, die Answer traegt beide Payload-Typen. libwebrtc
// erkennt den Codec-Wechsel am Payload-Typ und baut den Decoder neu auf. SSRC, Sequenz-
// nummer und Zeitstempel laufen weiter; das Keyframe-Tor schliesst sich wieder, bis das
// erste H.264-IDR da ist (der Capture faehrt H.264 ueber codecDemand bedarfsgesteuert hoch).
void RelayCore::fallbackToH264(Session& s) {
    printf("relay: %s AV1-WAECHTER: %u Keyframes zugestellt, Keyframe-Anfragen in %u Abstaenden in Folge (gesamt %u, %lld ms) - Zuschauer dekodiert kein AV1 -> Fallback auf H.264 (PT %d)\n",
           s.id.substr(0, 6).c_str(), s.keySent, s.pliStreak, s.pli.load(), (long long)(nowMs() - s.openedMs), s.h264Pt);
    auto old = s.vCfg;
    auto cfg = make_shared<rtc::RtpPacketizationConfig>(old->ssrc, old->cname, (uint8_t)s.h264Pt, rtc::H264RtpPacketizer::ClockRate);
    cfg->sequenceNumber = old->sequenceNumber; cfg->timestamp = old->timestamp; cfg->startTimestamp = old->startTimestamp;
    cfg->midId = old->midId; cfg->mid = old->mid;
    auto pk = make_shared<rtc::H264RtpPacketizer>(rtc::NalUnit::Separator::StartSequence, cfg, kMaxRtpPayload);
    pk->addToChain(make_shared<rtc::RtcpSrReporter>(cfg));
    pk->addToChain(s.nach = make_shared<Nachlieferung>(kNackHistory));
    s.video->setMediaHandler(pk);
    s.vCfg = cfg;
    s.fallback = true; s.vAv1 = false; s.vFirst = true; s.gateLogged = false; s.keySent = 0; s.pliStreak = 0;
}

// Je Zuschauer eine Zeile. "wartet-auf-Keyframe" ist der entscheidende Zustand: steht ein
// Zuschauer dauerhaft darauf, bekommt er nie ein Bild, obwohl die Verbindung offen ist.
// "pli=" zeigt die Keyframe-Anfragen des Browsers: steigt die Zahl bei laufendem Strom
// stetig, dekodiert der Zuschauer nichts (oder verliert massiv Pakete).
void RelayCore::logSessionDiag() {
    std::lock_guard<std::mutex> lk(mx_);
    for (auto& s : sessions_) {
        const char* st = !s->video ? "kein-Video" : (s->vFirst ? "WARTET-AUF-KEYFRAME" : "laeuft");
        uint32_t pli = s->pli.load();
        printf("relay: %s %s%s %s gesendet=%lluKB ok=%llu fehlgeschlagen=%llu ausnahmen=%llu wiederholt=%llu abgelehnt=%llu pli=%u%s %s\n",
               s->id.substr(0, 6).c_str(), s->vAv1 ? "AV1" : "H264", s->fallback ? "(Fallback)" : "", st,
               (unsigned long long)(s->bytesSent / 1024), (unsigned long long)s->sendOk,
               (unsigned long long)s->sendFail, (unsigned long long)s->sendEx,
               (unsigned long long)(s->nach ? s->nach->geliefert.load() : 0), (unsigned long long)(s->nach ? s->nach->abgelehnt.load() : 0),
               pli, (pli > s->pliLogged + 5 && !s->vFirst) ? " PLI-ANSTIEG" : "",
               s->pc && s->pc->remoteAddress() ? s->pc->remoteAddress()->c_str() : "?");
        s->pliLogged = pli;
    }
}

void RelayCore::sendAudioFrame(const uint8_t* pkt, size_t len, uint64_t pts90k) {
    std::lock_guard<std::mutex> lk(mx_);
    bytesIn_ += len; lastIngestMs_ = nowMs();
    for (auto& s : sessions_) {
        if (!s->audio || !s->audio->isOpen() || !s->aCfg) continue;
        if (s->vFirst && s->video) continue;                 // Ton erst, wenn Video laeuft (A/V-Start sync)
        if (!s->aTsSet) { s->aTs = s->aCfg->startTimestamp; s->aTsSet = true; }
        else {
            int64_t d = (int64_t)pts90k - (int64_t)s->aLastPts;
            if (d < 0 || d > 90000 * 10) d = seitSprung(s->aLastMs, 1800);   // Diskontinuitaet, im 20-ms-Raster der Opus-Frames
            // 90kHz -> 48kHz: *8/15 (ganzzahlig exakt, da Opus-Frames auf 20ms-Raster liegen)
            s->aTs += (uint32_t)((d * 8) / 15);
        }
        s->aLastPts = pts90k; s->aLastMs = nowMs();
        s->aCfg->timestamp = s->aTs;
        try {
            if (s->audio->send(reinterpret_cast<const std::byte*>(pkt), len)) s->bytesSent += len;
        } catch (...) {}
    }
}

bool RelayCore::ingestAlive() const {
    std::lock_guard<std::mutex> lk(mx_);
    return lastIngestMs_ != 0 && (nowMs() - lastIngestMs_) < 3000;
}

uint64_t RelayCore::bytesIn() const {
    std::lock_guard<std::mutex> lk(mx_);
    return bytesIn_;
}
