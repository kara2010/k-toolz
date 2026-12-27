// Bau-Test: Obergrenze der Nachlieferung (nachliefern.h)
#include <algorithm>
#include "../nachliefern.h"
#include <cstdio>
int main() {
    int fehler = 0; auto pruef = [&](const char* w, bool ok) { if (!ok) { printf("nachliefern: FEHL %s\n", w); ++fehler; } };
    const size_t P = 1200;
    auto lauf = [&](double mbit, int sek, double verlust, int runden) {   // Anteil der erfuellten Wiederholungen in der letzten Sekunde, dazu Mbit Wiederholung
        Nachlieferung n(4096); const double jeMs = mbit * 1000 / 8 / P; double rest = 0, schuld = 0; long long an = 0, ja = 0;
        for (int ms = 1; ms <= sek * 1000; ++ms) {
            for (rest += jeMs; rest >= 1; rest -= 1) { n.neu(P, ms); for (schuld += verlust * runden; schuld >= 1; schuld -= 1) { const bool d = n.darf(P); if (ms > (sek - 1) * 1000) { ++an; ja += d; } } }
        }
        return std::pair<double, double>(an ? (double)ja / an : 1, ja * P * 8 / 1e6);
    };
    pruef("5 % Verlust wird ganz nachgeliefert", lauf(25, 5, 0.05, 1).first == 1);
    pruef("15 % Verlust wird ganz nachgeliefert", lauf(25, 5, 0.15, 1).first == 1);
    { auto r = lauf(25, 5, 0.8, 5); pruef("Ueberlast: Wiederholungen bleiben bei 20 % des Bildes", r.second > 4.5 && r.second < 5.5); }
    { Nachlieferung n(4096); int ms = 1; for (; ms <= 3000; ++ms) for (int k = 0; k < 3; ++k) n.neu(P, ms); int ja = 0; for (int k = 0; k < 900; ++k) ja += n.darf(P); pruef("Kurzer Aussetzer (300 ms) wird ganz nachgeliefert", ja == 900);
      for (int k = 0; k < 9000; ++k) n.darf(P); for (; ms <= 6000; ++ms) if (ms % 5 == 0) n.neu(P, ms); ja = 0; for (int k = 0; k < 900; ++k) ja += n.darf(P); pruef("Nach dem Senken sinkt auch das Angesparte", ja <= 100); }
    if (!fehler) printf("nachliefern: ok\n"); return fehler;
}
