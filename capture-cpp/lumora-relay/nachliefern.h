// Nachlieferung verlorener Bildpakete (NACK, RFC 4585) MIT Obergrenze. Der Baustein der Bibliothek beantwortet jede
// Anforderung sofort und unbegrenzt. Auf einer ueberlasteten Strecke fordert der Browser fast alles an, und das immer
// wieder: gemessen 28 Mbit Bild + 53 Mbit Wiederholungen in eine 6-Mbit-Leitung (_testlab/obs/leitung-test.js). Der Stau
// ernaehrte sich damit selbst und blieb auch nach dem Senken der Bitrate bestehen.
// Budget: jedes neue Byte Bild erlaubt 0,2 Byte Wiederholung, angespart bis zu einer halben Sekunde Bild. Ein kurzer Aussetzer
// wird also weiter vollstaendig nachgeliefert, Dauerverlust ueber rund 16 % nicht mehr (dann senkt die App die Bitrate).
#pragma once
#include "rtc/rtc.hpp"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <mutex>
#include <vector>

class Nachlieferung final : public rtc::MediaHandler {
public:
    explicit Nachlieferung(size_t pakete) : ring_(pakete) {}
    std::atomic<uint64_t> geliefert{ 0 }, abgelehnt{ 0 };

    void outgoing(rtc::message_vector& ms, const rtc::message_callback&) override {
        std::lock_guard<std::mutex> lk(m_);
        for (const auto& p : ms) {
            if (!p || p->type == rtc::Message::Control || p->size() < 12) continue;
            const uint16_t nr = zahl(*p, 2); auto& f = ring_[nr % ring_.size()]; f.nr = nr; f.p = p;
            neu(p->size(), std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
        }
    }
    void incoming(rtc::message_vector& ms, const rtc::message_callback& send) override {
        for (const auto& b : ms) {
            if (!b || b->type != rtc::Message::Control) continue;
            for (size_t i = 0; i + 4 <= b->size();) {
                const uint8_t b0 = (uint8_t)(*b)[i], pt = (uint8_t)(*b)[i + 1];
                const size_t ende = i + ((size_t)zahl(*b, i + 2) + 1) * 4;
                if ((b0 >> 6) != 2 || ende > b->size()) break;
                if (pt == 205 && (b0 & 0x1F) == 1)
                    for (size_t p = i + 12; p + 4 <= ende; p += 4) {
                        const uint16_t nr = zahl(*b, p), weitere = zahl(*b, p + 2);
                        liefern(nr, send);
                        for (int k = 0; k < 16; ++k) if (weitere & (1 << k)) liefern((uint16_t)(nr + k + 1), send);
                    }
                i = ende;
            }
        }
    }
    // Rechenkern (Bau-Test nachliefern_test.cpp): Bild gesendet / darf ein Paket dieser Groesse wiederholt werden?
    void neu(size_t bytes, int64_t ms) {
        if (!fensterAb_ || ms - fensterAb_ >= 500) { rate_ = fensterAb_ && ms - fensterAb_ < 1500 ? fenster_ : 0; fenster_ = 0; fensterAb_ = ms; }
        fenster_ += bytes; const double grenze = (double)(std::max)((std::max)(rate_, fenster_), (size_t)64 * 1024);
        guthaben_ = (std::min)(guthaben_ + 0.2 * (double)bytes, grenze);
    }
    bool darf(size_t bytes) { if (guthaben_ < (double)bytes) return false; guthaben_ -= (double)bytes; return true; }

private:
    struct Fach { uint16_t nr = 0; rtc::message_ptr p; };
    std::vector<Fach> ring_; std::mutex m_;
    double guthaben_ = 64 * 1024; size_t rate_ = 0, fenster_ = 0; int64_t fensterAb_ = 0;
    static uint16_t zahl(const rtc::binary& b, size_t p) { return (uint16_t)(((uint16_t)(uint8_t)b[p] << 8) | (uint8_t)b[p + 1]); }
    void liefern(uint16_t nr, const rtc::message_callback& send) {
        rtc::message_ptr p;
        { std::lock_guard<std::mutex> lk(m_); auto& f = ring_[nr % ring_.size()]; if (!f.p || f.nr != nr) return; if (!darf(f.p->size())) { ++abgelehnt; return; } p = f.p; }
        try { send(p); ++geliefert; } catch (const std::exception&) {}   // ein nicht sendbares Paket reisst die uebrigen nicht mit
    }
};
