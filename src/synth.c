/* PION/1 -- the synth voice bank (see synth.h). */

#include "synth.h"

#include "env.h"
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

/* A release shift at or above this marks an editor-set release curve
 * (set_amp_env): the multiplier alone, rounded, with no extra subtract.
 * The presets use smaller shifts and keep their original arithmetic. */
#define PION1_RELEASE_SHIFT_CURVE 24u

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
    { "slow",  3855u, 17u,  65519u, 12u, 23438u },
    { "pluck",   16u, 4096u, 65519u, 3u,   469u },
    { "pad",  12500u,  5u,  65527u, 13u, 46875u },
};

const uint32_t pion1_synth_env_count =
    (uint32_t)(sizeof(pion1_synth_envs) / sizeof(pion1_synth_envs[0]));

/* ------------------------------------------------------------------ */
/* Envelope arithmetic                                                 */
/* ------------------------------------------------------------------ */

/* 65536 * 2^(-i/16), i = 0..16: one octave of 2^-x in sixteenths. */
static const uint32_t k_exp2_neg[17] = {
    65536u, 62757u, 60097u, 57549u, 55109u, 52773u, 50535u, 48393u,
    46341u, 44376u, 42495u, 40693u, 38968u, 37316u, 35734u, 34219u,
    32768u
};

/* log2(1000) in 16.16: the exponent of a 60 dB fall. */
#define PION1_LOG2_1000_Q16 653118u

/*
 * 65536 * 2^-x for x >= 0 in 16.16 (0 once x reaches 16 octaves).  Whole
 * octaves are a shift, sixteenths of an octave come exactly from the
 * table, and the rest, r < 1/16 octave, from e^-y = 1 - y + y^2/2 with
 * y = r * ln 2 < 0.044 (error y^3/6 < 2e-5, under one count).  Used at
 * setting and note-on time only, so the one 64-bit multiply costs
 * nothing.
 */
static uint32_t exp2_neg_q16(uint32_t x)
{
    uint32_t n = x >> 16;
    uint32_t f = x & 0xFFFFu;
    uint32_t idx = f >> 12;
    uint32_t y = ((f & 0xFFFu) * 45426u) >> 16;   /* r * ln 2, Q16 */
    uint32_t e = 65536u - y + ((y * y) >> 17);

    if (n >= 16u) {
        return 0u;
    }
    return (uint32_t)(((uint64_t)k_exp2_neg[idx] * e) >> 16) >> n;
}

uint32_t pion1_env_release_mul(uint32_t words)
{
    uint32_t v;

    if (words == 0u) {
        return 0u;
    }

    /*
     * mul = 2^-x with x = log2(1000) / words.  A release is very close to
     * unity, so its time lives in 1 - mul: linear interpolation in the
     * table was ~1.5 % off there; exp2_neg_q16() is exact to a count.
     */
    v = exp2_neg_q16((PION1_LOG2_1000_Q16 + words / 2u) / words);
    return (v > 65535u) ? 65535u : v;
}

/* ln(1000) in 32.32: the exponent of a 60 dB fall. */
#define PION1_LN1000_Q32 29668460618ull

uint32_t pion1_env_fall_k(uint32_t words)
{
    uint64_t y;
    uint64_t term;
    int64_t sum;
    uint32_t n;
    uint32_t halvings = 0u;

    if (words == 0u) {
        return 0xFFFFFFFFu;
    }
    /*
     * e^-y with y = ln(1000) / words, in 0.32.  y is halved below 1/2 (only
     * stages under ~1 ms need it) so a short Taylor series is exact to a
     * few units of 2^-32, then squared back up.  1 - e^-y is what sets
     * the time, and for a 20 s stage it is only ~95000 / 2^32, so it has
     * to come from a 32-bit fraction: a 16.16 multiplier rounds it by up
     * to 30 %.  Runs when a setting changes, never per word.
     */
    y = (PION1_LN1000_Q32 + words / 2u) / words;
    while (y > (1ull << 31)) {
        y >>= 1;
        halvings++;
    }
    sum = (int64_t)1 << 32;
    term = (uint64_t)1 << 32;
    for (n = 1u; n <= 12u; n++) {
        term = ((term * y) >> 32) / n;
        sum += (n & 1u) ? -(int64_t)term : (int64_t)term;
    }
    while (halvings--) {
        sum = (int64_t)(((uint64_t)sum * (uint64_t)sum) >> 32);
    }
    {
        uint64_t k = ((uint64_t)1 << 32) - (uint64_t)sum;

        if (k == 0u) {
            k = 1u;
        }
        return (k > 0xFFFFFFFFull) ? 0xFFFFFFFFu : (uint32_t)k;
    }
}

