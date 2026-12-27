<?php
// K-Toolz Gruppen-Vermittlung ("Rendezvous"): EINE Datei, kein Datenbank-Zwang.
// Verwaltet Raumcodes und die aktuellen Adressen der Mitglieder und liefert den
// Grid-Player aus. Der VIDEO-Traffic laeuft NIE hierueber - die Browser bauen
// direkte WebRTC-Verbindungen zu den Streamern auf; dieses Skript reicht nur die
// Verbindungs-Handshakes (WHEP: kleine SDP-Textnachrichten) durch, weil eine
// HTTPS-Seite nicht selbst per fetch() mit http://-Adressen reden darf (Mixed
// Content) - PHP darf das serverseitig.
//
// Selbst hosten: diese Datei auf einen beliebigen PHP-Webspace legen (PHP 7+,
// curl, Schreibrechte im eigenen Ordner). In StreamToFriend unter Gruppe die URL
// eintragen - fertig. Es entsteht ein Unterordner "gruppen/" fuer die Raumdaten.
// Die Raumdateien heissen <CODE>.php und beginnen mit einem PHP-exit-Kopf (ROOM_HDR): ein
// Direktabruf liefert damit auch dann nichts, wenn der Webserver die .htaccess
// im Datenordner nicht auswertet (nginx, Apache ohne AllowOverride).
//
// Zugangsmodell: Der Raumcode ist die Grenze fuer ZUSCHAUEN (list/whep/cfg). Einen
// Mitgliedseintrag aendern oder entfernen (update/leave) darf nur, wer den geheimen
// Mitgliedsschluessel mk des Eintrags kennt (siehe a=update). Ratenbegrenzung je
// Client-Adresse gegen Massenanfragen und Ausprobieren von Codes.

error_reporting(0);
header('Access-Control-Allow-Origin: *');
header('Access-Control-Allow-Methods: GET, POST, OPTIONS');
header('Access-Control-Allow-Headers: Content-Type');
if ((isset($_SERVER['REQUEST_METHOD']) ? $_SERVER['REQUEST_METHOD'] : '') === 'OPTIONS') { http_response_code(204); exit; }

define('TTL_S', 45);              // Mitglied gilt nach so langer Funkstille als weg
define('MAX_MEMBERS', 16);
define('MAX_PER_SOURCE', 12);     // hoechstens so viele Mitglieder EINES Raums von derselben Client-Adresse: eine Quelle allein kann den Raum nicht fuellen ("16 erfundene Mitglieder -> room-full"), 10 Freunde hinter einer IP passen mit Reserve
define('CODE_CHARS', 'ABCDEFGHJKLMNPQRSTUVWXYZ23456789');   // ohne 0/O/1/I - diktierbar
// Laenge neuer Raumcodes: 10 Zeichen = 2^50 Moeglichkeiten. Apps, die das koennen, fordern sie mit
// a=create&len=10 an. Ohne den Parameter (aeltere Apps, die nur 6 Zeichen annehmen) gibt es weiter
// 6 Zeichen = 2^30; solche Raeume und Links bleiben gueltig.
define('CODE_LEN_NEU', 10);
define('CODE_LEN_ALT', 6);
define('MAX_ACTIVE_ROOMS', 300);  // gleichzeitig AKTIVE Raeume (mit lebendem Mitglied oder frischem Platzhalter)
define('MAX_ROOM_FILES', 3000);   // harte Grenze fuer Raumdateien insgesamt (Plattenschutz)
define('PLACEHOLDER_S', 120);     // Raum ohne echtes Mitglied wird nach so langer Zeit verworfen
define('DEAD_ROOM_S', 600);       // Raum, dessen Mitglieder alle so lange stumm sind, wird geloescht
define('MAX_KEYS', 128);         // gemerkte Mitgliedsschluessel je Raum (16 Mitglieder x reichlich Wechsel)
define('KEY_KEEP_S', 86400);      // Mitgliedsschluessel ausgetretener/abgelaufener Mitglieder so lange merken
define('ROOM_HDR', "<?php exit; ?>\n");

// Ratenbegrenzung: Anfragen je Client-Adresse (IPv4 einzeln, IPv6 je /64) und Fenster.
// Normalbetrieb (nachgelesen in main.cpp, player.html und dem Grid-JS unten):
//   Mitglied: update alle 8 s (Gruppe) bzw. 20 s (Einzelstream-Raum) = bis 10,5/min,
//   create nur beim Streamstart, probe einmal je Router-Phase/IP-Wechsel.
//   Einzelplayer: cfg alle 4 s (15/min), qos alle 5 s (12/min), whep beim Warten auf
//   Freigabe alle 2,5 s (24/min), list einmal je Verbindungsaufbau.
//   Grid: list alle 4 s (15/min), je Kachel qos alle 5 s und cfg hoechstens 1/min.
// Ausgelegt fuer ~10 Teilnehmer gleichzeitig hinter EINER Adresse (Haushalt, LAN-Party,
// Mobilfunk-CGNAT) mit Reserve; jede Aktion hat ihren EIGENEN Topf (list-Polls blockieren
// kein update). Rechnung je Minute fuer 10 Teilnehmer:
//   update  10 x (7,5 Gruppe + 3 Einzelstream-Raum)                 = 105      -> 240
//   list    10 Grid-Zuschauer x 15 + Player-Aufloesungen            = ~160     -> 300
//   whep    10 wartende Player x 24 bzw. Kacheln im 4-s-Neuaufbau    = 240..600 -> 1200
//   cfg     10 Player x 15 + Grid-Neuaufbauten                      = 150..600 -> 1200
//   qos     10 Grid-Zuschauer x 15 Kacheln x 12                     = 1800     -> 2400
//   create/leave/probe/unwhep: je Streamstart/-ende bzw. Seitenwechsel wenige.
define('RL_WINDOW_S', 60);
define('RL_CREATE', 30);
define('RL_UPDATE', 240);
define('RL_LEAVE', 60);
define('RL_LIST', 300);
define('RL_WHEP', 1200);
define('RL_CFG', 1200);
define('RL_PROBE', 60);
define('RL_QOS', 2400);
define('RL_UNWHEP', 300);
// Zugriffe auf NICHT vorhandene Raeume (alle Wege mit Code: API, ?s=, ?p=). Ist die
// Grenze erreicht, wird bis zum Fensterende JEDER Code-Zugriff dieser Adresse mit
// rate-limit beantwortet - auch fuer vorhandene Raeume, sonst verriete die Antwort
// weiter, welche Codes es gibt. Die Grenze zaehlt JE ADRESSE (IPv6 je /64) - wer viele
// Adressen hat, vervielfacht seine Versuche. Darum sind neue Codes 10 Zeichen lang:
// 2^50 Codes / 100 aktive Raeume / 300 je Minute = rund 71.000 Jahre je Adresse, und auch
// mit 65.536 Adressen (ein IPv6-/48) noch rund ein Jahr. 6-Zeichen-Codes aelterer Apps:
// 2^30 / 100 / 300 = rund 25 Tage je Adresse. Normalbetrieb: 10 offene Offline-Seiten
// (?s=, alle 6 s) = 100/min; das Grid fragt nach no-room nur noch alle 20 s.
define('RL_MISS', 300);

$dir = __DIR__ . '/gruppen';
if (!is_dir($dir)) {
  @mkdir($dir, 0755, true);
  @file_put_contents($dir . '/.htaccess', "Require all denied\n");   // Rohdaten (IPs) nicht direkt abrufbar
  @file_put_contents($dir . '/index.php', '');
}

function jout($o) { header('Content-Type: application/json; charset=utf-8'); echo json_encode($o); exit; }
function code_ok($c) { return is_string($c) && preg_match('/^(?:[A-Z2-9]{' . CODE_LEN_ALT . '}|[A-Z2-9]{' . CODE_LEN_NEU . '})$/', $c); }
// Raumcode aus einem Dateinamen im Datenordner (alles vor dem ersten Punkt).
function code_of_file($f) { $c = strstr(basename($f), '.', true); return is_string($c) ? $c : ''; }
// Dateien im Datenordner fuer beide Codelaengen: $suffix z. B. '.php' oder '.json.lock'.
function room_glob($suffix) {
  global $dir;
  return array_merge((array)@glob($dir . '/' . str_repeat('?', CODE_LEN_ALT) . $suffix), (array)@glob($dir . '/' . str_repeat('?', CODE_LEN_NEU) . $suffix));
}
// GET-Parameter NUR als Zeichenkette (?a[]=x liefert ein Array -> sonst TypeError in trim/preg/isset).
function gstr($k) { return (isset($_GET[$k]) && is_string($_GET[$k])) ? $_GET[$k] : ''; }
// Mitglieds-/Zuschauer-Kennung: nur [a-zA-Z0-9], hoechstens 32 Zeichen; alles andere -> ''.
function clean_id($v) {
  if (!is_string($v) && !is_int($v)) return '';
  return (string)substr((string)preg_replace('/[^a-zA-Z0-9]/', '', (string)$v), 0, 32);
}
// Anzeigename: gueltiges UTF-8, ohne Steuerzeichen, hoechstens 24 Zeichen (Codepoints,
// wie mb_substr). Ungueltiges UTF-8 -> $def (wuerde sonst json_encode brechen).
function clean_name($v, $def) {
  if (!is_string($v) && !is_int($v)) return $def;
  $s = preg_replace('/[\x00-\x1F\x7F]/u', '', (string)$v);
  if (!is_string($s)) return $def;
  return preg_match('/^.{0,24}/us', $s, $mm) ? $mm[0] : $def;
}
function room_path($c) { global $dir; return $dir . '/' . $c . '.php'; }
function room_path_old($c) { global $dir; return $dir . '/' . $c . '.json'; }   // Altformat (vor 12/2026), wird nur noch gelesen
function room_exists($c) { return is_file(room_path($c)) || is_file(room_path_old($c)); }
function file_payload($f) {
  $s = @file_get_contents($f);
  if (!is_string($s)) return null;
  if (strncmp($s, ROOM_HDR, strlen(ROOM_HDR)) === 0) $s = (string)substr($s, strlen(ROOM_HDR));
  return $s;
}

// Mitglieds-Link zulaessig? NUR http auf eine WOERTLICHE, OEFFENTLICHE IP mit hohem
// Port. Die relay()-Aufrufe fragen sonst JEDE vom Client registrierte Adresse an -
// auch 127.0.0.1 oder interne Netze des Hosters (SSRF; a=cfg gaebe die Antwort sogar
// woertlich zurueck). Hostnamen sind bewusst draussen: die Clients registrieren
// ausschliesslich STUN-ermittelte IPs, nie Namen.
// http oder https: mit "Verbindung verschluesseln" meldet K-Toolz https://<IP>:<Port>/ (Let's-Encrypt-
// IP-Zertifikat). curl prueft das Zertifikat dann wie ein Browser (Standard: Pruefung an).
function link_ok($u) {
  if (!is_string($u) || $u === '' || strlen($u) > 100) return false;
  $p = @parse_url($u);
  $sch = isset($p['scheme']) ? $p['scheme'] : '';
  if (!is_array($p) || ($sch !== 'http' && $sch !== 'https') || empty($p['host'])) return false;
  if (isset($p['user']) || isset($p['pass']) || isset($p['query']) || isset($p['fragment'])) return false;
  if (isset($p['path']) && $p['path'] !== '' && $p['path'] !== '/') return false;
  $port = isset($p['port']) ? (int)$p['port'] : 80;
  if ($port < 1024 || $port > 65535) return false;
  $h = trim($p['host'], '[]');
  if (filter_var($h, FILTER_VALIDATE_IP, FILTER_FLAG_NO_PRIV_RANGE | FILTER_FLAG_NO_RES_RANGE) === false) return false;
  // Carrier-NAT-Bereich 100.64.0.0/10 (RFC 6598): die WAN-Adresse eines Routers hinter
  // Provider-NAT. PHP zaehlt ihn nicht zu den privaten Bereichen, aus dem Internet ist er
  // aber genauso unerreichbar - ein solcher Link brachte jeden Handshake erst in den
  // Connect-Timeout (Befund 31.10.2026).
  if (strpos($h, ':') === false && (ip2long($h) & 0xffc00000) === ip2long('100.64.0.0')) return false;
  return true;
}
// Ursprung "<schema>://<host>:<port>" kanonisch (IPv6 per inet_pton/inet_ntop normalisiert),
// fuer den EXAKTEN Vergleich einer Session-URL mit den Mitgliedsadressen. null = unbrauchbar.
// Das Schema gehoert dazu: eine http-Session passt nicht zu einer https-Mitgliedsadresse.
function origin_of($p) {
  $sch = is_array($p) && isset($p['scheme']) ? strtolower($p['scheme']) : '';
  if (!is_array($p) || ($sch !== 'http' && $sch !== 'https') || empty($p['host'])) return null;
  if (isset($p['user']) || isset($p['pass'])) return null;
  $h = strtolower(trim($p['host'], '[]'));
  $bin = @inet_pton($h);
  if ($bin === false) return null;   // nur woertliche IPs (wie link_ok)
  $h = inet_ntop($bin);
  if (strpos($h, ':') !== false) $h = '[' . $h . ']';
  $port = isset($p['port']) ? (int)$p['port'] : ($sch === 'https' ? 443 : 80);
  return $sch . '://' . $h . ':' . $port;
}
// WHEP-Session-Pfad pruefen: K-Toolz meldet "/whep/<id>" (main.cpp schreibt die
// Relay-Location darauf um). Nur dieser Pfadraum, nur unkritische Zeichen, kein "..".
function whep_path_ok($path) {
  return is_string($path) && strlen($path) <= 200 && strpos($path, '..') === false
      && preg_match('#^/whep/[A-Za-z0-9._~\-]+(?:/[A-Za-z0-9._~\-]+)*$#', $path);
}
// Location-Header einer WHEP-Antwort: NUR den Pfad uebernehmen (Host/Port eines
// absoluten Location-Werts werden verworfen, die Session haengt immer an der
// Mitgliedsadresse, an die das Angebot ging).
function whep_loc_path($loc) {
  if (!is_string($loc) || $loc === '') return null;
  if (preg_match('#^[a-zA-Z][a-zA-Z0-9+.\-]*://#', $loc)) {
    $p = @parse_url($loc);
    if (!is_array($p) || !isset($p['path']) || isset($p['query']) || isset($p['fragment'])) return null;
    $loc = $p['path'];
  }
  return whep_path_ok($loc) ? $loc : null;
}

