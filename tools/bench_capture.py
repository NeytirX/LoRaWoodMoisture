#!/usr/bin/env python3
"""Record lab readings from the bench build (pio run -e bench) into a CSV.

Per specimen: type its ID and species, connect the node to the screws, and the
script takes the next full reading from the board (the one in progress when you
pressed Enter is skipped, it may have started before the probe was on). Then
unclip the node, clip the reference meter on the same screws, and type its
reading. Never connect both at once: each puts its own voltage on the wood.

Every BENCH line the board prints is also kept in <out>.raw.log, so nothing is
lost if a prompt is answered wrong.

Usage: python bench_capture.py <port> <out.csv> [room_temp_c]
       e.g. python bench_capture.py COM5 readings_2026-12-17.csv
Room temperature is fixed for the session: 21 C unless given as the third argument.
Needs pyserial (pip install pyserial).
"""
import csv
import datetime
import math
import os
import queue
import re
import sys
import threading

import serial

HERE = os.path.dirname(os.path.abspath(__file__))
SPECIES_HEADER = os.path.join(HERE, "..", "include", "wood_species_data.h")
SPECIES_CODES = ["DF", "OAK", "ASH", "WAL", "BEE"]  # same order as species_data[]
FRONT_ENDS = {"0": "divider", "1": "oscillator", "2": "none"}
FIELDS = ["time", "specimen", "species", "m0_label_g", "mass_g", "seq", "firmware", "r_kohm",
          "front_end", "adc_nonlinear", "node_mc", "meter_mc", "meter_setting", "room_temp_c",
          "note"]


def load_species():
    """A and B per species, read from the firmware header so they cannot drift."""
    text = open(SPECIES_HEADER, encoding="utf-8").read()
    pairs = re.findall(r"\{SPECIES_NAME_\d+,\s*([-\d.]+)f,\s*([-\d.]+)f\}", text)
    if len(pairs) != len(SPECIES_CODES):
        sys.exit(f"expected {len(SPECIES_CODES)} species in {SPECIES_HEADER}, found {len(pairs)}")
    return {code: (float(a), float(b)) for code, (a, b) in zip(SPECIES_CODES, pairs)}


def mc_from_r(r_kohm, a, b):
    """M = 10^(A + B log10 R_kOhm), the firmware's species curve, no temperature correction."""
    if r_kohm <= 0:
        return float("nan")
    return 10 ** (a + b * math.log10(r_kohm))


def reader(port, lines, raw_path):
    ser = serial.Serial()
    ser.port = port
    ser.baudrate = 115200
    ser.timeout = 1
    ser.dtr = False  # keeps IO0 high: the board stays in run mode (AGENTS.md)
    ser.rts = False
    ser.open()
    with open(raw_path, "a", encoding="utf-8") as raw:
        while True:
            line = ser.readline().decode("utf-8", errors="replace").strip()
            if line.startswith("BENCH,"):
                stamp = datetime.datetime.now().isoformat(timespec="seconds")
                raw.write(f"{stamp},{line}\n")
                raw.flush()
                lines.put(line)


def ask(prompt, default=""):
    shown = f" [{default}]" if default else ""
    answer = input(f"{prompt}{shown}: ").strip()
    return answer or default


def next_reading(lines):
    """Drop what is queued, skip the reading in progress, return the next one."""
    while not lines.empty():
        lines.get_nowait()
    print("  waiting for a full reading (up to a few minutes on the oscillator)...")
    lines.get()
    return lines.get().split(",")


def main():
    if len(sys.argv) not in (3, 4):
        sys.exit(__doc__)
    port, out_path = sys.argv[1], sys.argv[2]
    room = sys.argv[3] if len(sys.argv) == 4 else "21"
    species = load_species()
    lines = queue.Queue()
    threading.Thread(target=reader, args=(port, lines, out_path + ".raw.log"),
                     daemon=True).start()

    new_file = not os.path.exists(out_path)
    out = open(out_path, "a", newline="", encoding="utf-8")
    writer = csv.DictWriter(out, fieldnames=FIELDS)
    if new_file:
        writer.writeheader()

    specimen, code, m0, mass, setting = "", "", "", "", ""
    last_specimen = ""
    print(f"Room temperature {room} C for every row. Ctrl+C to stop. Blank answer keeps the value in brackets.")
    while True:
        # No default for the ID: an Enter pressed by habit would file this
        # reading under the previous specimen.
        specimen = ""
        while not specimen:
            specimen = ask("\nspecimen ID (typed every time)")
        prefix = specimen.split("-")[0].upper()
        code = ask(f"species {'/'.join(SPECIES_CODES)}",
                   prefix if prefix in species else code).upper()
        if code not in species:
            print(f"  unknown species {code!r}")
            continue
        # Kept only when the same specimen is read again (e.g. moved to the
        # oscillator); a new ID starts blank so no mass carries over by accident.
        if specimen != last_specimen:
            m0, mass = "", ""
        last_specimen = specimen
        m0 = ask("m0 from the bag label (g)", m0)
        mass = ask("mass straight out of the bag (g)", mass)
        input("connect the NODE to the screws, then press Enter")
        f = next_reading(lines)
        _, fw, seq, r_kohm, fe, nonlinear, _, _, _ = f
        node_mc = mc_from_r(float(r_kohm), *species[code])
        print(f"  R = {float(r_kohm):,.1f} kOhm via {FRONT_ENDS.get(fe, fe)}"
              f"{', ADC NONLINEAR' if nonlinear == '1' else ''}; node MC ({code}) = {node_mc:.1f} %")
        meter = ask("unclip the node, read the METER: meter MC %")
        setting = ask("meter material setting", setting)
        note = ask("note (optional)")
        writer.writerow({
            "time": datetime.datetime.now().isoformat(timespec="seconds"),
            "specimen": specimen, "species": code, "m0_label_g": m0, "mass_g": mass,
            "seq": seq, "firmware": fw, "meter_setting": setting,
            "r_kohm": r_kohm, "front_end": FRONT_ENDS.get(fe, fe),
            "adc_nonlinear": nonlinear, "node_mc": f"{node_mc:.2f}",
            "meter_mc": meter, "room_temp_c": room, "note": note,
        })
        out.flush()
        print("  saved")


if __name__ == "__main__":
    try:
        main()
    except (KeyboardInterrupt, EOFError):
        print("\nstopped")
