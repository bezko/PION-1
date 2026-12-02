/*
 * PION/1 Studio -- serial link to the board.
 *
 * The firmware's console port (the USB CDC) already accepts everything the
 * editor edits, so this transport needs no new firmware: parameter changes
 * are sent as console keys, notes as raw MIDI, and the two mix on the same
 * port exactly as the firmware intends (status byte -> MIDI, data byte ->
 * console key).
 *
 * Why console keys and not MIDI SysEx?  The CDC port has no SysEx handler
 * today, and a SysEx parser would be a new on-device dependency the board
 * cannot refuse.  A key press is atomic by construction, so a slider drag
 * becomes a short burst of keys.  The console already reports the resulting
 * state in its banner; the editor's model is the source of truth.
 *
 * A pure SysEx transport (PION1_SYSEX_* below) is scaffolded for a future
 * firmware that wants one packet per parameter set instead of key bursts;
 * nothing sends it yet.
 */

#include "transport.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ------------------------------------------------------------------ */
/* SysEx packet format (scaffold)                                      */
/* ------------------------------------------------------------------ */

size_t pion1_sysex_build(const Pion1Model *m, uint8_t *out, size_t cap)
{
    size_t n = 0;
    int i;
    const uint32_t v[] = {
        m->master, m->fm_index_q8, m->fm_ratio, m->env_preset,
        (uint32_t)(m->transpose + 128), m->synth_on,
        m->fdn_wet, m->fdn_morph, m->fdn_lfo_depth, m->fdn_env_fade
    };

    if (cap < 5u + 3u * 10u + 1u) return 0;
    out[n++] = 0xF0;
    out[n++] = 0x7D;              /* educational / non-commercial id */
    out[n++] = 0x01;              /* PION/1 product id */
    out[n++] = 0x01;              /* command: set all parameters */
    for (i = 0; i < 10; i++) {
        /* 7-bit packing, 3 bytes per 32-bit value. */
        out[n++] = (uint8_t)((v[i] >> 14) & 0x7F);
        out[n++] = (uint8_t)((v[i] >> 7) & 0x7F);
        out[n++] = (uint8_t)(v[i] & 0x7F);
    }
    out[n++] = 0xF7;
    return n;
}

/* ------------------------------------------------------------------ */
/* Console-key transport (implemented per OS)                          */
/* ------------------------------------------------------------------ */

size_t pion1_keys_for_change(const Pion1Model *oldm, const Pion1Model *newm,
                             char *out, size_t cap)
{
    size_t n = 0;
    uint32_t v, t;
    int dir;

    if (cap < 64u) return 0;

    /* Master: '+' / '-' steps of 2048. */
    if (oldm->master != newm->master) {
        v = oldm->master; t = newm->master;
        dir = (t > v) ? 1 : -1;
        while ((dir > 0 && v < t) || (dir < 0 && v > t)) {
            if (dir > 0) { v = (v + 2048u > 65535u) ? 65535u : v + 2048u; out[n++] = '+'; }
            else         { v = (v > 2048u) ? v - 2048u : 0u;               out[n++] = '-'; }
            if (n > cap - 16u) return n;
        }
    }
    /* Transpose: 'o' walks 0 -> 12 -> 24 -> 36 -> 0, '4' is +42. */
    if (oldm->transpose != newm->transpose) {
        int32_t cur = oldm->transpose;
        uint32_t guard = 0u;

        while (cur != newm->transpose && guard++ < 8u && n < cap - 4u) {
            if (cur >= 36) {
                cur = 0;
            } else {
                cur += 12;
            }
            out[n++] = 'o';
        }
    }
    /* FM ratio: 'r' cycles 1..4. */
    if (oldm->fm_ratio != newm->fm_ratio) {
        uint32_t cur = oldm->fm_ratio;
        while (cur != newm->fm_ratio && n < cap - 4u) {
            cur = (cur % 4u) + 1u;
            out[n++] = 'r';
        }
    }
    /* Envelope preset: 'e' cycles slow -> pluck -> pad. */
    if (oldm->env_preset != newm->env_preset) {
        uint32_t cur = oldm->env_preset;
        while (cur != newm->env_preset && n < cap - 4u) {
            cur = (cur + 1u) % pion1_synth_env_count;
            out[n++] = 'e';
        }
    }
    /* Mute: 'm' toggles. */
    if (oldm->synth_on != newm->synth_on) out[n++] = 'm';

    /* FDN morph: 'i' up / 'd' down in 8192 steps. */
    if (oldm->fdn_morph != newm->fdn_morph) {
        uint32_t cur = oldm->fdn_morph;
        while (cur < newm->fdn_morph && n < cap - 4u) {
            cur = (cur > 65535u - 8192u) ? 65535u : cur + 8192u;
            out[n++] = 'i';
        }
        while (cur > newm->fdn_morph && n < cap - 4u) {
            cur = (cur > 8192u) ? cur - 8192u : 0u;
            out[n++] = 'd';
        }
    }
    /* FDN wet: 'k' up / 'j' down. */
    if (oldm->fdn_wet != newm->fdn_wet) {
        uint32_t cur = oldm->fdn_wet;
        while (cur < newm->fdn_wet && n < cap - 4u) {
            cur = (cur > 65536u - 8192u) ? 65536u : cur + 8192u;
            out[n++] = 'k';
        }
        while (cur > newm->fdn_wet && n < cap - 4u) {
            cur = (cur > 8192u) ? cur - 8192u : 0u;
            out[n++] = 'j';
        }
    }
    /* FDN LFO depth: 'y' cycles 0, 8192, 16384, 32768. */
    if (oldm->fdn_lfo_depth != newm->fdn_lfo_depth) {
        static const uint32_t steps[] = { 0u, 8192u, 16384u, 32768u };
        uint32_t cur = oldm->fdn_lfo_depth;
        while (cur != newm->fdn_lfo_depth && n < cap - 4u) {
            int idx = 0, k;
            for (k = 0; k < 4; k++) if (steps[k] == cur) idx = k;
            cur = steps[(idx + 1) % 4];
            out[n++] = 'y';
        }
    }
    /* FDN envelope preset: 'x' toggles. */
    if (oldm->fdn_env_fade != newm->fdn_env_fade) out[n++] = 'x';

    return n;
}
