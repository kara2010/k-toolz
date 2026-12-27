// Ende-zu-Ende-Selbsttest des OBS-Eingangs: Testsender (verhaelt sich wie die WHIP-Ausgabe von
// OBS) -> Relay -> echter Browser. Nimmt weder Bildschirm noch Mikrofon auf: Testbild aus ffmpeg,
// Ton = 440-Hz-Ton. Eigene Ports, stoert ein laufendes K-Toolz nicht.
// Aufruf: node whip-e2e.js   (vorher: cmake --build build --config Release --target whip_testsender)
const { spawn, spawnSync, execSync } = require('child_process');
const fs = require('fs'), path = require('path'), http = require('http'), os = require('os');
const REL = path.join(__dirname, '..', 'build', 'Release'), ROOT = path.resolve(__dirname, '..', '..', '..');
const EDGE = ['C:/Program Files (x86)/Microsoft/Edge/Application/msedge.exe', 'C:/Program Files/Microsoft/Edge/Application/msedge.exe'].find(p => fs.existsSync(p));
const P = { ingest: 18558, whep: 18889, ctrl: 19997, ice: 18189, whip: 18890 }, TOKEN = 'test-schluessel-123';
const tmp = fs.mkdtempSync(path.join(os.tmpdir(), 'k-toolz-whip-')), kinder = [];
let fehl = 0; const pruef = (n, ok, z) => { console.log((ok ? 'OK   ' : 'FEHL ') + n + (z ? '  (' + z + ')' : '')); if (!ok) ++fehl; };
const warte = (ms) => new Promise(r => setTimeout(r, ms));
const frage = (port, method, pfad, body, kopf) => new Promise((res) => { const q = http.request({ host: '127.0.0.1', port, method, path: pfad, headers: kopf || {} }, (r) => { let b = ''; r.on('data', d => b += d); r.on('end', () => res({ s: r.statusCode, b })); }); q.on('error', () => res({ s: 0, b: '' })); q.end(body); });
const status = async () => JSON.parse((await frage(P.ctrl, 'GET', '/v3/whip')).b);
const start = (exe, a) => { const p = spawn(exe, a, { windowsHide: true }); p.log = ''; for (const s of [p.stdout, p.stderr]) s && s.on('data', d => p.log += d); p.ende = new Promise(r => p.once('exit', r)); kinder.push(p); return p; };
const kill = (p) => { if (p && p.exitCode === null) try { execSync('taskkill /PID ' + p.pid + ' /T /F', { stdio: 'ignore' }); } catch {} };
const video = (name, kbit, gop) => { const f = path.join(tmp, name); const r = spawnSync(path.join(ROOT, 'bin', 'ffmpeg.exe'), ['-v', 'error', '-f', 'lavfi', '-i', 'testsrc2=size=1920x1080:rate=60', ...(kbit > 20000 ? ['-vf', 'noise=alls=40:allf=t'] : []), '-t', '12.5', '-c:v', 'h264_nvenc', '-preset', 'p4', '-rc', 'cbr', '-b:v', kbit + 'k', '-bufsize', kbit + 'k', '-g', String(gop), '-bf', '0', '-aud', '1', '-pix_fmt', 'yuv420p', '-f', 'h264', f], { windowsHide: true }); if (r.status !== 0) throw new Error('ffmpeg: ' + r.stderr); return f; };
const sender = (datei, kbit, sek, token = TOKEN, codec = 'h264') => start(path.join(REL, 'whip_testsender.exe'), [String(P.whip), token, datei, '60', String(kbit), String(sek), codec]);
async function zuschauer(dauer) {
  let srv, br; try {
    const erg = new Promise(res => { srv = http.createServer((q, r) => { if (q.url === '/result') { let b = ''; q.on('data', d => b += d); q.on('end', () => { r.end('ok'); res(JSON.parse(b)); }); return; } if (q.method === 'POST') { r.end('ok'); return; } r.setHeader('Content-Type', 'text/html; charset=utf-8'); r.end(fs.readFileSync(path.join(__dirname, 'whep-probe.html'))); }); });
    await new Promise(r => srv.listen(0, '127.0.0.1', r));
    br = start(EDGE, ['--headless=new', '--disable-extensions', '--no-first-run', '--no-default-browser-check', '--autoplay-policy=no-user-gesture-required', '--user-data-dir=' + path.join(tmp, 'edge' + Date.now()), 'http://127.0.0.1:' + srv.address().port + '/?ton=1&dauer=' + dauer + '&whep=' + encodeURIComponent('http://127.0.0.1:' + P.whep + '/whep')]);
    return await Promise.race([erg, warte((dauer + 20) * 1000).then(() => { throw new Error('Browser meldet nichts'); })]);
  } finally { kill(br); if (srv) srv.close(); }
}
(async () => {
  try {
    if (!EDGE) throw new Error('Edge fehlt');
    const v1 = video('gop60.h264', 8000, 60), v4 = video('gop250.h264', 8000, 250), v50 = video('b50.h264', 50000, 60);
    const relay = start(path.join(REL, 'k-toolz-relay.exe'), ['--ingest-port', P.ingest, '--whep-port', P.whep, '--ctrl-port', P.ctrl, '--ice-port', P.ice, '--whip-port', P.whip, '--codec', 'h264'].map(String));
    for (let i = 0; i < 50 && !relay.log.includes('relay bereit'); ++i) await warte(100);
    let s = sender(v1, 8000, 2); await s.ende; pruef('ohne gesetzten Schluessel ist der Eingang zu', /POST 401/.test(s.log));
    await frage(P.ctrl, 'POST', '/v3/config/whip', JSON.stringify({ token: TOKEN }), { 'Content-Type': 'application/json' });
    s = sender(v1, 8000, 2, 'falsch'); await s.ende; pruef('falscher Schluessel abgelehnt und gemeldet', /POST 401/.test(s.log) && (await status()).fehler === 'schluessel');
    s = sender(v1, 8000, 2, TOKEN, 'av1'); await s.ende; pruef('AV1 abgelehnt und gemeldet', /POST 415/.test(s.log) && (await status()).fehler === 'codec');
    pruef('fremde Webseite kommt nicht an den Eingang', (await frage(P.whip, 'POST', '/whip', 'x', { Origin: 'https://example.com', 'Content-Type': 'application/sdp', Authorization: 'Bearer ' + TOKEN })).s === 403);
    pruef('Zuschauer-Anschluss kennt den Eingang nicht', (await frage(P.whep, 'POST', '/whip', 'x', { 'Content-Type': 'application/sdp', Authorization: 'Bearer ' + TOKEN })).s === 404);

    s = sender(v1, 8000, 22); await warte(1500);
    const udp = execSync('netstat -ano -p udp').toString().split('\n').filter(l => l.trim().endsWith(' ' + relay.pid)).map(l => l.trim().split(/\s+/)[1]);
    pruef('Medienempfang nur auf dem eigenen PC', udp.some(a => a.startsWith('127.0.0.1:') && !a.endsWith(':' + P.ingest)), udp.map(a => a.replace(/^(?!127\.|0\.0\.0\.0)[^:]+/, '(LAN)')).join(' '));
    let e = await zuschauer(12); let l = e.proben[e.proben.length - 1] || {}, st = await status();
    pruef('Zuschauer sieht das Bild aus dem Eingang', !e.fehler && l.framesDekodiert > 500 && l.w === 1920 && l.lumaMax > 40 && /H264/i.test(l.codec), e.fehler || l.framesDekodiert + ' Bilder dekodiert, ' + l.w + 'x' + l.h);
    pruef('Zuschauer hoert den Ton', l.a440 > 0.15 && l.tonVerdeckt < 0.02, '440 Hz ' + (l.a440 || 0).toFixed(3) + ', Luecken ' + ((l.tonVerdeckt || 0) * 100).toFixed(2) + ' %');
    pruef('Zustand stimmt', st.verbunden && st.bildDa && Math.abs(st.fps - 60) < 3 && Math.abs(st.vollbildMs - 1000) < 100 && !st.verloren, JSON.stringify(st));
    await s.ende; await warte(300); st = await status(); const n = /gesendet (\d+) Bilder, (\d+)/.exec(s.log) || [];
    pruef('sauberes Ende', /DELETE 200/.test(s.log) && !st.verbunden && !st.bildDa); const m = /beendet \((\d+) Bilder, (\d+) Tonpakete, (\d+) verloren/.exec(relay.log) || [];
    pruef('nichts verloren', +n[1] - +m[1] <= 3 && +m[3] === 0, 'gesendet ' + n[1] + ', angekommen ' + m[1]);

    s = sender(v4, 8000, 24); await warte(1500); e = await zuschauer(9); const erstes = e.proben.find(q => q.framesDekodiert > 0); st = await status();
    console.log('INFO OBS-Voreinstellung (Vollbild alle 250 Bilder): gemessen ' + st.vollbildMs + ' ms, Zuschauer hat erstes Bild nach hoechstens ' + (erstes ? erstes.t : '>9') + ' s');
    pruef('auch mit OBS-Voreinstellung kommt ein Bild', !!erstes && Math.abs(st.vollbildMs - 4167) < 200);
    const zweiter = sender(v1, 8000, 4); await warte(2500); st = await status();
    pruef('neue Sendung loest eine haengende ab', st.verbunden && st.bildDa && /verbunden/.test(zweiter.log)); await zweiter.ende; kill(s);

    const vor = relay.log.length; s = sender(v50, 50000, 8); await s.ende; await warte(300);
    const g = /gesendet (\d+) Bilder/.exec(s.log) || [], a = /beendet \((\d+) Bilder, \d+ Tonpakete, (\d+) verloren, (\d+)/.exec(relay.log.slice(vor)) || [];
    pruef('50 Mbit/s ohne Verlust', +g[1] - +a[1] <= 3 && +a[2] === 0, 'gesendet ' + g[1] + ', angekommen ' + a[1] + ', nachgeliefert ' + a[3]);
    pruef('Relay laeuft noch', relay.exitCode === null);
    if (fehl) console.log('--- Relay ---\n' + relay.log.slice(-2500) + '\n--- Sender ---\n' + s.log);
  } catch (e) { console.log('ABBRUCH ' + e.message); ++fehl; for (const k of kinder) console.log(k.spawnfile.split(/[\\/]/).pop(), k.exitCode, k.log.slice(-900)); }
  kinder.forEach(kill); await warte(800); try { fs.rmSync(tmp, { recursive: true, force: true }); } catch {}
  console.log(fehl ? fehl + ' FEHLER' : 'ALLES OK'); process.exit(fehl ? 1 : 0);
})();
