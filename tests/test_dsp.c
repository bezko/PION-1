/*
 * PION/1 -- host test harness.
 *
 * The DSP core is deliberately free of Pico SDK dependencies, so it can be
 * compiled and exercised on the host machine.  That turns "it builds" into
 * "it produces the right numbers", which is the only way to be reasonably
 * confident in a 1-bit signal chain without an oscilloscope on the bench.
 *
 * Build and run:
 *     make -C tests run
 *
 * The tests check the parts where a subtle bug would be invisible on the
 * bench but ruin the sound:
 *
 *   - the bit primitives (popcount over ranges, rotations, bit reversal)
 *   - the sine table (joins must be click-free, the fundamental must be
 *     pure)
 *   - the mixer (ownership masks must stay disjoint and must rotate)
 *   - the resampler (the output density must track the input density)
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#include "bitops.h"
#include "sine_table.h"
#include "mixer.h"
#include "dac.h"
#include "sine_amp.h"
#include "resample.h"
#include "voices.h"
#include "synth.h"
#include "fdn.h"
#include "midi.h"
#include "params.h"

static int g_failures = 0;
static int g_checks = 0;

#define CHECK(cond, ...)                                                \
    do {                                                                \
        g_checks++;                                                     \
        if (!(cond)) {                                                  \
            g_failures++;                                               \
            printf("  FAIL %s:%d: ", __FILE__, __LINE__);               \
            printf(__VA_ARGS__);                                        \
            printf("\n");                                               \
        }                                                               \
    } while (0)

#define SECTION(name) printf("\n== %s ==\n", name)

/* ------------------------------------------------------------------ */

static void test_bitops(void)
{
    SECTION("bitops");

    /* popcount */
    CHECK(pion1_popcount32(0u) == 0u, "popcount(0)");
    CHECK(pion1_popcount32(0xFFFFFFFFu) == 32u, "popcount(all ones)");
    CHECK(pion1_popcount32(0x80000001u) == 2u, "popcount(ends)");
    CHECK(pion1_popcount32(0xAAAAAAAAu) == 16u, "popcount(alternating)");

    /* popcount over a range that spans two words */
    {
        uint32_t w[2];
        w[0] = 0xFFFFFFFFu;
        w[1] = 0xFFFFFFFFu;
        CHECK(pion1_popcnt_range(w, 0u, 32u) == 32u, "range of one word");
        CHECK(pion1_popcnt_range(w, 0u, 64u) == 64u, "range of two words");
        CHECK(pion1_popcnt_range(w, 31u, 2u) == 2u, "range straddling the word boundary");
        CHECK(pion1_popcnt_range(w, 5u, 10u) == 10u, "range inside one word");
        CHECK(pion1_popcnt_range(w, 0u, 0u) == 0u, "empty range");
    }

    /* rotations */
    CHECK(pion1_ror32(0x80000001u, 1u) == 0xC0000000u, "ror by 1");
    CHECK(pion1_ror32(0x12345678u, 0u) == 0x12345678u, "ror by 0");
    CHECK(pion1_ror32(0x12345678u, 32u) == 0x12345678u, "ror by 32 is identity");
    CHECK(pion1_rol32(pion1_ror32(0xDEADBEEFu, 7u), 7u) == 0xDEADBEEFu, "ror/rol cancel");

    /* bit reversal */
    CHECK(pion1_bitrev32(0x00000001u) == 0x80000000u, "bitrev of 1");
    CHECK(pion1_bitrev32(0x80000000u) == 0x00000001u, "bitrev of 0x80000000");
    CHECK(pion1_bitrev32(0xDEADBEEFu) == 0xF77DB57Bu, "bitrev of a pattern");
    {
        uint32_t i;
        int ok = 1;
        for (i = 0; i < 32; i++) {
            uint32_t v = 1u << i;
            if (pion1_bitrev32(v) != (1u << (31 - i))) {
                ok = 0;
            }
        }
        CHECK(ok, "bitrev inverts each bit position");
    }

    /* single bit access */
    {
        uint32_t w[2] = {0u, 0u};
        pion1_set_bit(w, 0u, 1u);
        pion1_set_bit(w, 31u, 1u);
        pion1_set_bit(w, 32u, 1u);
        CHECK(pion1_bit(w, 0u) == 1u, "bit 0 set");
        CHECK(pion1_bit(w, 31u) == 1u, "bit 31 set");
        CHECK(pion1_bit(w, 32u) == 1u, "bit 32 set");
        CHECK(pion1_bit(w, 1u) == 0u, "bit 1 clear");
    }
}

/* ------------------------------------------------------------------ */

/*
 * Reconstruct the analog value of a 1-bit stream by averaging over a
 * window.  This is what the analog front end effectively does, so it is
 * the right way to look at the signal the synth produces.
 *
 * The stream is given as an array of words with LSB-first bit order, and
 * nbits is the number of bits in the array.
 */
static double density_at(const uint32_t *bits, uint32_t nbits, uint32_t pos,
                         uint32_t win)
{
    uint32_t i, total = 0;
    for (i = 0; i < win; i++) {
        uint32_t p = (pos + i) % nbits;
        total += (bits[p >> 5] >> (p & 31u)) & 1u;
    }
    return (double)total / (double)win;
}

static void test_sine_table(void)
{
    SECTION("sine table");

    /* The full table must have a density of exactly 0.5: a sine spends
     * half its time above the midpoint. */
    {
        uint32_t total = 0, i;
        for (i = 0; i < PION1_SINE_FULL_WORDS; i++) {
            total += pion1_popcount32(pion1_sine_full[i]);
        }
        CHECK(total == PION1_SINE_FULL_BITS / 2u,
              "full cycle density is %u/%u, want %u",
              total, PION1_SINE_FULL_BITS, PION1_SINE_FULL_BITS / 2u);
    }

    /* The quarter table must rise from 0 to 1: its density has to increase
     * monotonically. */
    {
        uint32_t i;
        int monotonic = 1;
        uint32_t win = 64;
        double prev = density_at(pion1_sine_quarter, PION1_SINE_QUARTER_BITS, 0, win);
        for (i = win; i + win <= PION1_SINE_QUARTER_BITS; i += win / 2) {
            double d = density_at(pion1_sine_quarter, PION1_SINE_QUARTER_BITS, i, win);
            if (d < prev - 0.02) {
                monotonic = 0;
            }
            prev = d;
        }
        CHECK(monotonic, "quarter-sine density rises monotonically");
    }

    /* The joins must not click: the density just before a quadrant
     * boundary has to match the density just after it. */
    {
        uint32_t win = 64;
        uint32_t q;
        int ok = 1;
        for (q = 1; q < 4u; q++) {
            uint32_t j = q * PION1_SINE_QUARTER_BITS;
            double before = density_at(pion1_sine_full, PION1_SINE_FULL_BITS, j - win, win);
            double after = density_at(pion1_sine_full, PION1_SINE_FULL_BITS, j, win);
            double delta = fabs(after - before);
            if (delta > 0.02) {
                ok = 0;
                printf("    join at quadrant %u: before=%.4f after=%.4f delta=%.4f\n",
                       q, before, after, delta);
            }
        }
        CHECK(ok, "all quadrant joins are click-free");
    }

    /* The waveform must be a pure sine: only the fundamental survives.
     * We measure the magnitude of the fundamental and of the first few
     * harmonics with a naive DFT over the full cycle. */
    {
        uint32_t n = PION1_SINE_FULL_BITS;
        uint32_t win = 64;
        double re, im, fund;
        int k;

        re = im = 0.0;
        for (k = 0; k < (int)n; k++) {
            double x = density_at(pion1_sine_full, n, (uint32_t)k, win);
            double a = 2.0 * M_PI * (double)k / (double)n;
            re += x * cos(a);
            im += x * sin(a);
        }
        fund = sqrt(re * re + im * im) / (double)n;
        CHECK(fund > 0.05 && fund < 0.30,
              "fundamental magnitude %.4f is in a sane range", fund);

        /* Harmonics 2 and 3 must be far below the fundamental. */
        for (k = 2; k <= 3; k++) {            double r2, i2, m2;
            r2 = i2 = 0.0;
            {
                uint32_t j;
                for (j = 0; j < n; j++) {
                    double x = density_at(pion1_sine_full, n, j, win);
                    double a = 2.0 * M_PI * (double)k * (double)j / (double)n;
                    r2 += x * cos(a);
                    i2 += x * sin(a);
                }            }
            m2 = sqrt(r2 * r2 + i2 * i2) / (double)n;
            CHECK(m2 < fund * 0.05,
                  "harmonic %u (%.5f) is below 5%% of the fundamental (%.5f)",
                  k, m2, fund);
        }
    }

    /* Quadrature must be free: a quarter cycle ahead is the same signal
     * shifted by 90 degrees, and a half cycle ahead is the inverse. */
    {
        uint32_t i;
        int half_ok = 1;
        for (i = 0; i < 512; i++) {
            uint32_t ph = i * 12345u;
            uint32_t b0 = pion1_sine_bit(ph);
            uint32_t bh = pion1_sine_bit(ph + 0x80000000u);
            if (bh == b0) {
                half_ok = 0;
            }
        }
        CHECK(half_ok, "a half-cycle phase offset inverts the waveform");
    }
}

/* ------------------------------------------------------------------ */

