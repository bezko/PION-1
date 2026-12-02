/*
 * PION/1 -- 1-bit delta-sigma output stage.
 *
 * The last thing between the mixer and the pin is one bit at 500 kHz.
 * Turning a *sum of amplitudes* into that bit is a 1-bit DAC problem, and
 * the only way to do it without dumping quantisation noise into the audio
 * band is noise shaping: a second-order error-feedback modulator pushes the
 * quantisation error up towards Nyquist, where the reconstruction filter
 * (and the piezo) removes it.
 *
 * Why the old wavetable approach could not work
 * ---------------------------------------------
 * The previous oscillator stored the sine as a 1-bit *density* table and
 * replayed it at a variable rate.  Its noise had already been shaped for a
 * 61 Hz waveform at 500 kHz; replaying it 4x or 7x faster scaled that
 * spectrum by the same factor and aliased it back into the audio band.  The
 * measured result was a 440 Hz tone with only ~4 dB of signal-to-noise, and
 * the three-voice mix was worse still -- white noise with a faint tone in
 * it, which is exactly what it sounded like.
 *
 * Modulating the summed amplitude at the output rate instead keeps the
 * noise shaping tied to the *output* rate, so the in-band noise floor is
 * ~65 dB down at every pitch (measured, see tests/).
 *
 * The modulator
 * -------------
 *   v  = x + 2*e1 - e2        second-order error feedback
 *   q  = sign(v)              one-bit output, +-FULL
 *   e1 = v - q                quantisation error, fed back
 *   e2 = previous e1
 *
 * State is int32: the integrators never exceed a few times full scale, and
 * the input is clamped to 75 % of full scale to keep the loop stable.
 */
#ifndef PION1_DAC_H
#define PION1_DAC_H

#include <stdint.h>

/* Full-scale level of the modulator's output. */
#define PION1_DAC_FULL 32767

/* Largest input the second-order loop stays stable with, in the same units. */
#define PION1_DAC_MAX_INPUT 24576

typedef struct {
    int32_t e1;
    int32_t e2;
} pion1_dac_t;

/* Reset the loop.  Do this before the first bit of a stream. */
void pion1_dac_init(pion1_dac_t *d);

/*
 * One modulator step on loop state held by the caller, returning the bit.
 *
 * This is the whole modulator; pion1_dac_bit() is a wrapper.  It is
 * inline, and takes the state as two locals' addresses rather than the
 * struct, because the synth runs it 32 times per word in the audio core's
 * innermost loop: out of line, the call and the reload of every voice's
 * state around it cost more than the arithmetic.
 *
 * The coefficients (2, -1) are the binomial ones: they give two zeros at
 * DC in the noise transfer function, i.e. 12 dB/octave of noise shaping
 * above the audio band.  The integrators are not saturated: clamping the
 * input to +-PION1_DAC_MAX_INPUT is what keeps the loop stable, and with
 * a stable loop they stay within a few times full scale.
 */
static inline uint32_t pion1_dac_step(int32_t *e1, int32_t *e2, int32_t x)
{
    int32_t v;
    int32_t q;

    if (x > PION1_DAC_MAX_INPUT) {
        x = PION1_DAC_MAX_INPUT;
    } else if (x < -PION1_DAC_MAX_INPUT) {
        x = -PION1_DAC_MAX_INPUT;
    }

    v = x + 2 * *e1 - *e2;
    q = (v >= 0) ? PION1_DAC_FULL : -PION1_DAC_FULL;
    *e2 = *e1;
    *e1 = v - q;

    return (v >= 0) ? 1u : 0u;
}

/*
 * Modulate one sample and return one bit.
 *
 * `x` is the summed voice amplitude in Q15-ish units: 0 is silence,
 * +-PION1_DAC_FULL would be a full-scale square wave.  Values outside
 * +-PION1_DAC_MAX_INPUT are clamped, which keeps the loop stable.
 */
static inline uint32_t pion1_dac_bit(pion1_dac_t *d, int32_t x)
{
    return pion1_dac_step(&d->e1, &d->e2, x);
}

/*
 * Modulate `n` samples (n <= 32) and pack them into one output word,
 * LSB first -- bit 0 is the earliest sample, matching the PIO's shift
 * direction.
 */
uint32_t pion1_dac_word(pion1_dac_t *d, const int32_t *x, uint32_t n);

#endif /* PION1_DAC_H */
