#!/usr/bin/env python3
"""Loop "Twinkle Twinkle Little Star" as raw MIDI notes to PION/1.

Writes note on/off bytes straight to the USB CDC port, like send_notes.py,
but with the real rhythm (quarter notes, half note at each phrase end) and
an endless loop until Ctrl-C.  On the way out it sends all-notes-off so the
board never keeps sounding.

    ./twinkle.py                          # loop forever at 0.4 s per beat
    ./twinkle.py --beat 0.5 --loops 3     # three verses, slower
    ./twinkle.py --transpose 42           # piezo preset: up to ~3-5 kHz
    ./twinkle.py --dry-run                # print the schedule, no port

Tip: the firmware's default envelope is "slow" (250 ms attack, ~1.5 s
release), which blurs fast notes together.  Press 'e' on the console until
it says "pluck" for a crisp rendition.
"""

import argparse
import sys
import termios
import time
import tty

NOTE_ON = 0x90
NOTE_OFF = 0x80
CC = 0xB0
ALL_SOUND_OFF = 120
ALL_NOTES_OFF = 123

# (MIDI pitch, beats): quarter = 1, the phrase-end half note = 2.  C4 = 60.
A = [(60, 1), (60, 1), (67, 1), (67, 1), (69, 1), (69, 1), (67, 2)]   # C C G G A A G-
A2 = [(65, 1), (65, 1), (64, 1), (64, 1), (62, 1), (62, 1), (60, 2)]  # F F E E D D C-
B = [(67, 1), (67, 1), (65, 1), (65, 1), (64, 1), (64, 1), (62, 2)]   # G G F F E E D-
PHRASES = [("A", A), ("A'", A2), ("B", B), ("B'", B), ("A", A), ("A'", A2)]


def note_name(n):
    names = ["C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B"]
    return "%s%d" % (names[n % 12], n // 12 - 1)


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("port", nargs="?", default="/dev/ttyACM0")
    ap.add_argument("--beat", type=float, default=0.4,
                    help="seconds per quarter note (default 0.4)")
    ap.add_argument("--loops", type=int, default=0,
                    help="verses to play, 0 = forever (default 0)")
    ap.add_argument("--transpose", type=int, default=0,
                    help="semitones added to every pitch (42 = piezo preset)")
    ap.add_argument("--gap", type=float, default=0.04,
                    help="articulation silence between notes (default 0.04)")
    ap.add_argument("--phrase-gap", type=float, default=0.25,
                    help="extra silence between phrases (default 0.25)")
    ap.add_argument("--channel", type=int, default=0, help="MIDI channel 0-15")
    ap.add_argument("--velocity", type=int, default=100,
                    help="velocity byte sent (firmware ignores it)")
    ap.add_argument("--dry-run", action="store_true",
                    help="print the schedule without opening the port")
    args = ap.parse_args()

    ch = args.channel & 0x0F
    velocity = max(1, min(127, args.velocity))
    beat = max(0.05, args.beat)
    gap = max(0.0, min(args.gap, beat * 0.5))

    verse_beats = sum(b for _, phr in PHRASES for _, b in phr)
    verse_s = verse_beats * beat + len(PHRASES) * args.phrase_gap
    print("twinkle: %d phrases, %d beats/verse, ~%.1f s/verse, transpose %+d"
          % (len(PHRASES), verse_beats, verse_s, args.transpose))

    if args.dry_run:
        t = 0.0
        for name, phr in PHRASES:
            for pitch, beats in phr:
                p = max(0, min(127, pitch + args.transpose))
                hold = beats * beat - gap
                print("  %6.2f s  %-3s %-4s (%3d)  %.2f s"
                      % (t, name, note_name(p), p, hold))
                t += beats * beat
            t += args.phrase_gap
        return 0

    def play(port):
        loop = 0
        while args.loops == 0 or loop < args.loops:
            loop += 1
            print("loop %d%s" % (loop, "" if args.loops == 0
                                 else "/%d" % args.loops), flush=True)
            for _, phr in PHRASES:
                for pitch, beats in phr:
                    p = max(0, min(127, pitch + args.transpose))
                    port.write(bytes([NOTE_ON | ch, p, velocity]))
                    time.sleep(beats * beat - gap)
                    port.write(bytes([NOTE_OFF | ch, p, 0]))
                    time.sleep(gap)
                time.sleep(args.phrase_gap)

    with open(args.port, "wb", buffering=0) as port:
        # Raw mode: with ECHO on, the tty feeds the firmware's own banner
        # back into the RP2040 and its letters parse as console keys.
        try:
            tty.setraw(port.fileno(), when=termios.TCSANOW)
        except termios.error:
            pass
        try:
            play(port)
        except KeyboardInterrupt:
            print("\nstopping")
        finally:
            # Leave nothing sounding, whichever side dies first.
            port.write(bytes([CC | ch, ALL_NOTES_OFF, 0]))
            port.write(bytes([CC | ch, ALL_SOUND_OFF, 0]))

    return 0


if __name__ == "__main__":
    sys.exit(main())