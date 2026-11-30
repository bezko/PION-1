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
 * Modulate one sample and return one bit.
 *
 * `x` is the summed voice amplitude in Q15-ish units: 0 is silence,
 * +-PION1_DAC_FULL would be a full-scale square wave.  Values outside
 * +-PION1_DAC_MAX_INPUT are clamped, which keeps the loop stable.
 */
uint32_t pion1_dac_bit(pion1_dac_t *d, int32_t x);

/*
 * Modulate `n` samples (n <= 32) and pack them into one output word,
 * LSB first -- bit 0 is the earliest sample, matching the PIO's shift
 * direction.
 */
uint32_t pion1_dac_word(pion1_dac_t *d, const int32_t *x, uint32_t n);

#endif /* PION1_DAC_H */