uint32_t pion1_env_attack_step(uint32_t words)
{
    return words ? (65535u + words - 1u) / words : 65535u;
}

/* The same for the FM and morph envelopes, whose full scale is 65536
 * (exact unity) rather than the amplitude envelope's 65535. */
static uint32_t unit_attack_step(uint32_t words)
{
    return words ? (65536u + words - 1u) / words : 65536u;
}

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
    p->wet_prev = 0;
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
 * The modulator depth for a word: the index scaled by the FM envelope,
 * where `amount` (0..65536) is the share of the index the envelope
 * controls.  At amount 0, or with the envelope fully open, this is
 * exactly index_q8 << 9, the depth the bank used before it had an FM
 * envelope.
 */
static uint32_t PION1_RAMFUNC(fm_depth)(const pion1_synth_voice_t *p,
                                        uint32_t amount)
{
    /* gain = 65536 - amount * (1 - env), all 0..65536.  The product is
     * formed from amount / 2 so it stays inside 32 bits. */
    uint32_t gain = 65536u -
                    (((amount >> 1) * (65536u - p->fm_env)) >> 15);

    /* index (<= 2^10) * gain (<= 2^16) fits; >> 7 is << 9 then >> 16. */
    return (p->fm_index_q8 * gain) >> 7;
}

/*
 * Tap delay factor for keyboard tracking, 16.16:
 * 2^(-(note - 60) / 12 * track), track 0..65536.  Notes above C4 shorten
 * the delays (up to 2^-5.6 at note 127), notes below lengthen them (the
 * taps then clamp at the line length).  track 0 is exactly 1.0.
 */
static uint32_t track_factor(uint32_t track, uint32_t note)
{
    int32_t x = ((int32_t)note - 60) * (int32_t)track / 12;   /* octaves, Q16 */
    uint32_t ax;
    uint32_t n;

    if (x >= 0) {
        return exp2_neg_q16((uint32_t)x);
    }
    /* 2^|x| = 2^n * 2^-(n - |x|), n = ceil(|x|) <= 5 octaves. */
    ax = (uint32_t)(-x);
    n = (ax + 0xFFFFu) >> 16;
    return exp2_neg_q16((n << 16) - ax) << n;
}