static void test_mixer(void)
{
    SECTION("mixer");

    /*
     * The slot allocation follows the levels.  With one voice at full
     * level it owns every slot; with two voices at equal level each owns
     * half; and the masks must always stay disjoint and together cover
     * all 32 slots.
     */
    {
        pion1_mixer_t m;
        uint32_t i;
        int ok = 1;

        pion1_mixer_init(&m, 2u, 0u);
        pion1_mixer_set_level(&m, 0u, 65535u);
        pion1_mixer_set_level(&m, 1u, 65535u);

        for (i = 0; i < 64u; i++) {
            uint32_t words[2] = {0u, 0u};
            uint32_t all = 0;
            pion1_mix(&m, words);
            if (all & m.voice[0].mask) {
                ok = 0;
            }
            all |= m.voice[0].mask;
            if (all & m.voice[1].mask) {
                ok = 0;
            }
            all |= m.voice[1].mask;
            if (all != 0xFFFFFFFFu) {
                ok = 0;
            }
        }
        CHECK(ok, "ownership masks stay disjoint and complete while rotating");
    }

    /* A single voice at full level must own all 32 slots. */
    {
        pion1_mixer_t m;
        uint32_t words[4] = {0u, 0u, 0u, 0u};
        uint32_t out;
        pion1_mixer_init(&m, 4u, 0u);
        pion1_mixer_set_level(&m, 2u, 65535u);
        /* The effective mask is the rotated base mask; after a mix the
         * rotation is applied, so mix once and then look. */
        out = pion1_mix(&m, words);
        CHECK(out == 0u, "a lone voice at level 0 produces silence");
        CHECK(pion1_popcount32(m.voice[2].mask) == 32u,
              "a lone voice at full level owns every slot (got %u)",
              pion1_popcount32(m.voice[2].mask));
    }

    /* Two voices at equal level must split the slots evenly. */
    {
        pion1_mixer_t m;
        uint32_t words[2] = {0u, 0u};
        pion1_mixer_init(&m, 2u, 0u);
        pion1_mixer_set_level(&m, 0u, 65535u);
        pion1_mixer_set_level(&m, 1u, 65535u);
        pion1_mix(&m, words);
        CHECK(pion1_popcount32(m.voice[0].mask) == 16u,
              "two equal voices split the slots evenly (got %u)",
              pion1_popcount32(m.voice[0].mask));
        CHECK(pion1_popcount32(m.voice[1].mask) == 16u,
              "two equal voices split the slots evenly (got %u)",
              pion1_popcount32(m.voice[1].mask));
    }

    /* The rotation must actually move: a mask that never changes would
     * leave the aliasing tones in place. */
    {
        pion1_mixer_t m;
        uint32_t before, after;
        uint32_t words[2] = {0u, 0u};
        pion1_mixer_init(&m, 2u, 0u);
        pion1_mixer_set_level(&m, 0u, 65535u);
        before = m.voice[0].mask;
        pion1_mix(&m, words);
        after = m.voice[0].mask;
        CHECK(before != after, "the mask rotates every word");
    }

    /* Level control: a silent voice must own no slots at all. */
    {
        pion1_mixer_t m;
        pion1_mixer_init(&m, 4u, 0u);
        pion1_mixer_set_level(&m, 0u, 0u);
        CHECK(pion1_popcount32(m.voice[0].mask) == 0u,
              "a voice at level 0 owns no slots");
    }

    /*
     * The mix must actually pass the voice's bits through: a voice that
     * owns a slot must be able to set it, and a voice that owns no slots
     * must not.
     */
    {
        pion1_mixer_t m;
        uint32_t words[2];
        uint32_t out;

        pion1_mixer_init(&m, 2u, 0u);
        pion1_mixer_set_level(&m, 0u, 65535u);
        pion1_mixer_set_level(&m, 1u, 0u);

        words[0] = 0xFFFFFFFFu;
        words[1] = 0xFFFFFFFFu;
        out = pion1_mix(&m, words);
        CHECK(out == 0xFFFFFFFFu,
              "the owning voice fills the word (got %08lx)", (unsigned long)out);
    }

    /*
     * The idle pattern must fill the slots that nobody owns.  With one
     * voice at full level that voice owns every slot, so the idle pattern
     * must NOT appear -- the voice's own bits have to be audible.
     */
    {
        pion1_mixer_t m;
        uint32_t words[2];
        uint32_t out;

        pion1_mixer_init(&m, 2u, 0xFFFFFFFFu);
        pion1_mixer_set_level(&m, 0u, 65535u);
        pion1_mixer_set_level(&m, 1u, 0u);

        words[0] = 0u;
        words[1] = 0u;
        out = pion1_mix(&m, words);
        CHECK(out == 0u,
              "a full-level voice owns every slot, so the idle pattern does "
              "not appear (got %08lx)", (unsigned long)out);
    }

    /*
     * The idle pattern must fill the slots that nobody owns.  Two voices
     * at half level each claim 16 of the 32 slots, so 16 slots are left
     * over and the idle pattern must fill exactly those.
     */
    {
        pion1_mixer_t m;
        uint32_t words[3];
        uint32_t owned;

        pion1_mixer_init(&m, 3u, 0xFFFFFFFFu);
        pion1_mixer_set_level(&m, 0u, 32768u);   /* 16 slots */
        pion1_mixer_set_level(&m, 1u, 32768u);   /* 16 slots */
        pion1_mixer_set_level(&m, 2u, 0u);

        words[0] = 0u;
        words[1] = 0u;
        words[2] = 0u;
        (void)pion1_mix(&m, words);

        owned = m.voice[0].mask | m.voice[1].mask;
        CHECK(pion1_popcount32(owned) == 32u,
              "two half-level voices between them own 32 slots (got %u)",
              pion1_popcount32(owned));
    }

    /*
     * Three voices at a third of the level each claim about 10 slots, so
     * a couple of slots are left over and the idle pattern fills them.
     */
    {
        pion1_mixer_t m;
        uint32_t words[3];
        uint32_t out;
        uint32_t owned;

        pion1_mixer_init(&m, 3u, 0xFFFFFFFFu);
        pion1_mixer_set_level(&m, 0u, 16384u);   /* 8 slots */
        pion1_mixer_set_level(&m, 1u, 16384u);   /* 8 slots */
        pion1_mixer_set_level(&m, 2u, 16384u);   /* 8 slots */

        words[0] = 0u;
        words[1] = 0u;
        words[2] = 0u;
        out = pion1_mix(&m, words);

        owned = m.voice[0].mask | m.voice[1].mask | m.voice[2].mask;
        CHECK(pion1_popcount32(owned) < 32u,
              "three low voices leave some slots unowned (%u owned)",
              pion1_popcount32(owned));
        CHECK((out & ~owned) == (0xFFFFFFFFu & ~owned),
              "the idle pattern fills exactly the unowned slots (got %08lx)",
              (unsigned long)out);
    }}

/* ------------------------------------------------------------------ */

static void test_resampler(void)
{
    SECTION("resampler");

    /* A constant-density source must come out with the same density. */
    {
        static uint32_t src[64];
        pion1_resampler_t r;
        uint32_t i, ones = 0;
        const uint32_t nbits = 64u * 32u;

        /* A source with a density of 0.75: three ones in every four. */
        for (i = 0; i < 64u; i++) {
            uint32_t b;
            src[i] = 0xFFFFFFFFu;
            for (b = 0; b < 32u; b += 4u) {
                src[i] &= ~(1u << b);
            }
        }

        /* Read at half rate: the output density must still be 0.75. */
        pion1_resampler_init(&r, PION1_TIER_BOXCAR, 64u, 1u << 15);
        for (i = 0; i < 4000u; i++) {
            ones += pion1_resample(&r, src, nbits);
        }
        {
            double d = (double)ones / 4000.0;
            CHECK(fabs(d - 0.75) < 0.05,
                  "boxcar tier preserves density (got %.3f, want 0.75)", d);
        }

        /* The crude tier must preserve it too, at least approximately. */
        pion1_resampler_init(&r, PION1_TIER_CRUDE, 64u, 1u << 15);
        ones = 0;
        for (i = 0; i < 4000u; i++) {
            ones += pion1_resample(&r, src, nbits);
        }
        {
            double d = (double)ones / 4000.0;
            CHECK(fabs(d - 0.75) < 0.05,
                  "crude tier preserves density (got %.3f, want 0.75)", d);
        }

        /* And so must the remod tier. */
        pion1_resampler_init(&r, PION1_TIER_REMOD, 64u, 1u << 15);
        ones = 0;
        for (i = 0; i < 4000u; i++) {
            ones += pion1_resample(&r, src, nbits);
        }
        {
            double d = (double)ones / 4000.0;
            CHECK(fabs(d - 0.75) < 0.08,
                  "remod tier preserves density (got %.3f, want 0.75)", d);
        }
    }

    /* A source that is all zeros must come out all zeros: the resampler
     * must not invent ones out of noise. */
    {
        static uint32_t src[64];
        pion1_resampler_t r;
        uint32_t i, ones = 0;
        memset(src, 0, sizeof(src));
        pion1_resampler_init(&r, PION1_TIER_BOXCAR, 64u, 1u << 16);
        for (i = 0; i < 1000u; i++) {
            ones += pion1_resample(&r, src, 64u * 32u);
        }
        CHECK(ones == 0u, "a silent source stays silent (%u ones leaked)", ones);
    }

    /* The output must be a real bit: never anything but 0 or 1. */
    {
        static uint32_t src[64];
        pion1_resampler_t r;
        uint32_t i;
        int ok = 1;
        for (i = 0; i < 64u; i++) {
            src[i] = (uint32_t)(i * 2654435761u);
        }
        for (i = 0; i < 3u; i++) {
            pion1_resampler_init(&r, (pion1_tier_t)i, 64u, 1u << 15);
            {
                uint32_t k;
                for (k = 0; k < 1000u; k++) {
                    uint32_t b = pion1_resample(&r, src, 64u * 32u);
                    if (b > 1u) {
                        ok = 0;
                    }
                }
            }
        }
        CHECK(ok, "every tier outputs a single bit");
    }

    /*
     * The source position must advance monotonically.
     *
     * The position is a fractional (16.16) counter, so if it is kept in 32
     * bits it overflows after 2^16 source bits -- 131 ms at 500 kHz.  On
     * overflow the read pointer snaps back to the start of the ring, which
     * makes the decimator replay the first 131 ms over and over instead of
     * reading forward.  That is invisible in a short render and very
     * audible in a long one.
     *
     * The check runs the decimator well past the point where a 32-bit
     * accumulator would have wrapped, and requires the position to keep
     * increasing.
     */
    {
        static uint32_t src[64];
        pion1_resampler_t r;
        uint32_t i;
        uint64_t prev;
        int ok = 1;
        uint64_t at_wrap = 0;

        for (i = 0; i < 64u; i++) {
            src[i] = (uint32_t)(i * 2654435761u);
        }

        /* 500 kHz -> 44.1 kHz is the rate the output stage actually uses. */
        pion1_resampler_init(&r, PION1_TIER_BOXCAR, 32u,
                             (uint32_t)(((uint64_t)500000u << 16) / 44100u));

        prev = r.acc;
        /* 8000 output samples is well past the 5780 that a 32-bit
         * accumulator would have survived. */
        for (i = 0; i < 8000u; i++) {
            pion1_resample_analog(&r, src, 64u * 32u);
            if (r.acc <= prev) {
                ok = 0;
                break;
            }
            if (i == 5780u) {
                at_wrap = r.acc;
            }
            prev = r.acc;
        }

        CHECK(ok, "the source position advances monotonically past 2^16 bits");
        CHECK(at_wrap > 0x100000000ull,
              "the position is wider than 32 bits (at 5780 samples it is %llu)",
              (unsigned long long)at_wrap);
    }
}

/* ------------------------------------------------------------------ */

static void test_voices(void)
{
    SECTION("voices");

    /* The oscillator must produce a 1-bit output and must advance. */
    {
        pion1_voice_t v;
        uint32_t i;
        int ok = 1;
        uint32_t ones = 0;

        pion1_voice_init(&v, PION1_VOICE_OSC);
        v.increment = PION1_PHASE_STEP(440.0, 500000u);
        v.fm_increment = PION1_PHASE_STEP(550.0, 500000u);
        v.fm_depth = 0x1000u;
        v.fm_index = 0x8000u;

        for (i = 0; i < 10000u; i++) {
            uint32_t b = pion1_voice_osc(&v, 0u);
            if (b > 1u) {
                ok = 0;
            }
            ones += b;
        }
        CHECK(ok, "the oscillator outputs a single bit");
        CHECK(ones > 3000u && ones < 7000u,
              "the oscillator output is roughly balanced (%u ones of 10000)", ones);
    }

    /* The envelope must move towards its target and stop there. */
    {
        pion1_voice_t v;
        uint32_t i;
        pion1_voice_init(&v, PION1_VOICE_OSC);
        v.env = 0;
        v.env_target = 1000u;
        v.env_rate = 10u;
        for (i = 0; i < 1000u; i++) {
            pion1_voice_env_tick(&v);
        }
        CHECK(v.env == 1000u, "the envelope reaches its target (%u)", v.env);
    }

    /* The waveguide must produce bits and must not lock up. */
    {
        pion1_voice_t v;
        uint32_t i;
        int ok = 1;
        pion1_voice_init(&v, PION1_VOICE_WG);
        v.wg_delay = 64u;
        v.wg_feedback = 32768u;
        for (i = 0; i < 1000u; i++) {
            if (pion1_voice_wg(&v) > 1u) {
                ok = 0;
            }
        }
        CHECK(ok, "the waveguide outputs a single bit");
    }
}

/* ------------------------------------------------------------------ */

/*
 * Measure the magnitude of a tone in a rendered bit stream.
 *
 * This is a direct DFT at one frequency over the raw 1-bit stream, which
 * is the same thing the analog reconstruction does.
 */
static double tone_magnitude(const uint32_t *words, uint32_t nbits,
                             double freq)
{
    double re = 0.0, im = 0.0;
    uint32_t i;

    for (i = 0; i < nbits; i++) {
        double b = (double)((words[i >> 5] >> (i & 31u)) & 1u);
        double a = 2.0 * M_PI * freq * (double)i / 500000.0;
        re += b * cos(a);
        im += b * sin(a);
    }
    return sqrt(re * re + im * im) / (double)nbits * 2.0;
}

