// include/uplink_batch.h
// Pure logic for batched uplinks (docs/uplink_profiles.md): reading records,
// the packed payload, LoRa airtime, the 24 h airtime ledger and the "uplink
// due" decision. No Arduino or RadioLib here, so test/test_uplink_batch/ runs
// it on the host (pio test -e native). main.cpp owns all state and hardware.
//
// Packed payload v1, sent on fPort UB_FPORT:
//   header 4 B   battery code ((V - 2.5) * 100, 255 = none), reading interval [min],
//                sequence number of the newest record (mod 256, to drop repeats),
//                readings taken since the newest record (0 unless a backlog)
//   records      oldest first, evenly spaced by the interval; the newest one was
//                taken lag readings before the uplink's own reading
//   full  5 B    1 | R 16 | MC 10 | T 8 | flags 4 | 0          (bits, MSB first)
//   delta 3 B    0 | dR 10 | dMC 7 | dT 6                       (signed, vs previous record)
//   R     log10(R/ohm) from 2 to 12 in 65534 steps (~0.035 % each); 0 = no reading,
//         0xFFFF = open circuit / over range (>= 1 TOhm)
//   MC    0.1 % steps, 1023 = invalid
//   T     wood temperature, signed 0.5 C steps, -128 = not measured
//   flags bit0 temp fallback, bit1 ADC nonlinear, bits 2-3 front end (0 divider, 1 oscillator, 2 none)
// A delta is used only when the flags are unchanged, no field is a sentinel and
// every difference fits; otherwise a full record follows. tools/ttn_uplink_formatter.js
// decodes this.

#ifndef UPLINK_BATCH_H
#define UPLINK_BATCH_H

#include <stdint.h>
#include <stddef.h>
#include <math.h>

