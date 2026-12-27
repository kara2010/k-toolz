// StreamToFriend: OBS als Quelle. Nur von main.cpp eingebunden (nach Stream-Start/-Stopp).
// OBS sendet per WHIP an 127.0.0.1:8890. Diesen Eingang haelt die Shell offen, solange "OBS Studio" als
// Quelle gewaehlt ist - auch ohne laufenden Stream: "Stream starten" in OBS startet den Stream hier mit,
// "Stream beenden" beendet ihn. Bild und Ton nimmt das Relay entgegen (interner Port, je Start eigener
// Schluessel); die Shell reicht nur den Verbindungsaufbau durch. Es laeuft KEIN Aufnahmehelfer.
#pragma once
#include <deque>
static const int OBS_PORT = 8890;
static const ULONGLONG OBS_LUECKE_MS = 4000, OBS_FRIST_MS = 30000;   // erst nach 4 s ohne Bild "weg", danach 30 s Frist
static std::mutex g_obsSrvMx; static HttpMini* g_obsSrv = nullptr; static bool g_obsBelegt = false;   // Eingang, unter g_obsSrvMx
static std::mutex g_obsAnnahmeMx;   // eine Annahme zur Zeit
static std::string g_obsId, g_obsSendToken, g_obsFehler;   // angenommene Sendung (Pfad "/whip/<id>", ihr Schluessel), letzter Fehler - unter g_obsMx
static ULONGLONG g_obsGesehen = 0;  // letztes Bild bzw. Annahme (0 = in diesem Stream noch nie) - unter g_obsMx
static std::deque<int> g_obsKbitVerlauf; // letzte Messwerte aus OBS (2-s-Takt) - unter g_obsMx
static int g_obsBasis = 0;               // festgehaltene OBS-Bitrate, solange abgesenkt ist - unter g_obsMx
static bool g_obsUmFehler = false;       // Neu-Kodieren in diesem Stream gescheitert: nicht noch einmal versuchen - unter g_obsMx
static std::string g_obsUmrechnung = "aus";   // Stand des Relays: aus|anlauf|aktiv|zurueck|fehler - unter g_obsMx
static ULONGLONG g_obsSchwachAt = 0;   // letzter schwacher Empfang eines Zuschauers - unter g_obsMx
static json g_obsLive = { {"phase", "wartet"} };             // unter g_obsMx
static bool obsQuelle(const json& s) { return jv(s, "streamSource", "") == "obs"; }
static bool obsGleich(const std::string& a, const std::string& b) {   // Laufzeit haengt nicht vom Inhalt ab
    unsigned d = (unsigned)(a.size() ^ b.size());
    for (size_t i = 0; i < a.size(); ++i) d |= (unsigned char)a[i] ^ (unsigned char)(b.empty() ? 0 : b[i % b.size()]);
    return d == 0 && !a.empty();
}
static std::string obsToken(bool neu = false) {   // bleibt gleich, damit OBS nur einmal eingerichtet wird
    // Der angezeigte Schluessel gilt, auch wenn das Speichern gerade scheitert (Datei gehalten) - der naechste Aufruf holt es nach
    static std::mutex mx; static std::string gilt; std::lock_guard<std::mutex> lk(mx);
    const std::string t = jv(loadSettings(), "streamObsToken", std::string());
    if (neu) gilt = randHex(16); else if (gilt.empty()) gilt = t.size() >= 32 ? t : randHex(16);
    if (t != gilt) settingsAendern([&](json& s) { s["streamObsToken"] = gilt; });
    return gilt;
}
#include "obs_einrichten.h"
static json obsStatus() {
    const json prog = obsProgramm();
    const std::string t = obsToken(); bool lauscht, belegt;
    { std::lock_guard<std::mutex> lk(g_obsSrvMx); lauscht = g_obsSrv != nullptr; belegt = g_obsBelegt; }
    std::lock_guard<std::mutex> lk(g_obsMx);
    return { {"lauscht", lauscht}, {"belegt", belegt}, {"fehler", g_obsFehler}, {"url", "http://127.0.0.1:" + std::to_string(OBS_PORT) + "/whip"}, {"token", t}, {"live", g_obsLive}, {"obs", prog} };
}
static void obsMelden() { sendToUi("obs-status", obsStatus()); }
static void obsAblehnen(const char* fehler) {   // OBS selbst zeigt nur "Verbindung fehlgeschlagen" - den Grund nennt K-Toolz
    { std::lock_guard<std::mutex> lk(g_obsMx); g_obsFehler = fehler; }
    bcLogStream(std::string("obs: abgelehnt (") + fehler + ")"); obsMelden();
    if (!strcmp(fehler, "schluessel")) hinweis(HW_WARNUNG, L"OBS abgelehnt", L"OBS rejected", L"Bitte OBS in K-Toolz neu einrichten", L"Please set up OBS again in K-Toolz");
    else if (!strcmp(fehler, "codec")) hinweis(HW_WARNUNG, L"OBS abgelehnt", L"OBS rejected", L"Videokodierer in OBS auf H.264 stellen", L"Set the video encoder in OBS to H.264");
}
static void obsZuruecksetzen() { std::lock_guard<std::mutex> lk(g_obsMx); g_obsId.clear(); g_obsSendToken.clear(); g_obsGesehen = 0; g_obsSchwachAt = 0; g_obsKbitVerlauf.clear(); g_obsUmrechnung = "aus"; g_obsBasis = 0; g_obsUmFehler = false; g_obsLive = { {"phase", "wartet"} }; }
// Bitrate, die OBS sendet (Mittel der letzten 6 bis 10 s), als Ausgangswert fuer die Stufen der adaptiven Bitrate. Sie wird beim ersten
// Absenken festgehalten: die Stufen beziehen sich dann auf einen festen Wert statt auf den schwankenden Messwert.
static int obsMittelLocked() { if (g_obsKbitVerlauf.size() < 3) return 0; long long s = 0; for (int k : g_obsKbitVerlauf) s += k; return (int)(s / (long long)g_obsKbitVerlauf.size()); }
static int obsMittelKbit() { std::lock_guard<std::mutex> lk(g_obsMx); return obsMittelLocked(); }
static int obsBasisKbit(bool festhalten) {
    std::lock_guard<std::mutex> lk(g_obsMx); if (g_obsBasis) return g_obsBasis;
    const int m = obsMittelLocked(); if (festhalten) g_obsBasis = m; return m;
}
static void obsBasisSetzen(int kbit) { std::lock_guard<std::mutex> lk(g_obsMx); g_obsBasis = kbit; }   // Neustart kurz nach einer Absenkung
static void obsBasisFrei() { std::lock_guard<std::mutex> lk(g_obsMx); g_obsBasis = 0; }
static bool obsUmrechnungKaputt() { std::lock_guard<std::mutex> lk(g_obsMx); return g_obsUmFehler; }
// kbit 0 = Bild unveraendert weiterreichen, sonst laesst das Relay es mit dieser Bitrate neu kodieren
static void obsBitrate(int kbit) {   // aus dem Fenster-Faden gerufen: die Anfrage laeuft im Hintergrund
    static std::atomic<unsigned> s_nr{ 0 }; const unsigned nr = ++s_nr, gen = g_bcGen.load();
    if (kbit) bcBroadcastSwitch("bitrate", kbit);
    fadenStart([kbit, nr, gen]() {
        static std::mutex mx; std::lock_guard<std::mutex> lk(mx); if (s_nr.load() != nr || g_bcGen.load() != gen) return;   // ueberholt
        std::string e = bcShellEncoder(); const size_t us = e.find('_'); if (us != std::string::npos) e = e.substr(us + 1);
        const auto r = luart::httpPost("http://127.0.0.1:" + std::to_string(MTX_API_PORT) + "/v3/config/whip-bitrate", jdump(json({ {"kbit", kbit}, {"encoder", e} })), 1500);
        bcLogStream((kbit ? "obs: Bitrate senken auf " + std::to_string(kbit) + " kbit" : std::string("obs: Bild wieder unveraendert weiterreichen")) + (r.status == 200 ? "" : " - Relay antwortet nicht"));
    }).detach();
}
static bool obsBietetH264(const std::string& sdp) {
    std::string l = sdp; for (auto& c : l) c = (char)tolower((unsigned char)c);
    const size_t v = l.find("m=video"); return v != std::string::npos && l.find("h264/90000", v) != std::string::npos;
}
static void obsAnnehmen(const HttpReq& req, HttpResp& resp, const std::string& token) {
    std::lock_guard<std::mutex> eine(g_obsAnnahmeMx);
    const bool lief = bcActive();
    if (lief && !g_bcObs) { resp.status = 503; return; }   // Quelle gerade erst umgestellt, der alte Stream laeuft noch aus
    if (!lief) { bcSetCopyPending("hotkey"); startBroadcast(); if (!bcActive() || !g_bcObs) { resp.status = 503; return; } }
    const unsigned gen = g_bcGen.load();
    std::string key; { std::lock_guard<std::mutex> lk(g_obsMx); key = g_obsRelayKey; }
    // OBS wartet hoechstens 8 s auf die Antwort
    auto r = lusrv::proxyLocal(OBS_RELAY_PORT, "POST", "/whip", "application/sdp", "", req.body, 5000, "Authorization: Bearer " + key);
    if (r.status != 201) {
        bcLogStream("obs: Relay nimmt die Sendung nicht an (http " + std::to_string(r.status) + ")");
        if (!lief) { std::lock_guard<std::recursive_mutex> life(g_bcLifeRMx); if (g_bcGen.load() == gen) { bcSetCopyPending(""); bcStopCore(false); } }
        if (r.status == 415) obsAblehnen("codec"); else obsAblehnen("aufbau");
        resp.status = r.status == 415 ? 415 : 503; return;
    }
    { std::lock_guard<std::mutex> lk(g_obsMx); g_obsId = r.headers["Location"]; g_obsSendToken = token; g_obsGesehen = GetTickCount64(); g_obsKbitVerlauf.clear(); g_obsFehler.clear(); resp.headers["Location"] = g_obsId; }
    resp.status = 201; resp.contentType = "application/sdp"; resp.body = r.body;
    bcLogStream(lief ? "obs: Sendung angenommen (Stream lief schon)" : "obs: Sendung angenommen, Stream gestartet");
    hinweis(HW_LIVE, L"Stream läuft", L"Stream is live", L"Bild und Ton kommen aus OBS", L"Picture and sound come from OBS"); obsMelden();
}
static void obsBeenden(const HttpReq& req) {   // "Stream beenden" in OBS
    { std::lock_guard<std::mutex> lk(g_obsMx); if (g_obsId.empty() || req.path != g_obsId) return; g_obsId.clear(); }
    const unsigned gen = g_bcGen.load();
    std::string key; { std::lock_guard<std::mutex> lk(g_obsMx); key = g_obsRelayKey; }
    lusrv::proxyLocal(OBS_RELAY_PORT, "DELETE", req.path, "", "", "", 3000, "Authorization: Bearer " + key);
    bcLogStream("obs: Sendung in OBS beendet");
    fadenStart([gen]() {
        Sleep(2000);   // sofort wieder gestartet? Dann bleibt der Stream bestehen
        {
            std::lock_guard<std::recursive_mutex> life(g_bcLifeRMx);
            { std::lock_guard<std::mutex> lk(g_obsMx); if (!g_obsId.empty()) return; }
            if (g_bcGen.load() != gen || !bcActive() || !g_bcObs) return;
            bcSetCopyPending(""); bcStopCore(false);
        }
        hinweis(HW_LIVE, L"Stream beendet", L"Stream ended", L"In OBS beendet", L"Stopped in OBS");
    }).detach();
}
static void obsAnfrage(const HttpReq& req, HttpResp& resp) {
    resp.contentType = "text/plain";
    if (httpHasOrigin(req)) { resp.status = 403; return; }   // OBS sendet keinen Origin - Webseiten schon
    if (req.path != "/whip" && req.path.rfind("/whip/", 0) != 0) { resp.status = 404; return; }
    auto au = req.headers.find("authorization"); const std::string pre = "Bearer ";
    const std::string t = au != req.headers.end() && au->second.rfind(pre, 0) == 0 ? au->second.substr(pre.size()) : std::string();
    if (req.method == "POST" && req.path == "/whip") {
        if (!obsGleich(t, obsToken())) { resp.status = 401; obsAblehnen("schluessel"); return; }
        if (!httpMediaTypeIs(req, "application/sdp")) { resp.status = 415; return; }
        if (!obsBietetH264(req.body)) { resp.status = 415; obsAblehnen("codec"); return; }   // vor dem Start pruefen: sonst ginge ein Stream ohne Bild online
        obsAnnehmen(req, resp, t); return;
    }
    if (req.method == "DELETE") {
        bool ok; { std::lock_guard<std::mutex> lk(g_obsMx); ok = obsGleich(t, g_obsSendToken); }   // Schluessel, mit dem diese Sendung begann
        if (!ok && !obsGleich(t, obsToken())) { resp.status = 401; return; }
        obsBeenden(req); return;
    }
    resp.status = 405;
}
// Eingang oeffnen/schliessen, wie es Quelle und Werkzeugwahl verlangen. Nur aus Workern (Schliessen wartet auf laufende Anfragen).
static void obsEingangAbgleich() {
    {
        std::lock_guard<std::mutex> lk(g_obsSrvMx);
        json s = loadSettings(); const bool soll = obsQuelle(s) && moduleActive(s, "stream") && bcNativeRelay();
        if (soll && !g_obsSrv) {
            const bool warBelegt = g_obsBelegt; auto* h = new HttpMini; g_obsBelegt = !h->start((uint16_t)OBS_PORT, obsAnfrage);
            if (g_obsBelegt) delete h; else g_obsSrv = h;
            if (!g_obsBelegt || !warBelegt) bcLogStream(g_obsBelegt ? "obs: Eingang NICHT offen (Port 8890 belegt)" : "obs: Eingang offen (127.0.0.1:8890)");
        } else if (!soll) {
            g_obsBelegt = false;
            if (g_obsSrv) { g_obsSrv->stop(); g_obsSrv = nullptr; bcLogStream("obs: Eingang geschlossen"); }   // Objekt bleibt stehen: ein letzter Verbindungs-Thread darf es noch benutzen
        }
    }
    obsMelden();
}
// Zuschauertakt (2 s): Messwerte des Eingangs, Ausfall erkennen. OBS verbindet sich nach einem Abriss nicht selbst neu;
// die Frist gibt Zeit, dort noch einmal auf "Stream starten" zu klicken, ohne dass Zuschauer einen neuen Link brauchen.
static void obsTakt(unsigned gen) {
    auto r = luart::httpGet("http://127.0.0.1:" + std::to_string(MTX_API_PORT) + "/v3/whip", RELAY_API_HDR, 1500);
    json j = r.status == 200 ? json::parse(r.body, nullptr, false) : json(); if (!j.is_object()) j = json::object();
    const bool da = jv(j, "bildDa", false); const int fps = (int)(jv(j, "fps", 0.0) + 0.5); const ULONGLONG now = GetTickCount64();
    // Schwacher Empfang: bcAdaptTick senkt die Bitrate (OBS selbst tut es bei WHIP nicht). Nur wenn das nicht geht, erscheint der Hinweis.
    bool schwach = false; double verlust = 0; { std::lock_guard<std::mutex> lk(g_qosMx); qosBewerten(g_qosMap, now, schwach, verlust); }
    const std::string um = jv(j, "umrechnung", std::string("aus")); const bool adaptiv = jv(loadSettings(), "streamAdaptive", true); bool nurHinweis = false;
    std::string alt, neu, umAlt; bool ende = false; json live;
    {
        std::lock_guard<std::mutex> lk(g_obsMx);
        if (g_bcGen.load() != gen) return;
        alt = neu = jv(g_obsLive, "phase", std::string("wartet"));
        if (da) { g_obsGesehen = now; neu = "da"; }
        if (da && jv(j, "kbit", 0) > 0) { g_obsKbitVerlauf.push_back(jv(j, "kbit", 0)); if (g_obsKbitVerlauf.size() > 5) g_obsKbitVerlauf.pop_front(); }
        umAlt = g_obsUmrechnung; g_obsUmrechnung = um; if (um == "fehler") g_obsUmFehler = true; { const int m = obsMittelLocked(); nurHinweis = g_obsUmFehler || !adaptiv || (m && m <= 3000); }
        if (schwach || verlust >= QOS_SCHWER) { if (!g_obsSchwachAt) bcLogStream("obs: Zuschauer mit schwachem Empfang (" + std::to_string(jv(j, "kbit", 0)) + " kbit aus OBS)"); g_obsSchwachAt = now; }
        else if (g_obsSchwachAt && now - g_obsSchwachAt > 30000) g_obsSchwachAt = 0;
        const ULONGLONG ohne = g_obsGesehen ? now - g_obsGesehen : 0; int rest = 0;
        if (!da && ohne > OBS_LUECKE_MS) { neu = "weg"; ende = ohne > OBS_LUECKE_MS + OBS_FRIST_MS; rest = ende ? 0 : (int)((OBS_LUECKE_MS + OBS_FRIST_MS - ohne + 999) / 1000); }
        g_obsLive = { {"phase", neu}, {"fps", fps}, {"kbit", jv(j, "kbit", 0)}, {"vollbildMs", jv(j, "vollbildMs", 0)}, {"rest", rest}, {"schwach", nurHinweis && g_obsSchwachAt != 0}, {"umrechnung", um}, {"sendeKbit", jv(j, "sendeKbit", 0)} };
        live = g_obsLive;
    }
    sendToUi("obs-live", live);
    if (neu == "da" && fps > 0) {
        const std::string q = "OBS \xC2\xB7 " + std::to_string(fps) + " fps";
        if (alt != "da" && bcSetIfGen(gen, { {"quality", q}, {"obsFps", fps} })) bcPushState();
        else bcSetIfGen(gen, { {"quality", q}, {"obsFps", fps} });
    }
    if (neu != alt) bcLogStream("obs: " + alt + " -> " + neu);
    if (um != umAlt) bcLogStream("obs: Umrechnung " + umAlt + " -> " + um + (um == "aktiv" ? " (Verzug " + std::to_string(jv(j, "verzugMs", 0)) + " ms)" : ""));
    if (neu == "weg" && alt != "weg") hinweis(HW_WARNUNG, L"OBS sendet nicht mehr", L"OBS stopped sending", L"Der Stream endet gleich", L"The stream will end shortly");
    if (ende) bcStopFromWorker(uiLang() == L"en" ? "OBS stopped sending. Stream ended." : "OBS sendet nicht mehr. Stream beendet.");
}
