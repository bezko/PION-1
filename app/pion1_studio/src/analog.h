#ifndef PION1_STUDIO_ANALOG_H
#define PION1_STUDIO_ANALOG_H

/*
 * PION/1 Studio -- the board's output stage, emulated.
 *
 * The firmware's 500 kHz one-bit stream goes in; host-rate audio comes
 * out, as it would leave the board's output circuit.  Three steps:
 *
 *   1. 500 kHz -> 62.5 kHz: a 256-tap Kaiser low-pass (cutoff 30 kHz,
 *      ~100 dB stopband), convolved with the output circuit's high
 *      poles sampled at 500 kHz, evaluated a byte of the stream at a time
 *      through lookup tables -- the input is one bit, so a tap costs no
 *      multiply.
 *   2. 62.5 kHz -> host rate: a 96-tap polyphase Kaiser sinc (cutoff
 *      22 kHz, ~90 dB stopband) at any ratio, phases interpolated.
 *   3. The output circuit's low-frequency sections (DC block, piezo
 *      resonance), at the host rate, where they are accurate.
 *
 * Steps 1-2 replace the old 32-bit boxcar, which let the modulator's
 * shaped noise (it lives above 20 kHz) fold back into the audio band.
 * The circuit's corner poles (9-16 kHz) are discretised at the bit rate,
 * not the host rate: at 48 kHz a bilinear pole is ~3 dB off by 20 kHz,
 * exactly where a second-order modulator's noise is.
 *
 * Plain C with no SDL, so it can be measured outside the app.
 */

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    PION1_OUT_IDEAL = 0,   /* the stream band-limited to 20 kHz, nothing else */
    PION1_OUT_RC = 1,      /* docs/HARDWARE.md filter: 2 RC poles at 9 kHz + DC block */
    PION1_OUT_PIEZO = 2,   /* GP15 bare: 1 kOhm + piezo (approximate response) */
    PION1_OUT_COUNT = 3
} pion1_out_profile_t;

#define PION1_OUT_S1_TAPS   384      /* 256-tap low-pass * 128-bit analog tail */
#define PION1_OUT_S2_TAPS    96
#define PION1_OUT_S2_PHASES 512
#define PION1_OUT_HIST      256      /* stage-1 history, power of two */
#define PION1_OUT_BIQUADS     4

typedef struct {
    double b0, b1, b2, a1, a2;
    double z1, z2;
} pion1_biquad_t;

typedef struct {
    /* Stage 1: lut[t][byte] = sum of 8 taps for that byte at offset t. */
    float lut[PION1_OUT_S1_TAPS / 8][256];
    uint8_t bytes[PION1_OUT_S1_TAPS / 8];   /* the last 32 bytes, ring */
    uint32_t byte_pos;

    /* Stage 2. */
    float h2[PION1_OUT_S2_PHASES + 1][PION1_OUT_S2_TAPS];
    float hist[PION1_OUT_HIST];
    uint64_t s1_count;          /* stage-1 samples produced */
    double pos;                 /* read position, in stage-1 samples */
    double step;                /* 62500 / host_hz */

    /* Stage 3. */
    uint32_t host_hz;
    pion1_out_profile_t profile;
    pion1_biquad_t bq[PION1_OUT_BIQUADS];
    uint32_t n_bq;
    double gain;
} pion1_out_t;

/* Build the tables and the analog model for `host_hz`.  Starts silent. */
void pion1_out_init(pion1_out_t *o, uint32_t host_hz, pion1_out_profile_t p);

/* Switch the analog model (clears only its state). */
void pion1_out_set_profile(pion1_out_t *o, pion1_out_profile_t p);

/* Nonzero while the next output sample still needs more input words. */
int pion1_out_needs_word(const pion1_out_t *o);

/* Feed one 32-bit output word (LSB = earliest bit, as the firmware). */
void pion1_out_push_word(pion1_out_t *o, uint32_t word);

/* One host-rate sample, nominally -1..+1. */
double pion1_out_sample(pion1_out_t *o);

/* A short name for the UI. */
const char *pion1_out_profile_name(pion1_out_profile_t p);

#ifdef __cplusplus
}
#endif

#endif
