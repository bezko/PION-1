#!/usr/bin/env python3
"""
Generate the PION/1 TX81Z waveform bank.

The bank holds the eight fixed waveforms of the Yamaha TX81Z, imported from
the CSound f-table definitions in

    https://github.com/jbeuckm/CSound-TX81Z/blob/master/tx81z.csd

That file builds every wave out of a *single* base sine table by quadrant
algebra, and it is that algebra -- not a Yamaha ROM dump -- that is
imported here.  In CSound terms, with S the base sine of length N:

    W1  S                        the base sine
    W2  quadrant mirror of S     sin(t + 3pi/2)+1, sin(t + pi/2)+1,
                                  sin(t - pi/2)-1, sin(t - 3pi/2)-1
    W3  first half of S          sin(t), then silence
    W4  first half of W2         the mirrored sine, then silence
    W5  first half of S at half rate
    W6  first half of W2 at half rate
    W7  |W5|                     rectified
    W8  |W6|                     rectified

W3 to W8 are the *half-length* waves of the TX81Z.  The Yamaha waveform ROM
stores 64 levels per voice and waves 3 to 8 use only 32 of them; the
hardware plays those 32 levels twice per cycle.  The CSound file instead
pads the second half with silence, which is the "csound" variant below.
The "rom" variant repeats the half instead, which is what the hardware
does and what keeps the wave continuous.

Geometry
--------
One cycle is PION1_TX81Z_WAVE_BITS bits long, so the base frequency of the
bank is

    f_base = fs / PION1_TX81Z_WAVE_BITS

At 500 kHz that is 30.5 Hz, which puts the bottom of the MIDI range
(A0 = 27.5 Hz) just inside the table.

Each wave is stored the way PION/1 stores every waveform: as a *bit
stream*.  A first-order delta-sigma modulator turns the continuous
waveform into ones and zeros whose running density tracks the waveform's
amplitude.  The table is therefore the waveform, not a description of it.

The density mapping matches the one gen_sine_table.py uses for the plain
sine, so the TX81Z sine and the existing oscillator sit at the same level:

    density = 0.5 + x / 4        for x in [-1, 1]

Usage:
    python3 tools/gen_tx81z_table.py                 # write src/dsp/tx81z_table.c
    python3 tools/gen_tx81z_table.py --check         # verify only
    python3 tools/gen_tx81z_table.py --variant rom
    python3 tools/gen_tx81z_table.py --out path.c
"""

import argparse
import math
import os
import sys

# ---------------------------------------------------------------------------
# Geometry
# ---------------------------------------------------------------------------

WAVE_BITS = 16384           # bits in one cycle of one wave
QUARTER_BITS = WAVE_BITS // 4
WAVE_WORDS = WAVE_BITS // 32

ACC_SCALE = 1 << 24          # delta-sigma accumulator scale

# The density mapping: x in [-1, 1] becomes 0.5 + x/4.
DENSITY_BIAS = 0.5
DENSITY_GAIN = 0.25

# Reconstruction window used by the checks.
RECON_WIN = 64

# The reconstruction may not differ from the ideal density by more than
# this.  The window itself has a resolution of 1/64 = 0.0156, so this is
# about three quantisation steps.
RECON_LIMIT = 0.05


# ---------------------------------------------------------------------------
# The CSound wave algebra
# ---------------------------------------------------------------------------

def base_sine(n):
    """The base table: one cycle of a sine, `n` points."""
    return [math.sin(2.0 * math.pi * i / n) for i in range(n)]


def wave_w2(s, n):
    """GEN_W2: the sine with its quadrants mirrored and inverted.

    The CSound opcode reads the base table at a rotating offset and adds or
    subtracts one, which turns the sine into a waveform that starts at full
    scale, dips, holds, and comes back.
    """
    q = n // 4
    out = [0.0] * n
    for i in range(n):
        if i < q:
            out[i] = s[i + 3 * q] + 1.0
        elif i < 2 * q:
            out[i] = s[i + q] + 1.0
        elif i < 3 * q:
            out[i] = s[i - q] - 1.0
        else:
            out[i] = s[i - 3 * q] - 1.0
    return out


