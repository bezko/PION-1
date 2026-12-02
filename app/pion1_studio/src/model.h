#ifndef PION1_STUDIO_MODEL_H
#define PION1_STUDIO_MODEL_H

#include <stdint.h>
#include "synth.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef pion1_synth_t Pion1Synth;

/*
 * What the editor edits.
 *
 * `param` is indexed by the firmware's own parameter numbers
 * (PION1_PARAM_* in synth.h), in the DSP's own units, and applied through
 * the same pion1_synth_param_set() the board's SysEx handler calls -- so
 * the preview and the board cannot disagree about what a value means.
 *
 * Master and mute are not synth parameters: on the board they live in
 * the console's parameter bank, so they still travel as console keys.
 */
typedef struct {
    uint32_t master;         /* 0..65535 */
    uint32_t synth_on;       /* 0 = muted */
    int32_t param[PION1_PARAM_COUNT];
} Pion1Model;

/* The firmware's boot state, read back from a freshly initialised synth. */
void pion1_model_firmware(Pion1Model *m);

/*
 * The editor's starting point: the boot state, except that the filter's
 * level is set by the per-tap volumes rather than wet, so wet is pinned
 * at 100 % and the taps keep the firmware's 100 %.  The filter is
 * therefore heard from the start, so its settings are too; lowering
 * every tap volume to 0 gives the boot sound.
 */
void pion1_model_defaults(Pion1Model *m);

/*
 * Push the model into the synth.  Only parameters that differ from
 * `oldm` are applied; oldm NULL applies every one.  Applying only the
 * changes matters: setting an envelope parameter switches the bank from
 * the preset's release arithmetic to the editor's curve, so an untouched
 * setting must stay untouched.
 */
void pion1_model_apply(Pion1Synth *s, const Pion1Model *oldm,
                       const Pion1Model *m);

#ifdef __cplusplus
}
#endif

#endif