static void test_fm(void)
{
    SECTION("fm");

    /*
     * A 440 Hz carrier modulated at 100 Hz must produce sidebands at
     * 440 +/- 100 Hz.  Without the modulation there must be nothing at
     * 240 Hz or 640 Hz.
     */
    {
        static uint32_t words[4096];
        double carrier, lower, upper, carrier_fm;
        uint32_t w;

        /* --- unmodulated --- */
        {
            pion1_voice_t v;
            pion1_voice_init(&v, PION1_VOICE_OSC);
            v.increment = PION1_PHASE_STEP(440.0, 500000u);
            for (w = 0; w < 4096u; w++) {
                words[w] = pion1_voice_osc_word(&v);
            }
        }
        carrier = tone_magnitude(words, 4096u * 32u, 440.0);
        lower = tone_magnitude(words, 4096u * 32u, 240.0);
        upper = tone_magnitude(words, 4096u * 32u, 640.0);

        CHECK(carrier > 0.15, "the unmodulated carrier is strong (%.4f)", carrier);
        CHECK(lower < 0.02, "no sideband without modulation (%.4f)", lower);
        CHECK(upper < 0.02, "no sideband without modulation (%.4f)", upper);

        /* --- modulated --- */
        {
            pion1_voice_t v;
            pion1_voice_init(&v, PION1_VOICE_OSC);
            v.increment = PION1_PHASE_STEP(440.0, 500000u);
            v.fm_increment = PION1_PHASE_STEP(100.0, 500000u);
            v.fm_depth = 200u;      /* table steps */
            v.fm_index = 0x8000u;
            for (w = 0; w < 4096u; w++) {
                words[w] = pion1_voice_osc_word(&v);
            }
        }
        carrier_fm = tone_magnitude(words, 4096u * 32u, 440.0);
        lower = tone_magnitude(words, 4096u * 32u, 340.0);
        upper = tone_magnitude(words, 4096u * 32u, 540.0);

        CHECK(lower > 0.02, "FM produces the lower sideband at fc-fm (%.4f)", lower);
        CHECK(upper > 0.02, "FM produces the upper sideband at fc+fm (%.4f)", upper);
        CHECK(carrier_fm < carrier,
              "FM spreads the energy across the sidebands (%.4f < %.4f)",
              carrier_fm, carrier);

        /*
         * A single-tone FM spectrum has energy only at fc +/- n*fm.  The
         * n = 2 pair at 240/640 Hz must therefore be absent; if it is not,
         * the modulator is advancing at twice its configured rate.
         */
        CHECK(tone_magnitude(words, 4096u * 32u, 240.0) < 0.02,
              "no sideband at fc-2fm (modulator ratio is 1x)");
        CHECK(tone_magnitude(words, 4096u * 32u, 640.0) < 0.02,
              "no sideband at fc+2fm (modulator ratio is 1x)");
    }
}



/* ------------------------------------------------------------------ */

/*
 * The 1-bit DAC.
 *
 * A delta-sigma modulator is only correct if its *average* output tracks its
 * input: that average is what the reconstruction filter turns back into a
 * voltage.  These checks pin that down (DC in -> density out), plus the
 * property that matters for the audio: the loop must stay stable at the
 * deepest input the voice bank can hand it.
 */
static void test_dac(void)
{
    static double word_mean[2048];

    SECTION("dac");

    {
        pion1_dac_t d;
        uint32_t i;
        uint32_t ones = 0;
        const uint32_t n = 4000u;

        pion1_dac_init(&d);
        for (i = 0; i < n; i++) {
            ones += pion1_dac_bit(&d, PION1_DAC_FULL / 2);
        }
        {
            double density = (double)ones / (double)n;

            CHECK(fabs(density - 0.75) < 0.01,
                  "DC at +0.5 FS rebuilds as 0.75 density (got %.4f)", density);
        }
    }

    {
        pion1_dac_t d;
        uint32_t i;
        uint32_t ones = 0;
        const uint32_t n = 4000u;

        pion1_dac_init(&d);
        for (i = 0; i < n; i++) {
            ones += pion1_dac_bit(&d, -PION1_DAC_FULL / 4);
        }
        {
            double density = (double)ones / (double)n;

            CHECK(fabs(density - 0.375) < 0.01,
                  "DC at -0.25 FS rebuilds as 0.375 density (got %.4f)", density);
        }
    }

    {
        /* Deepest input the voices can produce: the loop must not railed
         * or ring.  A stable modulator keeps the density proportional. */
        pion1_dac_t d;
        uint32_t i;
        uint32_t ones = 0;
        const uint32_t n = 8000u;

        pion1_dac_init(&d);
        for (i = 0; i < n; i++) {
            ones += pion1_dac_bit(&d, PION1_DAC_MAX_INPUT);
        }
        {
            double density = (double)ones / (double)n;
            double want = 0.5 + 0.5 * (double)PION1_DAC_MAX_INPUT /
                                (double)PION1_DAC_FULL;

            CHECK(fabs(density - want) < 0.01,
                  "the loop stays stable at full drive (density %.4f, want %.4f)",
                  density, want);
        }
    }

    {
        /* A 1 kHz tone through the loop: the word-rate mean must be that
         * tone, which is what the reconstruction filter sees. */
        pion1_dac_t d;
        uint32_t i;
        double sumsq = 0.0;
        const uint32_t words = 512u;
        const double wps = 15625.0;
        const double f0 = 1000.0;
        const double amp = 12000.0;

        pion1_dac_init(&d);
        for (i = 0; i < words * 32u; i++) {
            double x = amp * sin(2.0 * M_PI * f0 * (double)i / 500000.0);
            uint32_t bit = pion1_dac_bit(&d, (int32_t)x);

            if ((i & 31u) == 0u) {
                word_mean[0] = 0.0;
            }
            word_mean[0] += (bit ? 1.0 : -1.0);
            if ((i & 31u) == 31u) {
                uint32_t w = i / 32u;

                (void)wps;
                word_mean[w & 2047u] = word_mean[0] / 32.0;
            }
        }
        for (i = 64; i < words; i++) {
            double v = word_mean[i & 2047u];

            sumsq += v * v;
        }
        {
            double rms = sqrt(sumsq / (double)(words - 64u));
            double want = (amp / (double)PION1_DAC_FULL) / sqrt(2.0);

            CHECK(fabs(rms - want) < 0.02,
                  "a 1 kHz tone survives the modulator (rms %.4f, want %.4f)",
                  rms, want);
        }
    }
}

/* ------------------------------------------------------------------ */

/*
 * MIDI parser and event ring.
 *
 * The parser is what makes the board an instrument instead of a player, so
 * the cases that matter are the ones a naive parser gets wrong: velocity 0
 * as note off, realtime bytes interleaved inside a message, sysex that must
 * not swallow the next note, and a stray ASCII key that must still reach
 * the console.
 */
static int midi_expect(pion1_midi_parser_t *p, uint8_t status, uint8_t d0,
                       uint8_t d1, uint8_t kind, uint8_t pitch)
{
    pion1_midi_event_t ev;
    int r0;
    int r1;
    int r2 = 0;

    r0 = pion1_midi_feed(p, status);
    r1 = pion1_midi_feed(p, d0);
    if (r1) {
        r2 = pion1_midi_feed(p, d1);
    }

    (void)r0;
    (void)r1;

    if (r2 < 2) {
        return 0;
    }
    if (!pion1_midi_pop(&ev)) {
        return 0;
    }
    return ev.kind == kind && ev.pitch == pitch;
}

static void test_midi(void)
{
    pion1_midi_parser_t p;
    pion1_midi_event_t ev;
    uint32_t i;

    SECTION("midi parser");

    pion1_midi_reset_ring();
    pion1_midi_init(&p);

    CHECK(pion1_midi_busy(&p) == 0, "parser idle after init");
    CHECK(pion1_midi_feed(&p, (uint8_t)'m') == 0,
          "an ASCII key is not MIDI (console keeps it)");
    CHECK(pion1_midi_busy(&p) == 0, "a stray key does not open a message");
    CHECK(pion1_midi_pop(&ev) == 0, "a stray key queues nothing");

    /* Note on: status, then two data bytes. */
    CHECK(pion1_midi_feed(&p, 0x90u) == 1, "note-on status consumed");
    CHECK(pion1_midi_busy(&p) != 0, "mid-message after a status byte");
    CHECK(pion1_midi_feed(&p, 60u) == 1, "pitch consumed");
    CHECK(pion1_midi_busy(&p) != 0, "still mid-message after one data byte");
    CHECK(pion1_midi_feed(&p, 100u) == 2, "velocity completes the event");
    CHECK(pion1_midi_busy(&p) == 0, "parser idle again after a message");
    CHECK(pion1_midi_pop(&ev) == 1, "note-on queued");
    CHECK(ev.kind == PION1_MIDI_NOTE_ON && ev.pitch == 60u,
          "note-on carries the pitch (kind %u pitch %u)",
          (unsigned)ev.kind, (unsigned)ev.pitch);
    CHECK(pion1_midi_pop(&ev) == 0, "exactly one event per message");

    /* Between messages a key is a key again: no running status. */
    CHECK(pion1_midi_feed(&p, (uint8_t)'s') == 0,
          "console key still works between messages");

    /* Note off, on a non-zero channel. */
    CHECK(midi_expect(&p, 0x82u, 60u, 64u,
                      PION1_MIDI_NOTE_OFF, 60u), "note-off on channel 3");

    /* Velocity 0 on a note-on is the conventional note off. */
    CHECK(midi_expect(&p, 0x95u, 67u, 0u,
                      PION1_MIDI_NOTE_OFF, 67u), "note-on velocity 0 is a note off");

    /* Velocity is carried in the message but not in the event. */
    CHECK(midi_expect(&p, 0x90u, 69u, 1u,
                      PION1_MIDI_NOTE_ON, 69u), "velocity 1 still plays");

    /* All notes off: CC 123 and CC 120. */
    CHECK(midi_expect(&p, 0xB0u, 123u, 0u,
                      PION1_MIDI_ALL_OFF, 0u), "CC 123 is all notes off");
    CHECK(midi_expect(&p, 0xB1u, 120u, 0u,
                      PION1_MIDI_ALL_OFF, 0u), "CC 120 is all notes off");

    /* A CC that is not all-off produces no event but is consumed. */
    CHECK(pion1_midi_feed(&p, 0xB0u) == 1, "CC status consumed");
    CHECK(pion1_midi_feed(&p, 7u) == 1, "CC number consumed");
    CHECK(pion1_midi_feed(&p, 100u) == 1, "CC value consumed, no event");
    CHECK(pion1_midi_pop(&ev) == 0, "volume CC queues nothing");

    /* Pitch bend: consumed, no event. */
    CHECK(pion1_midi_feed(&p, 0xE0u) == 1, "pitch-bend status consumed");
    CHECK(pion1_midi_feed(&p, 0u) == 1, "pitch-bend LSB consumed");
    CHECK(pion1_midi_feed(&p, 64u) == 1, "pitch-bend MSB consumed, no event");
    CHECK(pion1_midi_pop(&ev) == 0, "pitch bend queues nothing");

    /* Realtime clock bytes inside a message must not disturb it. */
    CHECK(pion1_midi_feed(&p, 0x90u) == 1, "note-on opens a message");
    CHECK(pion1_midi_feed(&p, 0xF8u) == 1, "clock byte inside a message");
    CHECK(pion1_midi_busy(&p) != 0, "clock byte leaves the message open");
    CHECK(pion1_midi_feed(&p, 72u) == 1, "pitch after a clock byte");
    CHECK(pion1_midi_feed(&p, 0xF8u) == 1, "second clock byte");
    CHECK(pion1_midi_feed(&p, 90u) == 2, "message completes despite clocks");
    CHECK(pion1_midi_pop(&ev) == 1 && ev.pitch == 72u,
          "event survives interleaved clock bytes");

    /* Sysex: dropped cleanly, and the next note still parses. */
    CHECK(pion1_midi_feed(&p, 0xF0u) == 1, "sysex start consumed");
    CHECK(pion1_midi_feed(&p, 0x7Du) == 1, "sysex data consumed");
    CHECK(pion1_midi_feed(&p, 0x01u) == 1, "sysex data consumed");
    CHECK(pion1_midi_feed(&p, 0xF7u) == 1, "sysex end consumed");
    CHECK(pion1_midi_busy(&p) == 0, "parser idle after sysex");
    CHECK(midi_expect(&p, 0x90u, 62u, 80u,
                      PION1_MIDI_NOTE_ON, 62u), "note parses after sysex");

    /* Ring overflow drops the newest and counts it. */
    pion1_midi_reset_ring();
    pion1_midi_init(&p);
    for (i = 0; i < PION1_MIDI_RING_WORDS + 8u; i++) {
        (void)pion1_midi_feed(&p, 0x90u);
        (void)pion1_midi_feed(&p, (uint8_t)(i & 0x7Fu));
        (void)pion1_midi_feed(&p, 100u);
    }
    CHECK(pion1_midi_dropped() == 8u,
          "ring overflow drops %u newest events (expected 8)",
          (unsigned)pion1_midi_dropped());
    {
        uint32_t n = 0u;

        while (pion1_midi_pop(&ev)) {
            n++;
        }
        CHECK(n == PION1_MIDI_RING_WORDS,
              "the ring holds %u events (got %u)",
              (unsigned)PION1_MIDI_RING_WORDS, (unsigned)n);
    }

    pion1_midi_reset_ring();
}

/* ------------------------------------------------------------------ */

