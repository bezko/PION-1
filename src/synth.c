/* PION/1 -- the synth voice bank (see synth.h). */

#include "synth.h"

#include "ramfunc.h"
#include "sine_amp.h"

/* The 1-bit zero: 50 % density, i.e. "no signal" in the output domain. */
#define PION1_IDLE_WORD 0x55555555u

/* A gate long enough to mean "held until note off" (76 hours at 15 625
 * words/s).  The counter still ticks down; note_off zeroes it. */
#define PION1_HOLD_WORDS 0xFFFFFFFFu

/* Velocity is fixed: this POC responds to pitch only. */
#define PION1_SYNTH_VELOCITY 127u

#define PION1_SYNTH_VEL_SHIFT 7u

/*
 * Envelope presets.  Times are output words (64 us):
 *
 *   slow   250 ms attack, ~1.5 s release   (default: a pad on a piezo)
 *   pluck  1 ms attack,   ~30 ms release   (the old pluck envelope)
 *   pad    840 ms attack, ~3 s release
 *
 * The decay multiplier is the per-word gain in 16.16 while the voice is
 * released; the release shift subtracts (env >> shift) + 1 on top, so the
 * envelope reaches exactly zero instead of stalling where the integer
 * multiply rounds the change away.
 */
const pion1_synth_env_t pion1_synth_envs[] = {
    { "slow",  3855u, 17u,  65519u, 12u },
    { "pluck",   16u, 4096u, 65519u, 3u },
    { "pad",  12500u,  5u,  65527u, 13u },
};

const uint32_t pion1_synth_env_count =
    (uint32_t)(sizeof(pion1_synth_envs) / sizeof(pion1_synth_envs[0]));

/* ------------------------------------------------------------------ */
/* Voices                                                              */
/* ------------------------------------------------------------------ */

static void PION1_RAMFUNC(voice_silence)(pion1_synth_voice_t *p)
{
    p->env = 0;
    p->gate = 0;
    p->attack = 0;
    p->level = 0;
    p->active = 0;
    p->pitch = 0xFFu;
    p->hold = 0;
}

static pion1_synth_voice_t *voice_alloc(pion1_synth_t *s)
{
    pion1_synth_voice_t *best = &s->voice[0];
    uint32_t i;

    for (i = 0; i < PION1_SYNTH_VOICES; i++) {
        if (!s->voice[i].active && s->voice[i].env == 0u) {
            return &s->voice[i];
        }
        if (s->voice[i].env < best->env) {
            best = &s->voice[i];
        }
    }
    /* Every voice is busy: steal the quietest one. */
    return best;
}

/*
 * Start (or restart) a voice.  The phase resets to zero, which the attack
 * ramp makes inaudible; the FM settings are latched here.
 */
static void voice_start(pion1_synth_t *s, pion1_synth_voice_t *p,
                        uint32_t pitch)
{
    int32_t shifted = (int32_t)(pitch & 0x7Fu) + s->transpose;

    if (shifted < 0) {
        shifted = 0;
    } else if (shifted > 127) {
        shifted = 127;
    }

    p->increment = pion1_note_step[shifted];
    p->phase = 0;

    p->fm_increment = p->increment * s->fm_ratio;
    p->fm_k = s->fm_index_q8 << 9;
    p->fm_phase = 0;

    p->env = 0;
    p->level = 0;
    p->velocity = PION1_SYNTH_VELOCITY;
    p->gate = PION1_HOLD_WORDS;
    p->hold = 1;
    p->pitch = pitch & 0x7Fu;
    p->active = 1;
    p->attack = s->attack_words;
    p->attack_step = s->attack_step;
    p->decay_mul = s->decay_mul;
    p->release_shift = s->release_shift;
}

void pion1_synth_note_on(pion1_synth_t *s, uint8_t pitch)
{
    pion1_synth_voice_t *p = 0;
    uint32_t i;

    /* A repeated note takes back the voice it left behind, rather than
     * stealing another one and orphaning the first. */
    for (i = 0; i < PION1_SYNTH_VOICES; i++) {
        if (s->voice[i].active && s->voice[i].pitch == (uint32_t)pitch) {
            p = &s->voice[i];
            break;
        }
    }
    if (!p) {
        p = voice_alloc(s);
    }
    voice_start(s, p, pitch);

    /* A note re-excites the filter's tap envelopes (a no-op with the
     * default static preset). */
    pion1_fdn_retrigger_envs(&s->fdn);
}

