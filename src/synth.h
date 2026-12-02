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
    uint32_t fm_k;          /* live modulator depth for this word:
                             * index_q8 << 9 scaled by the FM envelope;
                             * 0 = off */
    uint32_t fm_index_q8;   /* the voice's FM index before the envelope */
    uint32_t fm_env;        /* FM envelope, 0..65536 (65536 = full index) */
    uint32_t fm_attack;     /* words left in the FM envelope's attack */
    uint32_t fm_attack_step;
    uint32_t fm_frac;       /* 15 fraction bits below fm_env */
    uint32_t fm_release_k;  /* FM release, fall per word, 0.32 (env.h) */
    uint32_t fm_decay_k;    /* FM decay to sustain, fall per word, 0.32 */
    uint32_t fm_sustain;    /* FM envelope sustain, 0..65536 */
    uint32_t env;           /* amplitude envelope, 0..65535 */
    uint32_t velocity;      /* 1..127 (fixed at 127 for now) */
    uint32_t gate;          /* words left before release; 0 = released */
    uint32_t attack;        /* words left in the attack ramp */
    uint32_t attack_step;   /* envelope units per word during the attack */
    uint32_t decay_mul;     /* post-release decay, 16.16 per word */
    uint32_t release_shift; /* post-release subtract shift */
    uint32_t env_frac;      /* 15 fraction bits below env (curve stages) */
    uint32_t release_k;     /* editor-set release, fall per word, 0.32 */
    uint32_t amp_decay_k;   /* decay to sustain while held, 0.32 */
    uint32_t amp_sustain;   /* held level, 0..65535 */
    uint32_t level;         /* env * velocity * master, 0..65535 */
    uint32_t active;
    uint32_t pitch;         /* MIDI note this voice was started with */
    uint32_t hold;          /* 1 = sustain until note off */
    uint32_t track_note;    /* sounding note (after transpose), for tracking */
    uint32_t track_q16;     /* tap delay factor from tracking, 16.16 */
    int32_t wet_prev;       /* this voice's filter output, last word */
} pion1_synth_voice_t;