// ---- Client-Adresse, Salz, Ratenbegrenzung ------------------------------------
// Bewusst REMOTE_ADDR (X-Forwarded-For ist vom Client faelschbar). IPv6 je /64:
// ein Anschluss hat mindestens ein ganzes /64, einzelne Adressen waeren beliebig.
function client_key() {
  $ip = (isset($_SERVER['REMOTE_ADDR']) && is_string($_SERVER['REMOTE_ADDR'])) ? $_SERVER['REMOTE_ADDR'] : '';
  if (strpos($ip, ':') !== false) {
    $bin = @inet_pton($ip);
    if ($bin !== false && strlen($bin) === 16) {
      if (substr($bin, 0, 12) === str_repeat("\0", 10) . "\xff\xff") return inet_ntop(substr($bin, 12));   // ::ffff:a.b.c.d
      return bin2hex(substr($bin, 0, 8)) . '/64';
    }
  }
  return $ip;
}
// Zufaelliges Salz je Installation (gruppen/salt.php): Zaehlerdateien und Quell-Kennungen
// enthalten so nie die IP selbst und lassen sich auch nicht per Durchprobieren des
// IPv4-Raums zurueckrechnen.
function salt() {
  global $dir;
  static $s = null;
  if ($s !== null) return $s;
  $f = $dir . '/salt.php';
  $raw = file_payload($f);
  if (!is_string($raw) || strlen($raw) < 32) {
    $h = @fopen($f, 'x');   // nur EIN Prozess legt an
    if ($h) { @fwrite($h, ROOM_HDR . bin2hex(random_bytes(16))); @fclose($h); }
    else usleep(50000);     // anderer Prozess schreibt gerade
    $raw = file_payload($f);
  }
  $s = (is_string($raw) && strlen($raw) >= 32) ? $raw : 'ktoolz-ohne-salz';   // ohne Schreibrecht: Begrenzung wirkt ohnehin nicht
  return $s;
}
function src_hash() { return substr(hash_hmac('sha256', 'src|' . client_key(), salt()), 0, 16); }
// Fester 60-s-Zaehler je (Adresse, Topf) in gruppen/rl/<hash>.<topf>, unter flock.
// $inc=false: nur nachsehen. Rueckgabe true = noch unter der Grenze. Kann die Datei
// nicht angelegt werden, wird NICHT blockiert (lieber offen als den Dienst lahmlegen).
function rl_count($bucket, $limit, $inc) {
  global $dir;
  $rd = $dir . '/rl';
  if (!is_dir($rd)) @mkdir($rd, 0755, true);
  $h = @fopen($rd . '/' . substr(hash_hmac('sha256', client_key(), salt()), 0, 24) . '.' . $bucket, 'c+');
  if (!$h) return true;
  @flock($h, LOCK_EX);
  $now = time();
  $raw = stream_get_contents($h);
  $start = 0; $n = 0;
  if (is_string($raw) && preg_match('/^(\d+) (\d+)$/', trim($raw), $mm)) { $start = (int)$mm[1]; $n = (int)$mm[2]; }
  if ($now - $start >= RL_WINDOW_S || $start > $now) { $start = $now; $n = 0; }
  $ok = $n < $limit;
  if ($inc && $ok) { $n++; ftruncate($h, 0); rewind($h); fwrite($h, $start . ' ' . $n); fflush($h); }
  @flock($h, LOCK_UN);
  @fclose($h);
  return $ok;
}
function rate_limited() { http_response_code(429); header('Retry-After: ' . RL_WINDOW_S); jout(array('ok' => false, 'error' => 'rate-limit')); }
function limit_or_die($bucket, $limit) { if (!rl_count($bucket, $limit, true)) rate_limited(); }
// Vor JEDEM Zugriff ueber einen Code: 'limited' (zu viele Fehlgriffe), 'missing'
// (zaehlt als Fehlgriff) oder 'ok'. Legt KEINE Datei fuer den Code an.
function room_gate($c) {
  if (!rl_count('miss', RL_MISS, false)) return 'limited';
  if (room_exists($c)) return 'ok';
  rl_count('miss', RL_MISS, true);
  return 'missing';
}

// ---- Raumdateien ----------------------------------------------------------------
// Raum lesen + abgelaufene Mitglieder ausmisten. Ohne Sperre lesbar, weil room_save
// atomar per rename ersetzt (ein Leser sieht immer eine vollstaendige Datei - frueher
// liess das Kuerzen+Schreiben von file_put_contents Leser sporadisch "no-room" sehen).
function room_load($c) {
  $raw = file_payload(room_path($c));
  if ($raw === null) $raw = file_payload(room_path_old($c));
  if ($raw === null) return null;
  $j = json_decode($raw, true);
  if (!is_array($j) || !isset($j['members']) || !is_array($j['members'])) return null;
  if (!isset($j['keys']) || !is_array($j['keys'])) $j['keys'] = array();
  $now = time();
  foreach ($j['members'] as $id => $m) {
    if (!is_array($m) || !isset($m['lastSeen']) || $now - (int)$m['lastSeen'] > TTL_S) unset($j['members'][$id]);
  }
  foreach ($j['keys'] as $id => $k) {
    if (!is_array($k) || !isset($k['t']) || $now - (int)$k['t'] > KEY_KEEP_S) unset($j['keys'][$id]);
  }
  return $j;
}
function room_save($c, $j) {
  global $dir;
  if (count($j['members']) === 0) { @unlink(room_path($c)); @unlink(room_path_old($c)); return; }   // leerer Raum -> weg
  $json = json_encode($j);
  if (!is_string($json)) return;
  // Temp-Datei endet auf .php (mit exit-Kopf): auch waehrend des Schreibens nicht direkt abrufbar.
  $tmp = $dir . '/' . $c . '.tmp' . bin2hex(random_bytes(4)) . '.php';
  if (@file_put_contents($tmp, ROOM_HDR . $json) === false || !@rename($tmp, room_path($c))) { @unlink($tmp); return; }
  @unlink(room_path_old($c));   // Altformat nach der Umstellung entfernen
}
// Raum-Sperre fuer den GESAMTEN Lese-Aendern-Schreiben-Zyklus (sonst ueberschreibt die
// zweite von zwei gleichzeitigen Anfragen die Aenderung der ersten). Eigene .lock-Datei,
// weil room_save die Raumdatei per rename ersetzt. Aufrufer pruefen VORHER room_exists
// (bzw. legen den Raum gerade an) - sonst entstuende fuer jeden beliebigen Code eine
// Sperrdatei. touch: das Aufraeumen erkennt so frisch benutzte Sperren.
// Ein jout()-exit innerhalb der Sperre ist unkritisch: PHP gibt flock am Skriptende frei.
function room_lock($c) {
  global $dir;
  $f = $dir . '/' . $c . '.json.lock';
  $h = @fopen($f, 'c');
  if ($h) { @flock($h, LOCK_EX); @touch($f); }
  return $h;
}
function room_unlock($h) { if ($h) { @flock($h, LOCK_UN); @fclose($h); } }
// Gespeicherter Hash des Mitgliedsschluessels einer id: am Eintrag oder - nach
// Ablauf/Austritt - im Merkzettel "keys" (sonst koennte jemand eine bekannte id
// nach 45 s Funkstille mit eigenem Schluessel neu belegen). null = keiner bekannt.
function known_mkh($j, $id) {
  if (isset($j['members'][$id]) && is_array($j['members'][$id]) && isset($j['members'][$id]['mkh']) && is_string($j['members'][$id]['mkh'])) return $j['members'][$id]['mkh'];
  if (isset($j['keys'][$id]) && is_array($j['keys'][$id]) && isset($j['keys'][$id]['h']) && is_string($j['keys'][$id]['h'])) return $j['keys'][$id]['h'];
  return null;
}
// Merkzettel "keys" begrenzen. Weichen muss der aelteste Schluessel der Quelle mit den MEISTEN Eintraegen:
// wer den Raum mit erfundenen ids flutet, verdraengt nur die eigenen. Anwesende Mitglieder sind geschuetzt.
function keys_trim(&$j) {
  while (count($j['keys']) > MAX_KEYS) {
    $je = array();
    foreach ($j['keys'] as $id => $k) if (!isset($j['members'][$id])) $je[isset($k['ih']) ? $k['ih'] : ''][$id] = (int)$k['t'];
    if (!$je) return;
    uasort($je, function ($a, $b) { return count($b) - count($a); });
    $ids = reset($je); asort($ids); reset($ids);
    unset($j['keys'][key($ids)]);
  }
}
// mk aus dem JSON-Body: fehlt -> null (alter Client); vorhanden, aber nicht 32 Hex -> bad-key.
function body_mk($b) {
  if (!is_array($b) || !array_key_exists('mk', $b) || $b['mk'] === null) return null;
  if (!is_string($b['mk']) || !preg_match('/^[0-9a-fA-F]{32}$/', $b['mk'])) jout(array('ok' => false, 'error' => 'bad-key'));
  return strtolower($b['mk']);
}
// Oeffentliche Mitgliederliste: NUR diese Felder (Positivliste). Nicht ausgegeben werden
// vk (Tuersteher-Schluessel), mkh (Hash des Mitgliedsschluessels), ih (Quell-Kennung),
// goodAddr sowie die Links/IPs selbst - keiner der Clients liest sie aus list/update
// (Grid: nur "hat einen Link", Player/App: id, name, streaming). Die Mitglieds-id bleibt:
// Grid und Player adressieren damit whep/cfg/qos, die App erkennt sich selbst daran.
function members_out($j) {
  $out = array();
  foreach ($j['members'] as $id => $m) {
    if ((string)$id === '_' || !is_array($m)) continue;
    $out[] = array(
      'id' => (string)(isset($m['id']) ? $m['id'] : $id),
      'name' => isset($m['name']) ? $m['name'] : '',
      'streaming' => !isset($m['streaming']) || $m['streaming'] !== false,
      'hasLink' => !empty($m['linkV4']) || !empty($m['linkV6']),
      'joinedAt' => isset($m['joinedAt']) ? (int)$m['joinedAt'] : 0,
      'lastSeen' => isset($m['lastSeen']) ? (int)$m['lastSeen'] : 0,
    );
  }
  usort($out, function ($a, $b) { return $a['joinedAt'] <=> $b['joinedAt']; });
  return $out;
}
function read_body($max = 262144) { $s = file_get_contents('php://input', false, null, 0, $max); return is_string($s) ? $s : ''; }

// Aufraeumen (bei create und gelegentlich): loescht
//  - Raeume ohne echtes Mitglied, deren Platzhalter aelter als PLACEHOLDER_S ist,
//  - Raeume, deren Mitglieder alle laenger als DEAD_ROOM_S stumm sind (Absturz,
//    Ruhezustand, App-Ende ohne leave) - die Dateien enthalten IP-Adressen,
//  - alles, was seit 24 h unberuehrt ist, verwaiste Sperr-/Temp-Dateien und alte Zaehler.
// Rueckgabe: array(aktive Raeume, verbleibende Raumdateien).
function room_state($f) {
  $now = time();
  $raw = file_payload($f);
  $j = is_string($raw) ? json_decode($raw, true) : null;
  if (!is_array($j) || !isset($j['members']) || !is_array($j['members'])) {
    $mt = @filemtime($f);
    return array('alive' => false, 'dead' => $mt !== false && $now - $mt > 60);   // kaputt: erst nach 60 s verwerfen
  }
  $real = 0; $ph = false; $newest = 0;
  foreach ($j['members'] as $id => $m) {
    if (!is_array($m)) continue;
    $ls = isset($m['lastSeen']) ? (int)$m['lastSeen'] : 0;
    if ((string)$id === '_') { if ($now - $ls <= PLACEHOLDER_S) $ph = true; continue; }
    if ($ls > $newest) $newest = $ls;
    if ($now - $ls <= TTL_S) $real++;
  }
  $alive = $real > 0 || $ph;
  $dead = !$alive && ($newest === 0 || $now - $newest > DEAD_ROOM_S);
  $mt = @filemtime($f);
  if ($mt !== false && $now - $mt > 86400) $dead = true;
  return array('alive' => $alive, 'dead' => $dead);
}
function rl_cleanup() {
  global $dir;
  $now = time();
  foreach ((array)@glob($dir . '/rl/*') as $f) {
    if (!is_string($f) || $f === '') continue;
    $mt = @filemtime($f);
    if ($mt !== false && $now - $mt > 2 * RL_WINDOW_S) @unlink($f);
  }
}
function housekeeping() {
  global $dir;
  $now = time(); $alive = 0; $total = 0;
  $files = array_merge(room_glob('.php'), room_glob('.json'));
  foreach ($files as $f) {
    if (!is_string($f) || $f === '') continue;
    $c = code_of_file($f);
    if (!code_ok($c)) continue;
    $st = room_state($f);
    if ($st['dead']) {
      // Unter der Raum-Sperre neu pruefen: ein gerade eintreffender Heartbeat darf nicht verloren gehen.
      $lk = room_lock($c);
      $st = room_state($f);
      if ($st['dead']) @unlink($f);
      room_unlock($lk);
      if ($st['dead']) continue;
    }
    $total++;
    if ($st['alive']) $alive++;
  }
  foreach (room_glob('.json.lock') as $f) {   // verwaiste Sperrdateien (Raum weg, 10 min unbenutzt)
    if (!is_string($f) || $f === '') continue;
    $c = code_of_file($f);
    $mt = @filemtime($f);
    if (code_ok($c) && !room_exists($c) && $mt !== false && $now - $mt > 600) @unlink($f);
  }
  foreach (room_glob('.tmp*.php') as $f) {    // Reste abgebrochener Schreibvorgaenge
    if (!is_string($f) || $f === '') continue;
    $mt = @filemtime($f);
    if ($mt !== false && $now - $mt > 120) @unlink($f);
  }
  rl_cleanup();
  return array($alive, $total);
}

