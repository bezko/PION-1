#ifndef PION1_STUDIO_AUDIO_H
#define PION1_STUDIO_AUDIO_H

#include <stdint.h>
#include <SDL.h>

#include "model.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * The preview engine: the firmware's exact synth, ticked at the word rate
 * inside the SDL audio callback, and its 500 kHz one-bit stream played
 * through an emulation of the board's output stage (analog.h): a clean
 * band limit, then the chosen output circuit.  The DSP is emulation, not
 * a model -- what you hear is the board's bit stream.
 *
 * Note timing is quantized to the 64 us output word, exactly as on the
 * device; the GUI applies notes with the SDL audio lock held.
 */
typedef struct Pion1Audio Pion1Audio;

Pion1Audio *pion1_audio_create(uint32_t host_hz);
void        pion1_audio_destroy(Pion1Audio *a);
void        pion1_audio_start(Pion1Audio *a);
void        pion1_audio_stop(Pion1Audio *a);
void        pion1_audio_lock(Pion1Audio *a);
void        pion1_audio_unlock(Pion1Audio *a);

void        pion1_audio_apply_model(Pion1Audio *a, const Pion1Model *m);
void        pion1_audio_note(Pion1Audio *a, int pitch, int on);
void        pion1_audio_all_off(Pion1Audio *a);
void        pion1_audio_clear_filter(Pion1Audio *a);   /* kill ringing */
uint32_t    pion1_audio_voices(Pion1Audio *a);

/* Output circuit to emulate: a pion1_out_profile_t (analog.h).  The
 * default is PION1_OUT_RC, the documented reconstruction filter. */
void        pion1_audio_set_output(Pion1Audio *a, int profile);
uint32_t    pion1_audio_host_hz(Pion1Audio *a);

#ifdef __cplusplus
}
#endif

#endif
