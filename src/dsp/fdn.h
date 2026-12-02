/*
 * PION/1 -- word-rate feedback delay network ("morphing filter").
 *
 * Eight delay lines of 32 words each (64 us per word), read through
 * fractional taps and cross-coupled by a signed 8x8 reinjection matrix.
 * The network runs once per output word on the audio core, entirely in
 * integer math, and its output is folded back into the voice mix as the
 * word's constant wet component (see pion1_synth_tick()).
 *
 * What it is
 * ----------
 * A tap N words long rings at 15625/N Hz, so the 32-word lines put
 * resonances from ~488 Hz up through the piezo band.  The matrix decides
 * whether the lines are independent resonators (diagonal-heavy) or one
 * diffuse ringing mass (Hadamard-like), and two things morph that colour:
 *
 *   - the matrix crossfades between two endpoints (A -> B) under a
 *     0..65535 `morph` position, recomputed every 16th word because a
 *     filter-shape gesture is slow compared with the word rate;
 *   - a shared LFO (a sine from the same Q15 table the synth uses)
 *     wiggles the effective morph position, so one knob gives the whole
 *     network a breathing, auto-morphing character.
 *
 * Per-line one-stage envelopes
 * ----------------------------
 * Every line's tap output has its own one-shot envelope: a start value,
 * a length in words and an end value, all signed with 32768 = +1.0
 * (so -32768 .. +32768 is -1 .. +1).  The
 * envelope is (re)triggered from the API -- the synth retriggers them on
 * note_on -- so each note can re-excite the filter, e.g. taps that bloom
 * on the attack and fade over a second.  With the default static
 * preset (start = end = +1, length 0) the envelopes are unity and the
 * network is a plain filter.
 *
 * Stability contract
 * ------------------
 * Matrix coefficients are signed 16.16 and clamped to +-1.0 per entry on
 * the way in, so no product can overflow the int32 accumulator.  For a
 * loop that decays, keep each matrix row's sum of magnitudes below 1.0
 * (65536); the defaults satisfy this, and any convex crossfade or
 * sign-balanced LFO of two such matrices is then also stable, because
 * the row-sum norm is convex.  Coefficients that violate it do not
 * crash anything -- the line writes saturate to int16 -- but the network
 * will ring forever and the DAC input clamp will turn the overload into
 * bursts of full-scale noise, which is the 1-bit DAC's idea of clipping.
 *
 * Like everything in src/dsp/, this file has no Pico SDK dependency and
 * is exercised by the host test suite and the renderers.
 */
#ifndef PION1_FDN_H
#define PION1_FDN_H

#include <stdint.h>

/* Lines in the network.  A power of two so the cross-coupling matrix can
 * be an exact (scaled) Hadamard. */
#define PION1_FDN_LINES 8u

/* Words per line.  32 words = 2.05 ms, so the longest tap (32 words) rings
 * at ~488 Hz and the shortest useful one (2 words) at ~7.8 kHz. */
#define PION1_FDN_LINE_WORDS 32u
#define PION1_FDN_LINE_MASK  (PION1_FDN_LINE_WORDS - 1u)

/* Largest matrix coefficient, 16.16 (unity).  Clamped on the way in so
 * the reinjection multiply-accumulate can stay in int32. */
#define PION1_FDN_MAT_MAX 65536

/* Matrix crossfade recomputation period, in words.  The lerped matrix is
 * data for the word loop, not a per-word signal: recomputing it every
 * 16th word keeps an 8x8 morph at ~40 cycles per word instead of ~640. */
#define PION1_FDN_RELERP_WORDS 16u

/* A morph position the relerp can never produce (it clamps to 0..65535):
 * marks the live matrix as out of date after an endpoint changes. */
#define PION1_FDN_MAT_STALE 0xFFFFFFFFu

/* Envelope presets for the tap gains. */
#define PION1_FDN_ENV_STATIC 0u   /* unity, no ramp (the default) */
#define PION1_FDN_ENV_FADE   1u   /* bloom to full, fade to zero over 1 s */