// Antwort einer Gegenstelle in einen Puffer schreiben, aber hoechstens $max Bytes
// (mehr -> Abbruch). Begrenzt Speicher und das, was dieses Skript weiterreicht.
function cap_writer(&$buf, $max) {
  return function ($ch, $d) use (&$buf, $max) {
    if (strlen($buf) + strlen($d) > $max) return 0;
    $buf .= $d;
    return strlen($d);
  };
}
// HTTP-Request an ein Mitglied (serverseitig; nur Signalisierung, kurze Timeouts).
function relay($url, $method, $body, $contentType, $max = 262144) {
  $ch = curl_init($url);
  if (!$ch) return null;
  $buf = ''; $hdr = '';
  curl_setopt_array($ch, array(
    CURLOPT_CUSTOMREQUEST => $method,
    // 2 s statt 4 s: ein toter Adress-Kandidat (DS-Lite: IPv4 gesetzt, aber von
    // aussen zu) soll den Verbindungsaufbau nicht laenger als noetig aufhalten.
    CURLOPT_CONNECTTIMEOUT => 2,
    CURLOPT_TIMEOUT => 8,
    CURLOPT_FOLLOWLOCATION => false,
    CURLOPT_PROTOCOLS => CURLPROTO_HTTP | CURLPROTO_HTTPS,
    CURLOPT_WRITEFUNCTION => cap_writer($buf, $max),
    CURLOPT_HEADERFUNCTION => cap_writer($hdr, 16384),
  ));
  if ($body !== null) {
    curl_setopt($ch, CURLOPT_POSTFIELDS, $body);
    curl_setopt($ch, CURLOPT_HTTPHEADER, array('Content-Type: ' . $contentType));
  }
  $ok = curl_exec($ch);
  $status = curl_getinfo($ch, CURLINFO_RESPONSE_CODE);
  curl_close($ch);
  if ($ok === false) return null;
  $loc = null;
  if (preg_match('/^location:\s*(\S+)/mi', $hdr, $mm)) $loc = trim($mm[1]);
  return array('status' => $status, 'body' => $buf, 'location' => $loc);
}
// Adress-Kandidaten eines Mitglieds - NUR Adressen aus dem Roster, dieses Skript
// ist bewusst KEIN offener Proxy. Die zuletzt FUNKTIONIERENDE Adresse (goodAddr,
// vom cfg-Parallel-Check gelernt) kommt zuerst: der WHEP-Handshake zahlt dann im
// Normalfall nie den Connect-Timeout eines toten Kandidaten (DS-Lite-Falle).
function member_addrs($m) {
  $a = array();
  if (!is_array($m)) return $a;
  // link_ok auch HIER (zweite Verteidigungslinie): Altbestand in bestehenden
  // Raum-Dateien wurde vor der Einfuehrung der Pruefung ungeprueft gespeichert.
  if (!empty($m['linkV4']) && link_ok($m['linkV4'])) $a[] = rtrim($m['linkV4'], '/');
  if (!empty($m['linkV6']) && link_ok($m['linkV6'])) $a[] = rtrim($m['linkV6'], '/');
  if (!empty($m['goodAddr']) && in_array($m['goodAddr'], $a, true)) {
    array_splice($a, array_search($m['goodAddr'], $a, true), 1);
    array_unshift($a, $m['goodAddr']);
  }
  return $a;
}
// Schluessel eines curl-Handles fuer Zuordnungstabellen: PHP 8 liefert Objekte (CurlHandle),
// deren (int)-Umwandlung immer 1 ergibt (alle Handles kollidierten) - PHP 7 liefert Ressourcen.
function hid($ch) { return is_object($ch) ? spl_object_id($ch) : (int)$ch; }
// Mehrere Adress-Kandidaten PARALLEL anfragen (curl_multi), der erste Erfolg
// gewinnt - statt sequenziell je Kandidat bis zum Connect-Timeout zu warten.
// NUR fuer nebenwirkungsfreie Anfragen (cfg = GET) - ein paralleler WHEP-POST
// wuerde beim Streamer verwaiste Sessions anlegen. $pairs: array([url, base]).
// Rueckgabe: array(status, body, base) des Gewinners oder null.
function relay_multi($pairs, $okStatus, $max) {
  if (!$pairs) return null;
  $mh = curl_multi_init();
  $map = array();
  $bufs = array();
  foreach ($pairs as $i => $p) {
    $ch = curl_init($p[0]);
    if (!$ch) continue;
    $bufs[$i] = '';
    curl_setopt_array($ch, array(
      CURLOPT_CONNECTTIMEOUT => 2,
      CURLOPT_TIMEOUT => 6,
      CURLOPT_FOLLOWLOCATION => false,
      CURLOPT_PROTOCOLS => CURLPROTO_HTTP | CURLPROTO_HTTPS,
      CURLOPT_WRITEFUNCTION => cap_writer($bufs[$i], $max),
    ));
    curl_multi_add_handle($mh, $ch);
    $map[hid($ch)] = array($ch, $p[1], $i);
  }
  $best = null;
  do {
    $mrc = curl_multi_exec($mh, $running);
    if ($running) curl_multi_select($mh, 0.2);
    while ($info = curl_multi_info_read($mh)) {
      $ch = $info['handle'];
      $entry = isset($map[hid($ch)]) ? $map[hid($ch)] : null;
      $code = curl_getinfo($ch, CURLINFO_RESPONSE_CODE);
      curl_multi_remove_handle($mh, $ch);
      curl_close($ch);
      unset($map[hid($ch)]);
      if ($entry && $info['result'] === CURLE_OK && $code === $okStatus) {
        $best = array('status' => $code, 'body' => $bufs[$entry[2]], 'base' => $entry[1]);
        $running = 0;
        break;
      }
    }
  } while ($running && $mrc === CURLM_OK);
  foreach ($map as $entry) { @curl_multi_remove_handle($mh, $entry[0]); @curl_close($entry[0]); }
  curl_multi_close($mh);
  return $best;
}

$a = gstr('a');
$code = strtoupper(trim(gstr('code')));
if ($a !== '' && mt_rand(1, 200) === 1) rl_cleanup();   // Zaehler auch ohne create gelegentlich aufraeumen

// ---- API ---------------------------------------------------------------------
if ($a === 'create') {
  limit_or_die('create', RL_CREATE);
  // Aufraeum-Lauf + Zaehlung der AKTIVEN Raeume (nicht der Dateien: leere/abgelaufene
  // Raeume blockierten frueher bis zu 24 h die Anlage fuer alle).
  list($alive, $total) = housekeeping();
  // Obergrenze gegen Massenanlage: mehr aktive Raeume als das sind kein normaler
  // Betrieb, sondern ein Skript - dann ehrlich ablehnen statt die Platte zu fuellen.
  if ($alive >= MAX_ACTIVE_ROOMS || $total >= MAX_ROOM_FILES) jout(array('ok' => false, 'error' => 'server-voll'));
  // Wunsch-Code: der Client (5-Min-Karenz beim kurzen Stream-Neustart) will seinen
  // zuletzt genutzten Code wiederbekommen. NUR wenn er gerade frei ist -> KEIN
  // dauerhafter Anspruch, keine Reservierung. Ist er belegt/abgelaufen -> Zufallscode.
  $want = strtoupper(trim(gstr('want')));
  if (code_ok($want) && !room_exists($want)) {
    $lk = room_lock($want);
    if (!room_exists($want)) {   // Recheck UNTER der Sperre (zwei gleichzeitige create mit demselben want)
      room_save($want, array('code' => $want, 'created' => time(), 'members' => array('_' => array('id' => '_', 'lastSeen' => time(), 'joinedAt' => time())), 'keys' => array()));
      jout(array('ok' => true, 'code' => $want));
    }
    room_unlock($lk);
  }
  $len = gstr('len') === (string)CODE_LEN_NEU ? CODE_LEN_NEU : CODE_LEN_ALT;
  for ($i = 0; $i < 50; $i++) {
    $c = '';
    for ($k = 0; $k < $len; $k++) $c .= CODE_CHARS[random_int(0, strlen(CODE_CHARS) - 1)];
    if (!room_exists($c)) {
      $lk = room_lock($c);
      if (room_exists($c)) { room_unlock($lk); continue; }   // Recheck unter der Sperre
      // Platzhalter-Mitglied haelt den Raum bis zum ersten echten update am Leben
      // (hoechstens PLACEHOLDER_S, danach raeumt housekeeping ihn weg).
      room_save($c, array('code' => $c, 'created' => time(), 'members' => array('_' => array('id' => '_', 'lastSeen' => time(), 'joinedAt' => time())), 'keys' => array()));
      jout(array('ok' => true, 'code' => $c));
    }
  }
  jout(array('ok' => false, 'error' => 'no-code'));
}
// Eintrag anlegen/auffrischen (Heartbeat). Mitgliedsschluessel mk (32 Hex, geheim je
// Installation): beim ersten update MIT mk wird mkh = sha256(mk) gespeichert; danach
// werden update UND leave fuer diese id nur noch mit passendem mk angenommen
// (sonst bad-key). Der Hash bleibt nach Ablauf/Austritt KEY_KEEP_S im Raum gemerkt.
// UEBERGANG: Eintraege ohne mkh (alte Clients, die kein mk senden) bleiben wie bisher
// ohne Schluessel veraenderbar - und das erste update MIT mk bindet den Eintrag an
// diesen Schluessel. Sobald alle Clients mk senden, kann der schluessellose Weg entfallen.
if ($a === 'update') {
  limit_or_die('update', RL_UPDATE);
  if (!code_ok($code)) jout(array('ok' => false, 'error' => 'bad-code'));
  $m = json_decode(read_body(65536), true);
  if (!is_array($m)) jout(array('ok' => false, 'error' => 'bad-member'));
  $id = clean_id(isset($m['id']) ? $m['id'] : null);
  if ($id === '') jout(array('ok' => false, 'error' => 'bad-member'));
  $mk = body_mk($m);
  $g = room_gate($code);
  if ($g === 'limited') rate_limited();
  if ($g === 'missing') jout(array('ok' => false, 'error' => 'no-room'));
  $lk = room_lock($code);
  $j = room_load($code);
  if ($j === null) jout(array('ok' => false, 'error' => 'no-room'));
  unset($j['members']['_']);
  $known = known_mkh($j, $id);
  if ($known !== null && ($mk === null || !hash_equals($known, hash('sha256', $mk)))) jout(array('ok' => false, 'error' => 'bad-key'));
  $prev = (isset($j['members'][$id]) && is_array($j['members'][$id])) ? $j['members'][$id] : null;
  $src = src_hash();
  if (!$prev) {
    if (count($j['members']) >= MAX_MEMBERS) jout(array('ok' => false, 'error' => 'room-full'));
    $same = 0;
    foreach ($j['members'] as $om) if (is_array($om) && isset($om['ih']) && $om['ih'] === $src) $same++;
    if ($same >= MAX_PER_SOURCE) jout(array('ok' => false, 'error' => 'room-full'));
  }
  $mkh = $mk !== null ? hash('sha256', $mk) : null;
  $vk = (isset($m['vk']) && is_string($m['vk']) && $m['vk'] !== '') ? (string)substr((string)preg_replace('/[^a-zA-Z0-9]/', '', $m['vk']), 0, 64) : '';
  $j['members'][$id] = array(
    'id' => $id,
    'name' => clean_name(isset($m['name']) ? $m['name'] : null, 'Spieler'),
    'linkV4' => isset($m['linkV4']) && link_ok($m['linkV4']) ? (string)$m['linkV4'] : null,
    'linkV6' => isset($m['linkV6']) && link_ok($m['linkV6']) ? (string)$m['linkV6'] : null,
    'streaming' => !isset($m['streaming']) || $m['streaming'] !== false,
    'joinedAt' => ($prev && isset($prev['joinedAt'])) ? (int)$prev['joinedAt'] : time(),
    'lastSeen' => time(),
    // gelernten "funktionierenden Weg" ueber Heartbeats hinweg behalten
    // (member_addrs validiert ihn ohnehin gegen die aktuellen Links).
    'goodAddr' => ($prev && !empty($prev['goodAddr']) && is_string($prev['goodAddr'])) ? $prev['goodAddr'] : null,
    // Tuersteher-Schluessel des Streamers: server-seitig behalten, aber NIE oeffentlich
    // ausgeben (members_out laesst ihn weg). Der Client sendet ihn bei jedem Heartbeat mit.
    'vk' => $vk !== '' ? $vk : (($prev && isset($prev['vk'])) ? $prev['vk'] : null),
    'mkh' => $mkh,   // nie ausgeben
    'ih' => $src,    // Quell-Kennung (gesalzener Hash, keine IP) fuer MAX_PER_SOURCE
  );
  if ($mkh !== null) { $j['keys'][$id] = array('h' => $mkh, 't' => time(), 'ih' => $src); keys_trim($j); }
  room_save($code, $j);
  jout(array('ok' => true, 'members' => members_out($j)));
}
if ($a === 'list') {
  limit_or_die('list', RL_LIST);
  if (!code_ok($code)) jout(array('ok' => false, 'error' => 'bad-code'));
  $g = room_gate($code);
  if ($g === 'limited') rate_limited();
  $j = $g === 'ok' ? room_load($code) : null;
  if ($j === null) jout(array('ok' => false, 'error' => 'no-room'));
  jout(array('ok' => true, 'members' => members_out($j)));
}
if ($a === 'leave') {
  limit_or_die('leave', RL_LEAVE);
  if (!code_ok($code)) jout(array('ok' => false, 'error' => 'bad-code'));
  $b = json_decode(read_body(65536), true);
  $id = is_array($b) ? clean_id(isset($b['id']) ? $b['id'] : null) : '';
  $mk = body_mk($b);
  $g = room_gate($code);
  if ($g === 'limited') rate_limited();
  if ($g === 'missing' || $id === '') jout(array('ok' => true));
  $lk = room_lock($code);
  $j = room_load($code);
  if ($j !== null) {
    $known = known_mkh($j, $id);
    if ($known !== null && ($mk === null || !hash_equals($known, hash('sha256', $mk)))) jout(array('ok' => false, 'error' => 'bad-key'));
    if (isset($j['members'][$id])) { unset($j['members'][$id]); room_save($code, $j); }   // Schluessel bleibt in "keys" gemerkt
  }
  jout(array('ok' => true));
}
// WHEP-Handshake zum Streamer durchreichen (SDP-Offer hin, SDP-Answer zurueck).
if ($a === 'whep') {
  limit_or_die('whep', RL_WHEP);
  if (!code_ok($code)) jout(array('ok' => false, 'error' => 'bad-code'));
  $mid = clean_id(gstr('id'));
  $g = room_gate($code);
  if ($g === 'limited') rate_limited();
  $j = $g === 'ok' ? room_load($code) : null;
  if ($j === null || $mid === '' || !isset($j['members'][$mid]) || !is_array($j['members'][$mid])) jout(array('ok' => false, 'error' => 'no-member'));
  $sdp = read_body();
  if ($sdp === '') jout(array('ok' => false, 'error' => 'no-sdp'));
  // Individuelle Freigabe: Zuschauer-Name + wiedererkennbare vid mit durchreichen
  // (der Streamer sieht den Namen im Freigabe-Fenster und laesst pro Person zu).
  // GENAU diese bereinigten Werte werden signiert (sig2) und uebergeben.
  $vid = (string)substr((string)preg_replace('/[^a-zA-Z0-9]/', '', gstr('vid')), 0, 32);
  $nm  = clean_name(gstr('name'), '');
  // Tuersteher-Nachweis: NICHT den Token uebertragen, sondern eine HMAC-Signatur ueber
  // GENAU dieses SDP (+Zeitstempel), mit dem Streamer-Token als Schluessel. Ein Mitlauscher
  // sieht nur die Signatur (nicht umkehrbar, an dieses SDP gebunden, ~60 s gueltig) – nie
  // den Token. Der direkte IP-Zugriff ohne gueltige Signatur wird von K-Toolz abgewiesen.
  // sig  = HMAC(vk, sdp|ts)          - bisherige Form, fuer aeltere Apps
  // sig2 = HMAC(vk, sdp|ts|vid|name) - bindet zusaetzlich Zuschauer-Kennung und Namen
  $sig_qs = '';
  $mvk = (isset($j['members'][$mid]['vk']) && is_string($j['members'][$mid]['vk'])) ? $j['members'][$mid]['vk'] : '';
  if ($mvk !== '') {
    $ts = time();
    $sig = hash_hmac('sha256', $sdp . '|' . $ts, $mvk);
    $sig2 = hash_hmac('sha256', $sdp . '|' . $ts . '|' . $vid . '|' . $nm, $mvk);
    $sig_qs = '?sig=' . $sig . '&ts=' . $ts . '&sig2=' . $sig2 . '&vid=' . rawurlencode($vid) . '&name=' . rawurlencode($nm);
  } elseif ($vid !== '' || $nm !== '') {
    $sig_qs = '?vid=' . rawurlencode($vid) . '&name=' . rawurlencode($nm);
  }
  foreach (member_addrs($j['members'][$mid]) as $base) {
    $r = relay($base . '/whep' . $sig_qs, 'POST', $sdp, 'application/sdp');
    if ($r && ($r['status'] === 201 || $r['status'] === 200)) {
      $lp = whep_loc_path($r['location']);
      jout(array('ok' => true, 'sdp' => $r['body'], 'session' => $lp !== null ? $base . $lp : null));
    }
    // Tuersteher: K-Toolz hat BEWUSST abgewiesen (401 = kein gueltiger Nachweis,
    // 403 = pending/denied) -> Grund an den Player durchreichen, nicht als
    // "unreachable" verschleiern. Nur ein kurzes Schluesselwort, kein beliebiger Text.
    if ($r && ($r['status'] === 401 || $r['status'] === 403)) {
      jout(array('ok' => false, 'error' => (string)preg_replace('/[^a-zA-Z0-9_-]/', '', substr(trim((string)$r['body']), 0, 32))));
    }
  }
  jout(array('ok' => false, 'error' => 'unreachable'));
}
// WHEP-Session sauber abmelden (DELETE). Die Session-URL muss EXAKT zu einer
// Mitgliedsadresse passen: Schema http, Host und Port identisch (kanonisch verglichen),
// keine Benutzerangaben, kein Query/Fragment, Pfad unter /whep/. Angefragt wird dann
// die Roster-Adresse + geprueften Pfad - nie die URL aus der Anfrage selbst (frueher
// liess die Praefixpruefung "http://IP:5000@127.0.0.1:8080/..." oder ":50001" durch).
if ($a === 'unwhep') {
  limit_or_die('unwhep', RL_UNWHEP);
  if (!code_ok($code)) jout(array('ok' => false, 'error' => 'bad-code'));
  $b = json_decode(read_body(4096), true);
  $sess = (is_array($b) && isset($b['session']) && is_string($b['session'])) ? $b['session'] : '';
  $g = room_gate($code);
  if ($g === 'limited') rate_limited();
  $j = $g === 'ok' ? room_load($code) : null;
  $target = null;
  if ($j !== null && $sess !== '' && strlen($sess) <= 300) {
    $p = @parse_url($sess);
    if (is_array($p) && !isset($p['query']) && !isset($p['fragment']) && isset($p['path']) && whep_path_ok($p['path'])) {
      $origin = origin_of($p);
      if ($origin !== null) {
        foreach ($j['members'] as $m) {
          foreach (member_addrs($m) as $base) {
            if (origin_of(@parse_url($base)) === $origin) { $target = $base . $p['path']; break 2; }
          }
        }
      }
    }
  }
  if ($target !== null) relay($target, 'DELETE', null, null, 4096);
  jout(array('ok' => true));
}
// Empfangsqualitaet einer Grid-Kachel an den jeweiligen Streamer durchreichen
// (adaptive Bitrate). Wie whep nur an Roster-Adressen - kein offenes Relay.
// Die HTTPS-Seite darf nicht direkt an http://<streamer> posten (Mixed Content).
// Nur ein kleines JSON-Objekt wird weitergegeben.
if ($a === 'qos') {
  limit_or_die('qos', RL_QOS);
  if (!code_ok($code)) jout(array('ok' => false, 'error' => 'bad-code'));
  $mid = clean_id(gstr('id'));
  $g = room_gate($code);
  if ($g === 'limited') rate_limited();
  $j = $g === 'ok' ? room_load($code) : null;
  if ($j === null || $mid === '' || !isset($j['members'][$mid]) || !is_array($j['members'][$mid])) jout(array('ok' => false, 'error' => 'no-member'));
  $body = read_body(4096);
  $bj = $body !== '' ? json_decode($body, true) : null;
  if (is_array($bj)) {
    foreach (member_addrs($j['members'][$mid]) as $base) {
      $r = relay($base . '/qos', 'POST', $body, 'application/json', 4096);
      if ($r && ($r['status'] === 204 || $r['status'] === 200)) break;
    }
  }
  jout(array('ok' => true));
}
// Erreichbarkeit eines Mitglieds VON AUSSEN pruefen: dieser Server klopft an den im Raum
// registrierten Adressen des Mitglieds an (GET /instanz, parallel) und meldet je Weg, ob
// der Streamer dort antwortet. Die App ersetzt damit ihr bisheriges "Portfreigabe ok" (das
// nur den Router fragte und hinter Carrier-NAT falsch war) durch eine echte Messung.
// Kein offener Proxy: nur Adressen aus dem Raum (link_ok-geprueft), fester Pfad, Antwort
// hoechstens 8 KB gelesen und nicht durchgereicht - nur "antwortet DIESES Mitglied dort?".
if ($a === 'probe') {
  limit_or_die('probe', RL_PROBE);
  if (!code_ok($code)) jout(array('ok' => false, 'error' => 'bad-code'));
  $mid = clean_id(gstr('id'));
  $g = room_gate($code);
  if ($g === 'limited') rate_limited();
  $j = $g === 'ok' ? room_load($code) : null;
  if ($j === null || $mid === '' || !isset($j['members'][$mid]) || !is_array($j['members'][$mid])) jout(array('ok' => false, 'error' => 'no-member'));
  $m = $j['members'][$mid];
  $out = array('ok' => true, 'v4' => null, 'v6' => null);
  $mh = curl_multi_init();
  $map = array();
  $bufs = array();
  foreach (array('v4' => 'linkV4', 'v6' => 'linkV6') as $k => $lk) {
    if (empty($m[$lk]) || !link_ok($m[$lk])) continue;
    $out[$k] = false;
    $ch = curl_init(rtrim($m[$lk], '/') . '/instanz');
    if (!$ch) continue;
    $bufs[$k] = '';
    // 2 s wie relay(): ein toter Weg soll die Antwort (und damit den Hinweis beim Streamer) nicht laenger aufhalten
    curl_setopt_array($ch, array(CURLOPT_CONNECTTIMEOUT => 2, CURLOPT_TIMEOUT => 4, CURLOPT_FOLLOWLOCATION => false,
      CURLOPT_PROTOCOLS => CURLPROTO_HTTP | CURLPROTO_HTTPS, CURLOPT_WRITEFUNCTION => cap_writer($bufs[$k], 8192)));
    curl_multi_add_handle($mh, $ch);
    $map[hid($ch)] = array($ch, $k);
  }
  do {
    $mrc = curl_multi_exec($mh, $running);
    if ($running) curl_multi_select($mh, 0.2);
  } while ($running && $mrc === CURLM_OK);
  foreach ($map as $entry) {
    $ch = $entry[0];
    $r = json_decode($bufs[$entry[1]], true);
    // Erreichbar heisst: GENAU dieses Mitglied antwortet dort (id-Abgleich), nicht irgendein Host.
    if (curl_getinfo($ch, CURLINFO_RESPONSE_CODE) === 200 && is_array($r) && isset($r['id']) && $r['id'] === $mid) $out[$entry[1]] = true;
    curl_multi_remove_handle($mh, $ch);
    curl_close($ch);
  }
  curl_multi_close($mh);
  // Gelernten Weg merken: der WHEP-Handshake nimmt dann sofort die funktionierende Adresse.
  $good = $out['v4'] === true ? rtrim($m['linkV4'], '/') : ($out['v6'] === true ? rtrim($m['linkV6'], '/') : null);
  if ($good !== null && (empty($m['goodAddr']) || $m['goodAddr'] !== $good)) {
    $lk = room_lock($code);
    $j2 = room_load($code);
    if ($j2 !== null && isset($j2['members'][$mid]) && is_array($j2['members'][$mid])) { $j2['members'][$mid]['goodAddr'] = $good; room_save($code, $j2); }
    room_unlock($lk);
  }
  jout($out);
}
// ICE-Konfiguration (STUN/TURN) des jeweiligen Streamers durchreichen.
// PARALLEL an alle Adress-Kandidaten (nebenwirkungsfrei, GET) - der Gewinner wird
// als goodAddr im Raum gemerkt, damit der direkt folgende WHEP-Handshake sofort
// den funktionierenden Weg nimmt statt am toten Kandidaten zu haengen.
// Nur fester Pfad /cfg an Roster-Adressen, Antwort hoechstens 64 KB und nur, wenn
// sie ein JSON-Objekt ist (kein Durchreichen beliebiger Inhalte).
if ($a === 'cfg') {
  limit_or_die('cfg', RL_CFG);
  if (!code_ok($code)) jout(array('ok' => false, 'error' => 'bad-code'));
  $mid = clean_id(gstr('id'));
  $g = room_gate($code);
  if ($g === 'limited') rate_limited();
  $j = $g === 'ok' ? room_load($code) : null;
  if ($j !== null && $mid !== '' && isset($j['members'][$mid]) && is_array($j['members'][$mid])) {
    $pairs = array();
    foreach (member_addrs($j['members'][$mid]) as $base) $pairs[] = array($base . '/cfg', $base);
    $r = relay_multi($pairs, 200, 65536);
    if ($r && is_array(json_decode($r['body'], true))) {
      if (empty($j['members'][$mid]['goodAddr']) || $j['members'][$mid]['goodAddr'] !== $r['base']) {
        // Unter der Raum-Sperre FRISCH laden statt den alten $j zurueckzuschreiben -
        // sonst wuerde ein parallel gelaufener Heartbeat/Leave hier ueberschrieben.
        $lk = room_lock($code);
        $j2 = room_load($code);
        if ($j2 !== null && isset($j2['members'][$mid]) && is_array($j2['members'][$mid])) { $j2['members'][$mid]['goodAddr'] = $r['base']; room_save($code, $j2); }
        room_unlock($lk);
      }
      header('Content-Type: application/json'); echo $r['body']; exit;
    }
  }
  jout(array('ok' => false));
}

