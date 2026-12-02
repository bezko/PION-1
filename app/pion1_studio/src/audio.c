/* PION/1 Studio -- SDL audio preview of the exact firmware DSP. */

#include "audio.h"

#include <stdlib.h>
#include <string.h>

#include "resample.h"

/* The bit rate the firmware shifts out at. */
#define PION1_FS_HZ 500000u
#define PION1_WORDS_PER_SEC 15625u

/*
 * The preview ring.  The firmware renders one 32-bit word per 64 us; we
 * render into a power-of-two ring of those words and let the resampler
 * read it as a continuous bit stream, exactly as the host renderers do.
 * 512 words = 32 ms, so the ring holds far more than one callback.
 */
#define RING_WORDS 512u
#define RING_MASK  (RING_WORDS - 1u)

struct Pion1Audio {
    pion1_synth_t synth;
    Pion1Model model;
    uint32_t host_hz;

    /* Audio-thread state: the bit stream and the decimator. */
    uint32_t ring[RING_WORDS];
    uint32_t next_word;      /* next ring slot to render into */
    pion1_resampler_t rs;

    SDL_AudioDeviceID dev;
};

static uint32_t step_for(uint32_t host_hz)
{
    return (uint32_t)(((uint64_t)PION1_FS_HZ << 16) / host_hz);
}

static void callback(void *userdata, Uint8 *stream, int len)
{
    Pion1Audio *a = (Pion1Audio *)userdata;
    int16_t *out = (int16_t *)stream;
    int n = len / 2;
    int i;

    for (i = 0; i < n; i++) {
        /* Keep the resampler's read window (its position plus the boxcar
         * length) inside freshly rendered words.  One output sample
         * consumes ~11 source bits at 44.1 kHz, so we render a new word
         * whenever the read position approaches the write head. */
        uint32_t read_word = (uint32_t)(a->rs.acc >> 16) >> 5;

        while ((a->next_word - read_word) < 3u) {
            a->ring[a->next_word & RING_MASK] =
                pion1_synth_tick(&a->synth, a->model.master);
            a->next_word++;
            read_word = (uint32_t)(a->rs.acc >> 16) >> 5;
        }

        {
            double level = pion1_resample_analog(&a->rs, a->ring,
                                                 RING_WORDS * 32u);
            double v = level * 32767.0;

            if (v > 32767.0) v = 32767.0;
            if (v < -32768.0) v = -32768.0;
            out[i] = (int16_t)v;
        }
    }
}

Pion1Audio *pion1_audio_create(uint32_t host_hz)
{
    Pion1Audio *a = (Pion1Audio *)calloc(1, sizeof(Pion1Audio));
    SDL_AudioSpec want, have;
    uint32_t i;

    if (!a) {
        return NULL;
    }
    a->host_hz = host_hz;
    pion1_model_defaults(&a->model);
    pion1_synth_init(&a->synth);
    pion1_model_apply(&a->synth, &a->model);
    pion1_resampler_init(&a->rs, PION1_TIER_BOXCAR, 32u, step_for(host_hz));

    for (i = 0; i < RING_WORDS; i++) {
        a->ring[i] = 0x55555555u;   /* the 1-bit zero */
    }
    a->next_word = 0u;

    SDL_zero(want);
    want.freq = (int)host_hz;
    want.format = AUDIO_S16SYS;
    want.channels = 1;
    want.samples = 1024;
    want.callback = callback;
    want.userdata = a;
    a->dev = SDL_OpenAudioDevice(NULL, 0, &want, &have, 0);
    if (!a->dev) {
        free(a);
        return NULL;
    }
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
    a->model = *m;
    pion1_model_apply(&a->synth, m);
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
    pion1_fdn_init(&a->synth.fdn);
    pion1_model_apply(&a->synth, &a->model);
    SDL_UnlockAudioDevice(a->dev);
}

uint32_t pion1_audio_voices(Pion1Audio *a)
{
    uint32_t n = 0, i;
    for (i = 0; i < PION1_SYNTH_VOICES; i++) {
        if (a->synth.voice[i].active) n++;
    }
    return n;
}
