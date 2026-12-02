/* PION/1 -- 1-bit delta-sigma output stage (see dac.h). */

#include "dac.h"

void pion1_dac_init(pion1_dac_t *d)
{
    d->e1 = 0;
    d->e2 = 0;
}

/* pion1_dac_bit() and the modulator step itself are inline in dac.h. */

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