typedef struct {
    /* The delay lines.  `pos` is the next write slot, shared by all
     * lines; a tap reads `tap_q8` Q8 words behind the write head. */
    int16_t line[PION1_FDN_LINES][PION1_FDN_LINE_WORDS];
    uint32_t pos;
    uint32_t tap_q8[PION1_FDN_LINES];   /* 256 .. LINE_WORDS*256 */

    /* Reinjection matrix: two 16.16 endpoints and the lerped live copy. */
    int32_t mat_a[PION1_FDN_LINES][PION1_FDN_LINES];
    int32_t mat_b[PION1_FDN_LINES][PION1_FDN_LINES];
    int32_t mat[PION1_FDN_LINES][PION1_FDN_LINES];
    uint32_t morph;                     /* 0..65535 crossfade A -> B */
    uint32_t relerp_left;               /* words until the next relerp */
    uint32_t mat_pos;                   /* position `mat` was lerped at;
                                         * PION1_FDN_MAT_STALE = redo it */

    /* Shared LFO, applied to the effective morph position. */
    uint32_t lfo_phase;
    uint32_t lfo_increment;             /* phase step per word */
    uint32_t lfo_depth;                 /* 0..32768 excursion, Q15 scaled */

    /* Morph envelope: opens on a note, closes when the last key is up,
     * and adds `menv_amount * menv` to the morph position.  amount 0
     * (the default) leaves the morph alone. */
    uint32_t menv;                      /* 0..65536 */
    uint32_t menv_attack;               /* words left in the attack */
    uint32_t menv_attack_words;
    uint32_t menv_attack_step;
    uint32_t menv_release_words;
    uint32_t menv_frac;                 /* 15 fraction bits below menv */
    uint32_t menv_release_k;            /* fall per word, 0.32 (env.h) */
    uint32_t menv_decay_words;
    uint32_t menv_decay_k;              /* fall per word towards sustain */
    uint32_t menv_sustain;              /* 0..65536 level while held */
    uint32_t menv_gate;                 /* 1 while a key is held */
    int32_t menv_amount;                /* -65535..65535 of the morph range */

    /* Wet/dry: the tick() return value is scaled by this. */
    uint32_t wet;                       /* 0..65536, 65536 = unity */

    /* Output volume of each tap, signed Q15 (32768 = unity, the default):
     * the output is sum(tap * envelope * volume) / sqrt(8) * wet. */
    int32_t tap_vol[PION1_FDN_LINES];

    /* Multiplier on the live (morphed) matrix, 16.16, 0..2.0; 65536, the
     * default, leaves it exactly as lerped.  Each scaled coefficient is
     * still clamped to -65535..+65536, the range tick() relies on. */
    uint32_t coef_scale;

    /* Per-line one-stage tap-gain envelopes, signed Q15. */
    int32_t env_gain[PION1_FDN_LINES];  /* live gain */
    int32_t env_start[PION1_FDN_LINES];
    int32_t env_end[PION1_FDN_LINES];
    int32_t env_step[PION1_FDN_LINES];  /* per-word increment toward end */
    uint32_t env_words[PION1_FDN_LINES];
    uint32_t env_left[PION1_FDN_LINES]; /* words remaining in the ramp */
} pion1_fdn_t;

/* Set up the network: inharmonic default taps (32,29,23,19,17,13,11,7
 * words), a diagonal matrix A (independent resonators, gentle decay),
 * a scaled-Hadamard matrix B (one diffuse mass), morph at A, LFO off,
 * wet off, static unity envelopes. */
void pion1_fdn_init(pion1_fdn_t *f);

/*
 * Set one matrix endpoint (`which` 0 = A, 1 = B).  `rows` is 64 signed
 * 16.16 coefficients, row-major (row = destination line, column = source
 * line).  Entries are clamped to -65535 .. +65536 in 16.16 (one LSB
 * short of -1.0 at the bottom, which keeps the int32 reinjection product
 * from overflowing); see the stability contract above.
 */
void pion1_fdn_set_matrix(pion1_fdn_t *f, int which, const int32_t *rows);

/* One matrix entry (`which` 0 = A, 1 = B), clamped like set_matrix. */
void pion1_fdn_set_coef(pion1_fdn_t *f, int which, uint32_t row,
                        uint32_t col, int32_t value);