/* An envelope preset.  Times are in output words (64 us each). */
typedef struct {
    const char *name;
    uint32_t attack_words;   /* ramp length */
    uint32_t attack_step;    /* 65536 / attack_words, rounded up */
    uint32_t decay_mul;      /* 16.16 per-word decay after release */
    uint32_t release_shift;  /* env -= (env >> shift) + 1 per released word */
    uint32_t release_words;  /* nominal release time, for the editor */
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
    uint32_t release_words;  /* what decay_mul / release_k came from */
    uint32_t release_k;      /* editor-set release (release_shift 24) */
    uint32_t amp_decay_words;
    uint32_t amp_decay_k;
    uint32_t amp_sustain;    /* 0..65536; 65536 (default) = no decay */

    /* FM envelope: the index rises over the attack, holds while the key
     * is down and decays over the release.  `amount` is how much of the
     * index it controls: 0 leaves the index constant (the default),
     * 65536 sweeps it from zero.  The times are latched at note start;
     * the amount applies to sounding voices at their next envelope step. */
    uint32_t fm_env_attack_words;
    uint32_t fm_env_attack_step;
    uint32_t fm_env_release_words;
    uint32_t fm_env_release_k;
    uint32_t fm_env_amount;  /* 0..65536 */
    uint32_t fm_env_decay_words;
    uint32_t fm_env_decay_k;
    uint32_t fm_env_sustain; /* 0..65536 */

    /* Word-rate morphing filter (see fdn.h), one per voice: each voice's
     * oscillator feeds its own network, and the voice's amplitude
     * envelope (its VCA) scales oscillator and filter output together,
     * so the VCA comes after the filter.  The settings are shared -- a
     * parameter applies to all three -- while the state (lines, morph
     * envelope, tap envelopes) is per voice.  A voice's filter output
     * lands in its next word, constant across that word's 32 bits. */
    pion1_fdn_t fdn[PION1_SYNTH_VOICES];
    uint32_t fdn_on;        /* 0 = the filters are bypassed */

    /* Tap delays as set, before tracking scales them per voice. */
    uint32_t tap_base_q8[PION1_FDN_LINES];
    /* Keyboard tracking, 0..65536 (0..100 %): every tap delay is scaled
     * by 2^(-(note - 60) / 12 * tracking), so at 100 % an octave up
     * halves the delays and the resonances follow the note.  0, the
     * default, leaves the delays as set. */
    uint32_t fdn_track;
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
 * Envelope times in output words (64 us; 15625 words = 1 s).
 *
 * Attack is a linear ramp over `attack_words` (0 = instant).  Release is
 * exponential and reaches -60 dB after `release_words` (0 = instant).
 * set_amp_env replaces the preset's release curve with this one, applied
 * to notes started from now on.  set_fm_env applies to new notes too.
 */
void pion1_synth_set_amp_env(pion1_synth_t *s, uint32_t attack_words,
                             uint32_t release_words);
void pion1_synth_set_fm_env(pion1_synth_t *s, uint32_t attack_words,
                            uint32_t release_words, uint32_t amount);

/*
 * Decay and sustain, making each envelope an ADSR.  After the attack a
 * held note falls from full scale towards `sustain` (0..65536 = 0..100 %);
 * `decay_words` is the time for that distance to fall 60 dB (0 = jump
 * straight to sustain).  Sustain 65536, the default, holds at full and
 * leaves the sound exactly as it was without the stage.  Latched at note
 * start, like the other envelope times.
 */
void pion1_synth_set_amp_decay(pion1_synth_t *s, uint32_t decay_words,
                               uint32_t sustain);
void pion1_synth_set_fm_decay(pion1_synth_t *s, uint32_t decay_words,
                              uint32_t sustain);

/*
 * Per-word fall for an exponential stage that covers 60 dB of its
 * distance in `words` words: k = 2^32 * (1 - 10^(-3 / words)), as a 0.32
 * fraction for pion1_env_fall() (dsp/env.h).  0 words gives 0xFFFFFFFF,
 * an instant stage.  Computed exactly in integers, at setting time.
 */
uint32_t pion1_env_fall_k(uint32_t words);

/*
 * Per-word decay multiplier, 16.16, that falls 60 dB in `words` words:
 * 65536 * 10^(-3 / words), computed in integers (no floating point on
 * the firmware).  0 words gives 0, i.e. an instant release.
 */
uint32_t pion1_env_release_mul(uint32_t words);

/* Linear attack step that reaches full scale in `words` words. */
uint32_t pion1_env_attack_step(uint32_t words);

/*
 * Each voice's filter follows its note: the tap envelopes retrigger and
 * the morph envelope opens on the voice's note_on (with the default
 * static preset and morph amount 0 both are no-ops), the morph envelope
 * releases on its note_off, and a voice starting from silence starts
 * with empty delay lines.
 */

/* ------------------------------------------------------------------ */
/* Parameters by number                                                */
/* ------------------------------------------------------------------ */

/*
 * Every editable setting, by a stable number, so the editor and the
 * board's SysEx handler drive the bank through one table and cannot
 * drift apart.  Values are integers in the DSP's own units:
 *
 *   FM_INDEX        Q8 cycles, 0..1024        FM_RATIO       1..4
 *   TRANSPOSE       semitones, -48..48 (signed)
 *   *_ATTACK        words, 0 = instant        *_RELEASE      words to -60 dB
 *   FM_ENV_AMOUNT   0..65536 of the index     FDN_WET        0..65536
 *   FDN_MORPH       0..65535                  FDN_LFO_RATE   phase step/word
 *   FDN_LFO_DEPTH   0..32768                  FDN_TAP_FADE   0 static, 1 fade
 *   MORPH_ENV_AMOUNT  signed, -65535..65535 added to the morph position
 *   FDN_TAP + i     line i's tap, Q8 words, 256..8192
 *   FDN_MAT_A/B + row*8 + col   matrix entry, signed 16.16
 *
 * Numbers are part of the SysEx protocol: append, never renumber.
 */
#define PION1_PARAM_FM_INDEX          0u
#define PION1_PARAM_FM_RATIO          1u
#define PION1_PARAM_TRANSPOSE         2u
#define PION1_PARAM_AMP_ATTACK        3u
#define PION1_PARAM_AMP_RELEASE       4u
#define PION1_PARAM_FM_ATTACK         5u
#define PION1_PARAM_FM_RELEASE        6u
#define PION1_PARAM_FM_ENV_AMOUNT     7u
#define PION1_PARAM_FDN_WET           8u
#define PION1_PARAM_FDN_MORPH         9u
#define PION1_PARAM_FDN_LFO_RATE     10u
#define PION1_PARAM_FDN_LFO_DEPTH    11u
#define PION1_PARAM_FDN_TAP_FADE     12u
#define PION1_PARAM_MORPH_ATTACK     13u
#define PION1_PARAM_MORPH_RELEASE    14u
#define PION1_PARAM_MORPH_ENV_AMOUNT 15u
#define PION1_PARAM_FDN_TAP          16u   /* + line, 8 entries */
#define PION1_PARAM_FDN_MAT_A        32u   /* + row * 8 + col, 64 entries */
#define PION1_PARAM_FDN_MAT_B        96u   /* + row * 8 + col, 64 entries */
#define PION1_PARAM_AMP_DECAY       160u
#define PION1_PARAM_AMP_SUSTAIN     161u   /* 0..65536 */
#define PION1_PARAM_FM_DECAY        162u
#define PION1_PARAM_FM_SUSTAIN      163u   /* 0..65536 */
#define PION1_PARAM_MORPH_DECAY     164u
#define PION1_PARAM_MORPH_SUSTAIN   165u   /* 0..65536 */
#define PION1_PARAM_FDN_COEF_SCALE  166u   /* 16.16, 0..131072 */
#define PION1_PARAM_FDN_TAP_VOL     167u   /* + line, 8 entries, 16.16 signed */
#define PION1_PARAM_FDN_TRACK       175u   /* 0..65536 = 0..100 % */
#define PION1_PARAM_COUNT           176u

/* Set one parameter (clamped to its range).  Returns 0 for an unknown
 * number, 1 otherwise.  Called from the audio core only. */
int pion1_synth_param_set(pion1_synth_t *s, uint32_t id, int32_t value);

/* Read one parameter back in the same units.  Unknown numbers read 0. */
int32_t pion1_synth_param_get(const pion1_synth_t *s, uint32_t id);

/*
 * Render the next output word and advance every voice by one word (64 us).
 *
 * `master` is a 0..65535 gain on top of the note envelopes.  Silence is
 * returned as 0x55555555, the 1-bit zero -- not 0, which in this domain is
 * full negative DC.
 */
uint32_t pion1_synth_tick(pion1_synth_t *s, uint32_t master);

#endif /* PION1_SYNTH_H */