void pion1_synth_note_off(pion1_synth_t *s, uint8_t pitch)
{
    uint32_t i;

    for (i = 0; i < PION1_SYNTH_VOICES; i++) {
        pion1_synth_voice_t *p = &s->voice[i];

        if (p->active && p->pitch == (uint32_t)pitch) {
            /* Release now, even mid-attack: no slow ramp should finish
             * after the key is up. */
            p->hold = 0;
            p->gate = 0;
            p->attack = 0;
        }
    }
}

void pion1_synth_all_notes_off(pion1_synth_t *s)
{
    uint32_t i;

    for (i = 0; i < PION1_SYNTH_VOICES; i++) {
        pion1_synth_voice_t *p = &s->voice[i];

        p->hold = 0;
        p->gate = 0;
        p->attack = 0;
    }
}

/* ------------------------------------------------------------------ */
/* Settings                                                            */
/* ------------------------------------------------------------------ */

void pion1_synth_init(pion1_synth_t *s)
{
    uint32_t i;

    for (i = 0; i < PION1_SYNTH_VOICES; i++) {
        pion1_synth_voice_t *p = &s->voice[i];

        p->phase = 0;
        p->increment = 0;
        p->fm_phase = 0;
        p->fm_increment = 0;
        p->fm_k = 0;
        p->velocity = 0;
        voice_silence(p);
    }
    pion1_dac_init(&s->dac);

    s->enabled = 1;
    s->transpose = 0;

    /* Morphing filter: armed but neutral (wet off, static envelopes). */
    pion1_fdn_init(&s->fdn);
    s->fdn_wet_prev = 0;
    s->fdn_on = 1u;

    /* Default sound: slow envelope, FM at ratio 1, index 0.35. */
    pion1_synth_set_env_preset(s, PION1_SYNTH_ENV_SLOW);
    s->fm_ratio = 1u;
    s->fm_index_q8 = 90u;
}

void pion1_synth_set_enabled(pion1_synth_t *s, int enabled)
{
    s->enabled = enabled ? 1u : 0u;
}

void pion1_synth_set_transpose(pion1_synth_t *s, int32_t semitones)
{
    if (semitones < -48) {
        semitones = -48;
    } else if (semitones > 48) {
        semitones = 48;
    }
    s->transpose = semitones;
}

void pion1_synth_set_fm(pion1_synth_t *s, uint32_t ratio, uint32_t index_q8)
{
    uint32_t i;

    if (ratio < 1u) {
        ratio = 1u;
    } else if (ratio > PION1_SYNTH_MAX_RATIO) {
        ratio = PION1_SYNTH_MAX_RATIO;
    }
    if (index_q8 > PION1_SYNTH_MAX_INDEX_Q8) {
        index_q8 = PION1_SYNTH_MAX_INDEX_Q8;
    }

    s->fm_ratio = ratio;
    s->fm_index_q8 = index_q8;

    /* Retune the voices that are already sounding: turning FM up or down
     * should be audible on a held chord, not only on the next note. */
    for (i = 0; i < PION1_SYNTH_VOICES; i++) {
        pion1_synth_voice_t *p = &s->voice[i];

        if (p->active) {
            p->fm_increment = p->increment * ratio;
            p->fm_k = index_q8 << 9;
        }
    }
}

void pion1_synth_set_env(pion1_synth_t *s, uint32_t attack_words,
                         uint32_t attack_step, uint32_t decay_mul,
                         uint32_t release_shift)
{
    s->attack_words = attack_words;
    s->attack_step = attack_step;
    s->decay_mul = decay_mul;
    s->release_shift = (release_shift > 24u) ? 24u : release_shift;
}