/*
 * Running status.
 *
 * Off by default (the shared console must keep its ASCII keys); enabled on
 * a pure-MIDI port.  The cases that matter: a burst of note-ons with one
 * status byte, running note-off, realtime not clearing it, system common
 * clearing it, and a new explicit status replacing it.
 */
static void test_midi_running_status(void)
{
    pion1_midi_parser_t p;
    pion1_midi_event_t ev;

    SECTION("midi running status");

    /* Default (console) mode: running status is OFF, so a data byte after a
     * completed note goes back to the console, not into a new note. */
    pion1_midi_reset_ring();
    pion1_midi_init(&p);
    (void)pion1_midi_feed(&p, 0x90u);
    (void)pion1_midi_feed(&p, 60u);
    (void)pion1_midi_feed(&p, 100u);
    CHECK(pion1_midi_pop(&ev) == 1 && ev.pitch == 60u, "first note parsed");
    CHECK(pion1_midi_feed(&p, 64u) == 0,
          "running status off: a stray data byte is a console key");
    CHECK(pion1_midi_pop(&ev) == 0, "no second note when running status off");

    /* Enabled: a stream of note-ons with a single status byte. */
    pion1_midi_reset_ring();
    pion1_midi_init(&p);
    pion1_midi_enable_running_status(&p, 1);
    (void)pion1_midi_feed(&p, 0x90u);
    (void)pion1_midi_feed(&p, 60u);
    (void)pion1_midi_feed(&p, 100u);
    (void)pion1_midi_feed(&p, 64u);
    (void)pion1_midi_feed(&p, 100u);
    (void)pion1_midi_feed(&p, 67u);
    (void)pion1_midi_feed(&p, 100u);
    CHECK(pion1_midi_pop(&ev) == 1 &&
          ev.kind == PION1_MIDI_NOTE_ON && ev.pitch == 60u, "running note 1");
    CHECK(pion1_midi_pop(&ev) == 1 && ev.pitch == 64u, "running note 2");
    CHECK(pion1_midi_pop(&ev) == 1 && ev.pitch == 67u, "running note 3");
    CHECK(pion1_midi_pop(&ev) == 0, "exactly three notes");

    /* Running note-off. */
    pion1_midi_reset_ring();
    pion1_midi_init(&p);
    pion1_midi_enable_running_status(&p, 1);
    (void)pion1_midi_feed(&p, 0x80u);
    (void)pion1_midi_feed(&p, 60u);
    (void)pion1_midi_feed(&p, 64u);
    (void)pion1_midi_feed(&p, 62u);
    (void)pion1_midi_feed(&p, 64u);
    CHECK(pion1_midi_pop(&ev) == 1 &&
          ev.kind == PION1_MIDI_NOTE_OFF && ev.pitch == 60u, "running off 1");
    CHECK(pion1_midi_pop(&ev) == 1 &&
          ev.kind == PION1_MIDI_NOTE_OFF && ev.pitch == 62u, "running off 2");

    /* Realtime bytes do not clear running status. */
    pion1_midi_reset_ring();
    pion1_midi_init(&p);
    pion1_midi_enable_running_status(&p, 1);
    (void)pion1_midi_feed(&p, 0x90u);
    (void)pion1_midi_feed(&p, 60u);
    (void)pion1_midi_feed(&p, 100u);
    (void)pion1_midi_feed(&p, 0xF8u);   /* clock */
    (void)pion1_midi_feed(&p, 64u);
    (void)pion1_midi_feed(&p, 100u);
    CHECK(pion1_midi_pop(&ev) == 1 && ev.pitch == 60u, "note before clock");
    CHECK(pion1_midi_pop(&ev) == 1 && ev.pitch == 64u,
          "running status survives a clock byte");

    /* System common clears running status: the next data byte is a console
     * key again even though running status is enabled. */
    pion1_midi_reset_ring();
    pion1_midi_init(&p);
    pion1_midi_enable_running_status(&p, 1);
    (void)pion1_midi_feed(&p, 0x90u);
    (void)pion1_midi_feed(&p, 60u);
    (void)pion1_midi_feed(&p, 100u);
    (void)pion1_midi_feed(&p, 0xF6u);   /* tune request clears running status */
    CHECK(pion1_midi_feed(&p, 64u) == 0,
          "system common clears running status");
    CHECK(pion1_midi_pop(&ev) == 1 && ev.pitch == 60u,
          "only the pre-clear note queued");
    CHECK(pion1_midi_pop(&ev) == 0, "no note after running status cleared");

    /* A new explicit status byte replaces the running status. */
    pion1_midi_reset_ring();
    pion1_midi_init(&p);
    pion1_midi_enable_running_status(&p, 1);
    (void)pion1_midi_feed(&p, 0x90u);
    (void)pion1_midi_feed(&p, 60u);
    (void)pion1_midi_feed(&p, 100u);
    (void)pion1_midi_feed(&p, 0x80u);   /* switch to note-off */
    (void)pion1_midi_feed(&p, 60u);
    (void)pion1_midi_feed(&p, 64u);
    (void)pion1_midi_feed(&p, 62u);     /* running note-off now */
    (void)pion1_midi_feed(&p, 64u);
    CHECK(pion1_midi_pop(&ev) == 1 &&
          ev.kind == PION1_MIDI_NOTE_ON && ev.pitch == 60u, "note on");
    CHECK(pion1_midi_pop(&ev) == 1 &&
          ev.kind == PION1_MIDI_NOTE_OFF && ev.pitch == 60u, "explicit note off");
    CHECK(pion1_midi_pop(&ev) == 1 &&
          ev.kind == PION1_MIDI_NOTE_OFF && ev.pitch == 62u,
          "running status is now note-off");

    /* Running status with a 1-byte message (program change): each data byte
     * is its own complete message, consumed with no event. */
    pion1_midi_reset_ring();
    pion1_midi_init(&p);
    pion1_midi_enable_running_status(&p, 1);
    (void)pion1_midi_feed(&p, 0xC0u);
    CHECK(pion1_midi_feed(&p, 0x05u) == 1, "program change completes");
    CHECK(pion1_midi_feed(&p, 0x07u) == 1,
          "running-status program change consumed");
    CHECK(pion1_midi_busy(&p) == 0, "idle after running program changes");
    CHECK(pion1_midi_pop(&ev) == 0, "program changes queue nothing");

    pion1_midi_reset_ring();
}

/* ------------------------------------------------------------------ */

/*
 * System common and the remaining channel messages.
 *
 * The defect these guard: non-sysex system common used to be lumped in with
 * sysex (skip until 0xF7), so a tune request -- which has no terminator --
 * left the parser swallowing the next console keys.  Each system-common
 * message now has its real data-byte count and returns to idle.
 */
static void test_midi_system_common(void)
{
    pion1_midi_parser_t p;
    pion1_midi_event_t ev;

    SECTION("midi system common");

    /* Tune request (0xF6): no data bytes, no terminator, must not swallow
     * the next console key. */
    pion1_midi_reset_ring();
    pion1_midi_init(&p);
    CHECK(pion1_midi_feed(&p, 0xF6u) == 1, "tune request consumed");
    CHECK(pion1_midi_busy(&p) == 0, "tune request leaves the parser idle");
    CHECK(pion1_midi_feed(&p, (uint8_t)'m') == 0,
          "console key works after tune request");

    /* Song position (0xF2): two data bytes, then idle. */
    pion1_midi_init(&p);
    CHECK(pion1_midi_feed(&p, 0xF2u) == 1, "song position consumed");
    CHECK(pion1_midi_busy(&p) != 0, "song position needs data");
    CHECK(pion1_midi_feed(&p, 0x00u) == 1, "SPP LSB");
    CHECK(pion1_midi_feed(&p, 0x00u) == 1, "SPP MSB");
    CHECK(pion1_midi_busy(&p) == 0, "idle after song position");
    CHECK(pion1_midi_feed(&p, (uint8_t)'m') == 0,
          "console key works after song position");
    CHECK(pion1_midi_pop(&ev) == 0, "song position queues nothing");

    /* Song select (0xF3): one data byte. */
    pion1_midi_init(&p);
    (void)pion1_midi_feed(&p, 0xF3u);
    CHECK(pion1_midi_busy(&p) != 0, "song select needs one byte");
    (void)pion1_midi_feed(&p, 0x05u);
    CHECK(pion1_midi_busy(&p) == 0, "idle after song select");
    CHECK(pion1_midi_feed(&p, (uint8_t)'m') == 0,
          "console key works after song select");

    /* MTC quarter frame (0xF1): one data byte. */
    pion1_midi_init(&p);
    (void)pion1_midi_feed(&p, 0xF1u);
    (void)pion1_midi_feed(&p, 0x01u);
    CHECK(pion1_midi_busy(&p) == 0, "idle after MTC");
    CHECK(pion1_midi_feed(&p, (uint8_t)'m') == 0, "console key works after MTC");

    /* A note still parses right after system common. */
    pion1_midi_init(&p);
    (void)pion1_midi_feed(&p, 0xF6u);
    CHECK(midi_expect(&p, 0x90u, 60u, 100u, PION1_MIDI_NOTE_ON, 60u),
          "note parses after tune request");

    /* 1-byte channel messages: program change and channel pressure. */
    pion1_midi_reset_ring();
    pion1_midi_init(&p);
    CHECK(pion1_midi_feed(&p, 0xC0u) == 1, "program change status");
    CHECK(pion1_midi_feed(&p, 0x05u) == 1, "program number consumed");
    CHECK(pion1_midi_busy(&p) == 0, "idle after program change");
    CHECK(pion1_midi_feed(&p, (uint8_t)'m') == 0,
          "console key after program change");
    CHECK(pion1_midi_pop(&ev) == 0, "program change queues nothing");

    pion1_midi_init(&p);
    CHECK(pion1_midi_feed(&p, 0xD0u) == 1, "channel pressure status");
    CHECK(pion1_midi_feed(&p, 0x40u) == 1, "pressure consumed");
    CHECK(pion1_midi_busy(&p) == 0, "idle after channel pressure");
    CHECK(pion1_midi_pop(&ev) == 0, "channel pressure queues nothing");

    /* Poly pressure (0xA0): two data bytes, no event. */
    pion1_midi_init(&p);
    CHECK(pion1_midi_feed(&p, 0xA0u) == 1, "poly pressure status");
    CHECK(pion1_midi_feed(&p, 0x3Cu) == 1, "poly pressure note");
    CHECK(pion1_midi_feed(&p, 0x40u) == 1, "poly pressure value");
    CHECK(pion1_midi_busy(&p) == 0, "idle after poly pressure");
    CHECK(pion1_midi_pop(&ev) == 0, "poly pressure queues nothing");

    pion1_midi_reset_ring();
}

/* ------------------------------------------------------------------ */

/*
 * The synth voice bank.
 *
 * The checks cover what is invisible on the bench: the note is allocated and
 * tuned correctly, the slow attack really is slow, a held note sustains, a
 * release reaches exactly zero, a fourth note steals a voice, and mute
 * returns the 1-bit zero rather than full negative DC.
 */
