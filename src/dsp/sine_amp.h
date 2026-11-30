/*
 * PION/1 -- amplitude sine table.   GENERATED FILE, DO NOT EDIT.
 *
 * Regenerate with:  python3 tools/gen_sine_amp.py
 *
 * One full cycle, 1024 entries, Q15 (-32767 .. +32767).
 * Index with `phase >> 22`; `phase` is a 32-bit accumulator where one
 * cycle is 2^32.
 */
#ifndef PION1_SINE_AMP_H
#define PION1_SINE_AMP_H

#include <stdint.h>

#define PION1_SINE_AMP_BITS   1024u
#define PION1_SINE_AMP_SHIFT  22u
#define PION1_SINE_AMP_MASK   (PION1_SINE_AMP_BITS - 1u)
#define PION1_SINE_AMP_FULL   32767

extern const int16_t pion1_sine_amp[PION1_SINE_AMP_BITS];

/* Signed amplitude for a 32-bit phase, Q15. */
static inline int32_t pion1_sine_amp_at(uint32_t phase)
{
    return (int32_t)pion1_sine_amp[phase >> PION1_SINE_AMP_SHIFT];
}

#endif /* PION1_SINE_AMP_H */
