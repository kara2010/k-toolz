# Baut den K-Toolz-Installer: Shell bauen -> Staging -> NSIS -> signieren.
# Reproduzierbar; laeuft neben der Electron-App (eigener Ordner/Uninstall-Eintrag).
$ErrorActionPreference = "Stop"
# Repo-Root aus der Script-Lage ableiten (PC-unabhaengig; frueher hartkodiert).
# TrimEnd: ein Laufwerks-Root ("Z:\") kommt MIT Backslash aus Resolve-Path -
# ohne Trim verrutschen alle Substring-Pfadberechnungen um 1 Zeichen (icon->con!).
$root = (Resolve-Path "$PSScriptRoot\..\..").Path.TrimEnd('\')
$shell = "$root\capture-cpp\lumora-shell"
$stage = "$shell\stage"
# 3.2.6 wurde am 2026-08-08 ZURUECKGEZOGEN (OSD blieb leer). Ursache gefunden und
# behoben: beim Renderer-Umbau war netSeg() verschwunden, jeder Renderer rief sie
# weiter auf, das OSD-Skript brach schon beim Laden ab. Dagegen steht jetzt der
# osd-Rauchtest als Bau-Sperre (Schritt 0b). Die Nummer 3.2.6 bleibt verbrannt -
# wer sie gezogen hatte, bekaeme dieselbe Nummer nie erneut als Update angeboten
# (der Updater vergleicht nur die Versionsnummer, s. RELEASE.md 12).
$version = "4.1.2"   # 4.1.2: StreamToFriend mit Mikrofon und OBS Studio als Quelle.
# 4.1.0: PlainOSD-Profile (Vorlagen, Hotkey Alt+P, Live-Editor, "Gilt fuer" per Fensterliste/
                     #        Dateidialog/Bibliothek, Automatik ueber laufende Prozesse), Website-Demo mit Profilzeile.
$prev_4_0_5 = ""  # 4.0.5: AMD-GPU-Auslastung aus dem 3D-Engine-Zaehler (Taskmanager-Metrik) statt der ADL-Momentaufnahme
$prev_4_0_4 = ""  # 4.0.4: PlainOSD-Reiter: Farbwaehler nach Klick in der Vorschau neben dem Overlay
                     #        (Fensterrand als Grenze); Reiter-Vorschau mit englischen Rollennamen bei
                     #        englischer Oberflaeche; Panelflaeche in der Klick-Nachricht der Vorschau.
$prev_4_0_3 = ""  # 4.0.3: PlainOSD-Ausbau: zehn Designs (Tacho/Terminal/Punkte/HUD neu), sechs
                     #        Positionen je Design, sechs Paletten + eigene Farben fuer jede Textart
                     #        (Gruppen, Haupt-/Nebenwerte, Beschriftungen, Einheiten, Rahmen) per Klick
                     #        im Vorschau-Overlay (echte Messwerte) oder im Live-Editor; Grenzwerte mit
                     #        Warn-/Alarmschwelle je Wert, einzeln abschaltbar; Layout-Baukasten, Form,
                     #        Schriftart; Reiter als sieben Karten; Live-Editor und Reiter synchron.
$prev_4_0_2 = ""  # 4.0.2: Stream-Link in 0,5 s (Carrier-NAT-Schnellpfad, Pinholes parallel, Link vor der
                     #        Messung); tote ICE-Kandidaten (abgelehnte Pinhole-Adressen, Carrier-NAT-IPv4)
                     #        aus der WHEP-Antwort gestrichen; Pinholes fuer alle globalen IPv6-Adressen;
                     #        minimiertes Quellfenster -> Schwarzbild statt Neustartschleife + Hinweis;
                     #        ICE-Push, eigene/fremde Kandidaten und Pinhole-Ablehnungen im Stream-Log.
$prev_4_0_1 = ""  # 4.0.1: StreamToFriend misst nach dem Start die Erreichbarkeit von aussen
                     #        (Vermittlungsserver klopft an, stream.php?a=probe) statt sie aus der
                     #        Router-Freigabe zu schliessen; oeffentliche IPv4 per STUN statt UPnP;
                     #        Carrier-NAT erkannt und ehrlich gemeldet (Stream-Tab, Verbindungstest,
                     #        Player-Erklaerung fuer Zuschauer ohne IPv6); Zuschauer-Kandidaten im Log.
$prev_4_0_0 = ""  # 4.0.0: Lumora heisst K-Toolz. Werkzeuge PlainOSD/StreamToFriend/StutterHunter/
                     #        WheelToPad + Launcher, einzeln zuschaltbar; Produkt-Installer per Dateiname.
                     #        Programmdateien k-toolz*.exe, Datenordner %APPDATA%\K-Toolz (Umzug aus
                     #        lumora), Protokoll ktoolz:// (lumora:// bleibt), Komponenten-Manifest
                     #        k-toolz-components.json (components.json eingefroren). Treiber-Setups
                     #        im Paket. Start im zuletzt offenen Reiter; Werkbank DPI-skaliert.
$prev_3_2_10 = "" # 3.2.10: Streaming-Bild zurueck mit aktuellen NVIDIA-Treibern: der Encoder
                     #        liefert AV1-Frame-Header und Tile-Group als getrennte OBUs, der
                     #        Relay schickte jedes OBU als eigene RTP-Paketkette - Browser sahen
                     #        Bilder ohne Bilddaten und verwarfen alles (Schwarzbild in Player +
                     #        Vorschau). Jetzt wandert die ganze Temporal Unit als EINE Kette.
                     #        Dazu: Gamepad-Hotkey fuers Afterburner-OSD; OSD-Werte halten
                     #        kurze NVML-Aussetzer (Hybrid-Notebooks) statt zu flackern.
$prev_3_2_9 = ""  # 3.2.9: Einstellungen frieren nicht mehr ein: die Datenquellen-Anzeige
                     #        (osd-sources) startete bei jedem Oeffnen bis zu zwei PowerShell-
                     #        Laeufe SYNCHRON auf dem UI-Thread (Get-ScheduledTask, kalt mehrere
                     #        Sekunden) - der Thread pumpt beim WebView2 auch die Eingaben, die
                     #        App wirkte auf frischen PCs beim Tab-Wechsel tot (realer Anwenderfall).
                     #        Jetzt Ergebnis-Cache + nie-blockierende UI-Sicht + Vorwaermung.
$prev_3_2_8 = ""  # 3.2.8: Fensterzustand bleibt zuverlaessig erhalten - gespeichert wird jetzt
                     #        bei JEDER Aenderung (entprellt) statt nur beim Beenden, und eine
                     #        Sitzung, die das Fenster nie gezeigt hat (Autostart im Infobereich),
                     #        ueberschreibt den gemerkten Vollbild-Zustand nicht mehr. Die
                     #        Ruckler-Auswertung ist der Ort fuer Berichte: Klick auf einen Lauf
                     #        oeffnet sie sofort und maximiert, im Lumora-Fensterrahmen, mit
                     #        Erklaer-Overlay, Klartext-Beweisen und Flaschenhals-Kennzahl; ihre
                     #        Lauf-Liste wird wieder gefuellt (Antwort-Routing) und zeigt die
                     #        richtigen Urteilsfarben. Stream-Vorschau pausiert, solange ein Spiel
                     #        laeuft (spart lokale Decode-Last und ggf. den zweiten Encoder).
$prev_3_2_7 = ""  # 3.2.7: Analyse-Werkbank - Messlaeufe als zoombare Zeitleiste mit
                     #        synchronisierten Spuren, Beweis-Panel je Ruckler, Lauf-Browser und
                     #        Vergleich zweier Laeufe als Overlay. Netzwerk-Statistik pro Spiel
                     #        (zuschaltbar) inkl. NET-Gruppe im OSD und jederzeit loeschbaren
                     #        Zaehlern. OSD-Werte per Drag & Drop sortierbar, Werte-Board in den
                     #        Einstellungen und im Live-Editor neu gestaltet. Hauptfenster wird
                     #        maximiert nicht mehr von der Taskleiste abgeschnitten, Bibliothek
                     #        und Einstellungen scrollen wieder bis zum Ende. Enthaelt alles aus
                     #        der zurueckgezogenen 3.2.6 plus deren OSD-Korrektur.
$prev_3_2_5 = ""  # 3.2.5: A-Taste startete keine Spiele mehr, wenn sie in einem Gamepad-Hotkey
                     #        steckte (galt auch fuer B/X/Y/Start); Installer raeumt eine tote
                     #        Electron-Verknuepfung auf, die die Taskleisten-Identitaet ueberlagerte;
                     #        robusteres Laden von Bibliothek/Einstellungen beim Start.
$prev_3_1_1 = ""  # 3.1.1: OSD-Vorschau in den Einstellungen wirkt jetzt wirklich - sie lief bis
                     #        zur letzten Zeile und wurde dort verworfen (osdEnsureVisible pruefte
                     #        nur osdEnabled, nicht die Vorschau) - und greift jetzt bei JEDER
                     #        Aenderung (Design, Werte, FPS-Quelle, Grafikkarte), nicht nur an den
                     #        Reglern; die einmalige OSD-Einrichtung (Dialog + UAC) wird dabei
                     #        bewusst NICHT angestossen. Fenster kam nach einem Windows-Neustart
                     #        nicht maximiert hoch, wenn es maximiert-minimiert abgelegt war
                     #        (WPF_RESTORETOMAXIMIZED wurde nicht ausgewertet). Positions-Wahl im
                     #        Analyse-Reiter nutzt jetzt dieselbe Darstellung wie das Overlay
                     #        (2x2-Raster statt Viererreihe, eine gemeinsame Stilquelle).
$prev_3_1_0 = ""  # 3.1.0: Ruckler-Blackbox - neue Analyse-Funktion findet die Ursache von
                     #        Mikro-Rucklern (Kernel-ETW: Hintergrundprozesse, Treiber-DPC/ISR-
                     #        Latenzen, GPU-Throttling/VRAM, Datentraeger, Programmstarts) waehrend
                     #        einer expliziten Mess-Session, mit eigenem OSD, Klartext-Bericht,
                     #        Verlauf + Vergleich zweier Laeufe; dazu Flaschenhals-Erkennung
                     #        (GPU-/CPU-/Einzelkern-Limit, FPS-Limiter, Throttling, VRAM) als
                     #        Live-Badge + Verteilung im Bericht. Gamepad-Hotkey fuer Start/Stop
                     #        der Messung. Menue konsolidiert (Darstellung/Steuerung sind jetzt
                     #        Abschnitte in Allgemein). Gaming-OSD: sanftes Ein-/Ausblenden
                     #        repariert (DComp-Visual-Opacity scheiterte still, jetzt CSS-basiert),
                     #        Fensterinhalt konnte nach Vordergrund-Holen horizontal verrutschen
                     #        (fehlendes overflow-x auf drei Scroll-Containern) - behoben. Mehrere
                     #        Uebersetzungsluecken in der Eingabe-Bruecke geschlossen.
$prev_3_0_5 = ""  # 3.0.5: Xbox-Controller (Wireless-Dongle) verbindet sich bei laufendem Lumora
                     #        zuverlaessig neu (UI-Gamepad auf nativen gp-state-Push, Chromiums
                     #        Gamepad-Monitor gestubbt; XInput-Leerplatz-Probe nur nach
                     #        WM_DEVICECHANGE); OSD blockiert keine Desktop-Klicks mehr (Chromium-
                     #        Zwischenfenster click-through); Spielende-Erkennung event-getrieben
                     #        (HDR in ~1-3s zurueck); Doppelstart-Sperre; Live-Spielzeit auf dem
                     #        Start-Knopf; Update-Suche-URL repariert (/updates/-Pfad fehlte);
                     #        QSV-Bitrate-Fallback fuer aeltere Intel-Generationen (Reset -14).
$prev_3_0_4 = ""  # 3.0.4: Update-Hinweise zuverlaessig bei minimiertem Autostart: auch das stille
                     #        Komponenten-Update meldet sich per Tray-Balloon + Nachlieferung beim
                     #        naechsten Fenster-Oeffnen; Downgrade-Reinstall-Erkennung (veraltetes
                     #        componentsVersion machte den Updater blind).
$prev_3_0_3 = ""  # 3.0.3: OSD-Live-Editor komplett neu: eigenes windowed WebView2-Fenster mit
                     #        Desktop-Schnappschuss (DXGI Duplication + HDR->SDR, GDI-Fallback) statt
                     #        Composition-Input-Weiterleitung (scheiterte an DPI/Pointer-Capture);
                     #        Bedienleiste neu gestaltet; Balken als Standard-Design.
$prev_3_0_2 = ""  # 3.0.2: Hotkey-Poll in eigenen Thread entkoppelt (schnelles Fenster-/OSD-Toggeln
                     #        per Tastatur+Gamepad geht nicht mehr verloren/verklemmt); Fenster kommt per
                     #        Hotkey sofort bedienbar in den Vordergrund (AttachThreadInput gegen die
                     #        Foreground-Sperre + Refocus); OSD schaltet sofort pro Druck (ensureOsdSetup
                     #        async statt synchron-PowerShell) + schnelleres Ausblenden; Gamepad LB/RB
                     #        blaettert die Reiter (index.html); Update-Balloon bei minimiertem Autostart.
$prev_3_0_1 = ""  # 3.0.1: OSD-Overlay auf Panel-Groesse verkleinert (blockierte als Vollbild-Overlay
                     #        auf manchen Systemen die Desktop-Symbole, auch nach dem Deaktivieren);
                     #        Edit-Modus-Ende SWP_FRAMECHANGED-Fix; Relay/Capture tragen jetzt das App-Icon.
$prev_3_0_0 = ""  # 3.0.0: erstes offizielles Release der nativen Version (loest die Electron-
                     #        Linie 2.2.x ab). Buendelt die gesamte 0.2.x-Reihe: eigener C++-Stack
                     #        statt Electron/FFmpeg/mediamtx, Streaming-Stabilitaet, Eingabe-Bruecke,
                     #        Speicherleck-/Blackout-Fixes. Download 171 MB -> ~3,5 MB. App durchgaengig
                     #        uebersetzt, Ueber-Dialog + Versionsressource korrekt (vorher 0.1.0).
$prev_0_2_13 = "" # 0.2.13: Aufgabenplanung nach Electron->nativ-Umstieg repariert (alte OSD-
                     #         Broker-Aufgaben werden beim Installieren entfernt + Pfad-Abgleich
                     #         gegen die aktuelle exe), RTSS-FPS-Quelle schliesst dwm.exe aus
                     #         (zeigte sonst die Desktop-Hz statt der Spiel-Framerate), eigener
                     #         FPS-Broker bevorzugt jetzt das Vordergrundfenster statt "wer
                     #         praesentiert am meisten" (gleiches Symptom bei begrenzter fps),
                     #         Eingabe-Bruecke: Achsen/Knoepfe pro Quellgeraet (vid/pid) getrennt
                     #         (Lenken loeste Bremsen aus, wenn Lenkrad + Pedalset dieselbe
                     #         Achsen-Usage nutzten), build-installer prueft cmake-Exit-Code
                     #         (stiller Compile-Fehler lieferte sonst die ALTE exe weiter)
$prev_0_2_12 = "" # 0.2.12: AMD-Blackout-Fixes (Codec-Reconcile-Reihenfolge, AMF INPUT_FULL-Drain,
                     #         Codec-Race Vorschau vs. Push -> Relay-Default h264 + --codec-Spawn-Arg,
                     #         AV1-Faehigkeit persistiert), Relay-Sende-Thread (4K-Framedrops mit
                     #         Zuschauern), AMF SPEED-Preset (4K-Encode neben 4K-Decode), Router-Phase
                     #         parallelisiert (~halbe Wartezeit auf den oeffentlichen Link), Stream-Link
                     #         Auto-Kopieren + deutliche Rueckmeldung (Electron-Paritaet), Kopier-Klick
                     #         waehrend der Vorbereitung wird vorgemerkt statt abgewiesen
$prev_0_2_11 = "" # 0.2.11: Streaming-Stabilitaet (Keyframe-VBV-Deckel, NACK/SSRC-Fix, Regelungs-
                     #         Ueberreaktion entschaerft, AV1 nur mit HW-Decoder), Speicherleck-Fix
                     #         Encoder-Neustart, Fenstergroesse nach Windows-Neustart, schwarzes
                     #         Tuersteher-/Hauptfenster behoben, Eingabe-Bruecke greift nur mit
                     #         angeschlossenem Geraet + Profil-Loeschen fragt nach + Live-Controller-
                     #         Animation, eigener Dialog statt haesslicher System-Boxen, Ueber-Dialog
                     #         auf nativen Stand, Gruppen-Austritt beim Schliessen entblockt
                     # 0.2.10: Reihenfolge Einstellungs-Reiter zurueckgetauscht - Darstellung vor Steuerung
                     # 0.2.9: Reihenfolge Einstellungs-Reiter - Steuerung zwischen Allgemein und Darstellung
                     # 0.2.8: Beta-Schalter "Nativer Aufnahme-Modus" entfernt - der native Weg ist jetzt fest aktiv
                     # 0.2.7: FIX Encoder-Destruktoren (Speicherleck/Absturz), Eingabe-Bruecke visuell + Auto-Kalibrierung
                     # 0.2.6: Komponenten-Update bietet Neustart an (Shell-Tausch -> neue Version laeuft)
                     # 0.2.5: bedarfsgesteuertes AV1/H.264-Encoding, Player-Codec-Anzeige-Fix
                     # 0.2.4: AV1-Doppel-Encode, Eingabe-Bruecke, Komponenten-Updater, Statistik, libjuice-Patch
                     # 0.2.3: Alt-Electron-Version wird IMMER sauber deinstalliert (Parallel-Beta-Reste)
                     # 0.2.2: Auto-Update silent (/S), Update-Erkennung im Installer, Uninstall-Datenfrage, MUI2-Optik
                     # 0.2.1: BF6-HDR-Fix, Gamepad-Fokus, GPU-Name, Bitrate-Presets 35/50
                     # 0.2.0: eigener Relay (mediamtx-Abloesung), native HDR, ETW-FPS, libvpl statisch

# 0) Uebersetzung vollstaendig? (RELEASE.md Schritt 3 - jetzt automatisch statt von Hand)
# Schluessel im Woerterbuch I18N_EN ist der DEUTSCHE SATZ selbst. Aendert jemand den
# deutschen Text, findet der Schluessel nichts mehr und die englische Oberflaeche zeigt
# an dieser Stelle STILL Deutsch - ohne Fehler, ohne Warnung. Genau so gingen 3.1.0 bis
# 3.2.0 mit 7 Luecken raus. Darum ZUERST pruefen und bei Luecken abbrechen: lieber ein
# fehlgeschlagener Bau als eine halb uebersetzte Version beim Nutzer.
$node = (Get-Command node -EA SilentlyContinue).Source
if (-not $node) { throw "node.exe nicht gefunden - fuer den Uebersetzungs-Check benoetigt" }
& $node "$root\_testlab\i18n-check.js" "$root\index.html" "$root\_testlab\i18n-ignore.txt"
if ($LASTEXITCODE -ne 0) { throw "Uebersetzungs-Check fehlgeschlagen (s. Liste oben) - Bau abgebrochen" }
# Werkbank-Seite hat ein eigenes (kleines) I18N_EN -> eigene Pruefung, minKeys=5
& $node "$root\_testlab\i18n-check.js" "$root\analyze-werkbank.html" "$root\_testlab\i18n-ignore.txt" 5
if ($LASTEXITCODE -ne 0) { throw "Uebersetzungs-Check (Werkbank) fehlgeschlagen - Bau abgebrochen" }
# Analyse-OSD (StutterHunter-Mess-OSD) hat seit dem K-Toolz-Umbau ebenfalls ein eigenes I18N_EN
& $node "$root\_testlab\i18n-check.js" "$root\analyze-osd.html" "$root\_testlab\i18n-ignore.txt" 5
if ($LASTEXITCODE -ne 0) { throw "Uebersetzungs-Check (Analyse-OSD) fehlgeschlagen - Bau abgebrochen" }
# Meldungen, Tray und Dialoge aus dem Programmkern (C++): fehlten bis 4.1.2 im Abgleich
& $node "$root\_testlab\i18n-kern-check.js"
if ($LASTEXITCODE -ne 0) { throw "Uebersetzungs-Check (Programmkern) fehlgeschlagen - Bau abgebrochen" }

# 0b) OSD-Rauchtest: baut jedes der sechs Designs mit allen Wertegruppen in einer
# Sandbox WIRKLICH auf. Ein Syntax-Check reicht hier nicht - er ist auch dann
# bestanden, wenn eine aufgerufene Funktion gar nicht existiert. Genau das ging in
# 3.2.6 raus: beim Umbau der Renderer verschwand netSeg(), jeder Renderer rief sie
# weiter auf, das OSD-Skript brach schon beim Laden ab und das Overlay blieb beim
# Anwender komplett leer. Die Version musste zurueckgezogen werden.
& $node "$root\_testlab\osd-smoke.js"
if ($LASTEXITCODE -ne 0) { throw "OSD-Rauchtest fehlgeschlagen (s. Liste oben) - Bau abgebrochen" }

# 0c) Statische Abnahme der Oberflaechen-Dateien: Syntax JEDES Skriptblocks, Waisen
# in der Uebersetzungstabelle, unbekannte Kennungen/Handler. Grund: ein einziger
# Syntaxfehler beendet den kompletten Skriptblock - und weil dessen LETZTE Zeile den
# Boot-Schirm ausblendet, haengt Lumora danach fuer immer bei "Wird geladen...".
# Genau so passiert, als beim Ausbau der Tastatur-Bruecke ein zweizeiliger
# Uebersetzungseintrag nur zur Haelfte entfernt wurde.
& $node "$root\_testlab\ui-check.js"
if ($LASTEXITCODE -ne 0) { throw "ui-Pruefung fehlgeschlagen (s. Liste oben) - Bau abgebrochen" }

# 0d) Tote relative Verweise der Website (en/ -> Wurzel): siehe link-check.js.
& $node "$root\_testlab\link-check.js"
if ($LASTEXITCODE -ne 0) { throw "Link-Pruefung fehlgeschlagen (s. Liste oben) - Bau abgebrochen" }

# 0e) Geteiltes Berichts-Modul (App-Reiter + Werkbank + Webseite nutzen DIESELBE
# analyze-report.js). Anlass: verdictColor nimmt den Schluessel ODER den Bericht -
# die Werkbank uebergab das Objekt, das ist nie === 'clean', und so war jeder
# Lauf-Punkt rot. Kein Bau-Schritt hat das bemerkt.
& $node "$root\_testlab\report-check.js"
if ($LASTEXITCODE -ne 0) { throw "Bericht-Pruefung fehlgeschlagen (s. Liste oben) - Bau abgebrochen" }

# 1) Shell frisch bauen (cmake PC-unabhaengig suchen: VS2022 BuildTools ODER VS2026 Community -
# die Entwicklungs-PCs haben unterschiedliche Toolchains; build\ ist jeweils lokal konfiguriert)
$cmake = @(
  "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe",
  "C:\Program Files\Microsoft Visual Studio\18\Community\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe"
) | Where-Object { Test-Path $_ } | Select-Object -First 1
if (-not $cmake) { throw "cmake.exe nicht gefunden (VS2022 BuildTools / VS2026 Community)" }

# app.rc-Versionsressource aus $version patchen, damit die exe (und damit der "Ueber"-Dialog
# via shellVersion()/GetFileVersionInfo) NIE wieder von der Installer-Version abweicht. Genau
# das war lange kaputt: app.rc stand fix auf 0,1,0,0 -> "Ueber" zeigte 0.1.0, egal welche
# Installer-Version. $version ("3.0.0") -> Komma-Form "3,0,0,0" und Punkt-Form "3.0.0.0".
$verParts = ($version -split '\.') + @('0','0','0','0') | Select-Object -First 4
$verComma = $verParts -join ','
$verDot   = $verParts -join '.'
$rcPath = "$shell\app.rc"
$rc = Get-Content $rcPath -Raw
$rc = [regex]::Replace($rc, 'FILEVERSION\s+\d+,\d+,\d+,\d+', "FILEVERSION $verComma")
$rc = [regex]::Replace($rc, 'PRODUCTVERSION\s+\d+,\d+,\d+,\d+', "PRODUCTVERSION $verComma")
$rc = [regex]::Replace($rc, '("FileVersion",\s*")\d+\.\d+\.\d+\.\d+(")', "`${1}$verDot`${2}")
$rc = [regex]::Replace($rc, '("ProductVersion",\s*")\d+\.\d+\.\d+\.\d+(")', "`${1}$verDot`${2}")
[IO.File]::WriteAllText($rcPath, $rc, (New-Object Text.UTF8Encoding($false)))
Write-Output "app.rc auf $verDot gepatcht"

# Alte exe VOR dem Build wegraeumen + Exit-Code pruefen - sonst liefert ein stiller
# Compile-Fehler (Out-Null verschluckt die Meldung) unbemerkt die ALTE exe weiter, und der
# Installer wird faelschlich als "erfolgreich" mit unveraendertem Inhalt neu gebaut (real
# passiert: neuer Code kompilierte nicht, Installer war bit-identisch zum vorherigen Stand).
Remove-Item "$shell\build\Release\k-toolz.exe" -ErrorAction SilentlyContinue
& $cmake --build "$shell\build" --config Release
if ($LASTEXITCODE -ne 0) { throw "Shell-Build fehlgeschlagen (cmake/msbuild Exit-Code $LASTEXITCODE) - siehe Ausgabe oben" }
if (-not (Test-Path "$shell\build\Release\k-toolz.exe")) { throw "Shell-Build fehlgeschlagen (keine exe erzeugt)" }

# 2) Staging aufbauen
Remove-Item -Recurse -Force $stage -ErrorAction SilentlyContinue
New-Item -ItemType Directory -Force $stage | Out-Null
Copy-Item "$shell\build\Release\k-toolz.exe" "$stage\k-toolz.exe"

# UI-Assets (was das WebView2 laedt) - genau die Dateien, die die Shell via app.k-toolz mappt
# analyze-report.js MUSS mit: index.html laedt es synchron (<script src>) und greift
# direkt danach auf LumoraReport zu. Fehlt die Datei, wirft die Seite beim Laden und
# bleibt im Boot-Screen haengen (3.3.0 genau so ausgeliefert). Es ist die gemeinsame
# Quelle fuer App UND Website - beim Herausloesen aus index.html hier vergessen.
foreach ($f in "index.html","analyze-report.js","werkbank-timeline.js","styles.css","player.html","osd.html","analyze-osd.html","analyze-werkbank.html","doorman.html","icon.ico","icon-64.png") {
  if (Test-Path "$root\$f") { Copy-Item "$root\$f" $stage }
}
# UI-Bilder/Assets (Logos etc.), die index.html/styles.css referenzieren
foreach ($f in Get-ChildItem "$root\*.png","$root\*.svg" -ErrorAction SilentlyContinue) {
  if ($f.Length -lt 500KB) { Copy-Item $f.FullName $stage }   # Screenshots (mehrere MB) NICHT ins Paket
}
# Produkt-Icons: PNG fuer die Oberflaeche (Titelleiste, Werkzeug-Kacheln, Willkommensseite),
# ICO fuer Startmenue-/Desktop-Verknuepfungen (Installer + Shell zeigen auf icons\<name>.ico)
New-Item -ItemType Directory -Force "$stage\icons" | Out-Null
Copy-Item "$root\icons\*.png" "$stage\icons"
Copy-Item "$shell\icons\*.ico" "$stage\icons"
Copy-Item "$shell\app.ico" "$stage\icons\k-toolz.ico"

# Native Binaries (nur die, die die Shell wirklich startet - FFmpeg/C#-Helfer entfallen).
# k-toolz-relay.exe ist der EIGENE C++-Relay (capture-cpp/lumora-relay).
# KEIN mediamtx.exe im Paket (52 MB -> Installer waere doppelt so gross); der Fallback
# liegt archiviert auf dem NAS (Fileshare) und greift via useLegacyRelay nur, wenn er
# manuell in bin\ gelegt wird. libvpl.dll entfaellt (statisch gelinkt).
New-Item -ItemType Directory -Force "$stage\bin" | Out-Null
foreach ($b in "k-toolz-capture.exe","k-toolz-relay.exe","k-toolz-elevate.exe") {
  if (-not (Test-Path "$root\bin\$b")) { throw "bin\$b fehlt - Helfer bauen (BUILD.md)" }
  Copy-Item "$root\bin\$b" "$stage\bin"
}
# Visual-C++-Laufzeit APP-LOKAL mitliefern (vcruntime140/msvcp140). Die EXEs sind /MD
# gebaut und haengen an diesen DLLs - sie sind NICHT Teil von Windows, sondern kommen mit
# dem "VC++ Redistributable". Auf einem frischen Windows OHNE das Paket startete Lumora
# gar nicht ("VCRUNTIME140.dll fehlt"). Electron hatte das Problem nie (bundelte alles).
# Windows laedt DLLs zuerst aus dem EXE-Ordner -> die Kopien neben shell UND bin/ machen
# die App unabhaengig vom Systemzustand (Microsofts "local deployment", offiziell erlaubt).
# VC++-Laufzeit (vcruntime140/msvcp140) wird NICHT app-lokal mitgeliefert - sie liegt auf
# nahezu allen Windows-11-Maschinen bereits in System32. Fuer die seltenen Ausnahmen
# (sauberes Win10, LTSC/Enterprise, abgespeckte Images) prueft der Installer beim
# Einrichten und laedt bei Bedarf das offizielle Redist nach (installer.nsi, wie WebView2).

# Sensor-Module (OSD) neben die Shell (wie in der Electron-Struktur).
# HDRCmd.exe entfaellt (eigener Code: launch_game.h setHDR),
# PresentMon.exe entfaellt (eigener ETW-Consumer: etw_present.h).
foreach ($b in "AMDFamily17.bin","IntelMSR.bin") {
  if (Test-Path "$root\$b") { Copy-Item "$root\$b" $stage }
}
# Treiber-Setups mitliefern (seit 4.0.0): Installation bleibt bei Bedarf in der App (eine UAC-Abfrage),
# das Paket macht sie offline-faehig und pinnt die Versionen. Quelle: _testlab\tools\drivers (gitignoriert),
# fehlt eine Datei, wird sie von der gepinnten offiziellen Quelle geladen; SHA-256 MUSS stimmen (gemessen 2026-10-26).
$drivers = @(
  @{ name = "PawnIO_setup.exe"; url = "https://github.com/namazso/PawnIO.Setup/releases/download/2.2.0/PawnIO_setup.exe"; sha = "1F519A22E47187F70A1379A48CA604981C4FCF694F4E65B734AAA74A9FBA3032" },
  @{ name = "ViGEmBus_1.22.0_x64_x86_arm64.exe"; url = "https://github.com/nefarius/ViGEmBus/releases/download/v1.22.0/ViGEmBus_1.22.0_x64_x86_arm64.exe"; sha = "89220A7865076B342892F98865F3499FB7C4CFD673159E89D352C360FD014C6A" }
)
$drvDir = "$root\_testlab\tools\drivers"; New-Item -ItemType Directory -Force $drvDir | Out-Null
New-Item -ItemType Directory -Force "$stage\drivers" | Out-Null
foreach ($d in $drivers) {
  $f = "$drvDir\$($d.name)"
  if (-not (Test-Path $f)) { Write-Output "Lade $($d.name) ..."; Invoke-WebRequest -Uri $d.url -OutFile $f -UseBasicParsing }
  $h = (Get-FileHash $f -Algorithm SHA256).Hash
  if ($h -ne $d.sha) { throw "Treiber-Setup $($d.name): SHA-256 weicht ab ($h) - Datei pruefen, Pin nur nach bewusster Aktualisierung aendern" }
  if ((Get-AuthenticodeSignature $f).Status -ne "Valid") { throw "Treiber-Setup $($d.name): Signatur ungueltig" }
  Copy-Item $f "$stage\drivers"
}
Write-Output ("Treiber-Setups: " + ($drivers.name -join ", "))
# Lizenztexte (Distributionspflicht)
foreach ($f in Get-ChildItem "$root\*-LICENSE.txt","$root\*LICENSE*.txt" -ErrorAction SilentlyContinue) { Copy-Item $f.FullName $stage }

# "Was ist neu"-Uebersicht nach einem Update (Shell: whatsNewState): whatsnew.json mit den
# Release-Notes ALLER Versionen aus _testlab\release-notes\<ver>.txt (DE, ===EN=== trennt EN;
# alternativ <ver>.en.txt). Die App zeigt beim ersten Start einer neuen Version die Eintraege
# zwischen der zuletzt gesehenen und der aktuellen Version. Ohne Notiz fuer DIESE Version
# bricht der Bau ab - niemand soll eine neue Version ohne Erklaerung bekommen.
$rnDir = "$root\_testlab\release-notes"
$wn = @()
foreach ($nf in Get-ChildItem "$rnDir\*.txt" -ErrorAction SilentlyContinue | Where-Object { $_.Name -match '^\d+(\.\d+)+\.txt$' }) {
  $v = $nf.BaseName
  $raw = [IO.File]::ReadAllText($nf.FullName, [Text.Encoding]::UTF8)
  $parts = $raw -split "===EN===", 2
  $de = $parts[0].Trim(); $en = if ($parts.Count -gt 1) { $parts[1].Trim() } else { "" }
  if (-not $en -and (Test-Path "$rnDir\$v.en.txt")) { $en = [IO.File]::ReadAllText("$rnDir\$v.en.txt", [Text.Encoding]::UTF8).Trim() }
  $wn += [ordered]@{ version = $v; de = $de; en = $en }
}
$wnSemver = ($version -split '\.')[0..2] -join '.'   # Testbuilds (vierteilig) zeigen die Notiz der Basisversion
if (-not ($wn | Where-Object { $_.version -eq $wnSemver })) { throw "Release-Notes fehlen: $rnDir\$wnSemver.txt (Pflicht fuer die Was-ist-neu-Uebersicht)" }
$wn = @($wn | Sort-Object { [version]$_.version } -Descending | Select-Object -First 15)
[IO.File]::WriteAllText("$stage\whatsnew.json", (@{ versions = $wn } | ConvertTo-Json -Depth 4), (New-Object Text.UTF8Encoding($false)))
Write-Output "Was-ist-neu: whatsnew.json mit $($wn.Count) Versionen (aktuell $wnSemver)"

# WebView2-Evergreen-Bootstrapper (Win10-Absicherung; ~2 MB, laedt bei Bedarf nach)
$bootstrap = "$stage\MicrosoftEdgeWebview2Setup.exe"
if (-not (Test-Path "$shell\MicrosoftEdgeWebview2Setup.exe")) {
  Invoke-WebRequest "https://go.microsoft.com/fwlink/p/?LinkId=2124703" -OutFile "$shell\MicrosoftEdgeWebview2Setup.exe"
}
Copy-Item "$shell\MicrosoftEdgeWebview2Setup.exe" $bootstrap

# WAECHTER: jede lokale Datei, die eine AUSGELIEFERTE HTML-Seite per <script src>/
# <link href> statisch einbindet, MUSS im Paket liegen. Fehlt eine, startet das
# jeweilige Fenster gar nicht (weisser Boot-Screen) - so ist 3.3.0 zunaechst
# rausgegangen, weil analyze-report.js fehlte; der Waechter prueft seither, ABER
# zunaechst nur index.html - fuer die Werkbank-Seite waere dieselbe Luecke wieder
# offen gewesen. Jetzt: ALLE .html im Staging pruefen.
# Nur echte, statische Verweise (keine ${...}-JS-Ausdruecke, keine URLs).
$fehlend = @(); $refGesamt = 0
foreach ($seite in Get-ChildItem "$stage\*.html") {
  $html = Get-Content $seite.FullName -Raw
  $refs = [regex]::Matches($html, '(?:src|href)="([^"?]+)"') | ForEach-Object { $_.Groups[1].Value } |
          Where-Object { $_ -notmatch '^(https?:)?//|^data:|^#|^mailto:|\$\{|''|\+' } |
          ForEach-Object { ($_ -replace '^\./','') } | Sort-Object -Unique
  $refGesamt += $refs.Count
  foreach ($r in $refs) { if (-not (Test-Path (Join-Path $stage $r))) { $fehlend += "$($seite.Name) -> $r" } }
}
if ($fehlend.Count) {
  throw "ABBRUCH: HTML-Seiten verweisen auf Datei(en), die NICHT im Paket liegen: $($fehlend -join ', '). In die Staging-Liste aufnehmen (build-installer.ps1)."
}
Write-Output "Ressourcen-Waechter: alle $refGesamt statischen Verweise aller HTML-Seiten im Paket."

$stageSize = [math]::Round((Get-ChildItem $stage -Recurse | Measure-Object Length -Sum).Sum / 1MB, 1)
Write-Output "Staging: $stageSize MB"

# 2b) EIGENE EXE signieren - PFLICHT: Smart App Control / SmartScreen verlangen einen
# bestaetigten Herausgeber PRO ausfuehrbarer Datei, nicht nur fuer den Installer.
# Fremd-Binaries (Treiber-Setups, WebView2-Bootstrapper) sind bereits vom Hersteller signiert.
$signtool = "$root\_testlab\tools\signtool\signtool.exe"
if (Test-Path $signtool) {
  foreach ($exe in "$stage\k-toolz.exe", "$stage\bin\k-toolz-capture.exe", "$stage\bin\k-toolz-relay.exe", "$stage\bin\k-toolz-elevate.exe") {
    if (Test-Path $exe) {
      $st = (Get-AuthenticodeSignature $exe).Status
      if ($st -ne "Valid") {
        & $signtool sign /sha1 EC6B6B6FDEBDB88941519F15E9570994CE3E14E3 /fd sha256 /tr http://time.certum.pl /td sha256 $exe | Out-Null
      }
      Write-Output ("Signatur {0}: {1}" -f (Split-Path $exe -Leaf), (Get-AuthenticodeSignature $exe).Status)
    }
  }
} else { Write-Warning "signtool fehlt - EXE bleiben UNSIGNIERT (Smart App Control blockiert sie!)" }

# 3) NSIS-Installer bauen
# NSIS fest im Projekt (_testlab\tools\nsis, offizielles ZIP 3.11, SHA1 ef7ff767e5cbd9edd22add3a32c9b8f4500bb10d).
# Frueher nur aus dem electron-builder-Zwischenspeicher - der wurde auf dem Entwicklungs-PC geleert
# (05.12.2026), der Bau brach im letzten Schritt ab. Der Zwischenspeicher bleibt nur Rueckfall.
$makensis = "$root\_testlab\tools\nsis\makensis.exe"
if (-not (Test-Path $makensis)) { $makensis = (Get-ChildItem "$env:LOCALAPPDATA\electron-builder\Cache\nsis" -Recurse -Filter makensis.exe -ErrorAction SilentlyContinue | Select-Object -First 1).FullName }
if (-not $makensis) { throw "makensis.exe nicht gefunden (_testlab\tools\nsis)" }
Push-Location $shell
& $makensis "/DVERSION=$version" "/DSRCDIR=stage" installer.nsi
Pop-Location
$out = "$shell\K-Toolz-Setup-$version.exe"   # ein Installer fuer alle Produkte; download.php benennt ihn je Produkt um
if (-not (Test-Path $out)) { throw "NSIS-Build fehlgeschlagen" }

# 4) Signieren (Certum, wie alle unsere EXEs)
$signtool = "$root\_testlab\tools\signtool\signtool.exe"
if (Test-Path $signtool) {
  & $signtool sign /sha1 EC6B6B6FDEBDB88941519F15E9570994CE3E14E3 /fd sha256 /tr http://time.certum.pl /td sha256 $out | Select-Object -Last 1
  $sig = (Get-AuthenticodeSignature $out).Status
  Write-Output "Signatur: $sig"
}
$mb = [math]::Round((Get-Item $out).Length / 1MB, 1)
Write-Output "FERTIG: $out ($mb MB)"

# 5) Update-Feed erzeugen (native-update.json) - Rollout = diese 2 Dateien hochladen:
#    website\updates\K-Toolz-Setup-<version>.exe + website\updates\native-update.json
#    Bestandskunden ziehen das Update dann automatisch (Shell: setupAutoUpdate -> /S-Install).
#    Release-Notes optional aus _testlab\release-notes\<version>.txt (===EN===-Trenner wie latest.yml).
$updDir = "$root\website\updates"
New-Item -ItemType Directory -Force $updDir | Out-Null
Copy-Item $out $updDir -Force
$notes = ""; $notesEn = ""
$notesFile = "$root\_testlab\release-notes\$version.txt"
if (Test-Path $notesFile) {
  $raw = [IO.File]::ReadAllText($notesFile)
  $parts = $raw -split "===EN===", 2
  $notes = $parts[0].Trim()
  if ($parts.Count -gt 1) { $notesEn = $parts[1].Trim() }
}
$feed = @{ version = $version
           url = "https://k-toolz.de/updates/K-Toolz-Setup-$version.exe"
           notes = $notes; notesEn = $notesEn } | ConvertTo-Json
[IO.File]::WriteAllText("$updDir\native-update.json", $feed, (New-Object Text.UTF8Encoding($false)))   # BOM-frei (Feed-Parser!)
Write-Output "Update-Feed: $updDir\native-update.json (v$version)"

# 6) Komponenten-Manifest (k-toolz-components.json) + Dateiablage fuer den Komponenten-Updater
#    (update_components.h): SHA-256 je Staging-Datei; Rollout = updates\k-toolz-components.json
#    ACHTUNG: updates\components.json NIE mehr ueberschreiben - Staende vor der Umbenennung (lumora-shell.exe)
#    lesen sie; mit neuen Dateinamen darin wuerden sie sich fuer aktuell halten und nie den Voll-Installer holen,
#    der den Umzug erledigt. Eingefroren lassen, dann bekommen sie ueber native-update.json den Installer.
#    + updates\components\<version>\ hochladen. Bestandskunden tauschen dann nur die
#    geaenderten Dateien (atomar, signaturgeprueft) - der Basis-Installer bleibt unberuehrt.
$compDir = "$updDir\components\$version"
Remove-Item -Recurse -Force $compDir -ErrorAction SilentlyContinue
New-Item -ItemType Directory -Force $compDir | Out-Null
$files = @()
foreach ($f in Get-ChildItem $stage -Recurse -File) {
  if ($f.Name -eq "MicrosoftEdgeWebview2Setup.exe") { continue }   # Bootstrapper: nur Erstinstallation
  $rel = $f.FullName.Substring($stage.Length + 1)
  $sha = (Get-FileHash $f.FullName -Algorithm SHA256).Hash.ToLower()
  $dst = Join-Path $compDir $rel
  New-Item -ItemType Directory -Force (Split-Path $dst) | Out-Null
  Copy-Item $f.FullName $dst
  $files += @{ path = $rel; sha256 = $sha; size = $f.Length }
}
$manifest = @{ version = $version
               baseUrl = "https://k-toolz.de/updates/components/$version/"
               files = $files } | ConvertTo-Json -Depth 4
[IO.File]::WriteAllText("$updDir\k-toolz-components.json", $manifest, (New-Object Text.UTF8Encoding($false)))
Write-Output "Komponenten-Manifest: $updDir\k-toolz-components.json ($($files.Count) Dateien) - components.json bleibt eingefroren"

# 7) latest.yml (electron-updater-Format) - Auto-Update-Pfad der ALTEN Electron-Linie
#    (2.2.x, main.js). Bestandsnutzer, die noch nicht auf nativ umgestiegen sind, holen
#    sich hierueber den aktuellen Installer. Wurde bis 3.1.1 NICHT vom Build erzeugt und
#    musste jedes Mal von Hand nachgezogen werden - zweimal in Folge stand sie deshalb
#    beim Deploy noch auf der VORversion (der Feed haette Altnutzer auf ein veraltetes
#    Setup gezeigt). Jetzt faellt sie automatisch mit an.
#    sha512 ist base64-kodiert (nicht hex!) - genau so erwartet es electron-updater.
$setupName = Split-Path $out -Leaf
$sha512 = [Convert]::ToBase64String(
  [Security.Cryptography.SHA512]::Create().ComputeHash([IO.File]::ReadAllBytes($out)))
$size = (Get-Item $out).Length
# Invariante Kultur + UTC: sonst schreibt eine deutsche Locale z.B. Komma-Trennung
# oder lokale Zeit in den Zeitstempel.
$relDate = [DateTime]::UtcNow.ToString("yyyy-MM-ddTHH:mm:ss.fffZ", [Globalization.CultureInfo]::InvariantCulture)
$yml = @"
version: $version
files:
  - url: $setupName
    sha512: $sha512
    size: $size
path: $setupName
sha512: $sha512
releaseDate: '$relDate'
"@
# BOM-frei wie die anderen Feed-Dateien - ein BOM laesst YAML-Parser scheitern (siehe BUILD.md).
[IO.File]::WriteAllText("$updDir\latest.yml", $yml, (New-Object Text.UTF8Encoding($false)))
Write-Output "Alt-Feed (Electron): $updDir\latest.yml (v$version, $size Bytes)"
