/*
 * PION/1 -- GPIO assignment, in one place.
 *
 * This header is the only place the pin numbers are defined, so the PIO
 * configuration and anything else that touches a pin are checked against
 * each other by the preprocessor instead of by a scope probe.
 *
 * The capture pins are fixed: they are wired to the comparator / 74HC74
 * front end, and the PIO configuration assumes that order (input on GP0,
 * side-set clock on GP1).
 *
 * The playback pin is the one that is worth moving.  GP15 carries the
 * feedback piezo (through a 1 kOhm series resistor), which is the only
 * output on the board that is audible without the analog output stage, so
 * pointing the 1-bit stream at GP15 makes the synth itself audible on a
 * bare board.  There is no buzzer driver any more: one pin, one owner.
 */
#ifndef PION1_PINOUT_H
#define PION1_PINOUT_H

/* Capture path (fixed by the hardware). */
#define PION1_PIN_CAPTURE_IN  0u  /* GP0 -- comparator / flip-flop Q */
#define PION1_PIN_CAPTURE_CLK 1u  /* GP1 -- flip-flop clock (side-set) */

/*
 * Playback (synth) output.  Override at build time:
 *   cmake -B build -DPION1_PLAYBACK_PIN=2
 * The firmware passes the CMake value in as PION1_PIN_PLAYBACK_OUT.
 *
 * 15 = the piezo pin (physical pin 20), audible bare; 2 = the documented
 * output pin for the reconstruction filter / amplifier.
 */
#ifndef PION1_PIN_PLAYBACK_OUT
#define PION1_PIN_PLAYBACK_OUT 15u
#endif

#endif /* PION1_PINOUT_H */
