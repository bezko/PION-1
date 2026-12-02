#!/usr/bin/env python3
"""Generate src/synth_table.c: the MIDI note -> phase increment table.

One cycle of a 32-bit phase accumulator is 2^32, the bit rate is 500 kHz,
so note n needs

    step(n) = round(440 * 2^((n - 69) / 12) * 2^32 / 500000)

per output bit.  Usage:

    python3 tools/gen_note_table.py            # write src/synth_table.c
    python3 tools/gen_note_table.py --check    # verify the file is current
"""

import argparse
import os
import sys

BIT_RATE = 500000.0
PHASE_CYCLES = 4294967296.0


def step(note):
    hz = 440.0 * 2.0 ** ((note - 69) / 12.0)
    return int(round(hz * PHASE_CYCLES / BIT_RATE))


def render_source():
    lines = [
        "/*",
        " * PION/1 -- MIDI note table.   GENERATED FILE, DO NOT EDIT.",
        " *",
        " * Regenerate with:  python3 tools/gen_note_table.py",
        " *",
        " * Phase increment per bit at the 500 kHz bit rate, for a 32-bit phase",
        " * accumulator where one cycle is 2^32:",
        " *",
        " *     step(n) = round(440 * 2^((n - 69) / 12) * 2^32 / 500000)",
        " *",
        " * Index 0 is MIDI note 0 (8.18 Hz), index 127 is 12543.85 Hz.  A",
        " * transposed note is clamped to this range before the lookup.",
        " */",
        '#include "synth.h"',
        "",
        "const uint32_t pion1_note_step[128] = {",
    ]
    for base in range(0, 128, 4):
        row = ", ".join("%uu" % step(n) for n in range(base, base + 4))
        lines.append("    %s," % row)
    lines.append("};")
    return "\n".join(lines) + "\n"


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--out", default=None)
    ap.add_argument("--check", action="store_true")
    args = ap.parse_args()

    root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    path = args.out or os.path.join(root, "src", "synth_table.c")
    want = render_source()

    if args.check:
        try:
            with open(path, "r") as f:
                have = f.read()
        except OSError:
            print("missing %s" % path, file=sys.stderr)
            return 1
        if have != want:
            print("%s is stale" % path, file=sys.stderr)
            return 1
        return 0

    with open(path, "w") as f:
        f.write(want)
    print("wrote %s (128 entries)" % path)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