// ---- Einzelstream-Zuschauerlink (?s=<CODE>) ------------------------------------
// K-Toolz registriert jeden Einzelstream als Ein-Personen-"Schattenraum" und teilt
// DIESE URL statt der nackten IP (iPhone-tauglich + ueberlebt IP-Wechsel). Die Seite
// entscheidet CLIENTSEITIG (robuster als Server-UA, iPads melden sich als Macintosh):
// iOS -> Grid ueber HTTPS (Relay-Handshake, laeuft nachweislich auf dem iPhone); alle
// anderen -> Domain-Player (?p=, Signalisierung ueber diesen Server, Video P2P).
// Privatsphaere, wie es tatsaechlich ist: Die Adresszeile des Zuschauers zeigt keine
// IP, und diese Seite bettet die Streamer-IP nur noch ein, wenn player.html fehlt
// (dann ist die direkte IP-Weiterleitung der einzige Weg). Verborgen ist die IP damit
// aber NICHT: Das Video laeuft direkt per WebRTC, jeder Zuschauer sieht die Adresse
// des Streamers in den ICE-Kandidaten bzw. in seinen Verbindungsdaten.
$s = strtoupper(trim(gstr('s')));
if ($s !== '' && code_ok($s)) {
  $g = room_gate($s);
  $j = $g === 'ok' ? room_load($s) : null;
  $t4 = null; $t6 = null; $found = false;
  if ($j !== null) {
    foreach ($j['members'] as $mid => $m) {
      if ((string)$mid === '_' || !is_array($m)) continue;
      if ((!empty($m['linkV4']) || !empty($m['linkV6'])) && (!isset($m['streaming']) || $m['streaming'] !== false)) {
        $found = true;
        $t4 = !empty($m['linkV4']) ? (string)$m['linkV4'] : null;
        $t6 = !empty($m['linkV6']) ? (string)$m['linkV6'] : null;
        break;
      }
    }
  }
  header('Content-Type: text/html; charset=utf-8');
  header('Cache-Control: no-store');
  if (!$found) {
    // Stream (noch) nicht da: freundliche Offline-Seite, die alle 6 s selbst
    // nachschaut - wer den Link kurz vor dem Streamstart oeffnet, landet automatisch.
    // (Bei Ratenbegrenzung dieselbe Seite mit 429 - sie verraet nichts ueber den Code.)
    if ($g === 'limited') http_response_code(429);
    echo '<!DOCTYPE html><html lang="de"><head><meta charset="utf-8"><meta name="viewport" content="width=device-width, initial-scale=1"><meta http-equiv="refresh" content="6"><title>K-Toolz Stream</title></head>'
       . '<body style="background:#0b0d12;color:#e8e8ea;font-family:system-ui;display:flex;align-items:center;justify-content:center;height:100vh;margin:0">'
       . '<div style="text-align:center"><div style="font-size:20px;font-weight:600" id="t1">Der Stream ist gerade offline</div>'
       . '<div style="color:#888;margin-top:8px" id="t2">Diese Seite prüft alle paar Sekunden automatisch neu.</div></div>'
       . '<script>if((navigator.language||"").toLowerCase().indexOf("de")!==0){document.documentElement.lang="en";document.getElementById("t1").textContent="The stream is currently offline";document.getElementById("t2").textContent="This page automatically re-checks every few seconds."}</script>'
       . '</body></html>';
    exit;
  }
  // Desktop-Ziel: der Domain-Player (?p=..., IP bleibt aus der Adresszeile) -
  // nur wenn player.html neben diesem Skript deployt ist; sonst wie frueher
  // die direkte IP-Weiterleitung (Sicherheitsnetz, kein Redirect-Kreis moeglich).
  $hasPlayer = is_file(__DIR__ . '/player.html');
  $T4 = json_encode($hasPlayer ? null : $t4); $T6 = json_encode($hasPlayer ? null : $t6); $SC = json_encode($s);
  $desktopTarget = $hasPlayer ? '("?p=" + encodeURIComponent(code))' : '(v4 || v6)';
  echo '<!DOCTYPE html><html lang="de"><head><meta charset="utf-8"><meta name="viewport" content="width=device-width, initial-scale=1"><title>K-Toolz Stream</title></head>'
     . '<body style="background:#0b0d12;color:#e8e8ea;font-family:system-ui;display:flex;align-items:center;justify-content:center;height:100vh;margin:0">'
     . '<div style="text-align:center"><div style="font-size:16px;color:#888" id="msg">Stream wird geöffnet…</div>'
     . '<div style="margin-top:14px"><a id="fallback" style="color:#7ab3ff" href="#"></a></div></div>'
     . "<script>\n"
     . "var v4 = $T4, v6 = $T6, code = $SC;\n"
     . 'var de = (navigator.language||"").toLowerCase().indexOf("de")===0;'
     . 'if(!de){document.documentElement.lang="en";document.getElementById("msg").textContent="Opening stream…"}'
     . 'var ua = navigator.userAgent;'
     . 'var ios = /iPhone|iPad|iPod/.test(ua) || (/Macintosh/.test(ua) && "ontouchend" in document);'
     . 'var target = ios ? ("?code=" + encodeURIComponent(code)) : ' . $desktopTarget . ';'
     . 'var fb = document.getElementById("fallback");'
     . 'fb.href = target; fb.textContent = de ? "Falls nichts passiert: hier tippen" : "If nothing happens: tap here";'
     . 'location.replace(target);'
     . "</script></body></html>";
  exit;
}

