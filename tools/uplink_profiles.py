#!/usr/bin/env python3
"""Compute the uplink profiles in docs/uplink_profiles.md.

For each EU868 spreading factor (SF7..SF12, 125 kHz) this picks three
profiles under the same rules and prints them as Markdown tables:

  max       readings every 15 min, loss protection if it fits, freshest data
  balanced  readings every 30 min, an uplink every 2 h by day, loss protection
  saver     readings every 30 min, the fewest uplinks (day data at most 4 h old)

Rules shared by all profiles (see the doc for why):
  - day 07:00-20:00 local: an uplink when a day interval's readings are
    collected, and at the first day wake (the rest of the night)
  - night: an uplink only when a full one has collected
  - "repeat": each uplink also carries up to one day interval's worth of
    already sent readings, as far as they fit
  - payload: 4 B header, 5 B first reading, 3 B per following reading (deltas)
  - 3 B of each uplink kept free for MAC commands (FOpts)
  - airtime budget 25 s a day (TTN fair use allows 30 s)

Run: python3 tools/uplink_profiles.py [budget_s]   (default 25)
Standard library only. Airtime is the Semtech LoRa formula, not a measurement.
"""
import math
import sys

BUDGET_S = float(sys.argv[1]) if len(sys.argv) > 1 else 25.0   # FAIR_USE_AIRTIME_MS_PER_DAY
LORAWAN_OVERHEAD = 13       # MHDR, DevAddr, FCtrl, FCnt, FPort, MIC
FOPTS_RESERVE = 3           # room left for MAC answers in each uplink
HEADER, FIRST, DELTA = 4, 5, 3
DAY_START, DAY_END = 7, 20
RX_AWAKE_S = 6.0            # measured once at SF12 (2026-11-25): 8 s awake per uplink, 2 s of it TX

# EU868 at 125 kHz: SF -> (DR, max application payload from RadioLib's band
# table, typical demodulation SNR floor in dB from Semtech's LoRa docs)
SF_TABLE = {
    12: (0, 51, -20.0), 11: (1, 51, -17.5), 10: (2, 51, -15.0),
    9: (3, 115, -12.5), 8: (4, 242, -10.0), 7: (5, 242, -7.5),
}


def airtime_s(payload_b, sf):
    """Semtech time-on-air, 125 kHz, CR 4/5, 8-symbol preamble, explicit header, CRC on."""
    ldro = 1 if sf >= 11 else 0
    t_sym = 2 ** sf / 125e3
    n = 8 + max(math.ceil((8 * (payload_b + LORAWAN_OVERHEAD) - 4 * sf + 28 + 16)
                          / (4 * (sf - 2 * ldro))) * 5, 0)
    return (12.25 + n) * t_sym


def size_b(readings):
    return HEADER + FIRST + DELTA * (readings - 1)


def capacity(sf):
    limit = SF_TABLE[sf][1] - FOPTS_RESERVE
    return (limit - HEADER - FIRST) // DELTA + 1


def fit(n, cap):
    """Most readings that fit cap readings worth of payload (all deltas)."""
    return min(n, cap)


def simulate(sf, reading_min, uplink_min, repeat):
    """Run the firmware's rules (src/main.cpp, include/uplink_batch.h) for two
    days with the clock synced; report the second day. Every reading is
    assumed to encode as a delta after the first (3 B)."""
    cap = capacity(sf)
    per = max(1, uplink_min // reading_min)
    rep = per if repeat else 0
    total = sent = 0
    day_done = -1
    loads = []
    for k in range(2 * 24 * 60 // reading_min):
        t = k * reading_min
        day_idx, hour = t // 1440, (t % 1440) // 60
        total += 1
        unsent = total - sent
        full = size_b(unsent) + DELTA > SF_TABLE[sf][1] - FOPTS_RESERVE
        is_day = DAY_START <= hour < DAY_END
        first_day_wake = is_day and day_done != day_idx
        due = (first_day_wake or unsent >= per or full) if is_day else full
        if not due:
            continue
        if fit(unsent, cap) == unsent:
            n = fit(unsent + min(rep, sent), cap)
            sent = total
        else:
            n = cap
            sent += cap
        if is_day:
            day_done = day_idx
        if day_idx == 1:
            loads.append((hour, n))
    return loads


def evaluate(sf, reading_min, uplink_min, repeat):
    loads = simulate(sf, reading_min, uplink_min, repeat)
    air = sum(airtime_s(size_b(n), sf) for _, n in loads)
    night = sum(1 for h, _ in loads if not DAY_START <= h < DAY_END or h == DAY_START)
    return {
        "sf": sf, "reading": reading_min, "uplink": uplink_min, "repeat": repeat,
        "readings": 24 * 60 // reading_min, "uplinks": len(loads),
        "morning": night, "air": air,
        "awake": air + RX_AWAKE_S * len(loads), "max_b": max(size_b(n) for _, n in loads),
    }


def pick(sf, mode):
    # Loss protection first, then the shortest reading interval, then the
    # freshest data (max) or the fewest uplinks (saver).
    readings = (15, 20, 30) if mode == "max" else (30,)
    uplinks = {"max": (30, 60, 90, 120), "balanced": (120,),
               "saver": (240, 180, 120)}[mode]
    for repeat in (True, False):
        for r in readings:
            for u in uplinks:
                if u % r:
                    continue
                e = evaluate(sf, r, u, repeat)
                if e and e["air"] <= BUDGET_S:
                    return e
    return None


def row(name, e):
    if e is None:
        return f"| {name} | does not fit in {BUDGET_S:.0f} s/day | | | | | | | |"
    return (f"| {name} | {e['reading']} min | {e['uplink']} min | "
            f"{'yes' if e['repeat'] else 'no'} | {e['readings']} | {e['uplinks']} "
            f"({e['morning']} for the night) | {e['air']:.1f} s | {e['awake']:.0f} s | {e['max_b']} B |")


def main():
    print(f"Airtime budget {BUDGET_S:.0f} s/day. Awake = TX airtime + {RX_AWAKE_S:.0f} s "
          f"of receive windows per uplink.\n")
    print("| SF | DR | SNR floor | Max payload | Readings per uplink | 28 B uplink |")
    print("|----|----|-----------|-------------|---------------------|-------------|")
    for sf, (dr, maxp, snr) in SF_TABLE.items():
        print(f"| SF{sf} | DR{dr} | {snr:.1f} dB | {maxp} B | {capacity(sf)} | "
              f"{airtime_s(28, sf) * 1000:.0f} ms |")
    print()
    print("| Profile | Reading every | Day uplink every | Repeat | Readings/day | "
          "Uplinks/day | Airtime/day | Radio awake/day | Largest uplink |")
    print("|---------|---------------|------------------|--------|--------------|"
          "-------------|-------------|-----------------|----------------|")
    for sf in SF_TABLE:
        for mode in ("max", "balanced", "saver"):
            print(row(f"SF{sf} {mode}", pick(sf, mode)))
    print("\n### Templates for include/config.h\n")
    for sf in SF_TABLE:
        for mode in ("max", "balanced", "saver"):
            e = pick(sf, mode)
            if e is None:
                continue
            print(f"**SF{sf} {mode}**\n")
            print("```c")
            print(f"#define LORAWAN_UPLINK_DATARATE        {SF_TABLE[sf][0]}")
            print(f"#define READING_INTERVAL_MIN           {e['reading']}")
            print(f"#define DAY_UPLINK_INTERVAL_MIN        {e['uplink']}")
            print(f"#define UPLINK_REPEAT                  {1 if e['repeat'] else 0}")
            print("```\n")


if __name__ == "__main__":
    main()
