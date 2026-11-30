#!/usr/bin/env python3
"""
Measure a rendered PION/1 bit stream.

`tools/dump_bits.c` renders a synth note to a file of one byte per bit at
the 500 kHz bit rate.  This script reconstructs it and reports the numbers
that say whether the instrument is making a *note* or just noise:

    fundamental     share of the total power (0-20 kHz) in the note
    SNR             fundamental vs everything else, in dB
    octave bands    where the leftover noise actually sits

Two reconstruction filters are modelled:

    --filter ideal   a 20 kHz windowed-sinc low-pass (the ceiling)
    --filter rc      two RC poles at 16 kHz (the stage in docs/HARDWARE.md)

A second-order delta-sigma output stage puts its noise *above* the audio
band, so the `rc` figure is dominated by how steep the reconstruction filter
is, not by the modulator.  Both are reported so the difference is visible.

Usage:
    tests/build/dump_bits 400000 synth.bits 69
    python3 tools/analyse_stream.py synth.bits [--filter both|ideal|rc]
"""

import argparse
import sys

import numpy as np

FS_HZ = 500000.0
OUT_HZ = 44100.0
BANDS = [0, 200, 400, 800, 1600, 3200, 6400, 12800, 20000]


def load(path):
    bits = np.fromfile(path, dtype=np.uint8)
    return bits.astype(np.float64) * 2.0 - 1.0


def ideal_lp(y, fc=20000.0, taps=1023):
    n = np.arange(taps) - (taps - 1) / 2.0
    h = np.sinc(2.0 * fc / FS_HZ * n) * np.hamming(taps)
    return np.convolve(y, h / h.sum(), mode="same")


def rc_lp(y, fc=16000.0, poles=2):
    a = np.exp(-2.0 * np.pi * fc / FS_HZ)
    out = y.copy()
    for _ in range(poles):
        z = 0.0
        buf = np.empty_like(out)
        for i in range(len(out)):
            z = a * z + (1.0 - a) * out[i]
            buf[i] = z
        out = buf
    return out


def decimate(y):
    step = FS_HZ / OUT_HZ
    return y[(np.arange(int(len(y) / step)) * step).astype(int)]


def report(bits, flt, name, at):
    y = decimate(flt(bits))
    sr = OUT_HZ
    seg = y[int(at[0] * sr):int(at[1] * sr)]
    if len(seg) < 256:
        print("  window too short")
        return
    S = np.abs(np.fft.rfft(seg * np.hanning(len(seg)))) ** 2
    f = np.fft.rfftfreq(len(seg), 1.0 / sr)
    k = int(np.argmax(S * (f < 2000.0)))
    f0 = f[k]
    fund = (f > f0 - 10.0) & (f < f0 + 10.0)
    tot = S[(f > 20.0) & (f < 20000.0)].sum()
    if tot <= 0.0:
        print("  no signal")
        return
    snr = 10.0 * np.log10(max(S[fund].sum(), 1e-30) / max(tot - S[fund].sum(), 1e-30))
    prof = " ".join(
        "%d-%d:%+.0f" % (a, b, 10.0 * np.log10(max(S[(f >= a) & (f < b)].sum(), 1e-30) / tot))
        for a, b in zip(BANDS[:-1], BANDS[1:])
    )
    print("  %-18s f0=%6.1f Hz  fundamental %+6.1f dB  SNR %+6.1f dB" %
          (name, f0, 10.0 * np.log10(S[fund].sum() / tot), snr))
    print("                     bands dB: %s" % prof)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("bits")
    ap.add_argument("--filter", default="both", choices=["both", "ideal", "rc"])
    ap.add_argument("--window", default="0.62,0.92",
                    help="start,end seconds of the segment to measure")
    args = ap.parse_args()

    at = tuple(float(v) for v in args.window.split(","))
    bits = load(args.bits)
    if len(bits) == 0:
        print("empty stream", file=sys.stderr)
        return 1
    print("%s: %d bits, %.2f s at %.0f Hz" % (args.bits, len(bits),
                                              len(bits) / FS_HZ, FS_HZ))
    for name, flt in (("ideal 20 kHz", ideal_lp), ("2-pole RC 16k", rc_lp)):
        if args.filter in ("both", "ideal" if flt is ideal_lp else "rc"):
            report(bits, flt, name, at)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
