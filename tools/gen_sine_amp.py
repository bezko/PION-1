#!/usr/bin/env python3
"""
Generate the PION/1 *amplitude* sine table.

The PION/1 output is one bit at 500 kHz.  A 1-bit stream carries its
amplitude in the density of ones, but a stored 1-bit waveform cannot simply
be replayed at a variable rate: the quantisation noise that a delta-sigma
modulator pushed above the audio band gets scaled by the playback rate and
aliases straight back into it.  That is what made the old wavetable
oscillator sound like noise instead of a note.

So the oscillator now runs in the amplitude domain -- a signed sine table
indexed by a 32-bit phase accumulator -- and a delta-sigma modulator at the
output rate turns the summed voices into the 1-bit stream (see
src/dsp/dac.c).  The modulator's noise shaping then stays where it belongs,
above the audio band, for every pitch.

Geometry
--------
  1024 entries, full cycle, Q15: -32767 .. +32767
  index = phase >> 22   (32-bit phase, one cycle = 2^32)

Usage:
    python3 tools/gen_sine_amp.py            # write src/dsp/sine_amp.c
    python3 tools/gen_sine_amp.py --check    # verify the file is current
"""

import argparse
import math
import os
import sys

ENTRIES = 1024
FULL_SCALE = 32767


def table():
    """Q15 sine, one full cycle, no DC, no rounding below -32767."""
    out = []
    for i in range(ENTRIES):
        v = int(round(math.sin(2.0 * math.pi * i / ENTRIES) * FULL_SCALE))
        # Keep the range symmetric: the multiply in the voice needs
        # |amp| * 65535 to stay inside int32.
        out.append(max(-FULL_SCALE, min(FULL_SCALE, v)))
    return out


HEADER = """/*
 * PION/1 -- amplitude sine table.   GENERATED FILE, DO NOT EDIT.
 *
 * Regenerate with:  python3 tools/gen_sine_amp.py
 *
 * One full cycle, 1024 entries, Q15 (-32767 .. +32767).
 * Index with `phase >> 22`; `phase` is a 32-bit accumulator where one
 * cycle is 2^32.
 */
#ifndef PION1_SINE_AMP_H
#define PION1_SINE_AMP_H

#include <stdint.h>

#define PION1_SINE_AMP_BITS   1024u
#define PION1_SINE_AMP_SHIFT  22u
#define PION1_SINE_AMP_MASK   (PION1_SINE_AMP_BITS - 1u)
#define PION1_SINE_AMP_FULL   32767

extern const int16_t pion1_sine_amp[PION1_SINE_AMP_BITS];

/* Signed amplitude for a 32-bit phase, Q15. */
static inline int32_t pion1_sine_amp_at(uint32_t phase)
{
    return (int32_t)pion1_sine_amp[phase >> PION1_SINE_AMP_SHIFT];
}

#endif /* PION1_SINE_AMP_H */
"""


def render_source(vals):
    lines = []
    for i in range(0, len(vals), 8):
        chunk = ", ".join("%6d" % v for v in vals[i:i + 8])
        lines.append("    " + chunk + ",")
    return """/*
 * PION/1 -- amplitude sine table.   GENERATED FILE, DO NOT EDIT.
 *
 * Regenerate with:  python3 tools/gen_sine_amp.py
 *
 * One full cycle, 1024 entries, Q15, sine(2*pi*i/1024).
 */
#include "sine_amp.h"

#include "ramfunc.h"

/* In RAM on the firmware: it is read twice per voice per output bit. */
const int16_t PION1_RAMDATA(pion1_sine_amp)[PION1_SINE_AMP_BITS] = {
%s
};

_Static_assert(sizeof(pion1_sine_amp) == PION1_SINE_AMP_BITS * 2,
               "sine table must be 16-bit");
""" % "\n".join(lines)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--out", default=None)
    ap.add_argument("--check", action="store_true")
    args = ap.parse_args()

    root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    hdr_path = os.path.join(root, "src", "dsp", "sine_amp.h")
    src_path = args.out or os.path.join(root, "src", "dsp", "sine_amp.c")

    want_src = render_source(table())
    want_hdr = HEADER

    if args.check:
        ok = True
        for path, want in ((src_path, want_src), (hdr_path, want_hdr)):
            try:
                with open(path, "r") as f:
                    have = f.read()
            except OSError:
                print("missing %s" % path, file=sys.stderr)
                ok = False
                continue
            if have != want:
                print("%s is stale" % path, file=sys.stderr)
                ok = False
        return 0 if ok else 1

    with open(hdr_path, "w") as f:
        f.write(want_hdr)
    with open(src_path, "w") as f:
        f.write(want_src)
    print("wrote %s and %s (%d entries)" % (hdr_path, src_path, ENTRIES))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
