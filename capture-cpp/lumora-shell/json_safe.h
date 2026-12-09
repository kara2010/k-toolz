// Nicht werfendes Lesen aus JSON: jv(j, "schluessel", vorgabe).
//
// nlohmann::json::value() wirft, wenn j kein Objekt ist oder der Wert unter dem
// Schluessel einen anderen Typ hat als die Vorgabe (z. B. "hdr": "ja" statt true).
// Solche Daten entstehen durch beschaedigte oder von Hand bearbeitete Dateien
// (Einstellungen, Bibliothek, Profile, Berichte). In einem Timer der Fensterprozedur
// oder einem eigenen Thread beendete das die ganze App. jv liefert in diesen Faellen
// die Vorgabe - genau das, was value() bei einem fehlenden Schluessel ohnehin tut.
#pragma once
#include "json.hpp"
#include <utility>

template <class K, class T>
inline auto jv(const nlohmann::json& j, K&& k, T&& vorgabe) -> decltype(j.value(k, vorgabe)) {
    try { return j.value(k, vorgabe); }
    catch (const nlohmann::json::exception&) { return decltype(j.value(k, vorgabe))(std::forward<T>(vorgabe)); }
}
