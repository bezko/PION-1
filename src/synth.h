/*
 * PION/1 -- the synth voice bank.
 *
 * This is the instrument: a small polyphonic sine bank with phase
 * modulation (FM) and an amplitude envelope, rendered straight into the
 * 1-bit delta-sigma output stage.  There is no sequencer, no note table and
 * no self-playing arrangement -- the notes come from the MIDI input (or
 * from the host renderer, which drives the same API).
 *
 * Signal chain, per voice, per bit:
 *
 *   modulator phase -> sine_amp -> phase offset
 *                                     |
 *   carrier phase ----> (+) ---------> sine_amp -> * envelope level
 *
 * and then the sum of the voices goes through the second-order modulator
 * in dac.c to produce one bit.  Both sines live in the amplitude domain, so
 * the noise shaping stays tied to the 500 kHz output rate at every pitch
 * (see src/dsp/dac.h).
 *
 * Envelope
 * --------
 * A one-shot attack ramp, a sustain at full level while the key is down,
 * and an exponential release.  Attack length and release rate are voice
 * settings, latched at note start; the presets below are the ones the
 * console and the host renderer expose.  "slow" is the default: a 250 ms
 * attack and a ~1.5 s release, which suits a piezo disc and a pad.
 *
 * FM
 * --
 * `ratio` sets the modulator frequency as a multiple of the carrier
 * (1..4, integer) and `index_q8` sets the deviation in cycles (Q8, so 256
 * = one full cycle of carrier phase deviation).  index 0 disables the
 * modulator entirely, which also saves the second sine lookup per bit.
 *
 * Nothing here depends on the Pico SDK: the same code is compiled into the
 * host renderer and into the tests.
 */
#ifndef PION1_SYNTH_H
#define PION1_SYNTH_H

#include <stdint.h>

#include "dac.h"
#include "fdn.h"

/* Voices in the bank.  Small on purpose: every voice costs two sine
 * lookups per output bit on the audio core. */
#define PION1_SYNTH_VOICES 3u

/* Highest modulator ratio. */
#define PION1_SYNTH_MAX_RATIO 4u

/* Largest FM index, in Q8 cycles (4.0 cycles of phase deviation). */
#define PION1_SYNTH_MAX_INDEX_Q8 1024u

/*
 * MIDI note -> phase increment at the 500 kHz bit rate, 32-bit phase where
 * one cycle is 2^32.  Generated table (src/synth_table.c).
 */
extern const uint32_t pion1_note_step[128];

typedef struct {
    uint32_t phase;         /* carrier phase, one cycle = 2^32 */
    uint32_t increment;     /* carrier phase step per bit */
    uint32_t fm_phase;      /* modulator phase */
    uint32_t fm_increment;  /* modulator phase step per bit */
    uint32_t fm_k;          /* modulator depth: index_q8 << 9; 0 = off */
    uint32_t env;           /* amplitude envelope, 0..65535 */
    uint32_t velocity;      /* 1..127 (fixed at 127 for now) */
    uint32_t gate;          /* words left before release; 0 = released */
    uint32_t attack;        /* words left in the attack ramp */
    uint32_t attack_step;   /* envelope units per word during the attack */
    uint32_t decay_mul;     /* post-release decay, 16.16 per word */
    uint32_t release_shift; /* post-release subtract shift */
    uint32_t level;         /* env * velocity * master, 0..65535 */
    uint32_t active;
    uint32_t pitch;         /* MIDI note this voice was started with */
    uint32_t hold;          /* 1 = sustain until note off */
} pion1_synth_voice_t;

/* An envelope preset.  Times are in output words (64 us each). */
typedef struct {
    const char *name;
    uint32_t attack_words;   /* ramp length */
    uint32_t attack_step;    /* 65536 / attack_words, rounded up */
    uint32_t decay_mul;      /* 16.16 per-word decay after release */
    uint32_t release_shift;  /* env -= (env >> shift) + 1 per released word */
} pion1_synth_env_t;

#define PION1_SYNTH_ENV_SLOW  0u
#define PION1_SYNTH_ENV_PLUCK 1u
#define PION1_SYNTH_ENV_PAD   2u

extern const pion1_synth_env_t pion1_synth_envs[];
extern const uint32_t pion1_synth_env_count;

typedef struct {
    pion1_synth_voice_t voice[PION1_SYNTH_VOICES];
    pion1_dac_t dac;
    uint32_t enabled;
    int32_t transpose;      /* semitones added at note start */

    /* Voice settings, latched at note start (FM also retunes the voices
     * that are already sounding, so the change is audible immediately). */
    uint32_t fm_ratio;      /* 1..PION1_SYNTH_MAX_RATIO */
    uint32_t fm_index_q8;   /* 0..PION1_SYNTH_MAX_INDEX_Q8 */
    uint32_t attack_words;
    uint32_t attack_step;
    uint32_t decay_mul;
    uint32_t release_shift;

    /* Word-rate morphing filter (see fdn.h).  Runs on the summed voice
     * mix once per word; fdn_wet_prev is the previous word's wet output,
     * injected as a constant across the current word's 32 bits. */
    pion1_fdn_t fdn;
    int32_t fdn_wet_prev;
    uint32_t fdn_on;        /* 0 = the filter is bypassed */
} pion1_synth_t;

/* Set up the bank, silent: slow envelope, FM on at ratio 1, index 0.35. */
void pion1_synth_init(pion1_synth_t *s);

/*
 * MIDI note control.  note_on starts a voice at `pitch` (transposed) and
 * holds it until the matching note_off releases it.  Velocity is not
 * decoded yet, so every note plays at the same level.  A repeated note
 * re-uses the voice it left behind.  A fourth note steals the quietest
 * voice.  all_notes_off releases everything (CC 120 / 123).
 *
 * Called from the audio core only.
 */
void pion1_synth_note_on(pion1_synth_t *s, uint8_t pitch);
void pion1_synth_note_off(pion1_synth_t *s, uint8_t pitch);
void pion1_synth_all_notes_off(pion1_synth_t *s);

/* Mute without losing the voices: a muted synth returns the 1-bit zero. */
void pion1_synth_set_enabled(pion1_synth_t *s, int enabled);

/*
 * Transpose at note start, clamped to -48..+48 semitones.  Notes already
 * sounding keep their pitch.  Exists because the transducer may only
 * radiate part of the spectrum.
 */
void pion1_synth_set_transpose(pion1_synth_t *s, int32_t semitones);

/*
 * FM settings.  `ratio` is clamped to 1..4, `index_q8` to 0..1024.
 * Applies to sounding voices immediately.
 */
void pion1_synth_set_fm(pion1_synth_t *s, uint32_t ratio, uint32_t index_q8);

/* Envelope settings, applied to notes started from now on. */
void pion1_synth_set_env(pion1_synth_t *s, uint32_t attack_words,
                         uint32_t attack_step, uint32_t decay_mul,
                         uint32_t release_shift);
void pion1_synth_set_env_preset(pion1_synth_t *s, uint32_t index);

/*
 * The morphing filter's per-line tap envelopes retrigger on every
 * note_on, so each note re-excites the filter.  With the default
 * static preset this is a no-op.
 */

/*
 * Render the next output word and advance every voice by one word (64 us).
 *
 * `master` is a 0..65535 gain on top of the note envelopes.  Silence is
 * returned as 0x55555555, the 1-bit zero -- not 0, which in this domain is
 * full negative DC.
 */
uint32_t pion1_synth_tick(pion1_synth_t *s, uint32_t master);

#endif /* PION1_SYNTH_H */