namespace ub {

static const uint8_t  UB_FPORT        = 2;
static const size_t   UB_HEADER       = 4;
static const size_t   UB_FULL         = 5;
static const size_t   UB_DELTA        = 3;
static const uint16_t UB_R_NONE       = 0x0000;
static const uint16_t UB_R_OPEN       = 0xFFFF;
static const uint16_t UB_MC_INVALID   = 1023;
static const int8_t   UB_T_NONE       = -128;
static const float    UB_R_STEPS_PER_DECADE = 65534.0f / 10.0f;

// One stored reading, already quantised (6 B in RTC memory).
struct Rec {
    uint16_t r;          // log code, see header
    uint16_t mc;         // 0.1 %
    int8_t   t;          // 0.5 C
    uint8_t  flags;      // 4 bits used
};

inline uint16_t encode_r(float r_ohm) {
    if (!(r_ohm > 0.0f)) return UB_R_NONE;
    if (r_ohm >= 1.0e12f) return UB_R_OPEN;
    float code = (log10f(r_ohm) - 2.0f) * UB_R_STEPS_PER_DECADE;
    if (code < 1.0f) return 1;
    if (code > 65534.0f) return 65534;
    return (uint16_t)lroundf(code);
}

inline float decode_r(uint16_t code) {
    if (code == UB_R_NONE) return 0.0f;
    if (code == UB_R_OPEN) return INFINITY;
    return powf(10.0f, code / UB_R_STEPS_PER_DECADE + 2.0f);
}

inline uint16_t encode_mc(float mc) {
    if (!(mc >= 0.0f) || mc > 102.2f) return UB_MC_INVALID;
    return (uint16_t)lroundf(mc * 10.0f);
}

inline int8_t encode_t(bool measured, float t_c) {
    if (!measured || !(t_c > -63.6f && t_c < 63.6f)) return UB_T_NONE;
    return (int8_t)lroundf(t_c * 2.0f);
}

inline uint8_t make_flags(bool temp_fallback, bool adc_nonlinear, uint8_t front_end) {
    return (uint8_t)((temp_fallback ? 1 : 0) | (adc_nonlinear ? 2 : 0) | ((front_end & 3) << 2));
}

inline Rec make_rec(float r_ohm, float mc, bool t_measured, float t_c,
                    bool temp_fallback, bool adc_nonlinear, uint8_t front_end) {
    Rec rec;
    rec.r = encode_r(r_ohm);
    rec.mc = encode_mc(mc);
    rec.t = encode_t(t_measured, t_c);
    rec.flags = make_flags(temp_fallback, adc_nonlinear, front_end);
    return rec;
}

inline uint8_t encode_battery(float v) {
    if (!(v > 0.0f)) return 255;
    float c = (v - 2.5f) * 100.0f;
    if (c < 0.0f) return 0;
    if (c > 254.0f) return 254;
    return (uint8_t)lroundf(c);
}

// True when b can follow a as a 3 B delta record.
inline bool delta_fits(const Rec& a, const Rec& b) {
    if (a.flags != b.flags) return false;
    if (a.r == UB_R_NONE || a.r == UB_R_OPEN || b.r == UB_R_NONE || b.r == UB_R_OPEN) return false;
    if (a.mc == UB_MC_INVALID || b.mc == UB_MC_INVALID) return false;
    if ((a.t == UB_T_NONE) != (b.t == UB_T_NONE)) return false;
    long dr = (long)b.r - a.r, dmc = (long)b.mc - a.mc;
    long dt = (a.t == UB_T_NONE) ? 0 : (long)b.t - a.t;
    return dr >= -511 && dr <= 511 && dmc >= -63 && dmc <= 63 && dt >= -31 && dt <= 31;
}

// Encoded size of recs[0..n-1] (oldest first), header included.
inline size_t encoded_size(const Rec* recs, size_t n) {
    if (n == 0) return UB_HEADER;
    size_t s = UB_HEADER + UB_FULL;
    for (size_t i = 1; i < n; i++) s += delta_fits(recs[i - 1], recs[i]) ? UB_DELTA : UB_FULL;
    return s;
}

// Writes the payload; returns its length, or 0 if it does not fit in cap bytes.
inline size_t encode(const Rec* recs, size_t n, uint8_t battery, uint8_t interval_min,
                     uint8_t newest_seq, uint8_t lag, uint8_t* out, size_t cap) {
    if (n == 0 || encoded_size(recs, n) > cap) return 0;
    size_t p = 0;
    out[p++] = battery;
    out[p++] = interval_min;
    out[p++] = newest_seq;
    out[p++] = lag;
    for (size_t i = 0; i < n; i++) {
        const Rec& b = recs[i];
        if (i > 0 && delta_fits(recs[i - 1], b)) {
            const Rec& a = recs[i - 1];
            uint32_t dr = (uint32_t)((long)b.r - a.r) & 0x3FF;
            uint32_t dmc = (uint32_t)((long)b.mc - a.mc) & 0x7F;
            uint32_t dt = (uint32_t)((a.t == UB_T_NONE) ? 0 : ((long)b.t - a.t)) & 0x3F;
            uint32_t v = (dr << 13) | (dmc << 6) | dt;                 // bit 23 = 0
            out[p++] = (uint8_t)(v >> 16);
            out[p++] = (uint8_t)(v >> 8);
            out[p++] = (uint8_t)v;
        } else {
            uint64_t v = (1ULL << 39) | ((uint64_t)b.r << 23) | ((uint64_t)(b.mc & 0x3FF) << 13)
                       | ((uint64_t)(uint8_t)b.t << 5) | ((uint64_t)(b.flags & 0xF) << 1);
            for (int k = 4; k >= 0; k--) out[p++] = (uint8_t)(v >> (8 * k));
        }
    }
    return p;
}

// Most of the newest records (from recs[0..n-1], oldest first) that fit in cap.
inline size_t newest_that_fit(const Rec* recs, size_t n, size_t cap) {
    size_t k = n;
    while (k > 0 && encoded_size(recs + (n - k), k) > cap) k--;
    return k;
}

// Semtech LoRa time on air [ms]: 125 kHz, CR 4/5, 8-symbol preamble, explicit
// header, CRC on, low data rate optimisation at SF11/SF12. len = PHY payload
// (application payload + 13 B LoRaWAN overhead + FOpts).
inline uint32_t airtime_ms(size_t len, uint8_t sf) {
    int ldro = sf >= 11 ? 1 : 0;
    double t_sym = (double)(1UL << sf) / 125e3;
    double num = 8.0 * len - 4.0 * sf + 28 + 16;
    double n = 8 + fmax(ceil(num / (4.0 * (sf - 2 * ldro))) * 5, 0.0);
    return (uint32_t)lround((12.25 + n) * t_sym * 1000.0);
}

// 24 h airtime ledger kept in RTC memory by main.cpp.
static const size_t UB_LEDGER = 48;
struct Ledger {
    uint32_t t[UB_LEDGER];      // seconds, same clock as now
    uint16_t ms[UB_LEDGER];
    uint8_t next;
};

inline uint32_t ledger_used_ms(const Ledger& l, uint32_t now) {
    uint32_t sum = 0;
    for (size_t i = 0; i < UB_LEDGER; i++)
        if (l.ms[i] && now - l.t[i] < 86400UL) sum += l.ms[i];
    return sum;
}

inline bool ledger_allows(const Ledger& l, uint32_t now, uint32_t planned_ms, uint32_t budget_ms) {
    return ledger_used_ms(l, now) + planned_ms <= budget_ms;
}

inline void ledger_add(Ledger& l, uint32_t now, uint32_t ms) {
    l.t[l.next] = now;
    l.ms[l.next] = (uint16_t)(ms > 65535 ? 65535 : ms);
    l.next = (uint8_t)((l.next + 1) % UB_LEDGER);
}

// Shift every entry when the clock jumps (first time sync), so the 24 h
// window keeps counting the same uplinks.
inline void ledger_shift(Ledger& l, int64_t delta_s) {
    for (size_t i = 0; i < UB_LEDGER; i++)
        if (l.ms[i]) l.t[i] = (uint32_t)((int64_t)l.t[i] + delta_s);
}

// Is an uplink due at this wake?
//   unsent      readings not yet sent once
//   per_uplink  readings collected per day uplink interval
//   batch_full  the unsent readings fill an uplink (one more would not fit)
//   clock unknown : every per_uplink readings, around the clock
//   day           : every per_uplink readings, and at the first day wake (the night bundle)
//   night         : only when the batch is full
inline bool uplink_due(bool clock_known, int local_hour, int day_start, int day_end,
                       bool first_day_wake, size_t unsent, size_t per_uplink, bool batch_full) {
    if (unsent == 0) return false;
    if (per_uplink == 0) per_uplink = 1;
    if (!clock_known) return unsent >= per_uplink || batch_full;
    bool day = local_hour >= day_start && local_hour < day_end;
    if (!day) return batch_full;
    return first_day_wake || unsent >= per_uplink || batch_full;
}

// Readings are numbered from 0 since cold boot; reading n sits in
// ring[n % ring_n]. Readings below `sent` went out at least once.
inline const Rec& ring_at(const Rec* ring, size_t ring_n, uint32_t seq) {
    return ring[seq % ring_n];
}

// Oldest reading still held in the ring.
inline uint32_t ring_oldest(size_t ring_n, uint32_t total) {
    return total > ring_n ? total - (uint32_t)ring_n : 0;
}

// True when the unsent readings fill an uplink of cap bytes (one more delta
// record would not fit).
inline bool batch_full(const Rec* ring, size_t ring_n, uint32_t total, uint32_t sent,
                       size_t cap, Rec* scratch) {
    uint32_t from = sent < ring_oldest(ring_n, total) ? ring_oldest(ring_n, total) : sent;
    size_t n = total - from;
    for (size_t i = 0; i < n; i++) scratch[i] = ring_at(ring, ring_n, from + i);
    return n > 0 && encoded_size(scratch, n) + UB_DELTA > cap;
}

struct Pick {
    uint32_t first;     // sequence number of out[0]
    size_t count;       // readings copied to out
    uint32_t sent;      // new value of `sent` once the uplink went out
};

// Choose the readings for one uplink of cap bytes and copy them to out
// (oldest first). If all unsent readings fit, send them all, preceded by up
// to `repeat` already sent ones as far as they fit. If they do not fit (a
// backlog), send the oldest unsent ones that fit and leave the rest.
inline Pick pick_batch(const Rec* ring, size_t ring_n, uint32_t total, uint32_t sent,
                       size_t repeat, size_t cap, Rec* out) {
    Pick p = {0, 0, sent};
    uint32_t oldest = ring_oldest(ring_n, total);
    uint32_t first_unsent = sent < oldest ? oldest : sent;
    if (first_unsent >= total) return p;
    uint32_t from = first_unsent >= oldest + repeat ? first_unsent - (uint32_t)repeat : oldest;
    size_t n = total - from;
    for (size_t i = 0; i < n; i++) out[i] = ring_at(ring, ring_n, from + i);
    size_t k = newest_that_fit(out, n, cap);
    if (k >= total - first_unsent) {
        p.first = total - (uint32_t)k;
        p.count = k;
        p.sent = total;
        if (k < n) for (size_t i = 0; i < k; i++) out[i] = out[n - k + i];
        return p;
    }
    // Backlog: oldest unsent first.
    n = total - first_unsent;
    for (size_t i = 0; i < n; i++) out[i] = ring_at(ring, ring_n, first_unsent + i);
    k = 0;
    while (k < n && encoded_size(out, k + 1) <= cap) k++;
    p.first = first_unsent;
    p.count = k;
    p.sent = first_unsent + (uint32_t)k;
    return p;
}

} // namespace ub

#endif // UPLINK_BATCH_H