// ---- Einzelstream-Player von der Domain (?p=<CODE>) ---------------------------
// Liefert den vollwertigen Einzelplayer (player.html - DIESELBE Datei, die auch
// die App an lokale Zuschauer ausliefert) ueber HTTPS aus und injiziert
// window.RELAY: Die Signalisierung (cfg/whep/qos/unwhep) laeuft dann ueber diesen
// Vermittlungsserver, das Video bleibt direkt P2P. Ergebnis: In der Adresszeile
// des Zuschauers steht nie die IP des Streamers (in den WebRTC-Verbindungsdaten
// sieht er sie trotzdem, siehe ?s=). Die Member-ID ist nur ein
// Startwert - der Player loest sie bei jedem Verbindungsaufbau frisch per a=list
// auf (App-Neustart vergibt eine neue ID).
$p = strtoupper(trim(gstr('p')));
if ($p !== '' && code_ok($p)) {
  $j = room_gate($p) === 'ok' ? room_load($p) : null;
  $mid = null; $midAny = null;
  if ($j !== null) {
    foreach ($j['members'] as $id => $m) {
      if ((string)$id === '_' || !is_array($m)) continue;
      $id = (string)$id;
      if ($midAny === null) $midAny = $id;
      if (!isset($m['streaming']) || $m['streaming'] !== false) { $mid = $id; break; }
    }
  }
  if ($mid === null) $mid = $midAny;
  $html = ($mid !== null) ? @file_get_contents(__DIR__ . '/player.html') : false;
  // Raum weg oder player.html fehlt: zurueck zur ?s=-Seite (zeigt die Offline-
  // Ansicht mit Auto-Retry bzw. faellt ohne player.html auf die IP-Weiterleitung
  // zurueck - kein Kreis, weil ?s= nur bei vorhandener Datei auf ?p= zeigt).
  if ($html === false) { header('Location: ?s=' . $p); exit; }
  $cfg = '<script>window.RELAY = { api: ' . json_encode('?code=' . $p) . ', id: ' . json_encode($mid) . ', watch: ' . json_encode('?s=' . $p) . ' }</script>';
  $pos = strpos($html, '<head>');
  if ($pos !== false) $html = substr_replace($html, '<head>' . $cfg, $pos, strlen('<head>'));
  header('Content-Type: text/html; charset=utf-8');
  header('Cache-Control: no-store');
  echo $html; exit;
}