void pion1_synth_set_env_preset(pion1_synth_t *s, uint32_t index)
{
    const pion1_synth_env_t *e;

    if (index >= pion1_synth_env_count) {
        index = PION1_SYNTH_ENV_SLOW;
    }
    e = &pion1_synth_envs[index];
    pion1_synth_set_env(s, e->attack_words, e->attack_step, e->decay_mul,
                        e->release_shift);
}

/* ------------------------------------------------------------------ */
/* Audio                                                               */
/* ------------------------------------------------------------------ */

/* Advance one voice's envelope by one word and return its mixer level,
 * 0..65535.  Level is the envelope scaled by velocity and master. */
static uint32_t PION1_RAMFUNC(voice_tick)(pion1_synth_voice_t *p,
                                          uint32_t master)
{
    uint32_t level;

    if (!p->active) {
        return 0;
    }

    if (p->attack) {
        p->attack--;
        p->env += p->attack_step;
        if (p->env >= 65535u) {
            p->env = 65535u;
            p->attack = 0;
        }
    } else if (p->hold && p->gate) {
        /* Held note: sustain at full level until note off. */
        p->env = 65535u;
    } else {
        /* Released: exponential decay, with a decrement so it reaches
         * exactly zero rather than stalling at a small value. */
        p->env = (p->env * p->decay_mul) >> 16;
        if (p->env) {
            p->env--;
        }
    }

    if (p->gate) {
        p->gate--;
    } else if (p->env) {
        /* Saturating subtract: a plain subtraction underflows at zero and
         * wraps to full scale for one word, which is an audible click. */
        uint32_t drop = (p->env >> p->release_shift) + 1u;

        p->env = (p->env > drop) ? (p->env - drop) : 0u;
    }

    if (p->env == 0u) {
        voice_silence(p);
        return 0;
    }

    level = (p->env * p->velocity) >> PION1_SYNTH_VEL_SHIFT;
    if (level > 65535u) {
        level = 65535u;
    }

    /* Both factors are 16-bit, so the product fits in 32 bits exactly. */
    return (level * master) >> 16;
}

/*
 * Add one voice's 32 samples for this word into mix[] and advance its
 * phases by a word.  The phases are copied into locals so they stay in
 * registers for the loop, and the FM test is hoisted out of it: index 0
 * runs the plain loop and skips the modulator lookup entirely.
 */
static void PION1_RAMFUNC(render_voice)(pion1_synth_voice_t *p,
                                         int32_t *mix)
{
    const int32_t level = (int32_t)p->level;
    const uint32_t inc = p->increment;
    uint32_t ph = p->phase;
    uint32_t b;

    if (p->fm_k != 0u) {
        const uint32_t k = p->fm_k;
        const uint32_t fm_inc = p->fm_increment;
        uint32_t fm_ph = p->fm_phase;

        for (b = 0; b < 32u; b++) {
            /* Q15 modulator * Q8-ish depth -> phase offset.  The product
             * wraps modulo 2^32, which is exactly right: the phase domain
             * is modular, one cycle = 2^32. */
            uint32_t c = ph + (uint32_t)pion1_sine_amp_at(fm_ph) * k;

            /* Q15 sine * 0..65535 level -> +-32767. */
            mix[b] += (pion1_sine_amp_at(c) * level) >> 16;
            ph += inc;
            fm_ph += fm_inc;
        }
        p->fm_phase = fm_ph;
    } else {
        for (b = 0; b < 32u; b++) {
            mix[b] += (pion1_sine_amp_at(ph) * level) >> 16;
            ph += inc;
        }
    }
    p->phase = ph;
}