/* Set voice i's filter taps: the base delays scaled by its tracking. */
static void apply_taps(pion1_synth_t *s, uint32_t i)
{
    uint32_t factor = s->voice[i].track_q16;
    uint32_t l;

    for (l = 0; l < PION1_FDN_LINES; l++) {
        uint64_t q = ((uint64_t)s->tap_base_q8[l] * factor) >> 16;

        /* set_tap clamps to 1..32 words. */
        pion1_fdn_set_tap(&s->fdn[i], l,
                          (q > 0xFFFFFFFFull) ? 0xFFFFFFFFu : (uint32_t)q);
    }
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

    /* This voice's filter: empty if the voice was silent (a fresh note,
     * not a retrigger of a sounding one), its taps tracked to the note,
     * and its envelopes started. */
    {
        uint32_t i = (uint32_t)(p - s->voice);
        pion1_fdn_t *f = &s->fdn[i];

        if (!p->active) {
            pion1_fdn_clear_state(f);
            p->wet_prev = 0;
        }
        p->track_note = (uint32_t)shifted;
        p->track_q16 = track_factor(s->fdn_track, p->track_note);
        apply_taps(s, i);
        pion1_fdn_retrigger_envs(f);
        pion1_fdn_morph_env_gate(f, 1);
    }

    p->fm_increment = p->increment * s->fm_ratio;
    p->fm_index_q8 = s->fm_index_q8;
    p->fm_phase = 0;

    /* FM envelope.  With no attack it starts open, so the first word
     * plays the full index exactly as before there was an envelope. */
    p->fm_attack = s->fm_env_attack_words;
    p->fm_attack_step = s->fm_env_attack_step;
    p->fm_release_k = s->fm_env_release_k;
    p->fm_decay_k = s->fm_env_decay_k;
    p->fm_sustain = s->fm_env_sustain;
    p->fm_env = p->fm_attack ? 0u : 65536u;
    p->fm_frac = 0u;
    p->fm_k = fm_depth(p, s->fm_env_amount);

    /* With no attack the envelope starts at full, so the decay stage
     * still runs from the top (the first word held at full sounds the
     * same as the old jump from zero to full). */
    p->env = s->attack_words ? 0u : 65535u;
    p->env_frac = 0u;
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
    p->amp_decay_k = s->amp_decay_k;
    p->release_k = s->release_k;
    p->amp_sustain = (s->amp_sustain > 65535u) ? 65535u : s->amp_sustain;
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
            p->fm_attack = 0;
            pion1_fdn_morph_env_gate(&s->fdn[i], 0);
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
        p->fm_attack = 0;
        pion1_fdn_morph_env_gate(&s->fdn[i], 0);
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
        p->fm_index_q8 = 0;
        p->fm_env = 65536u;
        p->fm_attack = 0;
        p->fm_attack_step = 0;
        p->fm_frac = 0;
        p->fm_release_k = 0xFFFFFFFFu;
        p->fm_decay_k = 0xFFFFFFFFu;
        p->fm_sustain = 65536u;
        p->env_frac = 0;
        p->release_k = 0xFFFFFFFFu;
        p->amp_decay_k = 0xFFFFFFFFu;
        p->amp_sustain = 65535u;
        p->velocity = 0;
        p->track_note = 60u;
        p->track_q16 = 65536u;
        voice_silence(p);
    }
    pion1_dac_init(&s->dac);

    s->enabled = 1;
    s->transpose = 0;

    /* Morphing filters: armed but neutral (wet off, static envelopes),
     * no tracking. */
    for (i = 0; i < PION1_SYNTH_VOICES; i++) {
        pion1_fdn_init(&s->fdn[i]);
    }
    for (i = 0; i < PION1_FDN_LINES; i++) {
        s->tap_base_q8[i] = s->fdn[0].tap_q8[i];
    }
    s->fdn_track = 0u;
    s->fdn_on = 1u;

    /* Default sound: slow envelope, FM at ratio 1, index 0.35. */
    pion1_synth_set_env_preset(s, PION1_SYNTH_ENV_SLOW);
    s->fm_ratio = 1u;
    s->fm_index_q8 = 90u;

    /* FM envelope: present but neutral (amount 0). */
    s->fm_env_attack_words = 0u;
    s->fm_env_attack_step = 65536u;
    s->fm_env_release_words = 0u;
    s->fm_env_release_k = 0xFFFFFFFFu;   /* instant */
    s->fm_env_amount = 0u;

    /* Decay / sustain: sustain at full, so neither stage moves. */
    pion1_synth_set_amp_decay(s, 0u, 65536u);
    pion1_synth_set_fm_decay(s, 0u, 65536u);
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
            p->fm_index_q8 = index_q8;
            p->fm_k = fm_depth(p, s->fm_env_amount);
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
    s->release_words = e->release_words;
}

void pion1_synth_set_amp_env(pion1_synth_t *s, uint32_t attack_words,
                             uint32_t release_words)
{
    pion1_synth_set_env(s, attack_words, pion1_env_attack_step(attack_words),
                        pion1_env_release_mul(release_words),
                        PION1_RELEASE_SHIFT_CURVE);
    s->release_words = release_words;
    s->release_k = pion1_env_fall_k(release_words);
}

