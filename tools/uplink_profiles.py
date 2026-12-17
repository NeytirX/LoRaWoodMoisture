#!/usr/bin/env python3
"""Compute the uplink profiles in docs/uplink_profiles.md.

For each EU868 spreading factor (SF7..SF12, 125 kHz) this picks three
profiles under the same rules and prints them as Markdown tables:

  max       readings every 15 min, loss protection if it fits, freshest data
  balanced  readings every 30 min, an uplink every 2 h by day, loss protection
  saver     readings every 30 min, the fewest uplinks (day data at most 4 h old)

Rules shared by all profiles (see the doc for why):
  - day 07:00-20:00 local, one uplink per day interval; the night's readings
    are bundled into uplinks at 07:00
  - "repeat" means every day uplink also carries the previous uplink's readings
  - payload: 3 B header, 5 B first reading, 3 B per following reading (deltas)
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
HEADER, FIRST, DELTA = 3, 5, 3
DAY_MIN, NIGHT_MIN = 13 * 60, 11 * 60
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


def evaluate(sf, reading_min, uplink_min, repeat):
    cap = capacity(sf)
    new = uplink_min // reading_min
    per_day_uplink = 2 * new if repeat else new
    if per_day_uplink > cap:
        return None
    day_uplinks = math.ceil(DAY_MIN / uplink_min)
    night = NIGHT_MIN // reading_min
    night_uplinks = []
    while night > 0:
        night_uplinks.append(min(cap, night))
        night -= night_uplinks[-1]
    loads = [per_day_uplink] * day_uplinks + night_uplinks
    air = sum(airtime_s(size_b(n), sf) for n in loads)
    return {
        "sf": sf, "reading": reading_min, "uplink": uplink_min, "repeat": repeat,
        "readings": 24 * 60 // reading_min, "uplinks": len(loads),
        "morning": len(night_uplinks), "air": air,
        "awake": air + RX_AWAKE_S * len(loads), "max_b": max(size_b(n) for n in loads),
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


if __name__ == "__main__":
    main()
