/*
 * PION/1 -- MIDI input.
 *
 * A transport-agnostic MIDI byte parser and a lock-free note-event ring.
 *
 * The parser is deliberately separated from the transport.  Whatever the
 * bytes arrive on -- the USB CDC console today, a 31250 baud DIN input on a
 * UART later, or a USB-MIDI class endpoint -- the same pion1_midi_feed()
 * call turns them into note events.  That is the "room" left for the real
 * MIDI implementation: the DSP side only ever sees note on/off.
 *
 * This POC decodes note on/off (pitch only; velocity is ignored), the
 * all-notes-off controllers (120 and 123) and the PION/1 set-parameter
 * sysex (below).  Everything else -- pitch bend, CC, program change,
 * aftertouch, other sysex -- is consumed and dropped.
 *
 * Running status is opt-in per port (pion1_midi_enable_running_status) and
 * is OFF by default.  On the shared USB CDC console a byte below 0x80
 * outside a message must still reach the console as a key, so running
 * status stays off there.  A pure-MIDI transport (a 31250 baud DIN input on
 * a UART, or a USB-MIDI endpoint) enables it, because real MIDI devices
 * omit repeated status bytes.  The two behaviours cannot coexist on one
 * byte stream: a running-status data byte and a console key occupy the same
 * value range, so each port picks one.  A transport that enables running
 * status must feed every byte to pion1_midi_feed(), not split off console
 * keys.
 *
 * System common messages (0xF0..0xF7) are parsed with their real data-byte
 * counts and clear running status; only sysex (0xF0) is open-ended and
 * skipped until end-of-exclusive.  System realtime (0xF8..0xFF) never
 * disturbs a message in progress or the running status.
 *
 * Threading
 * ---------
 * One producer, one consumer:
 *
 *   producer: the core that owns the MIDI transport (core 0, or an IRQ on
 *             core 0).  Only it calls pion1_midi_feed().
 *   consumer: the audio core (core 1).  Only it calls pion1_midi_pop().
 *
 * The ring is single-producer/single-consumer, so head and tail are
 * published with release/acquire stores and no lock is needed.  A full ring
 * drops the newest event and bumps a counter; it never blocks the audio
 * path.
 *
 * This file has no Pico SDK dependency, so the parser is also exercised by
 * the host test harness.
 */
#ifndef PION1_MIDI_H
#define PION1_MIDI_H

#include <stdint.h>

/* Event ring depth.  Must be a power of two.  The editor can send a
 * whole patch -- 160 parameters -- in one burst, and the audio core drains
 * the ring once per 64 us word, so it holds a full patch with room left
 * for notes. */
#define PION1_MIDI_RING_WORDS 256u

/* What a queued event asks the voice bank to do. */
#define PION1_MIDI_NOTE_OFF 0u
#define PION1_MIDI_NOTE_ON  1u
#define PION1_MIDI_ALL_OFF  2u
#define PION1_MIDI_PARAM    3u   /* set synth parameter `param` to `value` */

typedef struct {
    uint8_t pitch;   /* MIDI note number, 0..127 (unused for ALL_OFF) */
    uint8_t kind;    /* PION1_MIDI_* */
    uint16_t param;  /* PARAM: PION1_PARAM_* number (synth.h) */
    int32_t value;   /* PARAM: the value, in the parameter's own units */
} pion1_midi_event_t;

/*
 * The PION/1 parameter SysEx message:
 *
 *   F0 7D 01 02 id1 id0 v4 v3 v2 v1 v0 F7
 *
 * 7D is the non-commercial manufacturer id, 01 the PION/1 product id,
 * 02 the "set one parameter" command.  The parameter number is 14 bits
 * (id1 high), the value 32 bits two's complement in five 7-bit groups,
 * most significant first (v4 carries the top 4 bits).  Any other sysex is
 * still skipped.
 */
#define PION1_SYSEX_MFR        0x7Du
#define PION1_SYSEX_PRODUCT    0x01u
#define PION1_SYSEX_SET_PARAM  0x02u
#define PION1_SYSEX_PARAM_LEN  10u   /* data bytes between F0 and F7 */

/* Parser state.  One per input port. */
typedef struct {
    uint8_t status;   /* the status byte of the message in progress, 0 = idle */
    uint8_t need;     /* data bytes the message needs in total */
    uint8_t have;     /* data bytes collected so far */
    uint8_t data[2];
    uint8_t running;  /* last channel status, retained for running status */
    uint8_t allow_running; /* 1 = re-arm from `running` on a stray data byte */
    uint8_t sx_len;   /* sysex data bytes seen; counts past the buffer */
    uint8_t sx[PION1_SYSEX_PARAM_LEN];
} pion1_midi_parser_t;

/* Reset the parser to "between messages".  Does not touch the event ring.
 * Running status is disabled (console-safe); see below. */
void pion1_midi_init(pion1_midi_parser_t *p);

/*
 * Enable or disable running status for this port.  Off by default so a
 * stray data byte on the shared console is handed back as a key.  Enable it
 * on a pure-MIDI transport (DIN / USB-MIDI) where every byte is MIDI and
 * devices omit repeated status bytes.  Disabling also clears the retained
 * status.  Does not touch the event ring.
 */
void pion1_midi_enable_running_status(pion1_midi_parser_t *p, int enable);

/*
 * Feed one received byte.
 *
 * Returns
 *   0  the byte is not MIDI (no message open and the byte is a data byte).
 *      The caller may treat it as console input.
 *   1  the byte was consumed as part of a MIDI message.
 *   2  consumed, and that byte completed a message that queued an event.
 *
 * The distinction between 1 and 2 exists so a console transport can leave
 * printable keys alone: a byte >= 0x80 always starts a message, so the
 * console only has to ask whether the parser is mid-message.
 */
int pion1_midi_feed(pion1_midi_parser_t *p, uint8_t byte);

/* True while a message is incomplete, i.e. the next data byte belongs to
 * MIDI rather than to the console. */
int pion1_midi_busy(const pion1_midi_parser_t *p);

/* Consumer side: pop one event.  Returns 1 if one was available. */
int pion1_midi_pop(pion1_midi_event_t *out);

/*
 * Encode a set-parameter sysex message into out (12 bytes).  Returns the
 * length.  Inline, so the editor can send parameters without compiling
 * the parser and its ring (which needs GCC atomics) on MSVC.
 */
static inline uint32_t pion1_midi_sysex_param(uint8_t *out, uint32_t id,
                                              int32_t value)
{
    uint32_t v = (uint32_t)value;

    out[0] = 0xF0u;
    out[1] = PION1_SYSEX_MFR;
    out[2] = PION1_SYSEX_PRODUCT;
    out[3] = PION1_SYSEX_SET_PARAM;
    out[4] = (uint8_t)((id >> 7) & 0x7Fu);
    out[5] = (uint8_t)(id & 0x7Fu);
    out[6] = (uint8_t)((v >> 28) & 0x0Fu);
    out[7] = (uint8_t)((v >> 21) & 0x7Fu);
    out[8] = (uint8_t)((v >> 14) & 0x7Fu);
    out[9] = (uint8_t)((v >> 7) & 0x7Fu);
    out[10] = (uint8_t)(v & 0x7Fu);
    out[11] = 0xF7u;
    return 12u;
}

/* Number of events dropped because the ring was full (producer side). */
uint32_t pion1_midi_dropped(void);

/* Empty the ring.  Used by the host tests; safe on the device between
 * producer and consumer as long as neither is running. */
void pion1_midi_reset_ring(void);

#endif /* PION1_MIDI_H */
