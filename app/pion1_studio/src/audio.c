/* PION/1 Studio -- SDL audio preview of the exact firmware DSP. */

#include "audio.h"

#include <stdlib.h>
#include <string.h>

#include "analog.h"

struct Pion1Audio {
    pion1_synth_t synth;
    Pion1Model model;
    uint32_t host_hz;

    /* Audio-thread state: the board's output stage.  Each 32-bit word
     * the synth renders (64 us of the 500 kHz stream) goes straight in;
     * it asks for words as its read position needs them. */
    pion1_out_t out;

    SDL_AudioDeviceID dev;
};

static void callback(void *userdata, Uint8 *stream, int len)
{
    Pion1Audio *a = (Pion1Audio *)userdata;
    int16_t *out = (int16_t *)stream;
    int n = len / 2;
    int i;

    for (i = 0; i < n; i++) {
        double v;

        while (pion1_out_needs_word(&a->out)) {
            pion1_out_push_word(&a->out,
                                pion1_synth_tick(&a->synth, a->model.master));
        }
        v = pion1_out_sample(&a->out) * 32767.0;
        if (v > 32767.0) v = 32767.0;
        if (v < -32768.0) v = -32768.0;
        out[i] = (int16_t)v;
    }
}

Pion1Audio *pion1_audio_create(uint32_t host_hz)
{
    Pion1Audio *a = (Pion1Audio *)calloc(1, sizeof(Pion1Audio));
    SDL_AudioSpec want, have;

    if (!a) {
        return NULL;
    }
    a->host_hz = host_hz;
    pion1_model_defaults(&a->model);
    pion1_synth_init(&a->synth);
    pion1_model_apply(&a->synth, NULL, &a->model);

    SDL_zero(want);
    want.freq = (int)host_hz;
    want.format = AUDIO_S16SYS;
    want.channels = 1;
    want.samples = 1024;
    want.callback = callback;
    want.userdata = a;
    a->dev = SDL_OpenAudioDevice(NULL, 0, &want, &have,
                                 SDL_AUDIO_ALLOW_FREQUENCY_CHANGE);
    if (!a->dev) {
        free(a);
        return NULL;
    }
    /* The device opens paused; build the output stage for the rate it
     * actually runs at. */
    a->host_hz = (uint32_t)have.freq;
    pion1_out_init(&a->out, a->host_hz, PION1_OUT_RC);
    return a;
}

void pion1_audio_destroy(Pion1Audio *a)
{
    if (!a) return;
    if (a->dev) SDL_CloseAudioDevice(a->dev);
    free(a);
}

void pion1_audio_start(Pion1Audio *a) { SDL_PauseAudioDevice(a->dev, 0); }
void pion1_audio_stop(Pion1Audio *a)  { SDL_PauseAudioDevice(a->dev, 1); }
void pion1_audio_lock(Pion1Audio *a)   { SDL_LockAudioDevice(a->dev); }
void pion1_audio_unlock(Pion1Audio *a) { SDL_UnlockAudioDevice(a->dev); }

void pion1_audio_apply_model(Pion1Audio *a, const Pion1Model *m)
{
    pion1_model_apply(&a->synth, &a->model, m);
    a->model = *m;
}

void pion1_audio_note(Pion1Audio *a, int pitch, int on)
{
    SDL_LockAudioDevice(a->dev);
    if (on) pion1_synth_note_on(&a->synth, (uint8_t)pitch);
    else    pion1_synth_note_off(&a->synth, (uint8_t)pitch);
    SDL_UnlockAudioDevice(a->dev);
}

void pion1_audio_all_off(Pion1Audio *a)
{
    SDL_LockAudioDevice(a->dev);
    pion1_synth_all_notes_off(&a->synth);
    SDL_UnlockAudioDevice(a->dev);
}

void pion1_audio_clear_filter(Pion1Audio *a)
{
    SDL_LockAudioDevice(a->dev);
    {
        static const uint32_t later[] = {
            PION1_PARAM_MORPH_DECAY, PION1_PARAM_MORPH_SUSTAIN,
            PION1_PARAM_FDN_COEF_SCALE,
            PION1_PARAM_FDN_TAP_VOL + 0u, PION1_PARAM_FDN_TAP_VOL + 1u,
            PION1_PARAM_FDN_TAP_VOL + 2u, PION1_PARAM_FDN_TAP_VOL + 3u,
            PION1_PARAM_FDN_TAP_VOL + 4u, PION1_PARAM_FDN_TAP_VOL + 5u,
            PION1_PARAM_FDN_TAP_VOL + 6u, PION1_PARAM_FDN_TAP_VOL + 7u,
            PION1_PARAM_FDN_TRACK
        };
        uint32_t id;
        uint32_t i;

        /* A fresh network, then the editor's filter settings again (and
         * only those: the voice settings were never lost).  The filter's
         * numbers are one block plus the ones appended after it. */
        for (i = 0; i < PION1_SYNTH_VOICES; i++) {
            pion1_fdn_init(&a->synth.fdn[i]);
        }
        for (id = PION1_PARAM_FDN_WET; id < PION1_PARAM_FDN_MAT_B + 64u; id++) {
            (void)pion1_synth_param_set(&a->synth, id, a->model.param[id]);
        }
        for (i = 0; i < sizeof(later) / sizeof(later[0]); i++) {
            (void)pion1_synth_param_set(&a->synth, later[i],
                                        a->model.param[later[i]]);
        }
    }
    SDL_UnlockAudioDevice(a->dev);
}

void pion1_audio_set_output(Pion1Audio *a, int profile)
{
    SDL_LockAudioDevice(a->dev);
    pion1_out_set_profile(&a->out, (pion1_out_profile_t)profile);
    SDL_UnlockAudioDevice(a->dev);
}

uint32_t pion1_audio_host_hz(Pion1Audio *a) { return a->host_hz; }

uint32_t pion1_audio_voices(Pion1Audio *a)
{
    uint32_t n = 0, i;
    for (i = 0; i < PION1_SYNTH_VOICES; i++) {
        if (a->synth.voice[i].active) n++;
    }
    return n;
}
