/* PION/1 -- word-rate feedback delay network (see fdn.h). */

#include "fdn.h"

#include "ramfunc.h"
#include "sine_amp.h"

/* Wet defaults: the network is armed but neutral.  Wet off means the
 * tick is silent and cheap to ignore downstream, so the synth's default
 * sound is unchanged until the console turns the filter up. */
#define PION1_FDN_DEFAULT_WET 0u

/* LFO default rate, phase steps per word.  2^32/15625 * 0.6 Hz. */
#define PION1_FDN_DEFAULT_LFO_INC 16536u

/* The 1.0 envelope gain.  32768, not 32767: (tap * 32768) >> 15 is an
 * exact pass-through, so a unity tap neither attenuates nor truncates. */
#define PION1_FDN_ENV_ONE 32768

/* Clamp a signed gain to the +-1.0 envelope range (32768 = +1.0). */
static int32_t clamp_env(int32_t v)
{
    if (v > PION1_FDN_ENV_ONE) {
        return PION1_FDN_ENV_ONE;
    }
    if (v < -PION1_FDN_ENV_ONE) {
        return -PION1_FDN_ENV_ONE;
    }
    return v;
}

static int32_t sat16(int32_t v)
{
    if (v > 32767) {
        return 32767;
    }
    if (v < -32768) {
        return -32768;
    }
    return v;
}

/* ------------------------------------------------------------------ */
/* Setup                                                               */
/* ------------------------------------------------------------------ */

void pion1_fdn_init(pion1_fdn_t *f)
{
    /* Inharmonic default taps, in Q8 words: 32, 29, 23, 19, 17, 13, 11, 7.
     * Near-prime spacings so the eight resonances do not stack into one
     * comb: ~488, 539, 679, 822, 920, 1202, 1420, 2232 Hz. */
    static const uint32_t taps[PION1_FDN_LINES] = {
        32u, 29u, 23u, 19u, 17u, 13u, 11u, 7u
    };
    uint32_t i;
    uint32_t j;

    for (i = 0; i < PION1_FDN_LINES; i++) {
        for (j = 0; j < PION1_FDN_LINE_WORDS; j++) {
            f->line[i][j] = 0;
        }
        f->tap_q8[i] = taps[i] << 8;
    }
    f->pos = 0u;

    /* Matrix A: diagonal, gentle decay -- eight independent resonators. */
    for (i = 0; i < PION1_FDN_LINES; i++) {
        for (j = 0; j < PION1_FDN_LINES; j++) {
            f->mat_a[i][j] = (i == j) ? 39321 : 0;   /* 0.6 in 16.16 */
            f->mat_b[i][j] = 0;
        }
    }

    /*
     * Matrix B: a Hadamard cross-coupling scaled to 0.7 row sum, so the
     * eight lines become one diffuse, ringing mass and every row is a
     * contraction.  Sign pattern: s(i,j) = (-1)^popcount(i & j).
     */
    for (i = 0; i < PION1_FDN_LINES; i++) {
        for (j = 0; j < PION1_FDN_LINES; j++) {
            /* Parity of the three index bits, spelled out rather than
             * __builtin_popcount, which MSVC (the Studio build on
             * Windows) does not have. */
            uint32_t x = i & j;
            uint32_t odd = (x ^ (x >> 1) ^ (x >> 2)) & 1u;

            f->mat_b[i][j] = odd ? -5734 : 5734;  /* 0.7/8 */
        }
    }

    /* Live matrix starts as endpoint A. */
    for (i = 0; i < PION1_FDN_LINES; i++) {
        for (j = 0; j < PION1_FDN_LINES; j++) {
            f->mat[i][j] = f->mat_a[i][j];
        }
    }
    f->morph = 0u;
    f->relerp_left = PION1_FDN_RELERP_WORDS;
    f->mat_pos = 0u;    /* the copy above is exactly the lerp at 0 */

    f->lfo_phase = 0u;
    f->lfo_increment = PION1_FDN_DEFAULT_LFO_INC;
    f->lfo_depth = 0u;

    f->wet = PION1_FDN_DEFAULT_WET;

    for (i = 0; i < PION1_FDN_LINES; i++) {
        f->env_gain[i] = PION1_FDN_ENV_ONE;
        f->env_start[i] = PION1_FDN_ENV_ONE;
        f->env_end[i] = PION1_FDN_ENV_ONE;
        f->env_step[i] = 0;
        f->env_words[i] = 0u;
        f->env_left[i] = 0u;
    }
}