void pion1_synth_set_fm_env(pion1_synth_t *s, uint32_t attack_words,
                            uint32_t release_words, uint32_t amount)
{
    s->fm_env_attack_words = attack_words;
    s->fm_env_attack_step = unit_attack_step(attack_words);
    s->fm_env_release_words = release_words;
    s->fm_env_release_k = pion1_env_fall_k(release_words);
    s->fm_env_amount = (amount > 65536u) ? 65536u : amount;
}

void pion1_synth_set_amp_decay(pion1_synth_t *s, uint32_t decay_words,
                               uint32_t sustain)
{
    s->amp_decay_words = decay_words;
    s->amp_decay_k = pion1_env_fall_k(decay_words);
    s->amp_sustain = (sustain > 65536u) ? 65536u : sustain;
}

void pion1_synth_set_fm_decay(pion1_synth_t *s, uint32_t decay_words,
                              uint32_t sustain)
{
    s->fm_env_decay_words = decay_words;
    s->fm_env_decay_k = pion1_env_fall_k(decay_words);
    s->fm_env_sustain = (sustain > 65536u) ? 65536u : sustain;
}

/* ------------------------------------------------------------------ */
/* Audio                                                               */
/* ------------------------------------------------------------------ */

/* Advance one voice's envelopes by one word and return its mixer level,
 * 0..65535.  Level is the envelope scaled by velocity and master;
 * `fm_amount` is the bank's FM envelope amount. */
