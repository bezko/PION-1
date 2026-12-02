/*
 * PION/1 -- shared parameter block.
 *
 * Core 0 owns the UI and writes parameters; core 1 reads them.  The block
 * is double buffered for real: core 0 edits the *inactive* bank and then
 * publishes it with a single atomic store of the bank index.  Core 1
 * loads the index and reads only that bank, so it never sees a
 * half-written set of parameters -- not even mid-publish.
 *
 * A snapshot returned by pion1_params_read() stays valid and untouched
 * until the publish *after* next (the bank only becomes the staging
 * target on the following round), so one iteration of the audio loop can
 * read it directly without copying.
 *
 * The banks live in RAM (not flash): they are written at console speed
 * and read at the audio rate, and the RP2040's aligned 32-bit stores are
 * atomic with respect to the other core.
 */
#ifndef PION1_PARAMS_H
#define PION1_PARAMS_H

#include <stdint.h>

#define PION1_N_PARAMS 16
#define PION1_PARAM_BANKS 2

/* Parameter indices. */
enum {
    PION1_P_MASTER = 0,     /* master level, 0..65535 */
    PION1_P_WAVE1_FREQ = 1,
    PION1_P_WAVE1_LEVEL = 2,
    PION1_P_WAVE1_FM_FREQ = 3,
    PION1_P_WAVE1_FM_DEPTH = 4,
    PION1_P_WAVE1_SHAPE = 5,
    PION1_P_SAMP_RATE = 6,  /* playback rate of the captured stream */
    PION1_P_SAMP_LEVEL = 7,
    PION1_P_SAMP_TIER = 8,
    PION1_P_BOXCAR_LEN = 9,
    PION1_P_WG_FREQ = 10,
    PION1_P_WG_LEVEL = 11,
    PION1_P_WG_FEEDBACK = 12,
    PION1_P_IDLE = 13,      /* idle pattern for unused mixer slots */
    PION1_P_SYNTH_ON = 14,  /* 0 = mute, 1 = the synth sounds */
    PION1_P_VERSION = 15
};

/*
 * Publish the staged bank.  Called by core 0 only: the whole inactive
 * bank has been written before the store that makes it live, and that
 * store is a release, so a reader that sees the new index also sees the
 * new data.
 */
void pion1_params_publish(void);

/*
 * Read the live parameters.  Called by core 1 only.  Returns a pointer
 * into the live bank, valid and untouched until the publish after next.
 */
const uint32_t *pion1_params_read(void);

/*
 * Staging helpers, core 0 only.  They edit the bank that the next
 * pion1_params_publish() will make live.  An out-of-range index is
 * ignored (set) and reads back as zero (get).
 */
void pion1_params_stage_set(uint32_t index, uint32_t value);
uint32_t pion1_params_stage_get(uint32_t index);

#endif /* PION1_PARAMS_H */
