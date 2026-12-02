#ifndef PION1_STUDIO_MODEL_H
#define PION1_STUDIO_MODEL_H

#include <stdint.h>
#include "synth.h"

#ifdef __cplusplus
extern "C" {
#endif

/* The LFO rate the firmware uses: ~0.6 Hz at the 15625 word/s rate. */
#define PION1_MODEL_FDN_LFO_INC 16536u

typedef pion1_synth_t Pion1Synth;

/*
 * The set of parameters the editor edits.  This mirrors exactly what the
 * firmware console exposes (main.c's g_* variables), nothing more.
 */
typedef struct {
    uint32_t master;         /* 0..65535 */
    uint32_t fm_index_q8;    /* 0..1024 (4 cycles) */
    uint32_t fm_ratio;       /* 1..4 */
    uint32_t env_preset;     /* 0 slow, 1 pluck, 2 pad */
    int32_t  transpose;      /* semitones, clamped -48..48 */
    uint32_t synth_on;       /* mute flag */

    uint32_t fdn_wet;        /* 0..65536 */
    uint32_t fdn_morph;      /* 0..65535 */
    uint32_t fdn_lfo_depth;  /* 0..32768 */
    uint32_t fdn_env_fade;   /* 0 static, 1 fade */
} Pion1Model;

/* The firmware's default sound (and the app's startup model). */
void pion1_model_defaults(Pion1Model *m);

/* Push the model into the portable synth (the exact firmware DSP). */
void pion1_model_apply(Pion1Synth *s, const Pion1Model *m);

#ifdef __cplusplus
}
#endif

#endif