void pion1_fdn_set_matrix(pion1_fdn_t *f, int which, const int32_t *rows)
{
    int32_t (*dst)[PION1_FDN_LINES];
    uint32_t i;
    uint32_t j;

    if (which != 0 && which != 1) {
        return;
    }
    dst = which ? f->mat_b : f->mat_a;
    for (i = 0; i < PION1_FDN_LINES; i++) {
        for (j = 0; j < PION1_FDN_LINES; j++) {
            int32_t c = rows[i * PION1_FDN_LINES + j];

            /* One short of -1.0 at the bottom: lines saturate to int16,
             * so a tap can be -32768, and -65536 * -32768 = 2^31 would
             * overflow the int32 reinjection product.  -65535 * -32768
             * fits, and the lerp never leaves the range of its endpoints. */
            if (c > PION1_FDN_MAT_MAX) {
                c = PION1_FDN_MAT_MAX;
            } else if (c < -(PION1_FDN_MAT_MAX - 1)) {
                c = -(PION1_FDN_MAT_MAX - 1);
            }
            dst[i][j] = c;
        }
    }
    /* An endpoint moved, so the live matrix is out of date even if the
     * morph position is not: the next relerp must not be skipped. */
    f->mat_pos = PION1_FDN_MAT_STALE;
}

void pion1_fdn_set_taps(pion1_fdn_t *f, const uint32_t *taps_q8)
{
    uint32_t i;

    for (i = 0; i < PION1_FDN_LINES; i++) {
        uint32_t t = taps_q8[i];

        if (t < 256u) {
            t = 256u;
        } else if (t > PION1_FDN_LINE_WORDS * 256u) {
            t = PION1_FDN_LINE_WORDS * 256u;
        }
        f->tap_q8[i] = t;
    }
}

void pion1_fdn_set_env(pion1_fdn_t *f, uint32_t line, int32_t start,
                       uint32_t words, int32_t end)
{
    if (line >= PION1_FDN_LINES) {
        return;
    }

    f->env_start[line] = clamp_env(start);
    f->env_end[line] = clamp_env(end);
    f->env_words[line] = words;
    f->env_gain[line] = f->env_start[line];
    f->env_step[line] = 0;

    if (words == 0u) {
        /* No ramp: land on the end value now. */
        f->env_gain[line] = f->env_end[line];
        f->env_left[line] = 0u;
        return;
    }

    /* Per-word increment in Q15, rounded to nearest so the ramp lands
     * close to the target even for short, steep envelopes. */
    {
        int32_t span = f->env_end[line] - f->env_start[line];

        f->env_step[line] = (span + (int32_t)(words / 2u)) / (int32_t)words;
    }
    f->env_left[line] = words;
}

void pion1_fdn_retrigger_envs(pion1_fdn_t *f)
{
    uint32_t i;

    for (i = 0; i < PION1_FDN_LINES; i++) {
        if (f->env_words[i] == 0u) {
            /* Static envelope: nothing to restart. */
            continue;
        }
        pion1_fdn_set_env(f, i, f->env_start[i], f->env_words[i],
                          f->env_end[i]);
    }
}

void pion1_fdn_set_env_preset(pion1_fdn_t *f, uint32_t preset)
{
    uint32_t i;

    if (preset == PION1_FDN_ENV_FADE) {
        /* Bloom on trigger, fade to silence over 1 s (15625 words). */
        for (i = 0; i < PION1_FDN_LINES; i++) {
            pion1_fdn_set_env(f, i, PION1_FDN_ENV_ONE, 15625u, 0);
        }
    } else {
        for (i = 0; i < PION1_FDN_LINES; i++) {
            pion1_fdn_set_env(f, i, PION1_FDN_ENV_ONE, 0u,
                              PION1_FDN_ENV_ONE);
        }
    }
}

void pion1_fdn_set_morph(pion1_fdn_t *f, uint32_t pos)
{
    f->morph = (pos > 65535u) ? 65535u : pos;
}

void pion1_fdn_set_lfo(pion1_fdn_t *f, uint32_t increment, uint32_t depth)
{
    f->lfo_increment = increment;
    f->lfo_depth = (depth > 32768u) ? 32768u : depth;
}

void pion1_fdn_set_wet(pion1_fdn_t *f, uint32_t wet)
{
    /* 65536 is exact unity: a full-wet network neither attenuates nor
     * truncates, which the pure-delay test relies on. */
    f->wet = (wet > 65536u) ? 65536u : wet;
}

/* ------------------------------------------------------------------ */
/* Audio                                                               */
/* ------------------------------------------------------------------ */

/*
 * Recompute the live matrix as the crossfade of A and B at the effective
 * morph position, which is the manual position plus the shared LFO's
 * excursion.  Runs every PION1_FDN_RELERP_WORDS words, not per word.
 *
 * The lerp is done in 64 bits: the endpoints span +-1.0 in 16.16 and the
 * position spans 16 bits, so the product needs 48 bits before the shift.
 */
