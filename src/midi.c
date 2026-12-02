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
    p->running = 0u;
    p->allow_running = 0u;   /* console-safe default: see midi.h */
}

void pion1_midi_enable_running_status(pion1_midi_parser_t *p, int enable)
{
    p->allow_running = enable ? 1u : 0u;
    if (!enable) {
        p->running = 0u;
    }
}

int pion1_midi_busy(const pion1_midi_parser_t *p)
{
    return p->status != 0u;
}

/*
 * Decode a completed message.  Returns 1 if an event was queued.
 *
 * `status` still holds the status byte; `data` holds the message bytes.
 * System-common statuses (0xF1..0xF3) land in the default arm: consumed,
 * no event.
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
         * system common, and anything else: no event, no error.  Velocity
         * and CC are out of scope for this POC. */
        return 0;
    }
}

/* Data-byte count for a channel status byte (0x80..0xEF). */
static uint8_t channel_need(uint8_t status)
{
    uint8_t type = (uint8_t)(status & 0xF0u);

    return (type == 0xC0u || type == 0xD0u) ? 1u : 2u;
}

/*
 * Finish the message in progress: decode it, then return to "between
 * messages".  `running` is left as-is -- a channel status keeps it for
 * running status, and system common already cleared it on arrival.
 */
static int complete(pion1_midi_parser_t *p)
{
    int queued = decode(p);

    p->status = 0u;
    p->need = 0u;
    p->have = 0u;

    return queued ? 2 : 1;
}

int pion1_midi_feed(pion1_midi_parser_t *p, uint8_t byte)
{
    /* System realtime (0xF8..0xFF) may appear between any two bytes of a
     * message; it must not disturb the message in progress, and it does
     * not clear running status. */
    if (byte >= 0xF8u) {
        return 1;
    }

    /* System common (0xF0..0xF7).  Each message has its own data-byte
     * count; all of them clear running status.  Only sysex (0xF0) is
     * open-ended and skipped until end-of-exclusive. */
    if (byte >= 0xF0u) {
        p->running = 0u;
        p->have = 0u;
        p->data[0] = 0u;
        p->data[1] = 0u;

        switch (byte) {
        case 0xF0u:   /* sysex: skip data until 0xF7 or the next status */
            p->status = 0xF0u;
            p->need = 0u;
            break;
        case 0xF1u:   /* MTC quarter frame */
        case 0xF3u:   /* song select */
            p->status = byte;
            p->need = 1u;
            break;
        case 0xF2u:   /* song position pointer */
            p->status = byte;
            p->need = 2u;
            break;
        default:      /* 0xF4/0xF5 undefined, 0xF6 tune request, 0xF7 EOX */
            p->status = 0u;
            p->need = 0u;
            break;
        }
        return 1;
    }

    if (byte & 0x80u) {
        /* A channel status byte starts a new message and becomes the
         * running status.  (0xF0.. was handled above.) */
        p->status = byte;
        p->running = byte;
        p->need = channel_need(byte);
        p->have = 0u;
        p->data[0] = 0u;
        p->data[1] = 0u;
        return 1;
    }

    /* --- a data byte (below 0x80) --- */

    /* Inside a sysex block: every data byte belongs to it, not to the
     * console.  The block ends at the 0xF7 handled above. */
    if (p->status == 0xF0u) {
        return 1;
    }

    /* A message is open: collect its data bytes. */
    if (p->status != 0u) {
        if (p->have < p->need) {
            p->data[p->have] = byte;
            p->have++;
        }
        if (p->have < p->need) {
            return 1;
        }
        return complete(p);
    }

    /* No message open.  With running status enabled (a pure-MIDI port), a
     * data byte re-arms the last channel message.  On the shared console
     * port running status is off, so this falls through and the byte is
     * handed back as a console key. */
    if (p->allow_running && p->running != 0u) {
        p->status = p->running;
        p->need = channel_need(p->running);
        p->have = 1u;
        p->data[0] = byte;
        p->data[1] = 0u;
        if (p->have < p->need) {
            return 1;
        }
        return complete(p);
    }

    /* A data byte with no message open and no running status is not MIDI:
     * hand it back so the console can act on it.  This is what keeps 'm',
     * 'o', 'v' ... usable between notes on the shared port. */
    return 0;
}