static uint32_t PION1_RAMFUNC(voice_tick)(pion1_synth_voice_t *p,
                                          uint32_t master,
                                          uint32_t fm_amount)
{
    uint32_t level;

    if (!p->active) {
        return 0;
    }

    if (p->attack) {
        p->attack--;
        p->env += p->attack_step;
        p->env_frac = 0u;
        if (p->env >= 65535u) {
            p->env = 65535u;
            p->attack = 0;
        }
    } else if (p->hold && p->gate) {
        /* Held note: decay to the sustain level and stay there until note
         * off.  At the default sustain (full) this holds at 65535. */
        pion1_env_fall(&p->env, &p->env_frac, p->amp_sustain,
                       p->amp_decay_k);
    } else if (p->release_shift >= PION1_RELEASE_SHIFT_CURVE) {
        /* An editor-set release: an exact exponential (env.h). */
        pion1_env_fall(&p->env, &p->env_frac, 0u, p->release_k);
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
    } else if (p->env && p->release_shift < PION1_RELEASE_SHIFT_CURVE) {
        /* Saturating subtract: a plain subtraction underflows at zero and
         * wraps to full scale for one word, which is an audible click. */
        uint32_t drop = (p->env >> p->release_shift) + 1u;

        p->env = (p->env > drop) ? (p->env - drop) : 0u;
    }

    if (p->env == 0u) {
        voice_silence(p);
        return 0;
    }

    /* FM envelope: same shape as the amplitude one, with its own times.
     * Only touched while it moves, and the depth is only recomputed then,
     * so a voice with a resting envelope costs nothing extra. */
    if (p->fm_attack) {
        p->fm_attack--;
        p->fm_env += p->fm_attack_step;
        p->fm_frac = 0u;
        if (p->fm_env >= 65536u || p->fm_attack == 0u) {
            p->fm_env = 65536u;
            p->fm_attack = 0u;
        }
        p->fm_k = fm_depth(p, fm_amount);
    } else if (p->hold && p->gate) {
        if (p->fm_env != p->fm_sustain || p->fm_frac != 0u) {
            pion1_env_fall(&p->fm_env, &p->fm_frac, p->fm_sustain,
                           p->fm_decay_k);
            p->fm_k = fm_depth(p, fm_amount);
        }
    } else if (p->fm_env != 0u || p->fm_frac != 0u) {
        pion1_env_fall(&p->fm_env, &p->fm_frac, 0u, p->fm_release_k);
        p->fm_k = fm_depth(p, fm_amount);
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
static int32_t PION1_RAMFUNC(render_voice)(pion1_synth_voice_t *p,
                                            int32_t *mix)
{
    const int32_t level = (int32_t)p->level;
    const uint32_t inc = p->increment;
    uint32_t ph = p->phase;
    uint32_t b;
    int32_t osc = 0;    /* the word's raw (pre-VCA) samples: filter input */

    if (p->fm_k != 0u) {
        const uint32_t k = p->fm_k;
        const uint32_t fm_inc = p->fm_increment;
        uint32_t fm_ph = p->fm_phase;

        for (b = 0; b < 32u; b++) {
            /* Q15 modulator * Q8-ish depth -> phase offset.  The product
             * wraps modulo 2^32, which is exactly right: the phase domain
             * is modular, one cycle = 2^32. */
            uint32_t c = ph + (uint32_t)pion1_sine_amp_at(fm_ph) * k;
            int32_t v = pion1_sine_amp_at(c);

            /* Q15 sine * 0..65535 level -> +-32767. */
            mix[b] += (v * level) >> 16;
            osc += v;
            ph += inc;
            fm_ph += fm_inc;
        }
        p->fm_phase = fm_ph;
    } else {
        for (b = 0; b < 32u; b++) {
            int32_t v = pion1_sine_amp_at(ph);

            mix[b] += (v * level) >> 16;
            osc += v;
            ph += inc;
        }
    }
    p->phase = ph;
    return osc;
}

uint32_t PION1_RAMFUNC(pion1_synth_tick)(pion1_synth_t *s, uint32_t master)
{
    uint32_t i;
    uint32_t word = 0;
    uint32_t b;
    uint32_t any = 0;
    uint32_t shift;
    uint32_t peak = 0;
    int32_t wet_sum = 0;
    int32_t osc[PION1_SYNTH_VOICES];
    int32_t mix[32];

    if (!s->enabled) {
        /* The 1-bit zero, not 0: a zero word is full negative DC in the
         * density domain and would thump on mute. */
        return PION1_IDLE_WORD;
    }

    /*
     * One envelope step per voice per word; the level is constant across
     * the 32 bits of the word, so it is computed once here.  The level is
     * the voice's VCA, and it scales both the oscillator and the voice's
     * filter output: the VCA comes after the filter.
     */
    for (i = 0; i < PION1_SYNTH_VOICES; i++) {
        pion1_synth_voice_t *p = &s->voice[i];

        p->level = voice_tick(p, master, s->fm_env_amount);
        if (p->level != 0u) {
            int32_t w = p->wet_prev;
            int32_t wet = (w * (int32_t)p->level) >> 16;
            /* Largest amplitude this voice can reach: Q15 sine plus its
             * filter output, scaled by the level.  Summed over voices
             * (not the max), because the headroom question is about what
             * they reach together. */
            uint32_t a = (32767u * p->level) >> 16;

            a += (uint32_t)((wet < 0) ? -wet : wet);
            wet_sum += wet;
            any = 1u;
            peak += a;
        }
    }

    if (!any) {
        /* Nothing sounding.  With the VCA after the filter a silent voice
         * is silent filter and all, so this is true silence: emit the
         * 1-bit zero and reset the modulator, so silence is exactly
         * 0x55555555 and the next note starts from a known state. */
        pion1_dac_init(&s->dac);
        return PION1_IDLE_WORD;
    }

    /*
     * Headroom from what the voices can actually reach, not from the
     * voice count alone: the modulator input must stay within
     * +-PION1_DAC_MAX_INPUT (24576).  The shift is derived, so only a
     * sum that would actually exceed the limit is attenuated.
     */
    shift = 0u;
    while (peak > 24575u) {
        peak >>= 1;
        shift++;
    }

    /*
     * Render the word in two passes:
     *   1. each sounding voice adds its 32 sine amplitudes, scaled by its
     *      envelope and with the carrier phase offset by the FM modulator,
     *      into mix[] (which starts at the voices' VCA'd filter outputs);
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
        mix[b] = wet_sum;
    }
    for (i = 0; i < PION1_SYNTH_VOICES; i++) {
        pion1_synth_voice_t *p = &s->voice[i];

        osc[i] = (p->level != 0u) ? render_voice(p, mix) : 0;
    }

    {
        /* The modulator state lives in locals for the word, see dac.h. */
        int32_t e1 = s->dac.e1;
        int32_t e2 = s->dac.e2;

        for (b = 0; b < 32u; b++) {
            word |= pion1_dac_step(&e1, &e2, mix[b] >> shift) << b;
        }
        s->dac.e1 = e1;
        s->dac.e2 = e2;
    }

    /*
     * One filter step per sounding voice per word, fed with the voice's
     * raw oscillator: the word's mean (a boxcar lowpass), halved for
     * headroom in the lines.  Its output lands in the voice's *next*
     * word: one word of latency in a delay network is on-brand.  A
     * silent voice's filter does not run; it is cleared at its next note.
     */
    for (i = 0; i < PION1_SYNTH_VOICES; i++) {
        pion1_synth_voice_t *p = &s->voice[i];

        if (p->level != 0u && s->fdn_on) {
            int32_t v = pion1_fdn_tick(&s->fdn[i], osc[i] >> 6);

            p->wet_prev = (v > 32767) ? 32767 : ((v < -32767) ? -32767 : v);
        } else {
            p->wet_prev = 0;
        }
    }

    return word;
}

/* ------------------------------------------------------------------ */
/* Parameters by number                                                */
/* ------------------------------------------------------------------ */

static uint32_t clamp_u(int32_t v, uint32_t lo, uint32_t hi)
{
    if (v < (int32_t)lo) {
        return lo;
    }
    if ((uint32_t)v > hi) {
        return hi;
    }
    return (uint32_t)v;
}

/* Envelope times are capped at ~67 s: long enough for any patch, and
 * small enough that the step and multiplier arithmetic stays exact. */
#define PION1_PARAM_MAX_WORDS 1048575u

/* The filter settings, applied to one network.  Every voice's network
 * gets the same call, so they stay identical; the `f->` values read here
 * are the same in all of them.  Returns 0 for a non-filter number. */
static int fdn_param_set(pion1_fdn_t *f, uint32_t id, int32_t value,
                         uint32_t w)
{
    if (id >= PION1_PARAM_FDN_MAT_A && id < PION1_PARAM_FDN_MAT_B + 64u) {
        uint32_t k = (id - PION1_PARAM_FDN_MAT_A) & 63u;

        pion1_fdn_set_coef(f, id >= PION1_PARAM_FDN_MAT_B ? 1 : 0,
                           k >> 3, k & 7u, value);
        return 1;
    }
    if (id >= PION1_PARAM_FDN_TAP_VOL && id < PION1_PARAM_FDN_TAP_VOL + 8u) {
        pion1_fdn_set_tap_vol(f, id - PION1_PARAM_FDN_TAP_VOL, value);
        return 1;
    }

    switch (id) {
    case PION1_PARAM_FDN_WET:
        pion1_fdn_set_wet(f, clamp_u(value, 0u, 65536u));
        return 1;
    case PION1_PARAM_FDN_MORPH:
        pion1_fdn_set_morph(f, clamp_u(value, 0u, 65535u));
        return 1;
    case PION1_PARAM_FDN_LFO_RATE:
        pion1_fdn_set_lfo(f, (uint32_t)value, f->lfo_depth);
        return 1;
    case PION1_PARAM_FDN_LFO_DEPTH:
        pion1_fdn_set_lfo(f, f->lfo_increment, clamp_u(value, 0u, 32768u));
        return 1;
    case PION1_PARAM_FDN_TAP_FADE:
        pion1_fdn_set_env_preset(f, value ? PION1_FDN_ENV_FADE
                                          : PION1_FDN_ENV_STATIC);
        return 1;
    case PION1_PARAM_MORPH_ATTACK:
        pion1_fdn_set_morph_env(f, w, unit_attack_step(w),
                                f->menv_release_words, f->menv_release_k,
                                f->menv_amount);
        return 1;
    case PION1_PARAM_MORPH_RELEASE:
        pion1_fdn_set_morph_env(f, f->menv_attack_words, f->menv_attack_step,
                                w, pion1_env_fall_k(w), f->menv_amount);
        return 1;
    case PION1_PARAM_MORPH_ENV_AMOUNT:
        pion1_fdn_set_morph_env(f, f->menv_attack_words, f->menv_attack_step,
                                f->menv_release_words, f->menv_release_k,
                                value);
        return 1;
    case PION1_PARAM_MORPH_DECAY:
        pion1_fdn_set_morph_decay(f, w, pion1_env_fall_k(w),
                                  f->menv_sustain);
        return 1;
    case PION1_PARAM_MORPH_SUSTAIN:
        pion1_fdn_set_morph_decay(f, f->menv_decay_words, f->menv_decay_k,
                                  clamp_u(value, 0u, 65536u));
        return 1;
    case PION1_PARAM_FDN_COEF_SCALE:
        pion1_fdn_set_coef_scale(f, clamp_u(value, 0u, 131072u));
        return 1;
    default:
        return 0;
    }
}

int pion1_synth_param_set(pion1_synth_t *s, uint32_t id, int32_t value)
{
    uint32_t w = clamp_u(value, 0u, PION1_PARAM_MAX_WORDS);
    uint32_t i;

    if (fdn_param_set(&s->fdn[0], id, value, w)) {
        for (i = 1; i < PION1_SYNTH_VOICES; i++) {
            (void)fdn_param_set(&s->fdn[i], id, value, w);
        }
        return 1;
    }
    if (id >= PION1_PARAM_FDN_TAP && id < PION1_PARAM_FDN_TAP + 8u) {
        /* The base delay; each voice's filter gets it scaled by that
         * voice's tracking, sounding voices included. */
        s->tap_base_q8[id - PION1_PARAM_FDN_TAP] = clamp_u(value, 256u, 8192u);
        for (i = 0; i < PION1_SYNTH_VOICES; i++) {
            apply_taps(s, i);
        }
        return 1;
    }

    switch (id) {
    case PION1_PARAM_FDN_TRACK:
        /* Retracks the sounding voices too, so the change is heard. */
        s->fdn_track = clamp_u(value, 0u, 65536u);
        for (i = 0; i < PION1_SYNTH_VOICES; i++) {
            s->voice[i].track_q16 = track_factor(s->fdn_track,
                                                 s->voice[i].track_note);
            apply_taps(s, i);
        }
        return 1;
    case PION1_PARAM_FM_INDEX:
        pion1_synth_set_fm(s, s->fm_ratio,
                           clamp_u(value, 0u, PION1_SYNTH_MAX_INDEX_Q8));
        return 1;
    case PION1_PARAM_FM_RATIO:
        pion1_synth_set_fm(s, clamp_u(value, 1u, PION1_SYNTH_MAX_RATIO),
                           s->fm_index_q8);
        return 1;
    case PION1_PARAM_TRANSPOSE:
        pion1_synth_set_transpose(s, value);
        return 1;
    case PION1_PARAM_AMP_ATTACK:
        pion1_synth_set_amp_env(s, w, s->release_words);
        return 1;
    case PION1_PARAM_AMP_RELEASE:
        pion1_synth_set_amp_env(s, s->attack_words, w);
        return 1;
    case PION1_PARAM_FM_ATTACK:
        pion1_synth_set_fm_env(s, w, s->fm_env_release_words,
                               s->fm_env_amount);
        return 1;
    case PION1_PARAM_FM_RELEASE:
        pion1_synth_set_fm_env(s, s->fm_env_attack_words, w,
                               s->fm_env_amount);
        return 1;
    case PION1_PARAM_FM_ENV_AMOUNT:
        pion1_synth_set_fm_env(s, s->fm_env_attack_words,
                               s->fm_env_release_words,
                               clamp_u(value, 0u, 65536u));
        return 1;
    case PION1_PARAM_AMP_DECAY:
        pion1_synth_set_amp_decay(s, w, s->amp_sustain);
        return 1;
    case PION1_PARAM_AMP_SUSTAIN:
        pion1_synth_set_amp_decay(s, s->amp_decay_words,
                                  clamp_u(value, 0u, 65536u));
        return 1;
    case PION1_PARAM_FM_DECAY:
        pion1_synth_set_fm_decay(s, w, s->fm_env_sustain);
        return 1;
    case PION1_PARAM_FM_SUSTAIN:
        pion1_synth_set_fm_decay(s, s->fm_env_decay_words,
                                 clamp_u(value, 0u, 65536u));
        return 1;
    default:
        return 0;
    }
}

int32_t pion1_synth_param_get(const pion1_synth_t *s, uint32_t id)
{
    /* The filter settings are the same in every voice's network. */
    const pion1_fdn_t *f = &s->fdn[0];

    if (id >= PION1_PARAM_FDN_MAT_A && id < PION1_PARAM_FDN_MAT_B + 64u) {
        uint32_t k = (id - PION1_PARAM_FDN_MAT_A) & 63u;

        return (id >= PION1_PARAM_FDN_MAT_B) ? f->mat_b[k >> 3][k & 7u]
                                             : f->mat_a[k >> 3][k & 7u];
    }
    if (id >= PION1_PARAM_FDN_TAP && id < PION1_PARAM_FDN_TAP + 8u) {
        return (int32_t)s->tap_base_q8[id - PION1_PARAM_FDN_TAP];
    }
    if (id >= PION1_PARAM_FDN_TAP_VOL && id < PION1_PARAM_FDN_TAP_VOL + 8u) {
        return f->tap_vol[id - PION1_PARAM_FDN_TAP_VOL] * 2;
    }

    switch (id) {
    case PION1_PARAM_FM_INDEX:         return (int32_t)s->fm_index_q8;
    case PION1_PARAM_FM_RATIO:         return (int32_t)s->fm_ratio;
    case PION1_PARAM_TRANSPOSE:        return s->transpose;
    case PION1_PARAM_AMP_ATTACK:       return (int32_t)s->attack_words;
    case PION1_PARAM_AMP_RELEASE:      return (int32_t)s->release_words;
    case PION1_PARAM_FM_ATTACK:        return (int32_t)s->fm_env_attack_words;
    case PION1_PARAM_FM_RELEASE:       return (int32_t)s->fm_env_release_words;
    case PION1_PARAM_FM_ENV_AMOUNT:    return (int32_t)s->fm_env_amount;
    case PION1_PARAM_FDN_WET:          return (int32_t)f->wet;
    case PION1_PARAM_FDN_MORPH:        return (int32_t)f->morph;
    case PION1_PARAM_FDN_LFO_RATE:     return (int32_t)f->lfo_increment;
    case PION1_PARAM_FDN_LFO_DEPTH:    return (int32_t)f->lfo_depth;
    case PION1_PARAM_FDN_TAP_FADE:     return f->env_words[0] ? 1 : 0;
    case PION1_PARAM_MORPH_ATTACK:     return (int32_t)f->menv_attack_words;
    case PION1_PARAM_MORPH_RELEASE:    return (int32_t)f->menv_release_words;
    case PION1_PARAM_MORPH_ENV_AMOUNT: return f->menv_amount;
    case PION1_PARAM_AMP_DECAY:        return (int32_t)s->amp_decay_words;
    case PION1_PARAM_AMP_SUSTAIN:      return (int32_t)s->amp_sustain;
    case PION1_PARAM_FM_DECAY:         return (int32_t)s->fm_env_decay_words;
    case PION1_PARAM_FM_SUSTAIN:       return (int32_t)s->fm_env_sustain;
    case PION1_PARAM_MORPH_DECAY:      return (int32_t)f->menv_decay_words;
    case PION1_PARAM_MORPH_SUSTAIN:    return (int32_t)f->menv_sustain;
    case PION1_PARAM_FDN_COEF_SCALE:   return (int32_t)f->coef_scale;
    case PION1_PARAM_FDN_TRACK:        return (int32_t)s->fdn_track;
    default:                           return 0;
    }
}
