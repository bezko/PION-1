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
 * This POC decodes note on/off (pitch only; velocity is ignored) and the
 * all-notes-off controllers (120 and 123).  Everything else -- pitch bend,
 * CC, program change, aftertouch, sysex -- is consumed and dropped.
 * Running status is intentionally NOT implemented, so that a byte below
 * 0x80 outside a message can still be handed to the console.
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

/* Event ring depth.  Must be a power of two.  64 events is over 2 s of a
 * dense stream at 30 notes/s, so the audio core would have to stall for
 * seconds before anything is dropped. */
#define PION1_MIDI_RING_WORDS 64u

/* What a queued event asks the voice bank to do. */
#define PION1_MIDI_NOTE_OFF 0u
#define PION1_MIDI_NOTE_ON  1u
#define PION1_MIDI_ALL_OFF  2u

typedef struct {
    uint8_t pitch;  /* MIDI note number, 0..127 (unused for ALL_OFF) */
    uint8_t kind;   /* PION1_MIDI_* */
} pion1_midi_event_t;

/* Parser state.  One per input port. */
typedef struct {
    uint8_t status;   /* the status byte of the message in progress, 0 = idle */
    uint8_t need;     /* data bytes the message needs in total */
    uint8_t have;     /* data bytes collected so far */
    uint8_t data[2];
} pion1_midi_parser_t;

/* Reset the parser to "between messages".  Does not touch the event ring. */
void pion1_midi_init(pion1_midi_parser_t *p);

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

/* Number of events dropped because the ring was full (producer side). */
uint32_t pion1_midi_dropped(void);

/* Empty the ring.  Used by the host tests; safe on the device between
 * producer and consumer as long as neither is running. */
void pion1_midi_reset_ring(void);

#endif /* PION1_MIDI_H */
