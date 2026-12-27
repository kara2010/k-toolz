// Kern des eigenen WHEP-Relays (mediamtx-Ersatz): Session-Verwaltung, WebRTC-Aufbau,
// H.264/Opus-RTP-Packetizing, Fan-out vom Ingest auf alle Zuschauer-Sessions.
// Bewusst als eigenstaendige Klasse (statische Lib denkbar) - Frontends sind
// UDP/TS-Ingest (ingest.cpp) und HTTP (whep_server/ctrl_server).
#pragma once
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace rtc { class PeerConnection; class Track; struct RtpPacketizationConfig; }

struct RelayIceServer { std::string url, user, pass; };

struct RelayConfig {
    uint16_t icePort = 8189;                    // fester ICE-UDP-Port (Mux fuer alle Sessions)
    std::vector<std::string> additionalHosts;   // oeffentliche IPv4/IPv6 fuer Kandidaten im Answer-SDP
    std::vector<RelayIceServer> iceServers;     // TURN (an Clients signalisiert UND lokal genutzt)
};

struct RelaySessionInfo {
    std::string id, remoteCandidate, userAgent, query; // remoteCandidate: "typ/proto/ip/port" (bcExtractIp-Format)
    uint64_t bytesSent = 0;
    int64_t createdMs = 0;
    uint32_t rrHoechste = 0; int32_t rrVerloren = 0; bool rrDa = false;   // letzter Empfangsbericht (RTCP) zum Bild
};

class RelayCore {
public:
    explicit RelayCore(const RelayConfig& cfg);
    ~RelayCore();

    // WHEP: Offer-SDP rein, Answer-SDP raus (blockiert bis ICE-Gathering fertig, max ~3s).
    // Liefert leeren String bei Fehler; outError dann "limit" (Session-Obergrenze erreicht),
    // "no-video" (Offer ohne nutzbaren Video-Codec) oder "invalid". userAgent/query nur fuer
    // die Roster-Anzeige.
    std::string createSession(const std::string& offerSdp, const std::string& userAgent,
                              const std::string& query, std::string& outSessionId, std::string& outError);
    // Obergrenze gleichzeitiger Sessions. Gruppen haben hoechstens 16 Mitglieder (gruppe.php
    // MAX_MEMBERS) -> hoechstens 15 Grid-Zuschauer je Streamer, dazu Einzelzuschauer, die
    // lokale Vorschau und kurzzeitig ueberlappende Sessions bei einem Player-Neuaufbau.
    static constexpr size_t kMaxSessions = 32;
    // Session ohne "connected" nach dieser Frist verwerfen. Groesser als jede Player-Frist:
    // player.html gibt einen Aufbau nach 15 s (mit IPv6-Warnung nach 45 s) auf.
    static constexpr int64_t kConnectDeadlineMs = 60000;
    // Noch nicht verbundene Sessions zaehlen nur so lange zum Codec-Bedarf (Normalfall: ICE
    // steht nach < 3 s; verbindet sie spaeter, zaehlt sie ab "connected" wieder).
    static constexpr int64_t kDemandGraceMs = 20000;
    bool deleteSession(const std::string& id);           // WHEP DELETE / Kick
    std::vector<RelaySessionInfo> listSessions();

    // ICE-Konfiguration live ersetzen - wirkt nur auf NEUE Sessions (bestehende bleiben verbunden).
    void setIceConfig(std::vector<std::string> additionalHosts, std::vector<RelayIceServer> iceServers);

    // Codec-Modus (Shell -> /v3/config/codec): "auto"|"av1" = AV1 wenn der Browser es anbietet,
    // sonst H.264-Fallback; "h264" = immer H.264 (kein AV1). Bestimmt die Codec-Wahl pro Session.
    void setCodecMode(const std::string& mode);
    // Bedarf der AKTUELLEN Zuschauer (echte Sessions, ohne lokale Vorschau): braucht die
    // Zuschauerschaft H.264 bzw. AV1? Steuert das bedarfsgesteuerte Encoding im Capture.
    void codecDemand(bool& needH264, bool& needAv1);

    // Ingest (vom TS-Demuxer): Annex-B-AU / AV1-Temporal-Unit / rohes Opus-Paket mit 90kHz-PTS.
    // H.264 geht an H.264-Sessions, AV1 an AV1-Sessions (Codec-Wahl pro Zuschauer per SDP).
    // ENTKOPPELT (4K-Framedrop-Fix, Log-belegt 2026-07-23): diese Calls legen nur noch in
    // eine Queue; ein eigener Sende-Thread verteilt an die Sessions. Vorher liefen die
    // WebRTC-Sends SYNCHRON im Ingest-Thread - sobald ein Zuschauer verbunden war, leerte
    // der Ingest den Loopback-UDP-Puffer langsamer, der Rueckstau bremste den sendenden
    // Capture-Helfer zu Bursts und AMFs Low-Latency-Eingangsqueue lief ueber (SubmitInput
    // AMF_INPUT_FULL ~1x/s ab Viewer-Connect, real nur ~52 statt 60 AUs/s bei 4K/25Mbit).
    void pushVideoAU(const uint8_t* au, size_t len, uint64_t pts90k);
    void pushVideoAuAv1(const uint8_t* tu, size_t len, uint64_t pts90k);
    void pushAudioFrame(const uint8_t* pkt, size_t len, uint64_t pts90k);
    uint64_t queueDropped() const { return qDropped_.load(); }   // Diagnose: verworfene Queue-Eintraege
    // Verlust im Ingest (TS-CC-Fehler -> AU verworfen, ts_demux.cpp): bis zum naechsten
    // Keyframe dieses Codecs nichts mehr einreihen (Folgebilder referenzieren das verlorene).
    void videoLoss(bool av1);

