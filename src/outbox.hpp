#pragma once
#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace elder {
enum class SmsPhase : uint8_t { Empty, Pending, InFlight };
enum class SmsSource : uint8_t { Family, Manual, Summary, Inactivity, Temperature };

struct Outgoing {
    uint64_t key;
    uint32_t atUtc;
    uint32_t token;
    char phone[17];
    char16_t text[61];
    SmsSource source;
    SmsPhase phase;
};
inline bool environmental(SmsSource source) {
    return source == SmsSource::Summary || source == SmsSource::Inactivity || source == SmsSource::Temperature;
}
struct OutboxData {
    Outgoing rows[8];
    uint64_t history[96]; // IDs only; no completed message bodies
    uint32_t serial;
    uint8_t historyHead;
};

class Outbox {
public:
    explicit Outbox(OutboxData& data) : d_(data) {}
    bool known(uint64_t key) const {
        if (!key) return false;
        for (const auto& r : d_.rows) if (r.phase != SmsPhase::Empty && r.key == key) return true;
        for (const auto id : d_.history) if (id == key) return true;
        return false;
    }
    bool enqueue(uint64_t key, uint32_t utc, uint32_t token, const char* phone,
                 const char16_t* text, SmsSource source) {
        if (known(key)) return true;
        if (!key || !phone || !text) return false;
        size_t p = 0, t = 0;
        while (p < 17 && phone[p]) ++p;
        while (t < 61 && text[t]) ++t;
        if (p == 0 || p >= 17 || t == 0 || t >= 61) return false;
        // Reserve two slots for notices originating from a physical press.
        unsigned free = 0;
        for (const auto& r : d_.rows) if (r.phase == SmsPhase::Empty) ++free;
        if (!free || (free <= 2 && source != SmsSource::Manual)) return false;
        for (auto& r : d_.rows) {
            if (r.phase != SmsPhase::Empty) continue;
            r = {};
            r.key = key; r.atUtc = utc; r.token = token; r.source = source; r.phase = SmsPhase::Pending;
            memcpy(r.phone, phone, p + 1); memcpy(r.text, text, (t + 1) * sizeof(char16_t));
            return true;
        }
        return false;
    }
    int next() const {
        int best = -1;
        for (int i = 0; i < 8; ++i) {
            if (d_.rows[i].phase != SmsPhase::Pending) continue;
            if (best < 0 || priority(d_.rows[i].source) < priority(d_.rows[best].source) ||
                (priority(d_.rows[i].source) == priority(d_.rows[best].source) &&
                 d_.rows[i].atUtc < d_.rows[best].atUtc)) best = i;
        }
        return best;
    }
    Outgoing& at(int i) { return d_.rows[i]; }
    void finish(int i) {
        if (d_.rows[i].phase == SmsPhase::Empty) return;
        if (d_.historyHead >= 96) d_.historyHead = 0;
        d_.history[d_.historyHead] = d_.rows[i].key;
        d_.historyHead = (d_.historyHead + 1) % 96;
        d_.rows[i] = {};
    }
    bool cancelEnvironmental() {
        bool edited = false;
        for (int i = 0; i < 8; ++i) if (d_.rows[i].phase == SmsPhase::Pending &&
                                               environmental(d_.rows[i].source)) {
            finish(i); edited = true;
        }
        return edited;
    }
    bool recover() {
        bool edited = cancelEnvironmental(); // interrupted observation is not evidence
        for (int i = 0; i < 8; ++i) if (d_.rows[i].phase == SmsPhase::InFlight) {
            finish(i); edited = true;         // may already have crossed Ctrl-Z; never replay
        }
        return edited;
    }
    bool expire(uint32_t utc) {
        if (!utc) return false;
        bool edited = false;
        for (int i = 0; i < 8; ++i) {
            const auto& r = d_.rows[i];
            if (r.phase != SmsPhase::Pending) continue;
            const uint32_t ttl = environmental(r.source) ? 900u : r.source == SmsSource::Manual ? 7200u : 86400u;
            if (r.atUtc && (utc < r.atUtc || utc - r.atUtc >= ttl)) { finish(i); edited = true; }
        }
        return edited;
    }
    uint64_t allocation() {
        if (++d_.serial == 0) ++d_.serial;
        return (uint64_t{1} << 60) | d_.serial;
    }
private:
    static unsigned priority(SmsSource s) {
        if (s == SmsSource::Manual) return 0;
        if (s == SmsSource::Inactivity) return 1;
        return 2;
    }
    OutboxData& d_;
};
}
