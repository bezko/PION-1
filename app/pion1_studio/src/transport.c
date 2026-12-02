/*
 * PION/1 Studio -- serial link to the board.
 *
 * Synth parameters go out as PION/1 SysEx, one message per parameter with
 * the exact value; the firmware's MIDI parser decodes them into the same
 * event ring as notes, so a parameter change and the note after it reach
 * the audio core in order.  Master and mute are console-bank settings on
 * the board, so they still go out as console keys, as before.
 */

#include "transport.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "midi.h"

size_t pion1_keys_for_change(const Pion1Model *oldm, const Pion1Model *newm,
                             char *out, size_t cap)
{
    size_t n = 0;
    uint32_t v, t;

    if (cap < 64u) return 0;

    /* Master: '+' / '-' steps of 2048, the console's own step. */
    if (oldm->master != newm->master) {
        v = oldm->master;
        t = newm->master;
        while (v != t && n < cap - 2u) {
            if (t > v) {
                v = (v + 2048u > 65535u) ? 65535u : v + 2048u;
                out[n++] = '+';
                if (v > t) break;   /* the console cannot land between */
            } else {
                v = (v > 2048u) ? v - 2048u : 0u;
                out[n++] = '-';
                if (v < t) break;
            }
        }
    }
    /* Mute: 'm' toggles. */
    if (oldm->synth_on != newm->synth_on && n < cap) out[n++] = 'm';
    return n;
}

int pion1_link_send_changes(Pion1Link *l, const Pion1Model *oldm,
                            const Pion1Model *newm)
{
    uint8_t buf[PION1_PARAM_COUNT * 12u];
    size_t n = 0;
    uint32_t id;

    for (id = 0; id < PION1_PARAM_COUNT; id++) {
        if (!oldm || oldm->param[id] != newm->param[id]) {
            n += pion1_midi_sysex_param(&buf[n], id, newm->param[id]);
        }
    }
    if (oldm) {
        char keys[64];
        size_t k = pion1_keys_for_change(oldm, newm, keys, sizeof(keys));

        if (k > 0 && pion1_link_write(l, keys, (int)k) < 0) return -1;
    }
    if (n == 0) return 0;
    return pion1_link_write(l, buf, (int)n);
}
