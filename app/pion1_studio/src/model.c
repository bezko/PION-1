/* PION/1 Studio -- the model the editor edits. */

#include "model.h"

void pion1_model_defaults(Pion1Model *m)
{
    m->master = 65535;
    m->fm_index_q8 = 90;         /* 0.35 cycles, the firmware default */
    m->fm_ratio = 1;
    m->env_preset = 0;           /* slow */
    m->transpose = 0;
    m->synth_on = 1;

    m->fdn_wet = 0;              /* armed but neutral */
    m->fdn_morph = 0;
    m->fdn_lfo_depth = 0;
    m->fdn_env_fade = 0;
}

void pion1_model_apply(Pion1Synth *s, const Pion1Model *m)
{
    pion1_synth_set_enabled(s, (int)m->synth_on);
    pion1_synth_set_transpose(s, m->transpose);
    pion1_synth_set_fm(s, m->fm_ratio, m->fm_index_q8);
    pion1_synth_set_env_preset(s, m->env_preset);
    pion1_fdn_set_wet(&s->fdn, m->fdn_wet);
    pion1_fdn_set_morph(&s->fdn, m->fdn_morph);
    pion1_fdn_set_lfo(&s->fdn, PION1_MODEL_FDN_LFO_INC, m->fdn_lfo_depth);
    pion1_fdn_set_env_preset(&s->fdn,
                             m->fdn_env_fade ? PION1_FDN_ENV_FADE
                                             : PION1_FDN_ENV_STATIC);
}
