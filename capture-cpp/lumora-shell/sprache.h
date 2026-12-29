// Zweisprachige Texte des Programmkerns: zs("deutsch", "english") liefert die Fassung zur Oberflaechensprache.
// Alles, was der Anwender sieht (Meldungen, Tray, Dialoge, an die Oberflaeche gesendete Texte), gehoert hier durch.
// Der Bau prueft das mit _testlab\i18n-kern-check.js.
#pragma once
static bool spracheEn();   // Definition nach uiLang() in main.cpp
static inline const char* zs(const char* de, const char* en) { return spracheEn() ? en : de; }
static inline const wchar_t* zs(const wchar_t* de, const wchar_t* en) { return spracheEn() ? en : de; }