def first_half(s):
    """GEN_W3 / GEN_W4: the first half of the source table."""
    return s[:len(s) // 2]


def decimate_two(s):
    """GEN_W5 / GEN_W6: every other point of the source table."""
    return s[::2]


def absolute(s):
    """GEN_W7 / GEN_W8: the absolute value of the source table."""
    return [abs(v) for v in s]


def build_waves(n, variant):
    """Build the eight waves as continuous waveforms of `n` points each.

    `variant` is "csound" (the second half of the half-length waves is
    silence, as in the CSound file) or "rom" (the half repeats, as the
    Yamaha hardware does).
    """
    s = base_sine(n)
    w2 = wave_w2(s, n)

    waves = [
        ("SINE",       "sine",                        s),
        ("MIRROR",     "sine, quadrants mirrored",    w2),
        ("HUMP",       "half sine",                   first_half(s)),
        ("HUMPMIRROR", "half of the mirrored sine",   first_half(w2)),
        ("SLOWSINE",   "sine at half rate",           decimate_two(s)),
        ("SLOWMIRROR", "mirrored sine at half rate", decimate_two(w2)),
        ("RECT",       "rectified sine at half rate", absolute(decimate_two(s))),
        ("RECTMIRROR", "rectified mirrored sine",    absolute(decimate_two(w2))),
    ]

    out = []
    for name, desc, pts in waves:
        if len(pts) == n // 2:
            if variant == "rom":
                # The hardware plays the 32 levels twice per cycle.
                pts = pts + pts
            else:
                # The CSound file pads the second half with silence.
                pts = pts + [0.0] * (n // 2)
        assert len(pts) == n, (name, len(pts))
        out.append((name, desc, pts))
    return out


# ---------------------------------------------------------------------------
# Turning a waveform into a bit stream
# ---------------------------------------------------------------------------

def dc_remove_normalise(wave):
    """Remove the DC offset and scale to +/-1.

    A 1-bit stream carries no DC offset: the density of ones *is* the
    amplitude, so a wave that sits high would simply be a louder wave.
    Subtracting the mean makes every wave in the bank sit at density 0.5
    when silent, which is what lets them be mixed against each other.
    """
    mean = sum(wave) / len(wave)
    centred = [v - mean for v in wave]
    peak = max(abs(v) for v in centred)
    if peak == 0.0:
        return centred
    return [v / peak for v in centred]


def density_target(wave):
    """The density the bit stream should have, point by point."""
    return [DENSITY_BIAS + DENSITY_GAIN * v for v in wave]


def dsm_bits(density):
    """First-order delta-sigma modulation of a density sequence.

    The accumulator carries the quantisation error forward, so the long-run
    average of the output bits equals the long-run average of the density,
    and the density follows the waveform point by point.
    """
    acc = 0
    bits = []
    prev = 0
    for d in density:
        acc += int(round(d * ACC_SCALE)) - prev * ACC_SCALE
        b = 1 if acc >= 0 else 0
        bits.append(b)
        prev = b
    return bits


def density(bits, start, length):
    """Mean density of `length` bits starting at `start`, wrapping."""
    n = len(bits)
    total = 0
    for k in range(length):
        total += bits[(start + k) % n]
    return total / length


def check_wave(bits, target):
    """Measure how well the bit stream reproduces the intended density.

    Returns (max_error, mean_density).  The reconstruction is a sliding
    window average of the bits, which is what the analog front end sees.
    """
    n = len(bits)
    half = RECON_WIN // 2
    err = 0.0
    for i in range(n):
        r = density(bits, i - half, RECON_WIN)
        d = abs(r - target[i])
        if d > err:
            err = d
    return err, sum(bits) / n


# ---------------------------------------------------------------------------
# C output
# ---------------------------------------------------------------------------

def pack_words(bits):
    """Pack an LSB-first bit list into 32-bit words (bit 0 == earliest)."""
    words = []
    for i in range(0, len(bits), 32):
        chunk = bits[i:i + 32]
        w = 0
        for k, b in enumerate(chunk):
            if b:
                w |= 1 << k
        words.append(w)
    return words


def c_array(words, per_line=4, indent="    "):
    out = []
    for i in range(0, len(words), per_line):
        row = ", ".join("0x%08xu" % w for w in words[i:i + per_line])
        out.append(indent + row + ",")
    return "\n".join(out)


def emit_c(all_words, names, variant):
    lines = []
    lines.append("/*")
    lines.append(" * PION/1 -- TX81Z waveform bank.   GENERATED FILE, DO NOT EDIT.")
    lines.append(" *")
    lines.append(" * Regenerate with:  python3 tools/gen_tx81z_table.py")
    lines.append(" *")
    lines.append(" * The eight fixed waveforms of the Yamaha TX81Z, imported from the")
    lines.append(" * CSound f-table definitions in")
    lines.append(" *")
    lines.append(" *     https://github.com/jbeuckm/CSound-TX81Z/blob/master/tx81z.csd")
    lines.append(" *")
    lines.append(" * Every wave is stored as a bit stream, %d bits long, LSB-first:" % WAVE_BITS)
    lines.append(" * bit 0 of each word is the EARLIEST sample, matching the PIO")
    lines.append(" * shift direction used everywhere else in the project.")
    lines.append(" *")
    lines.append(" * A cycle is %d bits, so the base frequency of the bank is" % WAVE_BITS)
    lines.append(" * fs / %d = %.2f Hz at fs = 500 kHz." % (WAVE_BITS, 500000.0 / WAVE_BITS))
    lines.append(" *")
    if variant == "rom":
        lines.append(" * The half-length waves repeat twice per cycle, as the Yamaha")
        lines.append(" * hardware does.")
    else:
        lines.append(" * The half-length waves are padded with silence in the second")
        lines.append(" * half of the cycle, as in the CSound file.")
    lines.append(" *")
    lines.append(" * The waves are:")
    lines.append(" *")
    for i, (name, desc) in enumerate(names):
        lines.append(" *   %d  %-11s %s" % (i, name, desc))
    lines.append(" */")
    lines.append('#include "tx81z_table.h"')
    lines.append("")
    lines.append("const uint32_t pion1_tx81z_waves[PION1_TX81Z_N_WAVES][PION1_TX81Z_WAVE_WORDS] = {")
    for i, words in enumerate(all_words):
        lines.append("    /* %d: %s */" % (i, names[i][0]))
        lines.append("    {")
        lines.append(c_array(words))
        lines.append("    },")
    lines.append("};")
    lines.append("")
    return "\n".join(lines)


# ---------------------------------------------------------------------------
# Main
# ---------------------------------------------------------------------------

def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    here = os.path.dirname(os.path.abspath(__file__))
    default_out = os.path.join(here, os.pardir, "src", "dsp", "tx81z_table.c")
    ap.add_argument("--out", default=os.path.normpath(default_out),
                    help="path of the C file to write")
    ap.add_argument("--check", action="store_true",
                    help="only run the checks, do not write the file")
    ap.add_argument("--variant", choices=("csound", "rom"), default="csound",
                    help="how the half-length waves 3..8 end their cycle")
    ap.add_argument("--quiet", action="store_true")
    args = ap.parse_args()

    waves = build_waves(WAVE_BITS, args.variant)

    ok = True
    all_words = []
    names = []

    for name, desc, wave in waves:
        names.append((name, desc))

        centred = dc_remove_normalise(wave)
        target = density_target(centred)
        bits = dsm_bits(target)
        err, mean = check_wave(bits, target)

        if not args.quiet:
            print("%-11s %-34s mean %.4f  recon err %.4f" %
                  (name, desc, mean, err))

        if err > RECON_LIMIT:
            print("   FAIL: reconstruction error above %.3f" % RECON_LIMIT)
            ok = False
        if abs(mean - 0.5) > 0.002:
            print("   FAIL: mean density %.4f is not 0.5" % mean)
            ok = False

        all_words.append(pack_words(bits))

    if not args.quiet:
        print()
        print("wave bank: %d waves x %d bits = %d bytes" %
              (len(waves), WAVE_BITS, len(waves) * WAVE_BITS // 8))
        print("base frequency: %.2f Hz" % (500000.0 / WAVE_BITS))

    if not ok:
        print()
        print("FAIL")
        return 1

    if not args.quiet:
        print()
        print("PASS")

    if args.check:
        return 0

    src = emit_c(all_words, names, args.variant)
    with open(args.out, "w") as f:
        f.write(src)
    if not args.quiet:
        print("wrote %s" % args.out)
    return 0


if __name__ == "__main__":
    sys.exit(main())
