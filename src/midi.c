/* PION/1 -- MIDI byte parser and note-event ring (see midi.h). */

#include "midi.h"

/* ------------------------------------------------------------------ */
/* Event ring: single producer (core 0), single consumer (core 1)      */
/* ------------------------------------------------------------------ */

static pion1_midi_event_t g_ring[PION1_MIDI_RING_WORDS];
static volatile uint32_t g_head;      /* written by the producer only */
static volatile uint32_t g_tail;      /* written by the consumer only */
static volatile uint32_t g_dropped;   /* written by the producer only */

#define PION1_MIDI_RING_MASK (PION1_MIDI_RING_WORDS - 1u)

static void ring_push(uint8_t pitch, uint8_t kind)
{
    uint32_t head = g_head;
    uint32_t tail = __atomic_load_n(&g_tail, __ATOMIC_ACQUIRE);

    if (head - tail >= PION1_MIDI_RING_WORDS) {
        /* Full: drop the newest.  The oldest notes are the ones already
         * sounding, so keeping them is the audible choice. */
        g_dropped++;
        return;
    }

    g_ring[head & PION1_MIDI_RING_MASK].pitch = pitch;
    g_ring[head & PION1_MIDI_RING_MASK].kind = kind;

    /* Publish the event only after its fields are written. */
    __atomic_store_n(&g_head, head + 1u, __ATOMIC_RELEASE);
}

int pion1_midi_pop(pion1_midi_event_t *out)
{
    uint32_t tail = g_tail;
    uint32_t head = __atomic_load_n(&g_head, __ATOMIC_ACQUIRE);

    if (tail == head) {
        return 0;
    }

    *out = g_ring[tail & PION1_MIDI_RING_MASK];

    __atomic_store_n(&g_tail, tail + 1u, __ATOMIC_RELEASE);
    return 1;
}

uint32_t pion1_midi_dropped(void)
{
    return g_dropped;
}

void pion1_midi_reset_ring(void)
{
    g_head = 0u;
    g_tail = 0u;
    g_dropped = 0u;
}

/* ------------------------------------------------------------------ */
/* Parser                                                              */
/* ------------------------------------------------------------------ */

void pion1_midi_init(pion1_midi_parser_t *p)
{
    p->status = 0u;
    p->need = 0u;
    p->have = 0u;
    p->data[0] = 0u;
    p->data[1] = 0u;
}

int pion1_midi_busy(const pion1_midi_parser_t *p)
{
    return p->status != 0u;
}

/*
 * Decode a completed message.  Returns 1 if an event was queued.
 *
 * `status` still holds the status byte; `data` holds the message bytes.
 */
static int decode(pion1_midi_parser_t *p)
{
    uint8_t type = (uint8_t)(p->status & 0xF0u);

    switch (type) {
    case 0x80u:   /* note off */
        ring_push(p->data[0] & 0x7Fu, PION1_MIDI_NOTE_OFF);
        return 1;

    case 0x90u:   /* note on; velocity 0 is the conventional note off */
        if ((p->data[1] & 0x7Fu) == 0u) {
            ring_push(p->data[0] & 0x7Fu, PION1_MIDI_NOTE_OFF);
        } else {
            ring_push(p->data[0] & 0x7Fu, PION1_MIDI_NOTE_ON);
        }
        return 1;

    case 0xB0u:   /* control change: 120 / 123 are all-notes-off */
        if (p->data[0] == 120u || p->data[0] == 123u) {
            ring_push(0u, PION1_MIDI_ALL_OFF);
            return 1;
        }
        return 0;

    default:
        /* Pitch bend, channel pressure, program change, poly pressure,
         * and anything else: no event, no error.  Velocity and CC are out
         * of scope for this POC. */
        return 0;
    }
}

int pion1_midi_feed(pion1_midi_parser_t *p, uint8_t byte)
{
    /* System realtime (0xF8..0xFF) may appear between any two bytes of a
     * message; it must not disturb the message in progress. */
    if (byte >= 0xF8u) {
        return 1;
    }

    /* System common (0xF0..0xF7): sysex and friends.  Drop the message in
     * progress and swallow data bytes until end-of-exclusive.  This POC
     * does not buffer sysex; it only guarantees that a sysex block cannot
     * be mistaken for a note message.  (0xF7 clears the skip state.) */
    if (byte >= 0xF0u) {
        p->status = (byte == 0xF7u) ? 0u : 0xF0u;
        p->need = 0u;
        p->have = 0u;
        return 1;
    }

    if (byte & 0x80u) {
        uint8_t type = (uint8_t)(byte & 0xF0u);

        p->status = byte;
        p->have = 0u;
        p->data[0] = 0u;
        p->data[1] = 0u;

        switch (type) {
        case 0x80u:   /* note off        */
        case 0x90u:   /* note on         */
        case 0xA0u:   /* poly pressure   */
        case 0xB0u:   /* control change  */
        case 0xE0u:   /* pitch bend      */
            p->need = 2u;
            break;
        case 0xC0u:   /* program change  */
        case 0xD0u:   /* channel pressure*/
            p->need = 1u;
            break;
        default:
            /* 0xF0.., handled above; nothing else is a channel message. */
            p->status = 0u;
            p->need = 0u;
            break;
        }
        return 1;
    }

    /* Inside a sysex block: every data byte belongs to it, not to the
     * console.  The block ends at the 0xF7 handled above. */
    if (p->status == 0xF0u) {
        return 1;
    }

    /* A data byte with no message open is not MIDI: hand it back so the
     * console can act on it.  This is what keeps 'm', 'o', 'v' ... usable
     * between notes. */
    if (p->status == 0u) {
        return 0;
    }

    if (p->have < p->need) {
        p->data[p->have] = byte;
        p->have++;
    }

    if (p->have < p->need) {
        return 1;
    }

    {
        int queued = decode(p);

        /* No running status: the next byte must be a status byte.  That is
         * what makes an ASCII key unambiguous again after the message. */
        p->status = 0u;
        p->need = 0u;
        p->have = 0u;

        return queued ? 2 : 1;
    }
}