static void PION1_RAMFUNC(relerp_matrix)(pion1_fdn_t *f)
{
    int32_t lfo = pion1_sine_amp_at(f->lfo_phase);
    int32_t excursion = (lfo * (int32_t)f->lfo_depth) >> 15;
    int32_t m = (int32_t)f->morph + excursion;
    uint32_t i;
    uint32_t j;

    if (m < 0) {
        m = 0;
    } else if (m > 65535) {
        m = 65535;
    }

    /* The lerp is a pure function of the endpoints and the position, so
     * an unchanged position means an unchanged matrix.  That is the usual
     * case -- with the LFO off the position only moves when the console
     * does -- and it saves 64 64-bit multiplies, which the M0+ does in
     * software, every 16th word. */
    if ((uint32_t)m == f->mat_pos) {
        return;
    }
    f->mat_pos = (uint32_t)m;

    for (i = 0; i < PION1_FDN_LINES; i++) {
        for (j = 0; j < PION1_FDN_LINES; j++) {
            int32_t a = f->mat_a[i][j];
            int32_t span = f->mat_b[i][j] - a;

            f->mat[i][j] = a + (int32_t)(((int64_t)span * (int64_t)m) >> 16);
        }
    }
}

int32_t PION1_RAMFUNC(pion1_fdn_tick)(pion1_fdn_t *f, int32_t x)
{
    int32_t s[PION1_FDN_LINES];
    int32_t out = 0;
    uint32_t i;
    uint32_t j;
    uint32_t pos = f->pos;

    /* --- envelopes: one step per line per word --- */
    for (i = 0; i < PION1_FDN_LINES; i++) {
        if (f->env_left[i] != 0u) {
            f->env_left[i]--;
            if (f->env_left[i] == 0u) {
                /* Snap: the accumulated steps may be a rounding off
                 * the target, and the envelope must land exactly. */
                f->env_gain[i] = f->env_end[i];
            } else {
                f->env_gain[i] += f->env_step[i];
            }
        }
    }

    /* --- taps: fractional reads, then the envelope gain --- */
    for (i = 0; i < PION1_FDN_LINES; i++) {
        uint32_t base = f->tap_q8[i] >> 8;
        uint32_t frac = f->tap_q8[i] & 255u;
        /* `base` words behind the write head: base 1 is the word written
         * last; the fraction interpolates toward the older neighbour. */
        uint32_t a0 = (pos + PION1_FDN_LINE_WORDS - base) &
                      PION1_FDN_LINE_MASK;
        uint32_t a1 = (a0 + PION1_FDN_LINE_WORDS - 1u) &
                      PION1_FDN_LINE_MASK;
        int32_t s0 = f->line[i][a0];
        int32_t s1 = f->line[i][a1];
        int32_t tap = s0 + (((s1 - s0) * (int32_t)frac) >> 8);

        s[i] = tap;
        out += (tap * f->env_gain[i]) >> 15;
    }

    /* --- wet output for the next word --- */
    out = (int32_t)(((int64_t)out * (int64_t)f->wet) >> 16);

    /* --- write: the input plus the matrix reinjection of this word's
     * taps, one new sample per line.  Coefficients are clamped to
     * -65535 .. +65536 in 16.16 and samples to int16, so each product
     * fits int32 and, after the shift, the row sum fits with room for
     * the input.
     *
     * The reinjection product truncates toward zero, on purpose: an
     * arithmetic shift floors toward -infinity, and a line settling
     * from below would stick at -1 forever instead of reaching the
     * exact silence the synth's ring-out depends on. --- */
    for (i = 0; i < PION1_FDN_LINES; i++) {
        int32_t w = x;

        for (j = 0; j < PION1_FDN_LINES; j++) {
            int32_t p = f->mat[i][j] * s[j];
            /* p >> 16 floors; adding 65535 when p < 0 rounds the same
             * way it does for p > 0, i.e. toward zero. */
            w += (p + ((p >> 31) & 65535)) >> 16;
        }
        f->line[i][pos] = (int16_t)sat16(w);
    }
    f->pos = (pos + 1u) & PION1_FDN_LINE_MASK;

    /* --- morph housekeeping: the LFO advances at the word rate but is
     * only sampled by the relerp, which is the only consumer. --- */
    f->lfo_phase += f->lfo_increment;
    f->relerp_left--;
    if (f->relerp_left == 0u) {
        f->relerp_left = PION1_FDN_RELERP_WORDS;
        relerp_matrix(f);
    }

    return out;
}
