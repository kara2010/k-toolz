<?php
// Update-Zaehler. Die App laedt Updates als einfache Dateien aus updates/; die .htaccess leitet genau zwei Arten
// von Abrufen intern hierher (die Adresse bleibt fuer die App unveraendert):
//   updates/components/<version>/k-toolz.exe (aeltere Versionen: lumora-shell.exe) -> ein Komponenten-Update
//     (die Programmdatei traegt in jedem Release eine neue Versionsnummer und wird deshalb bei jedem Update genau
//     einmal geladen; alle anderen Komponenten-Dateien liefert der Server weiter direkt aus)
//   updates/<Installer>.exe -> ein Update ueber den vollen Installer
// Das Skript liefert die Datei unveraendert aus (auch HEAD und einfache Range-Anfragen) und schreibt je Update eine
// Zeile in data/updates-JJJJ-MM.csv: Zeit (UTC, auf 5 Minuten gerundet),Weg (komponenten|installer),Zielversion und,
// sofern der Link sie nennt, die eingeschalteten Werkzeuge (?t=osd-stream; Versionen nach 4.1.1).
// Mit den Downloads (download.php, data/log-*.csv und count-*.txt) hat das nichts zu tun: Updates zaehlen dort NIE mit.
// Sonst wird NICHTS gespeichert (keine IP, kein User-Agent; Datenschutzerklaerung Punkt 4).
// Nicht gezaehlt: HEAD, Folge-Teilstuecke (Range nicht ab Byte 0), Suchmaschinen/Bots/Link-Vorschauen und
// Browser-Seitenaufrufe (Sec-Fetch-Mode: navigate = jemand oeffnet die Datei direkt im Browser).
header('X-Robots-Tag: noindex, nofollow');
$U = __DIR__ . '/updates';
$v = isset($_GET['v']) ? (string) $_GET['v'] : '';
$f = isset($_GET['f']) ? (string) $_GET['f'] : '';
$datei = null; $weg = ''; $ver = '';
if ($v !== '') {
    if (preg_match('/^\d+\.\d+\.\d+$/', $v) && in_array($f, ['k-toolz.exe', 'lumora-shell.exe'], true)) {
        // Jeder Client laedt nur die Programmdatei, die sein Manifest nennt (components.json: lumora-shell.exe,
        // k-toolz-components.json: k-toolz.exe) - ein Update zaehlt so genau einmal, egal was sonst im Ordner liegt
        $datei = "$U/components/$v/$f"; $weg = 'komponenten'; $ver = $v;
    }
} elseif (preg_match('/^[A-Za-z0-9][A-Za-z0-9 ._-]*\.exe$/', $f)) {
    $datei = "$U/$f"; $weg = 'installer';
    $ver = preg_match('/(\d+\.\d+\.\d+)/', $f, $m) ? $m[1] : '';
}
if (!$datei || !is_file($datei)) { http_response_code(404); exit('Datei nicht gefunden.'); }

function zaehlbar() {
    if (($_SERVER['REQUEST_METHOD'] ?? 'GET') !== 'GET') return false;
    $r = $_SERVER['HTTP_RANGE'] ?? '';
    if ($r !== '' && !preg_match('/^bytes=0-/', $r)) return false;
    $ua = $_SERVER['HTTP_USER_AGENT'] ?? '';
    if (preg_match('/bot|crawl|spider|slurp|bingpreview|facebookexternalhit|whatsapp|telegram|discord|twitter|linkedin|embedly|preview|semrush|ahrefs|mj12|petalbot|applebot|yandex|baidu|ia_archiver|monitor|uptime|pingdom|scan/i', $ua)) return false;
    if (($_SERVER['HTTP_SEC_FETCH_MODE'] ?? '') === 'navigate') return false;
    return true;
}
// Werkzeuge aus dem ORIGINAL-Link lesen: die .htaccess-Regel reicht nur v und f weiter. Nur bekannte Namen, feste Reihenfolge.
function werkzeuge() {
    parse_str((string) parse_url((string) ($_SERVER['REQUEST_URI'] ?? ''), PHP_URL_QUERY), $q);
    $t = isset($q['t']) && is_string($q['t']) ? explode('-', substr($q['t'], 0, 80)) : [];
    return implode('-', array_values(array_intersect(['osd', 'stream', 'stutter', 'wheel', 'launcher'], $t)));
}
// Die Statistik darf das Update nie aufhalten: schlaegt das Schreiben fehl, laeuft die Auslieferung weiter
if ($weg !== '' && zaehlbar()) {
    $t = time(); $t -= $t % 300;
    @file_put_contents(__DIR__ . '/data/updates-' . gmdate('Y-m', $t) . '.csv', gmdate('Y-m-d\TH:i\Z', $t) . ",$weg,$ver" . (($w = werkzeuge()) !== '' ? ",$w" : '') . "\n", FILE_APPEND | LOCK_EX);
}

// --- Auslieferung (wie der Webserver: ganze Datei oder ein einfacher Byte-Bereich) ---
$size = filesize($datei); $start = 0; $end = $size - 1; $teil = false;
if (isset($_SERVER['HTTP_RANGE']) && preg_match('/^bytes=(\d*)-(\d*)$/', $_SERVER['HTTP_RANGE'], $m) && ($m[1] !== '' || $m[2] !== '')) {
    if ($m[1] === '') $start = max(0, $size - (int) $m[2]);
    else { $start = (int) $m[1]; if ($m[2] !== '') $end = min($end, (int) $m[2]); }
    if ($start > $end || $start >= $size) { http_response_code(416); header("Content-Range: bytes */$size"); exit; }
    $teil = true;
}
@set_time_limit(0);
while (ob_get_level()) ob_end_clean();
header('Content-Type: application/octet-stream');
header('Accept-Ranges: bytes');
header('Last-Modified: ' . gmdate('D, d M Y H:i:s', filemtime($datei)) . ' GMT');
header('Cache-Control: no-store');
if ($teil) { http_response_code(206); header("Content-Range: bytes $start-$end/$size"); }
header('Content-Length: ' . ($end - $start + 1));
if (($_SERVER['REQUEST_METHOD'] ?? 'GET') === 'HEAD') exit;
$fp = fopen($datei, 'rb');
if (!$fp) exit;
fseek($fp, $start);
$rest = $end - $start + 1;
while ($rest > 0 && !feof($fp) && !connection_aborted()) {
    $buf = fread($fp, min(1048576, $rest));
    if ($buf === false || $buf === '') break;
    echo $buf; flush();
    $rest -= strlen($buf);
}
fclose($fp);
