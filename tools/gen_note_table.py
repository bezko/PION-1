#!/usr/bin/env python3
"""Generate src/synth_table.c: the MIDI note -> phase increment table.

One cycle of a 32-bit phase accumulator is 2^32, the bit rate is 500 kHz,
so note n needs

    step(n) = round(440 * 2^((n - 69) / 12) * 2^32 / 500000)

per output bit.  Usage:

    python3 tools/gen_note_table.py > src/synth_table.c
"""

import math

BIT_RATE = 500000.0
PHASE_CYCLES = 4294967296.0


def step(note):
    hz = 440.0 * 2.0 ** ((note - 69) / 12.0)
    return int(round(hz * PHASE_CYCLES / BIT_RATE))


def main():
    print("/*")
    print(" * PION/1 -- MIDI note table.   GENERATED FILE, DO NOT EDIT.")
    print(" *")
    print(" * Regenerate with:  python3 tools/gen_note_table.py > src/synth_table.c")
    print(" *")
    print(" * Phase increment per bit at the 500 kHz bit rate, for a 32-bit phase")
    print(" * accumulator where one cycle is 2^32:")
    print(" *")
    print(" *     step(n) = round(440 * 2^((n - 69) / 12) * 2^32 / 500000)")
    print(" *")
    print(" * Index 0 is MIDI note 0 (8.18 Hz), index 127 is 12543.85 Hz.  A")
    print(" * transposed note is clamped to this range before the lookup.")
    print(" */")
    print('#include "synth.h"')
    print()
    print("const uint32_t pion1_note_step[128] = {")
    for base in range(0, 128, 4):
        row = ", ".join("%uu" % step(n) for n in range(base, base + 4))
        print("    %s," % row)
    print("};")


if __name__ == "__main__":
    main()
