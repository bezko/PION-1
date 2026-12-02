/* PION/1 -- shared parameter block (see params.h). */

#include "params.h"

/*
 * The two banks live in RAM rather than flash: they are written at
 * console speed and read at the audio rate, and an XIP write would be
 * slow and destructive.
 */
#if defined(__not_in_flash)
__not_in_flash("params")
#endif
static uint32_t banks[PION1_PARAM_BANKS][PION1_N_PARAMS];

/*
 * Index of the bank core 1 is allowed to read.  Written by core 0 only,
 * with a release store; read by core 1 with an acquire load.  Starts at
 * bank 0 (all zeros, i.e. muted) so core 1 reads silence before the
 * first publish.
 */
static volatile uint32_t live_bank = 0u;

/* The bank core 0 is currently staging into; starts as the other one. */
static uint32_t staged_bank = 1u;

void pion1_params_publish(void)
{
    /* The whole staging bank has been written before this store; the
     * release makes the writes visible to a reader that acquires the
     * new index. */
    __atomic_store_n(&live_bank, staged_bank, __ATOMIC_RELEASE);
    staged_bank = 1u - staged_bank;
}

const uint32_t *pion1_params_read(void)
{
    uint32_t bank = __atomic_load_n(&live_bank, __ATOMIC_ACQUIRE);

    return banks[bank];
}

/* Staging helpers, core 0 only. */
void pion1_params_stage_set(uint32_t index, uint32_t value)
{
    if (index < PION1_N_PARAMS) {
        banks[staged_bank][index] = value;
    }
}

uint32_t pion1_params_stage_get(uint32_t index)
{
    if (index < PION1_N_PARAMS) {
        return banks[staged_bank][index];
    }
    return 0;
}