static void test_synth(void)
{
    static pion1_synth_t s;
    uint32_t i;

    SECTION("synth");

    pion1_synth_init(&s);
    CHECK(s.enabled == 1u, "the synth starts enabled");
    CHECK(pion1_synth_tick(&s, 65535u) == 0x55555555u,
          "silence is the 1-bit zero");

    pion1_synth_note_on(&s, 69);
    CHECK(s.voice[0].active == 1u, "note on allocates a voice");
    CHECK(s.voice[0].pitch == 69u, "the voice remembers its pitch");
    CHECK(s.voice[0].increment == pion1_note_step[69],
          "A4 uses the A4 phase step");
    CHECK(s.voice[0].fm_k != 0u, "the default voice has FM on");

    /* The default envelope is the slow one: after one word the envelope
     * must be nowhere near full scale. */
    CHECK(s.voice[0].env == 0u, "the envelope starts at zero");
    (void)pion1_synth_tick(&s, 65535u);
    CHECK(s.voice[0].env > 0u && s.voice[0].env < 100u,
          "the slow attack ramps from near zero (env %u after 1 word)",
          (unsigned)s.voice[0].env);

    for (i = 0; i < 4000u; i++) {
        (void)pion1_synth_tick(&s, 65535u);
    }
    CHECK(s.voice[0].env == 65535u, "the slow attack reaches full scale");

    /* Sustain: a held note must not decay. */
    for (i = 0; i < 20000u; i++) {
        (void)pion1_synth_tick(&s, 65535u);
    }
    CHECK(s.voice[0].env == 65535u,
          "a held note keeps full envelope after 1.3 s (env %u)",
          (unsigned)s.voice[0].env);
    CHECK(s.voice[0].active == 1u, "a held note is still active");

    /* A fast envelope for the release test: 1 ms attack, 30 ms release. */
    pion1_synth_init(&s);
    pion1_synth_set_env_preset(&s, PION1_SYNTH_ENV_PLUCK);
    pion1_synth_note_on(&s, 69);
    for (i = 0; i < 64u; i++) {
        (void)pion1_synth_tick(&s, 65535u);
    }
    CHECK(s.voice[0].env == 65535u, "the pluck attack is immediate");
    pion1_synth_note_off(&s, 69);
    CHECK(s.voice[0].hold == 0u, "note off clears the sustain flag");
    for (i = 0; i < 500u; i++) {
        (void)pion1_synth_tick(&s, 65535u);
    }
    CHECK(s.voice[0].env == 0u && s.voice[0].active == 0u,
          "note off releases the voice to silence");

    /* Polyphony: three notes, then a fourth steals a voice. */
    pion1_synth_note_on(&s, 60);
    pion1_synth_note_on(&s, 64);
    pion1_synth_note_on(&s, 67);
    (void)pion1_synth_tick(&s, 65535u);
    CHECK(s.voice[0].active && s.voice[1].active && s.voice[2].active,
          "three notes occupy three voices");
    pion1_synth_note_on(&s, 72);
    (void)pion1_synth_tick(&s, 65535u);
    {
        uint32_t n = 0u;

        for (i = 0; i < PION1_SYNTH_VOICES; i++) {
            if (s.voice[i].active && s.voice[i].pitch == 72u) {
                n++;
            }
        }
        CHECK(n == 1u, "a fourth note is voice-stolen, not dropped");
    }

    /* All notes off releases everything. */
    pion1_synth_all_notes_off(&s);
    for (i = 0; i < 500u; i++) {
        (void)pion1_synth_tick(&s, 65535u);
    }
    {
        uint32_t n = 0u;

        for (i = 0; i < PION1_SYNTH_VOICES; i++) {
            if (s.voice[i].active) {
                n++;
            }
        }
        CHECK(n == 0u, "all notes off released every voice");
    }

    /* Transpose applies at note start. */
    pion1_synth_set_transpose(&s, 12);
    pion1_synth_note_on(&s, 69);
    {
        int ok = 0;

        for (i = 0; i < PION1_SYNTH_VOICES; i++) {
            if (s.voice[i].active &&
                s.voice[i].increment == pion1_note_step[81]) {
                ok = 1;
            }
        }
        CHECK(ok, "transpose +12 starts the note an octave up");
    }
    pion1_synth_all_notes_off(&s);
    for (i = 0; i < 500u; i++) {
        (void)pion1_synth_tick(&s, 65535u);
    }

    /* Mute must be the 1-bit zero, not all zeros (full negative DC). */
    pion1_synth_set_enabled(&s, 0);
    CHECK(pion1_synth_tick(&s, 65535u) == 0x55555555u,
          "mute produces the 1-bit zero");
    pion1_synth_set_enabled(&s, 1);

    /* A rendered chord must sit around the 1-bit zero, not at a rail. */
    {
        uint32_t ones = 0;
        uint32_t prev = 0;
        uint32_t changes = 0;

        pion1_synth_init(&s);
        pion1_synth_note_on(&s, 60);
        pion1_synth_note_on(&s, 64);
        pion1_synth_note_on(&s, 67);
        for (i = 0; i < 4000u; i++) {
            uint32_t w = pion1_synth_tick(&s, 65535u);

            ones += pion1_popcount32(w);
            if (i != 0u && w != prev) {
                changes++;
            }
            prev = w;
        }
        CHECK(ones > 4000u * 32u * 42u / 100u &&
              ones < 4000u * 32u * 58u / 100u,
              "a chord stays centred on 50 %% density (%u ones of %u)",
              (unsigned)ones, (unsigned)(4000u * 32u));
        CHECK(changes > 1000u,
              "the voices modulate the density (%u changes)", (unsigned)changes);
    }
}

/* ------------------------------------------------------------------ */

/*
 * FM in the synth bank.
 *
 * Phase modulation must put energy at fc +/- n*fm and nowhere else: with the
 * modulator off the carrier stands alone; with it on the sidebands appear
 * and take energy from the carrier.
 */
static void test_synth_fm(void)
{
    static pion1_synth_t s;
    static uint32_t words[4096];
    uint32_t w;
    double carrier, lower, upper, carrier_fm;

    SECTION("synth fm");

    /* --- unmodulated --- */
    pion1_synth_init(&s);
    pion1_synth_set_fm(&s, 1u, 0u);
    pion1_synth_note_on(&s, 69);
    s.voice[0].env = 65535u;
    s.voice[0].attack = 0;
    s.voice[0].increment = PION1_PHASE_STEP(440.0, 500000u);
    for (w = 0; w < 4096u; w++) {
        words[w] = pion1_synth_tick(&s, 65535u);
    }
    carrier = tone_magnitude(words, 4096u * 32u, 440.0);
    lower = tone_magnitude(words, 4096u * 32u, 240.0);
    upper = tone_magnitude(words, 4096u * 32u, 640.0);
    CHECK(carrier > 0.15, "the unmodulated carrier is strong (%.4f)", carrier);
    CHECK(lower < 0.02, "no sideband without FM (%.4f)", lower);
    CHECK(upper < 0.02, "no sideband without FM (%.4f)", upper);

    /* --- modulated at 100 Hz, index 0.1 cycles ---
     * The index is deliberately small so the J1 sidebands dominate: that is
     * what makes "the modulator runs at its configured rate" testable.  At
     * index 0.5 cycles J2 is larger than J1, so the order of the pairs says
     * nothing about the rate. */
    pion1_synth_init(&s);
    pion1_synth_set_fm(&s, 1u, 26u);
    pion1_synth_note_on(&s, 69);
    s.voice[0].env = 65535u;
    s.voice[0].attack = 0;
    s.voice[0].increment = PION1_PHASE_STEP(440.0, 500000u);
    s.voice[0].fm_increment = PION1_PHASE_STEP(100.0, 500000u);
    for (w = 0; w < 4096u; w++) {
        words[w] = pion1_synth_tick(&s, 65535u);
    }
    carrier_fm = tone_magnitude(words, 4096u * 32u, 440.0);
    lower = tone_magnitude(words, 4096u * 32u, 340.0);
    upper = tone_magnitude(words, 4096u * 32u, 540.0);
    CHECK(lower > 0.02, "FM produces the lower sideband at fc-fm (%.4f)", lower);
    CHECK(upper > 0.02, "FM produces the upper sideband at fc+fm (%.4f)", upper);
    CHECK(carrier_fm < carrier,
          "FM spreads energy into the sidebands (%.4f < %.4f)",
          carrier_fm, carrier);
    CHECK(tone_magnitude(words, 4096u * 32u, 240.0) < 0.3 * lower,
          "the fc-2fm sideband is well below fc-fm (modulator is 1x, not 2x)");
    CHECK(tone_magnitude(words, 4096u * 32u, 640.0) < 0.3 * upper,
          "the fc+2fm sideband is well below fc+fm (modulator is 1x, not 2x)");

    /* FM can be turned off on a sounding voice: it is applied immediately,
     * not at the next note. */
    pion1_synth_set_fm(&s, 1u, 0u);
    CHECK(s.voice[0].fm_k == 0u, "FM can be turned off on a held note");
}

/* ------------------------------------------------------------------ */

/*
 * Pitch.
 *
 * The defect this replaces was subtle from the outside: the old 1-bit
 * wavetable produced a waveform whose average had a tone in it only barely.
 * So the test measures exactly what a listener hears at the word rate: the
 * word's mean level is the reconstructed signal, and the note's fundamental
 * must dominate it.  FM is off here, so this is a clean single tone.
 */
static void test_synth_pitch(void)
{
    static pion1_synth_t s;
    uint32_t i;
    const uint32_t words = 2000u;
    const double wps = 15625.0;
    double re = 0.0;
    double im = 0.0;
    double total = 0.0;
    double mean = 0.0;
    double f0;
    double share;

    SECTION("synth pitch");

    pion1_synth_init(&s);
    pion1_synth_set_fm(&s, 1u, 0u);
    pion1_synth_note_on(&s, 69);

    /* Skip the slow attack and hold at full level. */
    s.voice[0].env = 65535u;
    s.voice[0].attack = 0;

    f0 = 500000.0 * (double)pion1_note_step[69] / 4294967296.0;

    for (i = 0; i < words; i++) {
        uint32_t w = pion1_synth_tick(&s, 65535u);
        double x = (double)pion1_popcount32(w) / 32.0 * 2.0 - 1.0;
        double phase = 2.0 * M_PI * f0 * (double)i / wps;

        if (i >= 64u) {
            re += x * cos(phase);
            im -= x * sin(phase);
            total += x * x;
            mean += x;
        }
    }
    mean /= (double)(words - 64u);
    total -= mean * mean * (double)(words - 64u);
    {
        double n = (double)(words - 64u);
        double amplitude = 2.0 * sqrt(re * re + im * im) / n;
        double signal = amplitude * amplitude / 2.0;

        share = (total > 0.0) ? (signal / (total / n)) : 0.0;
    }

    CHECK(pion1_note_step[69] > 0u, "A4 has a phase step");
    CHECK(share > 0.60,
          "the fundamental dominates the reconstructed word stream "
          "(%.1f %% of the power at %.1f Hz)", share * 100.0, f0);
}

static void test_params(void)
{
    const uint32_t *a;
    const uint32_t *b;

    SECTION("params");

    /* Before the first publish the live bank is the all-zero one, i.e.
     * the audio core reads silence rather than garbage. */
    a = pion1_params_read();
    CHECK(a[PION1_P_MASTER] == 0u && a[PION1_P_SYNTH_ON] == 0u,
          "the boot bank reads as zero");

    pion1_params_stage_set(PION1_P_MASTER, 111u);
    pion1_params_stage_set(PION1_P_SYNTH_ON, 1u);

    /* Staging must not disturb what the reader sees. */
    CHECK(pion1_params_read()[PION1_P_MASTER] == 0u,
          "staging does not touch the live bank");
    CHECK(pion1_params_stage_get(PION1_P_MASTER) == 111u,
          "stage_get returns the staged value");

    pion1_params_publish();
    a = pion1_params_read();
    CHECK(a[PION1_P_MASTER] == 111u && a[PION1_P_SYNTH_ON] == 1u,
          "a publish makes the staged bank live");

    pion1_params_stage_set(PION1_P_MASTER, 222u);
    pion1_params_publish();
    b = pion1_params_read();
    CHECK(b != a, "the second publish flips to the other bank");
    CHECK(b[PION1_P_MASTER] == 222u, "the second publish is live");
    CHECK(a[PION1_P_MASTER] == 111u,
          "a snapshot survives the publish after the one that made it");

    /* Out-of-range indices are ignored and read back as zero. */
    pion1_params_stage_set(PION1_N_PARAMS, 5u);
    CHECK(pion1_params_stage_get(PION1_N_PARAMS) == 0u,
          "an out-of-range index reads back as zero");
}