uint32_t PION1_RAMFUNC(pion1_synth_tick)(pion1_synth_t *s, uint32_t master)
{
    uint32_t i;
    uint32_t word = 0;
    uint32_t b;
    uint32_t any = 0;
    uint32_t shift;
    uint32_t peak = 0;
    int32_t word_mean = 0;
    int32_t wet = s->fdn_on ? s->fdn_wet_prev : 0;
    int32_t mix[32];

    if (!s->enabled) {
        /* The 1-bit zero, not 0: a zero word is full negative DC in the
         * density domain and would thump on mute. */
        return PION1_IDLE_WORD;
    }

    /* One envelope step per voice per word; the level is constant across
     * the 32 bits of the word, so it is computed once here. */
    for (i = 0; i < PION1_SYNTH_VOICES; i++) {
        pion1_synth_voice_t *p = &s->voice[i];

        p->level = voice_tick(p, master);
        if (p->level != 0u) {
            /* Largest amplitude this voice's sine can reach: Q15 sine
             * scaled by the level.  Summed over voices (not the max),
             * because the headroom question is about what they reach
             * together. */
            uint32_t a = (32767u * p->level) >> 16;

            any = 1u;
            peak += a;
        }
    }

    if (!any) {
        /*
         * Nothing sounding, but the filter may still be ringing.  Keep
         * ticking it so a released chord tails off into silence instead
         * of freezing; true silence is still the 1-bit zero with the
         * modulator reset.
         */
        if (s->fdn_on) {
            int32_t v = pion1_fdn_tick(&s->fdn, 0);

            s->fdn_wet_prev = v;
            if (v != 0) {
                uint32_t b2;
                int32_t av = (v < 0) ? -v : v;

                /* This word carries only the wet signal, so it can be
                 * scaled to the modulator's stable input on its own. */
                while (av > 24575) {
                    v >>= 1;
                    av >>= 1;
                }
                for (b2 = 0; b2 < 32u; b2++) {
                    if (pion1_dac_bit(&s->dac, v)) {
                        word |= 1u << b2;
                    }
                }
                return word;
            }
        } else {
            s->fdn_wet_prev = 0;
        }

        /* Nothing sounding and the filter is quiet: emit the 1-bit zero
         * and reset the modulator, so silence is exactly 0x55555555 and
         * the next note starts from a known state. */
        pion1_dac_init(&s->dac);
        return PION1_IDLE_WORD;
    }

    /*
     * Headroom from what the voices can actually reach plus the filter's
     * wet contribution (it is added to every bit of this word), not from
     * the voice count alone: the modulator input must stay within
     * +-PION1_DAC_MAX_INPUT (24576).  The shift is derived, so only a
     * sum that would actually exceed the limit is attenuated.
     */
    {
        uint32_t p = peak + (uint32_t)((wet < 0) ? -wet : wet);

        shift = 0u;
        while (p > 24575u) {
            p >>= 1;
            shift++;
        }
    }

    /*
     * Render the word in two passes:
     *   1. each sounding voice adds its 32 sine amplitudes, scaled by its
     *      envelope and with the carrier phase offset by the FM modulator,
     *      into mix[];
     *   2. each bit's sum is attenuated to peak at 0.75 of full scale and
     *      noise-shaped to one bit.
     *
     * Voice-major rather than bit-major on purpose: the M0+ has eight low
     * registers, and walking all the voices for every bit reloads and
     * stores every voice's phases 32 times a word.  One voice at a time
     * keeps its whole state in registers.  The sum is integer, so the
     * order of the additions does not change a single bit of the output.
     */
    for (b = 0; b < 32u; b++) {
        mix[b] = wet;
    }
    for (i = 0; i < PION1_SYNTH_VOICES; i++) {
        pion1_synth_voice_t *p = &s->voice[i];

        if (p->level != 0u) {
            render_voice(p, mix);
        }
    }

    {
        /* The modulator state lives in locals for the word, see dac.h. */
        int32_t e1 = s->dac.e1;
        int32_t e2 = s->dac.e2;

        for (b = 0; b < 32u; b++) {
            int32_t x = mix[b] >> shift;

            /* The word's mean feeds the filter (a boxcar lowpass); >> 5
             * is the same arithmetic-shift rounding this domain uses
             * everywhere. */
            word_mean += x;
            word |= pion1_dac_step(&e1, &e2, x) << b;
        }
        s->dac.e1 = e1;
        s->dac.e2 = e2;
    }

    /* One filter step per word.  Its wet output lands in the *next* word:
     * one word of latency in a delay network is on-brand. */
    s->fdn_wet_prev = s->fdn_on ? pion1_fdn_tick(&s->fdn, word_mean >> 5)
                                : 0;

    return word;
}
