#ifndef PION1_DSP_ENV_H
#define PION1_DSP_ENV_H

/*
 * Exponential envelope stages (decay, release) with enough resolution
 * for long times.
 *
 * A 16-bit level with a 16.16 per-word multiplier cannot follow a slow
 * curve: for a 3 s stage the multiplier is 65532/65536, so below ~8000
 * the per-word change rounds to nothing and the stage turns into a
 * one-count-per-word straight line -- an audible second, faster decay.
 * Here the level carries 15 fraction bits and the per-word fall is a
 * 0.32 fraction `k` (pion1_env_fall_k() in synth.h computes it), so the
 * curve holds down to the last count.
 *
 * Header-only and free of 64-bit arithmetic: the high word of the
 * 32 x 32 product is built from four 16 x 16 multiplies, so the audio
 * core never calls a libgcc helper (which would run from flash).
 */

#include <stdint.h>

/* floor(a * b / 2^32), exactly, in 32-bit arithmetic. */
static inline uint32_t pion1_mulhi32(uint32_t a, uint32_t b)
{
    uint32_t ah = a >> 16, al = a & 0xFFFFu;
    uint32_t bh = b >> 16, bl = b & 0xFFFFu;
    uint32_t ll = al * bl, lh = al * bh, hl = ah * bl, hh = ah * bh;
    uint32_t mid = (ll >> 16) + (lh & 0xFFFFu) + (hl & 0xFFFFu);

    return hh + (lh >> 16) + (hl >> 16) + (mid >> 16);
}

/*
 * One word of a stage falling towards `target`: the distance to it, in
 * 17.15 (`*e` whole counts, `*frac` the fraction), shrinks by k / 2^32.
 * The fall is rounded up so the stage always ends; within one count of
 * the target it settles exactly on it.  A level below the target (the
 * target was raised under a note) snaps up to it.  k = 0xFFFFFFFF is an
 * instant stage.  `*e - target` is at most 65536, so the distance fits.
 */
static inline void pion1_env_fall(uint32_t *e, uint32_t *frac,
                                  uint32_t target, uint32_t k)
{
    uint32_t d;
    uint32_t sub;

    if (*e <= target) {
        *e = target;
        *frac = 0u;
        return;
    }
    d = ((*e - target) << 15) | *frac;
    sub = pion1_mulhi32(d, k) + 1u;
    d = (sub >= d) ? 0u : d - sub;
    if (d < (1u << 15)) {
        d = 0u;
    }
    *e = target + (d >> 15);
    *frac = d & 0x7FFFu;
}

#endif