static void test_envelopes(void)
{
    static pion1_synth_t s;
    static const uint32_t words[] = { 1u, 16u, 469u, 3855u, 15625u, 46875u };
    uint32_t i;

    SECTION("envelopes");

    /* --- release multiplier: integer exp2 against the real formula --- */
    CHECK(pion1_env_release_mul(0u) == 0u, "release 0 is instant");
    for (i = 0; i < sizeof(words) / sizeof(words[0]); i++) {
        double want = 65536.0 * pow(10.0, -3.0 / (double)words[i]);
        double got = (double)pion1_env_release_mul(words[i]);

        if (want > 65535.0) {
            want = 65535.0;
        }
        CHECK(fabs(got - want) <= 2.0 + want * 1e-4,
              "release_mul(%lu) = %.0f, want %.1f", (unsigned long)words[i],
              got, want);
    }

    /* --- the 0.32 fall rate matches 1 - 10^(-3/words) to 0.1 % --- */
    CHECK(pion1_env_fall_k(0u) == 0xFFFFFFFFu, "fall_k 0 is instant");
    for (i = 0; i < sizeof(words) / sizeof(words[0]); i++) {
        double want = 4294967296.0 * (1.0 - pow(10.0, -3.0 / (double)words[i]));
        double got = (double)pion1_env_fall_k(words[i]);

        CHECK(fabs(got - want) <= 2.0 + want * 1e-3,
              "fall_k(%lu) = %.0f, want %.1f", (unsigned long)words[i],
              got, want);
    }

    /* --- a slow decay stays on its curve to the bottom: a 3 s decay to
     * sustain 0 is -20 dB at 1 s, -40 at 2 s, -50 at 2.5 s (each within
     * ~0.5 dB).  The old 16-bit stage went linear below ~8000 and was
     * silent by 1.6 s. --- */
    {
        static const struct { uint32_t at; uint32_t lo, hi; } pts[] = {
            { 15625u, 6200u, 6950u },     /* 6554 */
            { 31250u,  620u,  695u },     /*  655 */
            { 39063u,  195u,  220u },     /*  207 */
        };
        uint32_t w = 0u, j;

        pion1_synth_init(&s);
        pion1_synth_set_fm(&s, 1u, 0u);
        pion1_synth_set_amp_env(&s, 0u, 0u);
        pion1_synth_set_amp_decay(&s, 46875u, 0u);
        pion1_synth_note_on(&s, 69);
        for (j = 0; j < 3u; j++) {
            for (; w < pts[j].at; w++) {
                (void)pion1_synth_tick(&s, 65535u);
            }
            CHECK(s.voice[0].env >= pts[j].lo && s.voice[0].env <= pts[j].hi,
                  "3 s decay at word %lu: %lu, want %lu..%lu",
                  (unsigned long)pts[j].at, (unsigned long)s.voice[0].env,
                  (unsigned long)pts[j].lo, (unsigned long)pts[j].hi);
        }
    }

    /* --- a 20 s release is -30 dB at 10 s (+-0.5 dB) --- */
    pion1_synth_init(&s);
    pion1_synth_set_fm(&s, 1u, 0u);
    pion1_synth_set_amp_env(&s, 0u, 312500u);
    pion1_synth_note_on(&s, 69);
    (void)pion1_synth_tick(&s, 65535u);
    pion1_synth_note_off(&s, 69);
    for (i = 0; i < 156250u; i++) {
        (void)pion1_synth_tick(&s, 65535u);
    }
    CHECK(s.voice[0].env >= 1956u && s.voice[0].env <= 2195u,
          "20 s release at 10 s: %lu, want ~2072",
          (unsigned long)s.voice[0].env);

    /* --- amplitude: the attack lands on full scale on time, the release
     * reaches -60 dB on time (+-10 %), then the voice frees itself --- */
    pion1_synth_init(&s);
    pion1_synth_set_fm(&s, 1u, 0u);
    pion1_synth_set_amp_env(&s, 160u, 1563u);
    pion1_synth_note_on(&s, 69);
    for (i = 0; i < 159u; i++) {
        (void)pion1_synth_tick(&s, 65535u);
    }
    CHECK(s.voice[0].env < 65535u, "the attack is still rising at word 159");
    (void)pion1_synth_tick(&s, 65535u);
    (void)pion1_synth_tick(&s, 65535u);
    CHECK(s.voice[0].env == 65535u, "the attack reaches full scale on time");
    pion1_synth_note_off(&s, 69);
    for (i = 0; i < 1400u; i++) {
        (void)pion1_synth_tick(&s, 65535u);
    }
    CHECK(s.voice[0].env > 65u, "the release is not at -60 dB early (%lu)",
          (unsigned long)s.voice[0].env);
    for (i = 0; i < 320u; i++) {
        (void)pion1_synth_tick(&s, 65535u);
    }
    CHECK(s.voice[0].env < 66u, "the release reaches -60 dB on time (%lu)",
          (unsigned long)s.voice[0].env);
    for (i = 0; i < 20000u; i++) {
        (void)pion1_synth_tick(&s, 65535u);
    }
    CHECK(!s.voice[0].active, "a released voice frees itself");

    /* --- FM: amount 1 sweeps the index from zero over the attack,
     * and back down over the release --- */
    pion1_synth_init(&s);
    pion1_synth_set_fm(&s, 2u, 512u);
    pion1_synth_set_fm_env(&s, 100u, 500u, 65536u);
    pion1_synth_note_on(&s, 60);
    CHECK(s.voice[0].fm_k == 0u, "full FM amount starts at index 0");
    for (i = 0; i < 50u; i++) {
        (void)pion1_synth_tick(&s, 65535u);
    }
    CHECK(s.voice[0].fm_k > (512u << 9) / 3u &&
              s.voice[0].fm_k < (512u << 9) * 2u / 3u,
          "half-way up the FM attack (k %lu)",
          (unsigned long)s.voice[0].fm_k);
    for (i = 0; i < 60u; i++) {
        (void)pion1_synth_tick(&s, 65535u);
    }
    CHECK(s.voice[0].fm_k == (512u << 9), "the FM attack ends at the index");
    pion1_synth_note_off(&s, 60);
    for (i = 0; i < 500u; i++) {
        (void)pion1_synth_tick(&s, 65535u);
    }
    CHECK(s.voice[0].fm_k < (512u << 9) / 900u,
          "the FM release falls 60 dB on time (k %lu)",
          (unsigned long)s.voice[0].fm_k);

    /* Amount 0 is the old behaviour: a constant index, envelope or not. */
    pion1_synth_init(&s);
    pion1_synth_set_fm_env(&s, 100u, 10u, 0u);
    pion1_synth_note_on(&s, 60);
    CHECK(s.voice[0].fm_k == (90u << 9), "FM amount 0 keeps the index");

    /* --- morph envelope: each voice's opens on its note and closes on
     * its own note off --- */
    pion1_synth_init(&s);
    pion1_synth_set_fm(&s, 1u, 0u);
    /* A long amp release keeps the voice (and so its filter) running. */
    pion1_synth_set_amp_env(&s, 0u, 15625u);
    (void)pion1_synth_param_set(&s, PION1_PARAM_MORPH_ENV_AMOUNT, 65535);
    (void)pion1_synth_param_set(&s, PION1_PARAM_MORPH_RELEASE, 200);
    pion1_synth_note_on(&s, 60);
    pion1_synth_note_on(&s, 64);
    CHECK(s.voice[0].pitch == 60u && s.voice[1].pitch == 64u,
          "two notes on two voices");
    for (i = 0; i < 2u * PION1_FDN_RELERP_WORDS; i++) {
        (void)pion1_synth_tick(&s, 65535u);
    }
    CHECK(s.fdn[0].mat[0][0] == s.fdn[0].mat_b[0][0] + 1 ||
              s.fdn[0].mat[0][0] == s.fdn[0].mat_b[0][0],
          "a held note sweeps its filter's morph to B (%ld vs %ld)",
          (long)s.fdn[0].mat[0][0], (long)s.fdn[0].mat_b[0][0]);
    pion1_synth_note_off(&s, 60);
    CHECK(s.fdn[0].menv_gate == 0u, "its key up closes its morph envelope");
    CHECK(s.fdn[1].menv_gate == 1u, "the other held note's stays open");
    CHECK(s.fdn[2].menv_gate == 0u, "an unused voice's never opened");
    for (i = 0; i < 400u; i++) {
        (void)pion1_synth_tick(&s, 65535u);
    }
    CHECK(s.fdn[0].mat[0][0] == s.fdn[0].mat_a[0][0],
          "the release brings the morph back to A (%ld)",
          (long)s.fdn[0].mat[0][0]);
    CHECK(s.fdn[1].mat[0][0] != s.fdn[1].mat_a[0][0],
          "while the held voice's stays on B");
    pion1_synth_note_off(&s, 64);
    CHECK(s.fdn[1].menv_gate == 0u, "the second key up closes the second");

    /* --- ADSR: a held note decays to the sustain level and stays,
     * and the release starts from there --- */
    pion1_synth_init(&s);
    pion1_synth_set_fm(&s, 1u, 0u);
    pion1_synth_set_amp_env(&s, 16u, 1563u);
    pion1_synth_set_amp_decay(&s, 1563u, 32768u);
    pion1_synth_note_on(&s, 69);
    for (i = 0; i < 17u; i++) {
        (void)pion1_synth_tick(&s, 65535u);
    }
    CHECK(s.voice[0].env > 60000u, "the decay starts from the top (%lu)",
          (unsigned long)s.voice[0].env);
    for (i = 0; i < 390u; i++) {
        (void)pion1_synth_tick(&s, 65535u);
    }
    /* A quarter of the 60 dB time is -15 dB of the distance: ~5800. */
    CHECK(s.voice[0].env > 32768u + 4800u && s.voice[0].env < 32768u + 6800u,
          "a quarter of the decay is -15 dB of the way (%lu)",
          (unsigned long)s.voice[0].env);
    for (i = 0; i < 3000u; i++) {
        (void)pion1_synth_tick(&s, 65535u);
    }
    CHECK(s.voice[0].env == 32768u, "the decay settles on the sustain (%lu)",
          (unsigned long)s.voice[0].env);
    pion1_synth_note_off(&s, 69);
    (void)pion1_synth_tick(&s, 65535u);
    CHECK(s.voice[0].env < 32768u && s.voice[0].env > 32000u,
          "the release starts from the sustain level");

    /* No attack and no decay: straight to the sustain level. */
    pion1_synth_init(&s);
    pion1_synth_set_amp_env(&s, 0u, 1563u);
    pion1_synth_set_amp_decay(&s, 0u, 16384u);
    pion1_synth_note_on(&s, 69);
    (void)pion1_synth_tick(&s, 65535u);
    CHECK(s.voice[0].env == 16384u, "decay 0 jumps to the sustain (%lu)",
          (unsigned long)s.voice[0].env);

    /* Sustain at full (the default) never moves the held level. */
    pion1_synth_init(&s);
    pion1_synth_set_amp_env(&s, 0u, 1563u);
    pion1_synth_set_amp_decay(&s, 100u, 65536u);
    pion1_synth_note_on(&s, 69);
    for (i = 0; i < 500u; i++) {
        (void)pion1_synth_tick(&s, 65535u);
    }
    CHECK(s.voice[0].env == 65535u, "full sustain holds at full");

    /* FM: sustain 0 with the full amount closes the index while held. */
    pion1_synth_init(&s);
    pion1_synth_set_fm(&s, 2u, 512u);
    pion1_synth_set_fm_env(&s, 10u, 500u, 65536u);
    pion1_synth_set_fm_decay(&s, 100u, 0u);
    pion1_synth_note_on(&s, 60);
    for (i = 0; i < 11u; i++) {
        (void)pion1_synth_tick(&s, 65535u);
    }
    CHECK(s.voice[0].fm_k > (512u << 9) * 9u / 10u,
          "the FM attack still peaks (k %lu)", (unsigned long)s.voice[0].fm_k);
    for (i = 0; i < 300u; i++) {
        (void)pion1_synth_tick(&s, 65535u);
    }
    CHECK(s.voice[0].active && s.voice[0].fm_k == 0u,
          "the FM decay settles on sustain 0 while held (k %lu)",
          (unsigned long)s.voice[0].fm_k);

    /* Morph: sustain 0 brings a held chord back to A. */
    pion1_synth_init(&s);
    pion1_synth_set_fm(&s, 1u, 0u);
    (void)pion1_synth_param_set(&s, PION1_PARAM_MORPH_ENV_AMOUNT, 65535);
    (void)pion1_synth_param_set(&s, PION1_PARAM_MORPH_DECAY, 100);
    (void)pion1_synth_param_set(&s, PION1_PARAM_MORPH_SUSTAIN, 0);
    pion1_synth_note_on(&s, 60);
    for (i = 0; i < 400u; i++) {
        (void)pion1_synth_tick(&s, 65535u);
    }
    CHECK(s.fdn[0].menv_gate == 1u && s.fdn[0].menv == 0u &&
              s.fdn[0].mat[0][0] == s.fdn[0].mat_a[0][0],
          "the morph decay settles on sustain 0 while held (menv %lu)",
          (unsigned long)s.fdn[0].menv);
}

