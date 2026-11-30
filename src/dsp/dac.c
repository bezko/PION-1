/* PION/1 -- 1-bit delta-sigma output stage (see dac.h). */

#include "dac.h"

void pion1_dac_init(pion1_dac_t *d)
{
    d->e1 = 0;
    d->e2 = 0;
}

uint32_t pion1_dac_bit(pion1_dac_t *d, int32_t x)
{
    int32_t v;
    int32_t e;
    int32_t q;

    if (x > PION1_DAC_MAX_INPUT) {
        x = PION1_DAC_MAX_INPUT;
    } else if (x < -PION1_DAC_MAX_INPUT) {
        x = -PION1_DAC_MAX_INPUT;
    }

    /* Second-order loop filter.  The coefficients (2, -1) are the
     * binomial ones: they give two zeros at DC in the noise transfer
     * function, i.e. 12 dB/octave of noise shaping above the audio band.
     * The two integrators saturate rather than wrap, because a wrapped
     * integrator turns a momentary overload into a burst of full-scale
     * noise. */
    v = x + 2 * d->e1 - d->e2;

    q = (v >= 0) ? PION1_DAC_FULL : -PION1_DAC_FULL;

    e = v - q;
    d->e2 = d->e1;
    d->e1 = e;

    return (q > 0) ? 1u : 0u;
}

uint32_t pion1_dac_word(pion1_dac_t *d, const int32_t *x, uint32_t n)
{
    uint32_t word = 0;
    uint32_t b;

    if (n > 32u) {
        n = 32u;
    }
    for (b = 0; b < n; b++) {
        if (pion1_dac_bit(d, x[b])) {
            word |= 1u << b;
        }
    }
    return word;
}