    // true sobald der Ingest AV1 liefert -> erst dann wird AV1 im SDP-Answer gewaehlt
    bool av1Active() const { return av1Active_.load(); }

    // NUR fuer den Selbsttest (selftest/stream-e2e.js --negative): AV1-Nutzdaten vor dem
    // Senden absichtlich beschaedigen, damit der Zuschauer nichts dekodieren kann. Beweist,
    // dass der AV1-Waechter (PLI-Sturm -> H.264-Fallback) wirklich anspringt.
    void setSelftestCorruptAv1(bool on) { corruptAv1_ = on; }

    bool ingestAlive() const;                            // Ingest in den letzten 3s gesehen?
    uint64_t framesIn() const { return framesIn_.load(); }
    uint64_t bytesIn() const;                            // Ingest-Bytes gesamt (Video-AUs + Opus-Pakete)
    void logSessionDiag();                               // je Zuschauer: Codec, Keyframe-Tor, Sendefehler

private:
    struct Session;
    void dropClosed();                                   // getrennte/geschlossene Sessions ausraeumen
    // Sende-Queue (s. pushVideoAU): Ingest-Thread legt ab, sendLoop() verteilt.
    struct QItem { int kind; std::vector<uint8_t> data; uint64_t pts; bool key = false; };   // kind: 0=H264 1=AV1 2=Audio
    void sendLoop();
    void pushVideo(int kind, const uint8_t* d, size_t len, uint64_t pts90k);
    void dropOldestLocked();                             // qmx_ gehalten
    // Nach einem Video-Verlust (Queue-Drop/CC-Fehler) je Codec: bis zum naechsten Keyframe
    // nichts einreihen. Sicherung gegen Dauer-Standbild: spaetestens nach kWaitKeyMaxMs wird
    // wieder durchgelassen (der Encoder liefert ohnehin jede Sekunde ein IDR/Keyframe).
    static constexpr int64_t kWaitKeyMaxMs = 3000;
    bool waitKey_[2] = { false, false };
    int64_t waitKeySince_[2] = { 0, 0 };
    void sendVideoAU(const uint8_t* au, size_t len, uint64_t pts90k);
    void sendVideoAuAv1(const uint8_t* tu, size_t len, uint64_t pts90k);
    void sendAudioFrame(const uint8_t* pkt, size_t len, uint64_t pts90k);
    void fallbackToH264(Session& s);                     // AV1-Waechter: Zuschauer auf H.264 umschalten (mx_ gehalten)
    bool corruptAv1_ = false;                            // s. setSelftestCorruptAv1
    std::deque<QItem> q_;
    std::mutex qmx_;
    std::condition_variable qcv_;
    std::atomic<bool> qRun_{ true };
    std::atomic<uint64_t> qDropped_{ 0 };
    std::thread sender_;
    RelayConfig cfg_;
    mutable std::mutex mx_;
    std::vector<std::shared_ptr<Session>> sessions_;
    size_t pending_ = 0;                                 // Sessions im Aufbau (zaehlen zur Obergrenze)
    std::atomic<uint64_t> framesIn_{ 0 };
    uint64_t bytesIn_ = 0;
    int64_t lastIngestMs_ = 0;
    std::atomic<bool> av1Active_{ false };               // Ingest liefert (auch) AV1
    // Default "h264" statt "auto" (Race-Fix, Log-belegt 2026-07-23 12:00): die Vorschau
    // reconnectet beim Stream-NEUstart schneller, als die Shell den Codec-Modus pushen kann -
    // unter "auto" bekam sie in diesem Fenster eine AV1-Session, die auf Hardware ohne
    // AV1-Encoder nie Bild bekommt. H.264 funktioniert immer; AV1 gibt es erst, wenn der
    // Modus explizit (per --codec beim Spawn oder Push) freigeschaltet wurde.
    std::string codecMode_ = "h264";                     // auto|av1|h264 (von der Shell gesetzt)
    // SPS/PPS-Cache: neuen Sessions fehlt sonst bis zum naechsten IDR (max 1s GOP) der Parametersatz
    std::vector<uint8_t> lastSpsPps_;
};
