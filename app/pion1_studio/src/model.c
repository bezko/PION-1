/* PION/1 Studio -- the model the editor edits. */

#include "model.h"

void pion1_model_firmware(Pion1Model *m)
{
    static pion1_synth_t fresh;
    uint32_t id;

    pion1_synth_init(&fresh);
    m->master = 65535u;
    m->synth_on = 1u;
    for (id = 0; id < PION1_PARAM_COUNT; id++) {
        m->param[id] = pion1_synth_param_get(&fresh, id);
    }
}

void pion1_model_defaults(Pion1Model *m)
{
    uint32_t i;

    pion1_model_firmware(m);
    m->param[PION1_PARAM_FDN_WET] = 65536;
    for (i = 0; i < 8u; i++) {
        m->param[PION1_PARAM_FDN_TAP_VOL + i] = 0;
    }
}

void pion1_model_apply(Pion1Synth *s, const Pion1Model *oldm,
                       const Pion1Model *m)
{
    uint32_t id;

    pion1_synth_set_enabled(s, (int)m->synth_on);
    for (id = 0; id < PION1_PARAM_COUNT; id++) {
        if (!oldm || oldm->param[id] != m->param[id]) {
            (void)pion1_synth_param_set(s, id, m->param[id]);
        }
    }
}
