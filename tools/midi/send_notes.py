#!/usr/bin/env python3
"""Send raw MIDI note messages to PION/1 over its USB CDC port.

The POC firmware parses MIDI bytes on the same CDC port the console uses,
so no MIDI driver or ALSA sequencer is needed: this writes the three bytes
of each note message straight to /dev/ttyACM0.

    ./send_notes.py                        # C major arpeggio, 0.5 s each
    ./send_notes.py --notes 57,60,64,69    # A minor
    ./send_notes.py --chord 60,64,67 --hold 1.0
    ./send_notes.py --port /dev/ttyACM0 --notes 69 --hold 2

Only pitch is decoded by the firmware; velocity is sent because every MIDI
note message carries it, and the firmware ignores it.
"""

import argparse
import sys
import termios
import time
import tty

NOTE_OFF = 0x80
NOTE_ON = 0x90
CC = 0xB0
ALL_SOUND_OFF = 120
ALL_NOTES_OFF = 123


def note_name(n):
    names = ["C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B"]
    return "%s%d" % (names[n % 12], n // 12 - 1)


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("port", nargs="?", default="/dev/ttyACM0")
    ap.add_argument("--notes", default="60,62,64,65,67,69,71,72",
                    help="comma-separated MIDI note numbers")
    ap.add_argument("--chord", default=None,
                    help="comma-separated notes played together, once")
    ap.add_argument("--hold", type=float, default=0.5,
                    help="seconds each note is held (default 0.5)")
    ap.add_argument("--gap", type=float, default=0.05,
                    help="seconds of silence between notes (default 0.05)")
    ap.add_argument("--velocity", type=int, default=100,
                    help="velocity byte sent (firmware ignores it)")
    ap.add_argument("--channel", type=int, default=0, help="MIDI channel 0-15")
    ap.add_argument("--repeat", type=int, default=1,
                    help="times to play the note sequence")
    args = ap.parse_args()

    ch = args.channel & 0x0F
    velocity = max(1, min(127, args.velocity))

    if args.chord:
        pairs = [("chord", [int(x) for x in args.chord.split(",")])]
    else:
        pairs = [("note", [int(x) for x in args.notes.split(",")])]

    with open(args.port, "wb", buffering=0) as port:
        # Put the port in raw mode: with the default ECHO on, the tty echoes
        # the firmware's own output back into the RP2040, which parses the
        # letters in its banner ("fm", "envelope", "mute") as console keys
        # and floods.  Raw mode is what a serial monitor does for you.
        try:
            tty.setraw(port.fileno(), when=termios.TCSANOW)
        except termios.error:
            pass

        for _ in range(args.repeat):
            for kind, notes in pairs:
                if kind == "chord":
                    for n in notes:
                        port.write(bytes([NOTE_ON | ch, n & 0x7F, velocity]))
                    time.sleep(args.hold)
                    for n in notes:
                        port.write(bytes([NOTE_OFF | ch, n & 0x7F, 0]))
                    print("chord %s held %.2f s" %
                          (" ".join(note_name(n) for n in notes), args.hold))
                    time.sleep(args.gap)
                else:
                    for n in notes:
                        port.write(bytes([NOTE_ON | ch, n & 0x7F, velocity]))
                        print("note on  %-4s (%3d) %.2f s" %
                              (note_name(n), n, args.hold))
                        time.sleep(args.hold)
                        port.write(bytes([NOTE_OFF | ch, n & 0x7F, 0]))
                        time.sleep(args.gap)

        # Leave nothing sounding, whichever side dies first.
        port.write(bytes([CC | ch, ALL_NOTES_OFF, 0]))
        port.write(bytes([CC | ch, ALL_SOUND_OFF, 0]))

    return 0


if __name__ == "__main__":
    sys.exit(main())