// ---- Grid-Player (Browser-Zuschauer) ------------------------------------------
if (!code_ok($code)) {
  header('Content-Type: text/html; charset=utf-8');
  echo '<!DOCTYPE html><html lang="de"><head><meta charset="utf-8"><title>K-Toolz Gruppen-Vermittlung</title></head>'
     . '<body style="background:#0b0d12;color:#e8e8ea;font-family:system-ui;display:flex;align-items:center;justify-content:center;height:100vh;margin:0">'
     . '<div style="text-align:center"><div style="font-size:20px;font-weight:600">K-Toolz Gruppen-Vermittlung ist aktiv ✅</div>'
     . '<div style="color:#888;margin-top:8px">Öffne einen Gruppen-Link mit ?code=… oder starte eine Gruppe in StreamToFriend.</div></div></body></html>';
  exit;
}
header('Content-Type: text/html; charset=utf-8');
header('Cache-Control: no-store');
$CODE_JS = json_encode($code);
echo <<<'HTMLHEAD'
<!DOCTYPE html>
<html lang="de">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1, viewport-fit=cover">
<title>K-Toolz Gruppen-Grid</title>
<style>
  * { margin: 0; padding: 0; box-sizing: border-box; }
  html, body { height: 100%; background: #0b0d12; color: #e8e8ea; font-family: system-ui, -apple-system, Segoe UI, sans-serif; overflow: hidden; }
  body { height: 100dvh; }
  #grid { display: grid; gap: 8px; padding: 8px; height: 100%; grid-template-columns: repeat(auto-fit, minmax(260px, 1fr)); grid-auto-rows: 1fr; }
  /* ── K-Toolz-Designsprache (wie App + Website): Akzentblau, Glas-Optik mit
     Licht-Kante, weiche Radien, Hover-Leben. Ein wiederverwendbarer Glas-Look
     fuer ALLE Overlays (Pills, Icons, Slider, Leisten-Knoepfe). ── */
  .tile { position: relative; background: #000; border-radius: 12px; overflow: hidden; cursor: pointer; border: 2px solid transparent; transition: border-color .18s, box-shadow .18s; touch-action: manipulation; }
  .tile:hover { border-color: rgba(255,255,255,.09); }
  .tile:fullscreen { border-radius: 0; border: none; background: #000; }
  .tile:-webkit-full-screen { border-radius: 0; border: none; background: #000; }
  .tile.active-audio { border-color: rgba(74,222,128,.75); box-shadow: 0 0 0 1px rgba(74,222,128,.25), 0 0 22px rgba(74,222,128,.18); }
  .tile video { width: 100%; height: 100%; object-fit: contain; background: #000; display: block; }
  .glass, .tile .label, .tile .stats, .tile .muteIco, .tile .statsIco, .tile .pipIco, .tile .volCtl {
    background: linear-gradient(180deg, rgba(30,34,48,.72), rgba(13,15,23,.78));
    -webkit-backdrop-filter: blur(14px) saturate(1.3); backdrop-filter: blur(14px) saturate(1.3);
    border: 1px solid rgba(255,255,255,.13);
    box-shadow: inset 0 1px 0 rgba(255,255,255,.09), 0 4px 16px rgba(0,0,0,.35);
  }
  .tile .label { position: absolute; left: 10px; bottom: 10px; max-width: calc(100% - 60px); padding: 6px 13px; border-radius: 999px; font-size: 13px; font-weight: 600; letter-spacing: .01em; display: flex; align-items: center; gap: 8px; overflow: hidden; white-space: nowrap; text-overflow: ellipsis; }
  .tile .dot { width: 8px; height: 8px; border-radius: 50%; background: #f5b942; animation: pulse 1.2s infinite; flex-shrink: 0; }
  .tile .dot.live { background: #4ade80; box-shadow: 0 0 7px rgba(74,222,128,.9); animation: none; }
  .tile .dot.err { background: #f05a5a; box-shadow: 0 0 7px rgba(240,90,90,.8); animation: none; }
  .tile .dot.off { background: #777; animation: none; }
  @keyframes pulse { 0%,100% { opacity: 1 } 50% { opacity: .35 } }
  /* Kachel-Icons: einheitliche runde Glas-Knoepfe mit Hover-Pop */
  .tile .muteIco, .tile .statsIco, .tile .pipIco { position: absolute; top: 10px; border-radius: 50%; width: 32px; height: 32px; display: flex; align-items: center; justify-content: center; font-size: 14px; opacity: .6; transition: opacity .16s, transform .16s, border-color .16s; }
  .tile .muteIco { right: 10px; font-size: 15px; opacity: .85; }
  .tile .statsIco { right: 50px; }
  .tile .pipIco { right: 90px; display: none; }
  .tile .muteIco:hover, .tile .statsIco:hover, .tile .pipIco:hover { opacity: 1; transform: scale(1.12); border-color: rgba(122,179,255,.55); }
  .tile.stats-on .statsIco { opacity: 1; border-color: rgba(122,179,255,.55); color: #7ab3ff; }
  .tile.active-audio .muteIco { border-color: rgba(74,222,128,.55); }
  .tile .stats { position: absolute; top: 10px; left: 10px; display: none; padding: 6px 12px; border-radius: 10px; font-size: 11.5px; font-variant-numeric: tabular-nums; color: #ddd; }
  .tile.stats-on .stats { display: block; }
  .tile .stats b { color: #74e857; font-weight: 600; }
  /* Verbindet-Zustand: Glas-Pill mit Spinner statt nacktem Grau-Text */
  .tile .wait { position: absolute; inset: 0; display: flex; align-items: center; justify-content: center; font-size: 13px; text-align: center; padding: 16px; pointer-events: none; }
  .tile .wait > span, .tile .wait { color: #b6b9c6; }
  .tile .wait::before { content: ""; width: 0; height: 0; margin-right: 0; transition: none; }
  .tile .wait.connecting::before { content: ""; width: 15px; height: 15px; margin-right: 10px; border: 2px solid rgba(122,179,255,.25); border-top-color: #7ab3ff; border-radius: 50%; animation: spin 0.9s linear infinite; flex-shrink: 0; }
  @keyframes spin { to { transform: rotate(360deg) } }
  /* Bild-in-Bild-Knopf (nur sichtbar, wenn der Browser es kann - JS blendet ein) */
  /* Lautstaerke-Slider: nur an der aktiven Ton-Kachel; unten ZENTRIERT, damit die
     fixe Fenster-Knopfleiste (#bar) ihn nie ueberlagert. Eigene Thumb/Track-Optik. */
  .tile .volCtl { position: absolute; bottom: 10px; left: 50%; transform: translateX(-50%); display: none; align-items: center; border-radius: 999px; padding: 9px 14px; }
  .tile.active-audio .volCtl { display: flex; }
  .tile .volCtl input { -webkit-appearance: none; appearance: none; width: 96px; height: 4px; border-radius: 4px; background: rgba(255,255,255,.22); cursor: pointer; outline: none; }
  .tile .volCtl input::-webkit-slider-thumb { -webkit-appearance: none; width: 15px; height: 15px; border-radius: 50%; background: #fff; border: none; box-shadow: 0 1px 5px rgba(0,0,0,.55), 0 0 0 1px rgba(0,0,0,.12); transition: transform .14s; }
  .tile .volCtl input::-webkit-slider-thumb:hover { transform: scale(1.2); }
  .tile .volCtl input::-moz-range-thumb { width: 15px; height: 15px; border-radius: 50%; background: #fff; border: none; box-shadow: 0 1px 5px rgba(0,0,0,.55); }
  .tile .volCtl input::-moz-range-track { height: 4px; border-radius: 4px; background: rgba(255,255,255,.22); }
  @media (max-width: 640px), (pointer: coarse) { .tile .volCtl input { width: 116px; height: 6px; } }
  /* Spotlight-Ansicht: EINE grosse Hauptkachel, die uebrigen als Leiste darunter
     (Klick auf ein Thumbnail macht es zur Hauptkachel). Rein per Klassen - das
     Raster bleibt der Standard, der Zustand wird im Browser gemerkt. */
  #grid.spotlight { grid-template-columns: repeat(auto-fit, minmax(140px, 1fr)); grid-template-rows: minmax(0, 1fr) 118px; }
  #grid.spotlight .tile.spot { grid-row: 1; grid-column: 1 / -1; }
  #grid.spotlight .tile:not(.spot) { grid-row: 2; }
  #grid.spotlight .tile:not(.spot) .statsIco, #grid.spotlight .tile:not(.spot) .pipIco,
  #grid.spotlight .tile:not(.spot) .volCtl, #grid.spotlight .tile:not(.spot) .stats { display: none; }
  #grid.spotlight .tile:not(.spot) .label { font-size: 11px; padding: 3px 8px; max-width: calc(100% - 16px); }
  #empty { display: none; align-items: center; justify-content: center; height: 100%; flex-direction: column; gap: 8px; color: #777; text-align: center; padding: 24px; }
  #empty .big { font-size: 16px; color: #ccc; }
  #soundHint { position: fixed; left: 50%; bottom: 10%; transform: translateX(-50%); display: none; align-items: center; gap: 12px; cursor: pointer; z-index: 20; white-space: nowrap; background: linear-gradient(180deg, rgba(32,38,56,.92), rgba(15,18,30,.94)); color: #fff; border: 1px solid rgba(122,179,255,.45); border-radius: 999px; padding: 15px 26px; font-size: 17px; font-weight: 600; -webkit-backdrop-filter: blur(12px); backdrop-filter: blur(12px); box-shadow: inset 0 1px 0 rgba(255,255,255,.10), 0 10px 34px rgba(0,0,0,.55), 0 0 26px rgba(79,142,247,.22); animation: soundPulse 1.9s ease-in-out infinite; -webkit-tap-highlight-color: transparent; }
  #soundHint.show { display: flex; }
  #soundHint .ico { font-size: 22px; }
  @keyframes soundPulse { 0%,100% { transform: translateX(-50%) scale(1); } 50% { transform: translateX(-50%) scale(1.045); } }
  @media (max-width: 640px), (pointer: coarse) { #soundHint { font-size: 15px; padding: 13px 20px; white-space: normal; max-width: 88vw; text-align: left; bottom: 14%; } }
  /* Fenster-Knopfleiste: Glas-Pillen mit Licht-Kante, Hover hebt an + Akzent-Rand.
     Der Beitritts-Knopf ist der Primaer-CTA im Marken-Gradient. */
  #bar { position: fixed; bottom: 0; right: 0; display: flex; justify-content: flex-end; align-items: center; gap: 10px; padding: 14px max(16px, env(safe-area-inset-right)) max(14px, env(safe-area-inset-bottom)) 16px; z-index: 15; }
  button.ctl, a.ctl {
    display: flex; align-items: center; gap: 8px;
    background: linear-gradient(180deg, rgba(30,34,48,.82), rgba(13,15,23,.88));
    color: #e8e8ea; border: 1px solid rgba(255,255,255,.13); border-radius: 12px;
    padding: 10px 16px; font-size: 13.5px; font-weight: 600; letter-spacing: .01em; cursor: pointer;
    -webkit-backdrop-filter: blur(14px) saturate(1.3); backdrop-filter: blur(14px) saturate(1.3);
    box-shadow: inset 0 1px 0 rgba(255,255,255,.09), 0 4px 16px rgba(0,0,0,.35);
    transition: transform .15s, border-color .15s, box-shadow .15s, background .15s;
    -webkit-tap-highlight-color: transparent; touch-action: manipulation; user-select: none;
  }
  button.ctl:hover, a.ctl:hover { border-color: rgba(122,179,255,.55); transform: translateY(-1px); box-shadow: inset 0 1px 0 rgba(255,255,255,.12), 0 8px 22px rgba(0,0,0,.45), 0 0 16px rgba(79,142,247,.15); }
  button.ctl:active, a.ctl:active { transform: translateY(0) scale(.97); }
  button.ctl svg { width: 17px; height: 17px; fill: currentColor; opacity: .9 }
  #lumoraJoinBtn { background: linear-gradient(135deg, #4f8ef7, #7ab3ff); color: #06080f; font-weight: 700; border-color: rgba(255,255,255,.22); box-shadow: inset 0 1px 0 rgba(255,255,255,.35), 0 6px 20px rgba(79,142,247,.35); }
  #lumoraJoinBtn:hover { border-color: rgba(255,255,255,.45); box-shadow: inset 0 1px 0 rgba(255,255,255,.4), 0 8px 26px rgba(79,142,247,.5); filter: brightness(1.06); }
  button.ctl:focus-visible, a.ctl:focus-visible { outline: 2px solid #7ab3ff; outline-offset: 2px; }
  @media (max-width: 560px) { #fsLabel { display: none; } }
  @media (max-width: 640px), (pointer: coarse) { button.ctl, a.ctl { padding: 12px 18px; font-size: 15px; min-height: 46px; border-radius: 13px; } }
  /* Steuerelemente bei Inaktivitaet ausblenden (wie im Einzel-Player): nach ein
     paar Sekunden ohne Maus/Tipp verschwinden Leiste, Kachel-Icons und Slider -
     nur Namens-Label und (angepinnte) Stats bleiben. Bewegung holt alles zurueck. */
  #bar { transition: opacity .3s; }
  .tile .volCtl { transition: opacity .3s; }
  body.idle #bar,
  body.idle .tile .muteIco, body.idle .tile .statsIco, body.idle .tile .pipIco,
  body.idle .tile .volCtl { opacity: 0; pointer-events: none; }
  body.idle { cursor: none; }
</style>
</head>
<body>
<div id="grid"></div>
<div id="empty">
  <div class="big">Noch niemand im Grid…</div>
  <div>Wartet auf Mitglieder der Gruppe.</div>
</div>
<div id="pipNote" style="display:none; align-items:center; justify-content:center; height:100%; flex-direction:column; gap:8px; color:#777; text-align:center; padding:24px; cursor:pointer">
  <div style="font-size:16px; color:#ccc">⧉ Das Grid läuft als Mini-Fenster</div>
  <div>Hier klicken, um es zurückzuholen.</div>
</div>
<div id="soundHint"><span class="ico">🔊</span><span>Auf eine Kachel tippen, um deren Ton zu hören</span></div>
<div id="bar">
  <!-- "Mit K-Toolz mitstreamen": oeffnet die installierte App per lumora://join/<CODE>
       (bewusst lumora:// - Staende vor der Umbenennung kennen nur dieses Schema, neue registrieren beide)
       (Protokoll registriert die App selbst). Nur auf Windows-Desktops eingeblendet
       (K-Toolz gibt es nur fuer Windows); ohne installierte App passiert beim Klick
       nichts - der Tooltip nennt die Download-Adresse. -->
  <a class="ctl" id="lumoraJoinBtn" style="display:none; text-decoration:none"
     title="Öffnet deine installierte K-Toolz-App und tritt der Gruppe bei – dein Stream startet automatisch mit. Noch kein K-Toolz? Kostenlos auf k-toolz.de" href="#">
    🎮 <span>Mit K-Toolz mitstreamen</span>
  </a>
  <button class="ctl" id="gridPipBtn" style="display:none" title="Das GANZE Grid als schwebendes Mini-Fenster über allen Programmen – ideal, um nebenbei selbst zu zocken. Ton und Klick-Bedienung funktionieren auch im Mini-Fenster.">
    ⧉ <span>Abdocken</span>
  </button>
  <button class="ctl" id="layoutBtn" style="display:none" title="Ansicht umschalten: Raster (alle gleich groß) / Spotlight (einer groß, Rest als Leiste)">
    <svg viewBox="0 0 24 24" id="layoutIcon"><path d="M3 3h18v12H3V3zm2 2v8h14V5H5zM3 17h5v4H3v-4zm6.5 0h5v4h-5v-4zM16 17h5v4h-5v-4z"/></svg>
    <span id="layoutLabel">Spotlight</span>
  </button>
  <button class="ctl" id="fsBtn" title="Vollbild (F) – Doppelklick auf eine Kachel für Einzelbild">
    <svg viewBox="0 0 24 24"><path d="M4 4h6v2H6v4H4V4zm10 0h6v6h-2V6h-4V4zM4 14h2v4h4v2H4v-6zm14 0h2v6h-6v-2h4v-4z"/></svg>
    <span id="fsLabel">Vollbild</span>
  </button>
</div>
<script>
HTMLHEAD;
echo "var ROOM = $CODE_JS;\n";
echo "var API = location.pathname + '?code=' + encodeURIComponent(ROOM);\n";
echo <<<'HTMLJS'
(function () {
  'use strict'
  // Grid-Player im Gruppen-Modus mit Vermittlungs-Server: Roster + Verbindungs-
  // Handshake laufen ueber DIESES Skript (HTTPS); die Videodaten selbst als
  // direkte WebRTC-Verbindung Browser <-> Streamer (kein Byte ueber den Server).
  var activeAudioId = null
  var tiles = new Map()
  var everInteracted = false
  var soundHintTimer = null, soundHintDone = false
  // EINE feste Element-Referenz aufs Grid: bleibt auch gueltig, wenn das Grid per
  // Document-PiP in ein anderes Fenster/Dokument verschoben wird (getElementById
  // im Haupt-document faende es dann nicht mehr).
  var gridEl = document.getElementById('grid')
  // Zuschauer-Kennung und Name: dieselben Speicher-Eintraege wie im Einzel-Player (gleiche Herkunft).
  // Beide reisen bei a=whep mit - der Streamer sieht unter "Wer schaut zu", wer es ist, und eine
  // gesperrte Kennung bleibt auch im Grid draussen. Vorher schickte das Grid keines von beiden.
  var VID = (function () {
    var v = ''; try { v = localStorage.getItem('ktoolz_vid') || localStorage.getItem('lumora_vid') || '' } catch (e) {}
    if (!v) v = (Date.now().toString(36) + Math.random().toString(36).slice(2, 12)).replace(/[^a-z0-9]/g, '')
    try { localStorage.setItem('ktoolz_vid', v); localStorage.removeItem('lumora_vid') } catch (e) {}
    return v
  })()
  function viewerName() { try { return (localStorage.getItem('ktoolz_name') || localStorage.getItem('lumora_name') || '').trim() } catch (e) { return '' } }
  // --- Sprache: folgt der BROWSER-Sprache des Zuschauers (nicht der App-Einstellung
  // des Streamers) - Zuschauer koennen irgendwo sitzen. de* -> Deutsch, sonst Englisch.
  var IS_DE = String(navigator.language || '').toLowerCase().indexOf('de') === 0
  var T = IS_DE ? {
    connecting: 'Verbindet…', lost: 'Verbindung unterbrochen…', noAccess: 'Kein Zutritt zu diesem Stream', waitOk: 'Wartet auf Freigabe…', paused: '⏸ Streamt gerade nicht',
    player: 'Spieler', fs: 'Vollbild', fsExit: 'Beenden', spot: 'Spotlight', grid: 'Raster',
    dock: 'Abdocken', undock: 'Zurückholen',
    emptyBig: 'Noch niemand im Grid…', emptySub: 'Wartet auf Mitglieder der Gruppe.',
    pipBig: '⧉ Das Grid läuft als Mini-Fenster', pipSub: 'Hier klicken, um es zurückzuholen.',
    soundHint: 'Auf eine Kachel tippen, um deren Ton zu hören',
    join: 'Mit K-Toolz mitstreamen',
    joinTitle: 'Öffnet deine installierte K-Toolz-App und tritt der Gruppe bei – dein Stream startet automatisch mit. Noch kein K-Toolz? Kostenlos auf k-toolz.de',
    dockTitle: 'Das GANZE Grid als schwebendes Mini-Fenster über allen Programmen – ideal, um nebenbei selbst zu zocken. Ton und Klick-Bedienung funktionieren auch im Mini-Fenster.',
    layoutTitle: 'Ansicht umschalten: Raster (alle gleich groß) / Spotlight (einer groß, Rest als Leiste)',
    fsTitle: 'Vollbild (F) – Doppelklick auf eine Kachel für Einzelbild',
    statsTitle: 'Infoanzeige ein/aus', volTitle: 'Lautstärke',
    pipTitle: 'Bild-in-Bild: schwebendes Mini-Fenster über allen Programmen – ideal, um nebenbei selbst zu zocken'
  } : {
    connecting: 'Connecting…', lost: 'Connection lost…', noAccess: 'No access to this stream', waitOk: 'Waiting for approval…', paused: '⏸ Not streaming right now',
    player: 'Player', fs: 'Fullscreen', fsExit: 'Exit', spot: 'Spotlight', grid: 'Grid',
    dock: 'Pop out', undock: 'Bring back',
    emptyBig: 'Nobody in the grid yet…', emptySub: 'Waiting for group members.',
    pipBig: '⧉ The grid is running as a mini window', pipSub: 'Click here to bring it back.',
    soundHint: 'Tap a tile to hear its sound',
    join: 'Join with K-Toolz',
    joinTitle: 'Opens your installed K-Toolz app and joins the group – your own stream starts along automatically. No K-Toolz yet? Free at k-toolz.de',
    dockTitle: 'Pops the WHOLE grid out as a floating always-on-top mini window – perfect for gaming on the side. Sound and click controls keep working in the mini window.',
    layoutTitle: 'Switch the view: grid (all equal) / spotlight (one large, the rest as a strip)',
    fsTitle: 'Fullscreen (F) – double-click a tile for single view',
    statsTitle: 'Toggle stats overlay', volTitle: 'Volume',
    pipTitle: 'Picture-in-picture: floating mini window above all programs – perfect for gaming on the side'
  }
  // Statische Texte des Grundgeruests einmalig auf die Zuschauer-Sprache setzen.
  ;(function applyLang() {
    try { document.documentElement.lang = IS_DE ? 'de' : 'en' } catch (e) {}
    document.querySelector('#empty .big').textContent = T.emptyBig
    document.querySelector('#empty div:last-child').textContent = T.emptySub
    var pn = document.getElementById('pipNote')
    pn.children[0].textContent = T.pipBig
    pn.children[1].textContent = T.pipSub
    document.querySelector('#soundHint span:last-child').textContent = T.soundHint
    var jb = document.getElementById('lumoraJoinBtn')
    jb.querySelector('span').textContent = T.join
    jb.title = T.joinTitle
    var gp = document.getElementById('gridPipBtn')
    gp.querySelector('span').textContent = T.dock
    gp.title = T.dockTitle
    document.getElementById('layoutBtn').title = T.layoutTitle
    document.getElementById('fsBtn').title = T.fsTitle
    document.getElementById('fsLabel').textContent = T.fs
  })()
  // Gemerkte Nutzer-Einstellungen (localStorage): Ton-Wahl je RAUM (kommt nach
  // Reload/Reconnect wieder), Lautstaerke + Ansicht geraeteweit.
  var AUDIO_KEY = 'lumoraGridAudio-' + ROOM
  var pendingAudioId = null
  try { pendingAudioId = localStorage.getItem(AUDIO_KEY) || null } catch (e) {}
  var savedVol = 1
  try { savedVol = Math.min(1, Math.max(0, parseFloat(localStorage.getItem('lumoraGridVol') || '1'))) } catch (e) {}
  if (isNaN(savedVol)) savedVol = 1
  var spotlightOn = false
  try { spotlightOn = localStorage.getItem('lumoraGridSpot') === '1' } catch (e) {}
  var spotId = null
  // Ton-Restore POLICY-FEST: Browser blockieren unmuted-Autoplay ohne Geste -
  // darum wird die gemerkte Ton-Wahl erst bei der ERSTEN Beruehrung der Seite
  // scharf geschaltet (irgendein Klick/Tipp genuegt), nicht schon beim Laden.
  document.addEventListener('pointerdown', function () {
    if (!activeAudioId && pendingAudioId && tiles.has(pendingAudioId)) {
      activeAudioId = pendingAudioId
      tiles.forEach(function (t) { applyMute(t) })
    }
    pendingAudioId = null
  }, { once: true, capture: true })
  // Spotlight-Ansicht anwenden: grosse Hauptkachel + Thumbnail-Leiste. Faellt
  // automatisch aufs Raster zurueck, solange weniger als 2 Kacheln da sind.
  function applySpotlight() {
    var grid = gridEl
    if (spotId && !tiles.has(spotId)) spotId = null
    if (!spotId || (tiles.get(spotId) && tiles.get(spotId).streaming === false)) {
      spotId = null
      tiles.forEach(function (t, id) { if (!spotId && t.streaming !== false) spotId = id })
      if (!spotId) tiles.forEach(function (t, id) { if (!spotId) spotId = id })
    }
    var on = spotlightOn && tiles.size >= 2
    grid.classList.toggle('spotlight', on)
    tiles.forEach(function (t, id) { t.el.classList.toggle('spot', on && id === spotId) })
    var btn = document.getElementById('layoutBtn')
    btn.style.display = tiles.size >= 2 ? 'flex' : 'none'
    document.getElementById('layoutLabel').textContent = spotlightOn ? T.grid : T.spot
  }
  function setSpot(id) { spotId = id; applySpotlight() }
  document.getElementById('layoutBtn').onclick = function () {
    spotlightOn = !spotlightOn
    try { localStorage.setItem('lumoraGridSpot', spotlightOn ? '1' : '0') } catch (e) {}
    applySpotlight()
  }
  // --- Das GANZE Grid als schwebendes Mini-Fenster (Document-PiP) --------------
  // Anders als das Kachel-PiP (nur EIN Video) dockt dies das komplette Grid ab:
  // alle Streams, Ton und Klick-Bedienung in einem Always-on-top-Fenster - man
  // sieht die ganze Runde, waehrend man selbst zockt. Chromium-API (Chrome/Edge);
  // der Knopf erscheint nur, wenn der Browser sie kann.
  var pipWin = null
  function setGridDocked(docked) {
    document.getElementById('gridPipBtn').querySelector('span').textContent = docked ? T.dock : T.undock
    document.getElementById('pipNote').style.display = docked ? 'none' : 'flex'
  }
  document.getElementById('pipNote').onclick = function () { toggleGridPip() }
  async function toggleGridPip() {
    everInteracted = true
    if (pipWin) { try { pipWin.close() } catch (e) {} ; return }   // pagehide holt das Grid zurueck
    try {
      pipWin = await documentPictureInPicture.requestWindow({ width: 520, height: 320 })
    } catch (e) { pipWin = null; return }
    // Styles des Hauptfensters ins PiP-Fenster kopieren (sonst nacktes Layout).
    try {
      var css = ''
      for (var i = 0; i < document.styleSheets.length; i++) {
        try { var rules = document.styleSheets[i].cssRules; for (var k = 0; k < rules.length; k++) css += rules[k].cssText + '\n' } catch (e2) {}
      }
      var st = pipWin.document.createElement('style')
      st.textContent = css
      pipWin.document.head.appendChild(st)
      pipWin.document.body.style.margin = '0'
      pipWin.document.body.style.background = '#0b0d12'
      pipWin.document.body.style.height = '100vh'
    } catch (e3) {}
    pipWin.document.body.appendChild(gridEl)
    // Videos pausieren beim Verschieben zwischen Dokumenten -> alle neu anwerfen
    // (zusaetzlich heilt der Watchdog haengende von selbst).
    tiles.forEach(function (t) { try { t.video.play().catch(function () {}) } catch (e4) {} })
    setGridDocked(false)
    // Fenster zu (X oder erneuter Klick): Grid an seinen Platz zurueckholen.
    pipWin.addEventListener('pagehide', function () {
      try { document.body.insertBefore(gridEl, document.getElementById('empty')) } catch (e5) {}
      tiles.forEach(function (t) { try { t.video.play().catch(function () {}) } catch (e6) {} })
      pipWin = null
      setGridDocked(true)
    })
  }
  if (typeof window.documentPictureInPicture !== 'undefined') {
    var gpb = document.getElementById('gridPipBtn')
    gpb.style.display = 'flex'
    gpb.onclick = toggleGridPip
  }
  // Bildschirm wachhalten (Handy/Tablet): ohne Wake Lock geht das Display nach
  // ~30 s aus, waehrend man zuschaut. Re-Acquire bei Rueckkehr aus dem Hintergrund.
  var wakeLock = null
  function acquireWakeLock() {
    try {
      if ('wakeLock' in navigator && document.visibilityState === 'visible') {
        navigator.wakeLock.request('screen').then(function (l) { wakeLock = l }).catch(function () {})
      }
    } catch (e) {}
  }
  acquireWakeLock()
  document.addEventListener('visibilitychange', function () { if (document.visibilityState === 'visible') acquireWakeLock() })
  // --- Steuerelemente bei Inaktivitaet ausblenden ------------------------------
  // Nur ECHTE Mausbewegung (pointerType 'mouse') blendet ein - mobile Browser
  // feuern nach jedem Tipp simulierte Maus-Events (gleiche Falle wie im Einzel-
  // Player). Touch: jeder Tipp zeigt die Elemente und startet den Timer neu.
  var idleTimer = null
  function activity() {
    document.body.classList.remove('idle')
    clearTimeout(idleTimer)
    idleTimer = setTimeout(function () { document.body.classList.add('idle') }, 2600)
  }
  if (window.PointerEvent) {
    document.addEventListener('pointermove', function (e) { if (e.pointerType === 'mouse') activity() })
  } else {
    document.addEventListener('mousemove', activity)
  }
  document.addEventListener('touchstart', activity, { passive: true })
  activity()

  // Raum weg (no-room) oder Ratenbegrenzung: 20 s Pause statt 4-s-Takt - eine vergessene
  // Grid-Seite haemmert sonst endlos auf den Server und verbraucht das Fehlgriff-Kontingent
  // aller Zuschauer hinter derselben Adresse.
  var listPauseUntil = 0
  async function pollList() {
    if (Date.now() < listPauseUntil) return
    try {
      var r = await fetch(API + '&a=list', { cache: 'no-store' })
      var j = await r.json()
      if (j && j.ok) applyRoster(j)
      else if (j && (j.error === 'no-room' || j.error === 'rate-limit')) listPauseUntil = Date.now() + 20000
    } catch (e) {}
  }

  function applyRoster(j) {
    var members = j.members || []
    var seen = new Set()
    members.forEach(function (m) {
      seen.add(m.id)
      // hasLink: der Server gibt die Links (IPs) nicht mehr aus; linkV4/V6 nur fuer aeltere Server
      if (!m.hasLink && !m.linkV4 && !m.linkV6) return
      var t = tiles.get(m.id)
      var isNew = !t
      if (!t) { t = createTile(m.id); tiles.set(m.id, t) }
      t.nm.textContent = m.name || T.player
      var wasStreaming = t.streaming
      t.streaming = m.streaming !== false
      if (!t.streaming) {
        killPc(t)
        t.dot.className = 'dot off'
        t.wait.textContent = T.paused; t.wait.classList.remove('connecting')
        t.wait.style.display = 'flex'
        return
      }
      // ERSTAUFBAU SOFORT anstossen (neue Kachel bzw. pausiert -> streamt wieder):
      // vorher uebernahm das ausschliesslich der 4s-Watchdog - jede Kachel wartete
      // dadurch bis zu 4 s VOR dem ersten Verbindungsversuch (Hauptposten der
      // "dauert lange"-Wahrnehmung). Der Watchdog bleibt der einzige HEIL-Pfad
      // fuer alles Weitere; der connecting-Guard verhindert Doppelaufbauten.
      if (isNew || wasStreaming === false) connectTile(t)
    })
    tiles.forEach(function (t, id) { if (!seen.has(id)) { closeTile(t); tiles.delete(id) } })
    applySpotlight()   // Spotlight-Zuordnung nach jeder Roster-Aenderung nachfuehren
    var has = tiles.size > 0
    document.getElementById('empty').style.display = has ? 'none' : 'flex'
    var show = has && !everInteracted && !soundHintDone
    document.getElementById('soundHint').classList.toggle('show', show)
    if (show && !soundHintTimer) soundHintTimer = setTimeout(function () {
      soundHintDone = true
      document.getElementById('soundHint').classList.remove('show')
    }, 2000)
  }

  function createTile(id) {
    var el = document.createElement('div')
    el.className = 'tile'
    el.innerHTML =
      '<video muted autoplay playsinline></video>' +
      '<span class="wait">' + T.connecting + '</span>' +
      '<span class="label"><span class="dot"></span><span class="nm"></span></span>' +
      '<span class="stats"></span>' +
      '<span class="pipIco" title="' + T.pipTitle + '">⧉</span>' +
      '<span class="statsIco" title="' + T.statsTitle + '">📊</span>' +
      '<span class="muteIco">🔇</span>' +
      '<span class="volCtl"><input type="range" min="0" max="100" title="' + T.volTitle + '"></span>'
    // Klick: im Spotlight-Modus macht ein Klick aufs THUMBNAIL es zur Hauptkachel;
    // sonst (Raster bzw. Klick auf die grosse Kachel) schaltet er wie gehabt den Ton.
    el.onclick = function () {
      var isThumb = gridEl.classList.contains('spotlight') && !el.classList.contains('spot')
      if (isThumb) { everInteracted = true; setSpot(id) } else setActiveAudio(id)
    }
    el.ondblclick = function () { focusTile(id) }
    // iOS-Safari feuert bei Touch KEIN dblclick-Event - Doppel-Tipp selbst
    // erkennen (2 Taps < 350 ms auf derselben Kachel = Fokus-Vollbild).
    var lastTap = 0
    el.addEventListener('touchend', function () {
      var now = Date.now()
      if (now - lastTap < 350) { lastTap = 0; focusTile(id) } else lastTap = now
    })
    var t = {
      id: id, el: el, video: el.querySelector('video'), dot: el.querySelector('.dot'),
      nm: el.querySelector('.nm'), wait: el.querySelector('.wait'), muteIco: el.querySelector('.muteIco'),
      stats: el.querySelector('.stats'), statsOn: false, lastBytes: 0, lastTs: 0,
      streaming: true, pc: null, session: null,
      gen: 0,            // Verbindungs-Generation: entwertet Events/Fortsetzungen alter Verbindungen
      connecting: false, // genau EIN Aufbau zur Zeit
      startedAt: 0,      // Beginn des aktuellen Aufbaus (Watchdog: haengt der Aufbau?)
      retryAt: 0,        // vom Streamer abgewiesen: fruehester Zeitpunkt der naechsten Anfrage
      lastFrames: -1, stallCount: 0,   // Watchdog: kommen wirklich neue Bilder an?
    }
    t.video.addEventListener('error', function () { setTimeout(function () { tileFehler(t) }, 0) })
    var ico = el.querySelector('.statsIco')
    ico.onclick = function (e) { e.stopPropagation(); t.statsOn = !t.statsOn; el.classList.toggle('stats-on', t.statsOn) }
    ico.ondblclick = function (e) { e.stopPropagation() }
    // Bild-in-Bild: nur anzeigen, wenn der Browser es kann (Chromium/Safari; auf
    // iPhone via webkitSetPresentationMode). Klick toggelt rein/raus.
    var pip = el.querySelector('.pipIco')
    var pipStd = 'pictureInPictureEnabled' in document && document.pictureInPictureEnabled
    var pipWebkit = t.video.webkitSupportsPresentationMode && typeof t.video.webkitSetPresentationMode === 'function'
    if (pipStd || pipWebkit) pip.style.display = 'flex'
    pip.onclick = function (e) {
      e.stopPropagation()
      everInteracted = true
      try {
        if (pipStd) {
          if (document.pictureInPictureElement === t.video) document.exitPictureInPicture().catch(function () {})
          else t.video.requestPictureInPicture().catch(function () {})
        } else if (pipWebkit) {
          t.video.webkitSetPresentationMode(t.video.webkitPresentationMode === 'picture-in-picture' ? 'inline' : 'picture-in-picture')
        }
      } catch (e2) {}
    }
    pip.ondblclick = function (e) { e.stopPropagation() }
    pip.addEventListener('touchend', function (e) { e.stopPropagation() })
    // Lautstaerke-Slider (nur an der aktiven Ton-Kachel sichtbar): Wert gilt
    // geraeteweit fuer alle Kacheln und wird gemerkt. Alle Events stoppen, damit
    // das Ziehen weder den Ton umschaltet noch als Doppel-Tipp (Vollbild) zaehlt.
    var vol = el.querySelector('.volCtl'), volInput = vol.querySelector('input')
    volInput.value = Math.round(savedVol * 100)
    volInput.oninput = function () {
      savedVol = Math.min(1, Math.max(0, volInput.value / 100))
      try { localStorage.setItem('lumoraGridVol', String(savedVol)) } catch (e2) {}
      tiles.forEach(function (o) { try { o.video.volume = savedVol; if (o !== t) o.el.querySelector('.volCtl input').value = volInput.value } catch (e3) {} })
    }
    ;['click', 'dblclick', 'pointerdown', 'touchend', 'touchstart'].forEach(function (ev) {
      vol.addEventListener(ev, function (e) { e.stopPropagation() })
    })
    try { t.video.volume = savedVol } catch (e2) {}
    gridEl.appendChild(el)   // gridEl statt getElementById: funktioniert auch im abgedockten PiP-Fenster
    return t
  }
  setInterval(function () {
    tiles.forEach(function (t) {
      if (!t.statsOn || !t.pc) return
      t.pc.getStats().then(function (s) {
        var inb = null
        s.forEach(function (r) { if (r.type === 'inbound-rtp' && r.kind === 'video') inb = r })
        if (!inb) return
        var fps = inb.framesPerSecond != null ? Math.round(inb.framesPerSecond) : '–'
        var res = (inb.frameWidth && inb.frameHeight) ? inb.frameWidth + '×' + inb.frameHeight : '–'
        var now = performance.now(), mbit = '–'
        if (t.lastTs && inb.bytesReceived != null) {
          var v = (inb.bytesReceived - t.lastBytes) * 8 / ((now - t.lastTs) / 1000) / 1e6
          if (v >= 0) mbit = v.toFixed(1)
        }
        t.lastBytes = inb.bytesReceived || 0; t.lastTs = now
        t.stats.innerHTML = '<b>' + fps + '</b> fps · ' + res + ' · ' + mbit + ' Mbit/s'
      }).catch(function () {})
    })
  }, 1000)

  // QoS-Meldung an den jeweiligen Streamer (adaptive Bitrate): alle 5 s ein
  // kleiner Delta-Bericht pro Kachel, via PHP-Relay (a=qos). Der Streamer senkt
  // bei anhaltend schlechtem Empfang automatisch seine Bitrate.
  var qosId = Math.random().toString(36).slice(2, 8)
  setInterval(function () {
    // Hintergrund-Tab: gedrosseltes Rendering laesst drop/freeze steigen, ohne
    // dass das Netz ein Problem hat - nicht melden (sonst Fehl-Drosselung).
    if (document.visibilityState !== 'visible') { tiles.forEach(function (t) { t.qosPrev = null }); return }
    tiles.forEach(function (t) {
      if (!t.pc || t.pc.connectionState !== 'connected') { t.qosPrev = null; return }
      t.pc.getStats().then(function (s) {
        var inb = null
        s.forEach(function (r) { if (r.type === 'inbound-rtp' && r.kind === 'video') inb = r })
        if (!inb) return
        var cur = { recv: inb.packetsReceived || 0, lost: inb.packetsLost || 0, drop: inb.framesDropped || 0, frz: inb.freezeCount || 0 }
        if (t.qosPrev) {
          fetch(API + '&a=qos&id=' + encodeURIComponent(t.id), { method: 'POST', body: JSON.stringify({
            id: qosId,
            recv: cur.recv - t.qosPrev.recv, lost: cur.lost - t.qosPrev.lost,
            drop: cur.drop - t.qosPrev.drop, frz: cur.frz - t.qosPrev.frz,
            jit: inb.jitter != null ? Math.round(inb.jitter * 1000) : 0,
            fps: inb.framesPerSecond != null ? inb.framesPerSecond : null,
          }) }).catch(function () {})
        }
        t.qosPrev = cur
      }).catch(function () {})
    })
  }, 5000)

  // Verbindung einer Kachel hart beenden + WHEP-Session abmelden. Erhoeht die
  // Generation, damit alle Events/awaits der ALTEN Verbindung wirkungslos werden -
  // eine sterbende alte Verbindung konnte sonst eine frisch aufgebaute kapern
  // (ihr failed-Event riss die neue wieder ab: Endlos-"Verbindet…").
  function killPc(t) {
    t.gen++
    var pc = t.pc
    t.pc = null
    if (pc) { try { pc.close() } catch (e) {} }
    if (t.session) {
      try { fetch(API + '&a=unwhep', { method: 'POST', keepalive: true, body: JSON.stringify({ session: t.session }) }) } catch (e) {}
      t.session = null
    }
  }
  function closeTile(t) {
    killPc(t)
    t.el.remove()
  }
  async function connectTile(t) {
    if (t.streaming === false || t.connecting) return
    t.connecting = true
    killPc(t)
    var gen = t.gen
    t.startedAt = Date.now()
    t.retryAt = 0
    t.lastFrames = -1; t.stallCount = 0
    t.wait.textContent = T.connecting; t.wait.classList.add('connecting'); t.wait.style.display = 'flex'; t.dot.className = 'dot'
    try {
      var ice = [{ urls: 'stun:stun.l.google.com:19302' }, { urls: 'stun:stun.cloudflare.com:3478' }], relay = false
      var bufMs = 300
      try {
        // cfg je Kachel 60 s cachen: Reconnects (Watchdog-Heilung, Qualitaets-
        // wechsel des Streamers) sparen die komplette Relay-Runde Browser->PHP->
        // Streamer. Nebeneffekt des frischen cfg-Aufrufs beim ERSTaufbau: der
        // PHP-Relay lernt dabei den funktionierenden Adress-Weg (goodAddr) fuer
        // den direkt folgenden WHEP-Handshake.
        var cfg = (t.cfgCache && (Date.now() - t.cfgCacheAt < 60000)) ? t.cfgCache
          : await fetch(API + '&a=cfg&id=' + encodeURIComponent(t.id), { cache: 'no-store' }).then(function (r) { return r.json() })
        if (cfg && cfg.ok !== false) { t.cfgCache = cfg; t.cfgCacheAt = Date.now() }
        if (cfg && Array.isArray(cfg.iceServers) && cfg.iceServers.length) ice = cfg.iceServers
        relay = !!(cfg && cfg.forceRelay)
        if (cfg && typeof cfg.buffer === 'number') bufMs = cfg.buffer
      } catch (e) {}
      if (gen !== t.gen) return   // inzwischen ersetzt/geschlossen
      var pc = new RTCPeerConnection({ iceServers: ice, iceTransportPolicy: relay ? 'relay' : 'all', bundlePolicy: 'max-bundle' })
      t.pc = pc
      var stream = new MediaStream()
      pc.addTransceiver('video', { direction: 'recvonly' })
      pc.addTransceiver('audio', { direction: 'recvonly' })
      pc.ontrack = function (e) {
        if (t.pc !== pc) return
        stream.addTrack(e.track)
        t.video.srcObject = stream
        // Empfangspuffer (Jitter-Buffer) setzen - fehlte im Grid komplett! Ohne ihn
        // lief jede Kachel mit Minimal-Puffer und JEDE kleine Sende-/Netzschwankung
        // schlug als Ruckler/"Verschlucken" durch. Wert kommt vom Streamer (/cfg),
        // wie beim Einzel-Player.
        try { e.receiver.playoutDelayHint = bufMs / 1000 } catch (err) {}
        try { e.receiver.jitterBufferTarget = bufMs } catch (err) {}
      }
      // Nur ANZEIGE - das Heilen uebernimmt zentral der Watchdog. 'disconnected'
      // ist bei WebRTC oft nur ein voruebergehender Schluckauf, der sich von
      // selbst erholt - nicht sofort abreissen.
      pc.addEventListener('connectionstatechange', function () {
        if (t.pc !== pc) return
        if (pc.connectionState === 'connected') {
          t.dot.className = 'dot live'; t.wait.style.display = 'none'; applyMute(t)
        } else if (pc.connectionState === 'failed') {
          t.dot.className = 'dot err'; t.wait.textContent = T.lost; t.wait.classList.remove('connecting'); t.wait.style.display = 'flex'
        }
      })
      var offer = await pc.createOffer()
      await pc.setLocalDescription(offer)
      await new Promise(function (res) {
        if (pc.iceGatheringState === 'complete') return res()
        // 1,5 s statt 2,5 s Sicherheits-Deckel: STUN antwortet normal in <300 ms
        // und 'complete' feuert vorher - der Deckel greift nur, wenn ein Adapter
        // (VPN o.ae.) das Sammeln aufhaelt. Dann reichen die bis dahin gesammelten
        // Kandidaten fast immer; im Zweifel heilt der Watchdog.
        var to = setTimeout(res, 1500)
        pc.addEventListener('icegatheringstatechange', function () { if (pc.iceGatheringState === 'complete') { clearTimeout(to); res() } })
      })
      if (gen !== t.gen) { try { pc.close() } catch (e) {}; return }
      var resp = await fetch(API + '&a=whep&id=' + encodeURIComponent(t.id) + '&vid=' + encodeURIComponent(VID) + '&name=' + encodeURIComponent(viewerName()), { method: 'POST', headers: { 'Content-Type': 'application/sdp' }, body: pc.localDescription.sdp })
      var j = await resp.json()
      if (gen !== t.gen) { try { pc.close() } catch (e) {}; return }
      if (!j || !j.ok || !j.sdp) {
        // Streamer (noch) nicht erreichbar: Verbindung SAUBER entsorgen, damit der
        // Watchdog es weiter versucht - eine liegengebliebene pc-Leiche blockierte
        // frueher jeden weiteren Aufbau ("kommt nie wieder auf die Beine").
        killPc(t)
        // Vom Streamer BEWUSST abgewiesen (gesperrt, abgelehnt, Einzelfreigabe einer aelteren App):
        // Grund anzeigen und mit Abstand erneut anfragen, statt im 4-s-Takt Verbindungen auf- und
        // abzubauen. Auf eine Freigabe wartet nur, wer einen Namen hat - ohne Namen fragt die App
        // den Streamer gar nicht erst.
        var err = j && j.error
        var abgewiesen = err === 'pending' || err === 'denied' || err === 'banned' || err === 'blocked'
        var wartet = err === 'pending' && viewerName() !== ''
        if (abgewiesen) t.retryAt = Date.now() + (wartet ? 8000 : 30000)
        t.dot.className = 'dot err'; t.wait.textContent = abgewiesen ? (wartet ? T.waitOk : T.noAccess) : T.lost; t.wait.classList.remove('connecting'); t.wait.style.display = 'flex'
        return
      }
      t.session = j.session || null
      await pc.setRemoteDescription({ type: 'answer', sdp: j.sdp })
    } catch (e) {
      if (gen === t.gen) killPc(t)
    } finally {
      if (gen === t.gen) t.connecting = false
      else t.connecting = false
    }
  }
  // Fehler des <video>: Faellt die Tonausgabe des Geraets aus, haelt Chrome Bild UND Ton an. play() bewirkt
  // dann nichts, und weil weiter Bilder dekodiert werden, haelt der Watchdog die Kachel fuer gesund - sie
  // blieb dauerhaft stehen. Nur neues Anhaengen des Streams loescht den Fehler (hoechstens 3-mal je Minute).
  // Chrome benutzt fuer ALLE Kacheln einer Seite EINE gemeinsame Tonausgabe, meldet ihren Ausfall aber nur
  // einer Kachel und schliesst sie erst, wenn keine Kachel sie mehr benutzt. Darum immer alle Kacheln
  // gemeinsam loesen und wieder anhaengen - bei nur einer bliebe der Ton der uebrigen dauerhaft weg.
  var tonFehler = []
  function alleNeuAnhaengen() {
    var l = []
    tiles.forEach(function (t) { if (t.video.srcObject) l.push([t.video, t.video.srcObject]) })
    l.forEach(function (x) { x[0].srcObject = null })
    l.forEach(function (x) { x[0].srcObject = x[1]; x[0].play().catch(function () {}) })
  }
  function tileFehler(t) {
    var jetzt = Date.now()
    if (!t.video.error || !t.video.srcObject || (document.visibilityState !== 'visible' && !pipWin)) return
    tonFehler = tonFehler.filter(function (x) { return jetzt - x < 60000 })
    if (tonFehler.length >= 3) return
    tonFehler.push(jetzt)
    alleNeuAnhaengen()
  }
  // Ton-Waechter (wie im Einzelplayer, dort ausfuehrlich begruendet): das Geraet nimmt keinen Ton mehr ab,
  // ohne dass Chrome einen Fehler meldet. Der Zaehler gilt fuer die gemeinsame Tonausgabe, es genuegt also
  // die Statistik einer Kachel. Wartezeit je Versuch laenger, hoechstens 3 Versuche, bei einem Geraet, das
  // noch nie Ton abgenommen hat, nur 1; ein Tipp auf den Ton erlaubt neue Versuche.
  var tw = { n: -1, seit: 0, stand: Date.now(), vers: 0, zuletzt: 0, prueft: false }
  setInterval(function () {
    var a = null, jetzt = Date.now()
    if (document.visibilityState === 'visible' || pipWin) tiles.forEach(function (t) {
      var so = t.video.srcObject
      if (!a && t.pc && so && so.getAudioTracks().length && !t.video.error && !t.video.paused) a = t
    })
    if (!a) { tw.n = -1; return }
    if (tw.prueft || (jetzt - tw.stand > 10000 && jetzt - tw.zuletzt < 1900)) return
    tw.prueft = true; tw.zuletzt = jetzt
    a.pc.getStats().then(function (s) {
      tw.prueft = false
      var po = null, z = Date.now()
      s.forEach(function (r) { if (r.type === 'media-playout') po = r })
      if (!po || po.totalSamplesCount == null) { tw.n = -1; return }
      if (po.totalSamplesCount !== tw.n) {
        tw.n = po.totalSamplesCount; tw.seit = z
        if (z - tw.stand > 10000) tw.vers = 0
        return
      }
      if (z - tw.seit < 900 + tw.vers * 1000) return
      tw.stand = z
      if (tw.vers >= (tw.n > 0 ? 3 : 1)) return
      tw.vers++; tw.seit = z
      alleNeuAnhaengen()
    }).catch(function () { tw.prueft = false })
  }, 500)
  function framesDecoded(t) {
    return new Promise(function (res) {
      if (!t.pc) return res(null)
      t.pc.getStats().then(function (s) {
        var n = null; s.forEach(function (r) { if (r.type === 'inbound-rtp' && r.kind === 'video') n = r.framesDecoded })
        res(n)
      }).catch(function () { res(null) })
    })
  }
  // --- Watchdog: DER eine Heil-Pfad fuer alle Lebenslagen --------------------
  // Alle 4 s wird jede streamende Kachel geprueft und bei Bedarf neu verbunden:
  //  - keine Verbindung vorhanden (Erstaufbau, gescheiterter Versuch, Rueckkehr)
  //  - Verbindung failed/closed (Sender-Absturz, Netzwechsel)
  //  - Aufbau haengt seit >15 s (WHEP/ICE steckengeblieben)
  //  - Status sagt "connected", aber >12 s kein neues Bild (stiller Tod - mobile
  //    Browser und harte Sender-Abstuerze lassen den Status gern "connected" luegen)
  // Egal welcher Einzelpfad versagt: spaetestens hier heilt die Kachel von selbst.
  async function watchTile(t) {
    if (t.streaming === false || t.connecting) return
    if (document.visibilityState !== 'visible') return   // im Hintergrund kein Akku-Verbrennen; Rueckkehr triggert sofort
    if (!t.pc) { if (Date.now() >= t.retryAt) connectTile(t); return }
    var st = t.pc.connectionState
    if (st === 'failed' || st === 'closed') { connectTile(t); return }
    if (st === 'new' || st === 'connecting') {
      if (Date.now() - t.startedAt > 15000) connectTile(t)
      return
    }
    if (t.video.error) tileFehler(t)   // Bremse abgelaufen oder Fehler im Hintergrund: hier nachholen
    if (t.video.paused) t.video.play().catch(function () {})
    var n = await framesDecoded(t)
    if (n == null || t.connecting || !t.pc) return
    if (n === t.lastFrames) {
      t.stallCount++
      if (t.stallCount >= 3) connectTile(t)
    } else { t.stallCount = 0; t.lastFrames = n }
  }
  setInterval(function () { tiles.forEach(function (t) { watchTile(t) }) }, 4000)

  function setActiveAudio(id) {
    everInteracted = true
    tw.vers = 0
    document.getElementById('soundHint').classList.remove('show')
    activeAudioId = (activeAudioId === id) ? null : id
    // Wahl je Raum merken: nach Reload/Reconnect kommt der Ton (nach der ersten
    // Beruehrung, s. Policy-Restore oben) automatisch von derselben Person zurueck.
    try {
      if (activeAudioId) localStorage.setItem(AUDIO_KEY, activeAudioId)
      else localStorage.removeItem(AUDIO_KEY)
    } catch (e) {}
    tiles.forEach(function (t) { applyMute(t) })
  }
  function applyMute(t) {
    var on = t.id === activeAudioId
    t.video.muted = !on
    try { t.video.volume = savedVol } catch (e) {}
    t.el.classList.toggle('active-audio', on)
    t.muteIco.textContent = on ? '🔊' : '🔇'
  }

  // Vollbild mit Apple-Fallbacks: iPad-Safari kennt das Fullscreen-API nur mit
  // webkit-Prefix, iPhone-Safari GAR nicht fuer beliebige Elemente - dort bleibt
  // nur das NATIVE Video-Vollbild (video.webkitEnterFullscreen). Ein nackter
  // requestFullscreen()-Aufruf wirft auf dem iPhone einen synchronen TypeError,
  // den .catch() nicht faengt - der Knopf waere kommentarlos tot.
  function fsRequest(el) {
    try {
      if (el.requestFullscreen) { el.requestFullscreen().catch(function () {}); return true }
      if (el.webkitRequestFullscreen) { el.webkitRequestFullscreen(); return true }
    } catch (e) {}
    return false
  }
  function fsActive() { return document.fullscreenElement || document.webkitFullscreenElement || null }
  function fsExit() {
    try {
      if (document.exitFullscreen) document.exitFullscreen().catch(function () {})
      else if (document.webkitExitFullscreen) document.webkitExitFullscreen()
    } catch (e) {}
  }
  function toggleFullscreen() {
    if (fsActive()) { fsExit(); return }
    if (fsRequest(document.documentElement)) return
    // iPhone: kein Element-Vollbild moeglich. Wenn genau eine Kachel Ton hat bzw.
    // nur eine existiert, deren Video nativ in den Vollbildmodus schicken.
    var t = tiles.get(activeAudioId) || (tiles.size === 1 ? tiles.values().next().value : null)
    if (t && t.video && t.video.webkitEnterFullscreen) { try { t.video.webkitEnterFullscreen() } catch (e) {} }
  }
  function focusTile(id) {
    everInteracted = true
    document.getElementById('soundHint').classList.remove('show')
    activeAudioId = id
    tiles.forEach(function (t) { applyMute(t) })
    var t = tiles.get(id)
    if (!t) return
    // Doppelklick/Doppel-Tipp auf die BEREITS bildschirmfuellende Kachel fuehrt
    // wieder HERAUS (vorher lief erneutes requestFullscreen ins Leere - man kam
    // per Doppelklick rein, aber nicht mehr raus).
    if (fsActive() === t.el) { fsExit(); return }
    if (fsRequest(t.el)) return
    if (t.video && t.video.webkitEnterFullscreen) { try { t.video.webkitEnterFullscreen() } catch (e) {} }   // iPhone: natives Video-Vollbild
  }
  document.getElementById('fsBtn').onclick = toggleFullscreen
  // "Mit K-Toolz mitstreamen" nur auf Windows-Desktops zeigen (K-Toolz ist Windows-
  // only; auf iPhone/Android waere der Protokoll-Link eine Sackgasse).
  if (/Windows NT/.test(navigator.userAgent) && !/Mobile/.test(navigator.userAgent)) {
    var jb = document.getElementById('lumoraJoinBtn')
    if (jb) { jb.href = 'lumora://join/' + encodeURIComponent(ROOM); jb.style.display = 'flex' }
  }
  document.getElementById('soundHint').onclick = function () { everInteracted = true; document.getElementById('soundHint').classList.remove('show') }
  function fsLabelSync() { document.getElementById('fsLabel').textContent = fsActive() ? T.fsExit : T.fs }
  document.addEventListener('fullscreenchange', fsLabelSync)
  document.addEventListener('webkitfullscreenchange', fsLabelSync)
  document.addEventListener('keydown', function (e) { if (e.key === 'f' || e.key === 'F') toggleFullscreen() })

  // Rueckkehr aus dem Hintergrund: der Watchdog heilt ohnehin alles - hier nur
  // SOFORT einen Durchlauf anstossen (statt bis zu 4 s zu warten) und die vom
  // mobilen Browser pausierten Videos wieder anwerfen.
  function resumeAll() { tiles.forEach(function (t) { watchTile(t) }) }
  document.addEventListener('visibilitychange', function () { if (document.visibilityState === 'visible') resumeAll() })
  window.addEventListener('pageshow', function (e) { if (e.persisted) resumeAll() })
  function leaveAll() { tiles.forEach(function (t) { if (t.session) { try { fetch(API + '&a=unwhep', { method: 'POST', keepalive: true, body: JSON.stringify({ session: t.session }) }) } catch (e) {} } }) }
  window.addEventListener('pagehide', function (e) { if (!e.persisted) leaveAll() })
  window.addEventListener('beforeunload', leaveAll)

  pollList()
  setInterval(pollList, 4000)
})()
</script>
</body>
</html>
HTMLJS;