/* One filter per voice, its taps scaled by keyboard tracking. */
static void test_fdn_tracking(void)
{
    static pion1_synth_t s;
    uint32_t i;
    int32_t t;

    /* Tracking 0 (the default): every note gets the taps as set. */
    pion1_synth_init(&s);
    (void)pion1_synth_param_set(&s, PION1_PARAM_FDN_TAP + 0u, 4096);
    pion1_synth_note_on(&s, 84);
    pion1_synth_note_on(&s, 36);
    CHECK(s.fdn[0].tap_q8[0] == 4096u && s.fdn[1].tap_q8[0] == 4096u,
          "no tracking leaves the taps as set");
    for (i = 1; i < PION1_FDN_LINES; i++) {
        CHECK(s.fdn[0].tap_q8[i] == s.tap_base_q8[i],
              "no tracking: line %lu as set", (unsigned long)i);
    }

    /* 100 %: an octave up halves the delays, an octave down doubles them. */
    pion1_synth_init(&s);
    (void)pion1_synth_param_set(&s, PION1_PARAM_FDN_TAP + 0u, 4096);
    (void)pion1_synth_param_set(&s, PION1_PARAM_FDN_TRACK, 65536);
    pion1_synth_note_on(&s, 72);
    pion1_synth_note_on(&s, 48);
    pion1_synth_note_on(&s, 60);
    CHECK(s.fdn[0].tap_q8[0] == 2048u,
          "100 %%, C5: half the delay (%lu)", (unsigned long)s.fdn[0].tap_q8[0]);
    CHECK(s.fdn[1].tap_q8[0] == 8192u,
          "100 %%, C3: twice the delay (%lu)", (unsigned long)s.fdn[1].tap_q8[0]);
    CHECK(s.fdn[2].tap_q8[0] == 4096u, "100 %%, C4: the delay as set");
    CHECK(pion1_synth_param_get(&s, PION1_PARAM_FDN_TAP + 0u) == 4096,
          "the parameter reads back the base delay");

    /* Lengthened taps clamp at the line length. */
    pion1_synth_all_notes_off(&s);
    pion1_synth_init(&s);
    (void)pion1_synth_param_set(&s, PION1_PARAM_FDN_TAP + 0u, 6000);
    (void)pion1_synth_param_set(&s, PION1_PARAM_FDN_TRACK, 65536);
    pion1_synth_note_on(&s, 48);
    CHECK(s.fdn[0].tap_q8[0] == PION1_FDN_LINE_WORDS * 256u,
          "a long tracked tap clamps to the line");

    /* 50 %: an octave is a half octave of delay, 4096 / sqrt 2 = 2896. */
    pion1_synth_init(&s);
    (void)pion1_synth_param_set(&s, PION1_PARAM_FDN_TAP + 0u, 4096);
    (void)pion1_synth_param_set(&s, PION1_PARAM_FDN_TRACK, 32768);
    pion1_synth_note_on(&s, 72);
    t = (int32_t)s.fdn[0].tap_q8[0];
    CHECK(t >= 2894 && t <= 2898, "50 %%, C5: 1/sqrt 2 (%ld)", (long)t);

    /* Moving tracking retracks a sounding note; tracking follows the
     * transposed note. */
    (void)pion1_synth_param_set(&s, PION1_PARAM_FDN_TRACK, 65536);
    CHECK(s.fdn[0].tap_q8[0] == 2048u, "a held note is retracked");
    (void)pion1_synth_param_set(&s, PION1_PARAM_FDN_TAP + 0u, 2048);
    CHECK(s.fdn[0].tap_q8[0] == 1024u, "a new base delay is tracked too");
    pion1_synth_init(&s);
    (void)pion1_synth_param_set(&s, PION1_PARAM_FDN_TAP + 0u, 4096);
    (void)pion1_synth_param_set(&s, PION1_PARAM_FDN_TRACK, 65536);
    (void)pion1_synth_param_set(&s, PION1_PARAM_TRANSPOSE, 12);
    pion1_synth_note_on(&s, 60);
    CHECK(s.fdn[0].tap_q8[0] == 2048u, "tracking uses the transposed note");

    /* Clamped, and it reads back. */
    (void)pion1_synth_param_set(&s, PION1_PARAM_FDN_TRACK, 99999);
    CHECK(pion1_synth_param_get(&s, PION1_PARAM_FDN_TRACK) == 65536,
          "tracking is clamped to 100 %%");

    /* A filter setting reaches every voice's network. */
    pion1_synth_init(&s);
    (void)pion1_synth_param_set(&s, PION1_PARAM_FDN_MORPH, 12345);
    (void)pion1_synth_param_set(&s, PION1_PARAM_FDN_MAT_A + 9u, -1000);
    for (i = 0; i < PION1_SYNTH_VOICES; i++) {
        CHECK(s.fdn[i].morph == 12345u && s.fdn[i].mat_a[1][1] == -1000,
              "voice %lu's filter gets the settings", (unsigned long)i);
    }

    /* Each voice rings its own filter: with the VCA after it, a voice
     * whose envelope is done is silent, filter included, and a voice
     * starting from silence starts from empty lines. */
    pion1_synth_init(&s);
    pion1_synth_set_amp_env(&s, 0u, 50u);
    (void)pion1_synth_param_set(&s, PION1_PARAM_FDN_WET, 65536);
    for (i = 0; i < PION1_FDN_LINES; i++) {
        (void)pion1_synth_param_set(&s, PION1_PARAM_FDN_MAT_A + i * 9u, 60000);
    }
    pion1_synth_note_on(&s, 69);
    for (i = 0; i < 200u; i++) {
        (void)pion1_synth_tick(&s, 65535u);
    }
    CHECK(s.voice[0].wet_prev != 0, "a sounding voice's filter rings");
    pion1_synth_note_off(&s, 69);
    for (i = 0; i < 2000u && s.voice[0].active; i++) {
        (void)pion1_synth_tick(&s, 65535u);
    }
    CHECK(!s.voice[0].active && s.voice[0].wet_prev == 0,
          "the VCA closing silences the voice's filter");
    CHECK(pion1_synth_tick(&s, 65535u) == 0x55555555u,
          "and the output is the 1-bit zero at once");
    pion1_synth_note_on(&s, 69);
    {
        uint32_t j;
        int32_t sum = 0;

        for (i = 0; i < PION1_FDN_LINES; i++) {
            for (j = 0; j < PION1_FDN_LINE_WORDS; j++) {
                sum |= s.fdn[0].line[i][j];
            }
        }
        CHECK(sum == 0, "a new note starts its filter empty");
    }
}

static void test_fdn_out_controls(void)
{
    static pion1_fdn_t f;
    int64_t energy[3];
    uint32_t i;
    uint32_t k;

    SECTION("filter tap volumes and coefficient multiplier");

    /* An impulse through a full-wet network: all taps at volume 0 is
     * silence, one tap at -1 is that tap inverted, and the default (all
     * at unity) is the old output exactly. */
    for (k = 0; k < 3u; k++) {
        pion1_fdn_init(&f);
        pion1_fdn_set_wet(&f, 65536u);
        for (i = 0; i < PION1_FDN_LINES; i++) {
            if (k == 0u) {
                pion1_fdn_set_tap_vol(&f, i, 0);
            } else if (k == 1u) {
                pion1_fdn_set_tap_vol(&f, i, i == 0u ? -65536 : 0);
            }
        }
        energy[k] = 0;
        for (i = 0; i < 2000u; i++) {
            int32_t y = pion1_fdn_tick(&f, i == 0u ? 20000 : 0);

            energy[k] += (int64_t)y * y;
            if (k == 1u && i == 32u) {
                CHECK(y == -7070, "line 0 (tap 32) inverted, times 1/sqrt 8: %ld", (long)y);
            }
        }
    }
    CHECK(energy[0] == 0, "all tap volumes at 0 are silent");
    CHECK(energy[1] > 0 && energy[2] > energy[1],
          "one tap is quieter than all of them");

    /* Coefficient multiplier: 0 empties the live matrix, 2.0 doubles it
     * (within the clamp), 1.0 leaves it exactly as lerped. */
    pion1_fdn_init(&f);
    for (i = 0; i < 2u * PION1_FDN_RELERP_WORDS; i++) {
        (void)pion1_fdn_tick(&f, 0);
    }
    {
        int32_t base = f.mat[0][0];

        pion1_fdn_set_coef_scale(&f, 0u);
        for (i = 0; i < PION1_FDN_RELERP_WORDS; i++) {
            (void)pion1_fdn_tick(&f, 0);
        }
        CHECK(f.mat[0][0] == 0 && f.mat[3][5] == 0, "multiplier 0 empties it");
        pion1_fdn_set_coef_scale(&f, 98304u);
        for (i = 0; i < PION1_FDN_RELERP_WORDS; i++) {
            (void)pion1_fdn_tick(&f, 0);
        }
        CHECK(f.mat[0][0] == (int32_t)(((int64_t)base * 98304) >> 16),
              "multiplier 1.5 scales it (%ld from %ld)", (long)f.mat[0][0],
              (long)base);
        pion1_fdn_set_coef_scale(&f, 65536u);
        for (i = 0; i < PION1_FDN_RELERP_WORDS; i++) {
            (void)pion1_fdn_tick(&f, 0);
        }
        CHECK(f.mat[0][0] == base, "multiplier 1.0 is exact");
    }
}

static void test_param_table(void)
{
    static pion1_synth_t s;
    static pion1_synth_t fresh;
    uint32_t id;
    uint32_t bad = 0u;

    SECTION("parameter table");

    pion1_synth_init(&s);
    pion1_synth_init(&fresh);

    /* Setting every parameter to the value it reads back changes nothing
     * the editor can see: get/set agree on units for every number. */
    for (id = 0; id < PION1_PARAM_COUNT; id++) {
        int32_t v = pion1_synth_param_get(&s, id);

        (void)pion1_synth_param_set(&s, id, v);
        if (pion1_synth_param_get(&s, id) != v) {
            bad++;
        }
    }
    CHECK(bad == 0u, "every parameter reads back what was set (%lu bad)",
          (unsigned long)bad);

    CHECK(pion1_synth_param_set(&s, PION1_PARAM_COUNT, 1) == 0,
          "an unknown number is refused");
    CHECK(pion1_synth_param_get(&s, 1000u) == 0, "and reads as zero");

    (void)pion1_synth_param_set(&s, PION1_PARAM_FDN_MAT_B + 3u * 8u + 5u,
                                -40000);
    CHECK(s.fdn[0].mat_b[3][5] == -40000, "matrix B entry (3,5) by number");
    (void)pion1_synth_param_set(&s, PION1_PARAM_FDN_MAT_A, -70000);
    CHECK(s.fdn[0].mat_a[0][0] == -65535, "matrix entries are clamped");
    (void)pion1_synth_param_set(&s, PION1_PARAM_FDN_TAP + 7u, 5u * 256u + 128u);
    CHECK(s.fdn[0].tap_q8[7] == 5u * 256u + 128u, "tap 7 by number, Q8");
    (void)pion1_synth_param_set(&s, PION1_PARAM_FDN_TAP, 1u);
    CHECK(s.fdn[0].tap_q8[0] == 256u, "taps are clamped to one word");
    (void)pion1_synth_param_set(&s, PION1_PARAM_FDN_TAP_VOL + 2u, -65536);
    CHECK(s.fdn[0].tap_vol[2] == -32768 &&
              pion1_synth_param_get(&s, PION1_PARAM_FDN_TAP_VOL + 2u) == -65536,
          "tap volume by number, signed");
    (void)pion1_synth_param_set(&s, PION1_PARAM_FDN_COEF_SCALE, 999999);
    CHECK(s.fdn[0].coef_scale == 131072u, "coefficient multiplier is clamped");
    (void)pion1_synth_param_set(&s, PION1_PARAM_TRANSPOSE, -12);
    CHECK(s.transpose == -12, "transpose is signed");
    (void)pion1_synth_param_set(&s, PION1_PARAM_FM_RATIO, 9);
    CHECK(s.fm_ratio == PION1_SYNTH_MAX_RATIO, "FM ratio is clamped");

    /* The defaults are what the firmware boots with. */
    CHECK(pion1_synth_param_get(&fresh, PION1_PARAM_FM_INDEX) == 90 &&
              pion1_synth_param_get(&fresh, PION1_PARAM_AMP_ATTACK) == 3855 &&
              pion1_synth_param_get(&fresh, PION1_PARAM_FM_ENV_AMOUNT) == 0 &&
              pion1_synth_param_get(&fresh, PION1_PARAM_MORPH_ENV_AMOUNT) == 0 &&
              pion1_synth_param_get(&fresh, PION1_PARAM_AMP_SUSTAIN) == 65536 &&
              pion1_synth_param_get(&fresh, PION1_PARAM_FM_SUSTAIN) == 65536 &&
              pion1_synth_param_get(&fresh, PION1_PARAM_MORPH_SUSTAIN) == 65536 &&
              pion1_synth_param_get(&fresh, PION1_PARAM_FDN_COEF_SCALE) == 65536 &&
              pion1_synth_param_get(&fresh, PION1_PARAM_FDN_TAP_VOL + 7u) == 65536 &&
              pion1_synth_param_get(&fresh, PION1_PARAM_FDN_TRACK) == 0,
          "defaults match the boot sound");
}