/* Set all tap positions at once, in Q8 words (256 = 1 word). */
void pion1_fdn_set_taps(pion1_fdn_t *f, const uint32_t *taps_q8);

/* Set one line's tap position, Q8 words, clamped to 256 .. 32 * 256. */
void pion1_fdn_set_tap(pion1_fdn_t *f, uint32_t line, uint32_t tap_q8);

/*
 * Set one line's tap-gain envelope: from `start` over `words` output
 * words to `end`, all signed with 32768 = +1.0 (-32768 .. +32768,
 * i.e. -1 .. +1; the unity value is exact, no truncation).  The
 * ramp starts immediately.  `words` = 0 jumps straight to `end` (the
 * static default is start = end = +1, length 0).
 */
void pion1_fdn_set_env(pion1_fdn_t *f, uint32_t line, int32_t start,
                       uint32_t words, int32_t end);

/* Restart every line's envelope from its stored start value.  The synth
 * calls this on note_on, so a note re-excites the filter. */
void pion1_fdn_retrigger_envs(pion1_fdn_t *f);

/*
 * Empty the delay lines and close the morph envelope, keeping every
 * setting: a voice's filter starting from silence, not from whatever its
 * last note left in it.
 */
void pion1_fdn_clear_state(pion1_fdn_t *f);

/* Apply an envelope preset to all lines (PION1_FDN_ENV_*). */
void pion1_fdn_set_env_preset(pion1_fdn_t *f, uint32_t preset);

/* Matrix crossfade position, 0..65535 (A .. B). */
void pion1_fdn_set_morph(pion1_fdn_t *f, uint32_t pos);

/*
 * Shared LFO: a sine at `increment` phase steps per word (one cycle is
 * 2^32; ~16536 is 0.6 Hz at the 15625 word/s rate), wiggling the
 * effective morph position by up to `depth` (0..32768, Q15-scaled
 * fraction of the full morph range).
 */
void pion1_fdn_set_lfo(pion1_fdn_t *f, uint32_t increment, uint32_t depth);

/* Wet level, 0..65536 (65536 = exact unity). */
void pion1_fdn_set_wet(pion1_fdn_t *f, uint32_t wet);

/* Output volume of one tap, 16.16, -65536..65536 (-1.0..+1.0). */
void pion1_fdn_set_tap_vol(pion1_fdn_t *f, uint32_t line, int32_t vol);

/* Multiplier on every reinjection coefficient, 16.16, 0..131072. */
void pion1_fdn_set_coef_scale(pion1_fdn_t *f, uint32_t scale);

/*
 * Morph envelope.  The attack is a linear ramp over `attack_words` (0 =
 * instant); the release is exponential, falling `release_k` / 2^32 of
 * the way per word (see pion1_env_fall_k() in synth.h, which the synth
 * uses to fill it; 0xFFFFFFFF is instant).
 * `amount` is signed: positive sweeps towards B, negative towards A.
 * The words values are kept only so they can be read back.
 */
void pion1_fdn_set_morph_env(pion1_fdn_t *f, uint32_t attack_words,
                             uint32_t attack_step, uint32_t release_words,
                             uint32_t release_k, int32_t amount);

/*
 * Morph envelope decay and sustain: after the attack the envelope falls
 * towards `sustain` (0..65536), `decay_k` / 2^32 of the way per word, and holds
 * there until the gate closes.  The default, sustain 65536, holds at full
 * and makes the decay a no-op.
 */
void pion1_fdn_set_morph_decay(pion1_fdn_t *f, uint32_t decay_words,
                               uint32_t decay_k, uint32_t sustain);

/* Open (1: restart the attack) or close (0: release) the morph envelope. */
void pion1_fdn_morph_env_gate(pion1_fdn_t *f, int on);

/*
 * Run the network for one output word.
 *
 * `x` is this word's input sample, Q15.  Returns the wet contribution
 * for the *next* word (one word of latency -- in a delay network that
 * is on-brand), already scaled by the tap envelopes and the wet level,
 * and guaranteed to fit int32.
 */
int32_t pion1_fdn_tick(pion1_fdn_t *f, int32_t x);

#endif /* PION1_FDN_H */