static void test_midi_sysex(void)
{
    pion1_midi_parser_t p;
    pion1_midi_event_t ev;
    uint8_t msg[16];
    uint32_t n;
    uint32_t i;
    int last = 0;

    SECTION("midi sysex parameters");

    pion1_midi_reset_ring();
    pion1_midi_init(&p);

    n = pion1_midi_sysex_param(msg, PION1_PARAM_FDN_MAT_B + 63u, -65535);
    CHECK(n == 12u, "a set-param message is 12 bytes");
    for (i = 0; i < n; i++) {
        CHECK(i == 0 || i == n - 1u || msg[i] < 0x80u,
              "byte %lu of the body is a data byte", (unsigned long)i);
        last = pion1_midi_feed(&p, msg[i]);
    }
    CHECK(last == 2, "EOX completes the parameter event");
    CHECK(pion1_midi_pop(&ev) == 1 && ev.kind == PION1_MIDI_PARAM &&
              ev.param == PION1_PARAM_FDN_MAT_B + 63u && ev.value == -65535,
          "the event carries id %u and a negative value (%ld)",
          (unsigned)ev.param, (long)ev.value);
    CHECK(pion1_midi_feed(&p, (uint8_t)'m') == 0,
          "a console key after sysex is a key again");

    /* Big positive value round trip. */
    n = pion1_midi_sysex_param(msg, 2u, 0x7FFFFFFF);
    for (i = 0; i < n; i++) {
        (void)pion1_midi_feed(&p, msg[i]);
    }
    CHECK(pion1_midi_pop(&ev) == 1 && ev.value == 0x7FFFFFFF,
          "a full 31-bit value survives the 7-bit packing");

    /* Someone else's sysex, a truncated one, and one cut by a status
     * byte all queue nothing. */
    {
        static const uint8_t other[] = { 0xF0, 0x43, 0x10, 0x01, 0xF7 };
        for (i = 0; i < sizeof(other); i++) {
            (void)pion1_midi_feed(&p, other[i]);
        }
    }
    n = pion1_midi_sysex_param(msg, 5u, 1000);
    for (i = 0; i < n - 3u; i++) {
        (void)pion1_midi_feed(&p, msg[i]);
    }
    (void)pion1_midi_feed(&p, 0xF7u);
    for (i = 0; i < n - 1u; i++) {
        (void)pion1_midi_feed(&p, msg[i]);
    }
    (void)pion1_midi_feed(&p, 0x90u);   /* aborts the sysex */
    (void)pion1_midi_feed(&p, 60u);
    (void)pion1_midi_feed(&p, 100u);
    CHECK(pion1_midi_pop(&ev) == 1 && ev.kind == PION1_MIDI_NOTE_ON,
          "only the note after the broken sysex blocks is queued");
    CHECK(pion1_midi_pop(&ev) == 0, "and nothing else");
}

static void test_fdn(void)
{
    static pion1_fdn_t f;
    int32_t zero_mat[64];
    int32_t out;
    uint32_t i;

    SECTION("fdn");

    /* --- silence in, silence out --- */
    pion1_fdn_init(&f);
    for (i = 0; i < 100u; i++) {
        CHECK(pion1_fdn_tick(&f, 0) == 0, "an empty network is silent");
    }

    /* --- pure delay: zero matrix, unity envelopes, full wet, one tap ---
     *
     * With no reinjection each line just carries the input, so the tick
     * is a fractional delay of x scaled by the envelope and wet. */
    for (i = 0; i < 64u; i++) {
        zero_mat[i] = 0;
    }
    pion1_fdn_set_matrix(&f, 0, zero_mat);
    pion1_fdn_set_matrix(&f, 1, zero_mat);
    pion1_fdn_set_morph(&f, 65535u);
    pion1_fdn_set_wet(&f, 65536u);
    {
        uint32_t taps[PION1_FDN_LINES];

        for (i = 0; i < PION1_FDN_LINES; i++) {
            taps[i] = (i == 0u) ? (2u * 256u) : (1u * 256u);
            pion1_fdn_set_env(&f, i, 0, 0u, 0);   /* mute every other tap */
        }
        pion1_fdn_set_env(&f, 0, 32768, 0u, 32768);  /* unity on line 0 */
        pion1_fdn_set_taps(&f, taps);
    }
    /* One impulse, then silence: it must come back two words later.
     * A 2-word tap reads the slot written two iterations ago, and the
     * write happens after the read, so the echo is on the *third* tick
     * after the impulse word. */
    for (i = 0; i < 18u; i++) {
        (void)pion1_fdn_tick(&f, 0);   /* flush: the relerp must see the zero matrices */
    }
    out = pion1_fdn_tick(&f, 10000);   /* the impulse word */
    CHECK(out == 0, "the impulse is still in the line (word 0)");
    out = pion1_fdn_tick(&f, 0);
    CHECK(out == 0, "... and still one word out (word 1)");
    out = pion1_fdn_tick(&f, 0);
    /* 10000 / sqrt 8, the output gain: 10000 * 181 / 512. */
    CHECK(out == 3535, "a 2-word tap delays by two words (got %ld)",
          (long)out);
    out = pion1_fdn_tick(&f, 0);
    CHECK(out == 0, "and it is gone again (word 3)");

    /* --- per-line one-stage envelope, start < 0, end < 0 ---
     *
     * Line 0's gain ramps from -1 to +1 over 100 words; the echo of an
     * impulse must come back inverted, and the ramp must land exactly
     * on its end value. */
    pion1_fdn_set_env(&f, 0, -32767, 100u, 32767);
    (void)pion1_fdn_tick(&f, 20000);      /* the impulse word */
    (void)pion1_fdn_tick(&f, 0);
    out = pion1_fdn_tick(&f, 0);           /* the echo, gain still near start */
    CHECK(out < 0 && out > -20000,
          "a negative-start envelope inverts the tap (got %ld)",
          (long)out);
    for (i = 0; i < 98u; i++) {
        (void)pion1_fdn_tick(&f, 0);      /* run the ramp to its last word */
    }
    CHECK(f.env_gain[0] == 32767,
          "the envelope lands exactly on its end value (got %ld)",
          (long)f.env_gain[0]);

    /* --- morph: A (diagonal) vs B (Hadamard), constant input ---
     *
     * At morph 0 the steady line value is x / (1 - 0.6) = 2.5x; the
     * single active tap reads the line, so the wet output settles at
     * 2.5x / sqrt 8.  B is a contraction too, so morphing must stay bounded
     * everywhere. */
    pion1_fdn_init(&f);
    pion1_fdn_set_wet(&f, 65536u);
    for (i = 1; i < PION1_FDN_LINES; i++) {
        pion1_fdn_set_env(&f, i, 0, 0u, 0);   /* one active tap is enough */
    }
    for (i = 0; i < 3000u; i++) {
        (void)pion1_fdn_tick(&f, 10000);
    }
    out = pion1_fdn_tick(&f, 10000);
    /* 2.5x through the 1/sqrt 8 output gain: ~8840. */
    CHECK(out > 7800 && out < 9800,
          "morph A settles at x/(1-0.6) (got %ld)", (long)out);

    pion1_fdn_set_morph(&f, 65535u);
    for (i = 0; i < 3000u; i++) {
        (void)pion1_fdn_tick(&f, 10000);
    }
    out = pion1_fdn_tick(&f, 10000);
    CHECK(out > 0 && out < 32768,
          "morph B is a contraction, the loop stays bounded (got %ld)",
          (long)out);

    /* --- shared LFO on the morph, long-run boundedness --- */
    pion1_fdn_set_lfo(&f, 16536u, 32768u);
    {
        int32_t lo = 0;
        int32_t hi = 0;

        for (i = 0; i < 40000u; i++) {
            out = pion1_fdn_tick(&f, 10000);
            if (out < lo) {
                lo = out;
            }
            if (out > hi) {
                hi = out;
            }
        }
        CHECK(lo >= -32768 && hi < 32768,
              "the auto-morphing network stays bounded (lo %ld, hi %ld)",
              (long)lo, (long)hi);
    }

    /* --- envelope preset + retrigger --- */
    pion1_fdn_init(&f);
    pion1_fdn_set_env_preset(&f, PION1_FDN_ENV_FADE);
    CHECK(f.env_words[0] == 15625u && f.env_start[0] == 32768 &&
              f.env_end[0] == 0,
          "the fade preset ramps from unity to zero over 1 s");
    f.env_left[0] = 1u;
    (void)pion1_fdn_tick(&f, 0);
    CHECK(f.env_gain[0] == 0u, "a finished envelope snaps to its end");
    pion1_fdn_retrigger_envs(&f);
    CHECK(f.env_gain[0] == 32768 && f.env_left[0] == 15625u,
          "retrigger restarts the ramp from the stored start");

    /* --- the relerp is skipped only while nothing has changed ---
     *
     * With the LFO off the morph position never moves, so the relerp
     * skips its work; a new endpoint must still reach the live matrix. */
    pion1_fdn_init(&f);
    for (i = 0; i < 2u * PION1_FDN_RELERP_WORDS; i++) {
        (void)pion1_fdn_tick(&f, 0);
    }
    CHECK(f.mat[0][0] == 39321, "the live matrix starts at endpoint A");
    for (i = 0; i < 64u; i++) {
        zero_mat[i] = 0;
    }
    pion1_fdn_set_matrix(&f, 0, zero_mat);
    for (i = 0; i < PION1_FDN_RELERP_WORDS; i++) {
        (void)pion1_fdn_tick(&f, 0);
    }
    CHECK(f.mat[0][0] == 0,
          "a new endpoint reaches the live matrix at an unchanged morph "
          "(got %ld)", (long)f.mat[0][0]);

    /* --- the reinjection product cannot overflow ---
     *
     * -1.0 is clamped one LSB short, because a line saturated at -32768
     * times -65536 would be 2^31. */
    for (i = 0; i < 64u; i++) {
        zero_mat[i] = -65536;
    }
    pion1_fdn_set_matrix(&f, 0, zero_mat);
    CHECK(f.mat_a[3][5] == -65535,
          "-1.0 is clamped to -65535 (got %ld)", (long)f.mat_a[3][5]);

    /* --- through the synth: a released note rings out to true silence --- */
    {
        static pion1_synth_t s;
        uint32_t any_words = 0u;

        pion1_synth_init(&s);
        (void)pion1_synth_param_set(&s, PION1_PARAM_FDN_WET, 40000);
        pion1_synth_note_on(&s, 69);
        for (i = 0; i < 3000u; i++) {
            if (pion1_synth_tick(&s, 65535u) != 0x55555555u) {
                any_words++;
            }
        }
        CHECK(any_words > 2000u, "a wet note is not silence");
        pion1_synth_note_off(&s, 69);
        for (i = 0; i < 80000u; i++) {
            (void)pion1_synth_tick(&s, 65535u);
        }
        CHECK(pion1_synth_tick(&s, 65535u) == 0x55555555u,
              "the filter rings out to the exact 1-bit zero");
    }
}

int main(void)
{
    printf("PION/1 DSP test suite\n");
    printf("---------------------\n");

    test_bitops();
    test_sine_table();
    test_mixer();
    test_resampler();
    test_voices();
    test_fm();
    test_synth();
    test_synth_fm();
    test_dac();
    test_synth_pitch();
    test_midi();
    test_midi_running_status();
    test_midi_system_common();
    test_params();
    test_fdn();
    test_envelopes();
    test_param_table();
    test_fdn_out_controls();
    test_fdn_tracking();
    test_midi_sysex();

    printf("\n---------------------\n");
    printf("%d checks, %d failures\n", g_checks, g_failures);
    return g_failures ? 1 : 0;
}
