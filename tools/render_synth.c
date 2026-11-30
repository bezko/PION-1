/*
 * PION/1 -- synth audition renderer.
 *
 * Renders the *instrument* -- the oscillator voice, its FM and its bit-domain
 * wave shaping -- rather than the MIDI-driven synth bank.  It plays a fixed
 * phrase of simple plucks; this tool walks the synth through its own features
 * so they can be heard in isolation.
 *
 * Two files are produced:
 *
 *   --out FILE.wav   what the output stage makes of the bit stream: the
 *                    2-pole RC reconstruction filter, the output coupling
 *                    capacitor, and a boxcar decimation to 44.1 kHz.
 *
 *   --raw FILE.bin   the bit stream itself, one bit per 2 us sample, LSB
 *                    first within each byte, 500 000 bits per second.  This
 *                    is byte-for-byte what the playback pin shifts out, so it can be
 *                    scoped, replayed or fed to a logic analyser.
 *
 * Usage:
 *     render_synth [--seconds N] [--out FILE] [--raw FILE]
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#include "sine_table.h"
#include "voices.h"
#include "mixer.h"

#define FS_HZ        500000u
#define WORD_HZ      (FS_HZ / 32u)        /* 15 625 words per second */
#define OUT_HZ       44100u
#define MASTER_FULL  65535u

/* The reconstruction filter: two cascaded RC sections.  Two identical
 * one-pole stages at 18 kHz put the composite -3 dB point near 11 kHz, which
 * is the region docs/HARDWARE.md suggests for the output stage. */
#define RECON_FC_HZ  18000.0

/* A third pole at 40 kHz stands in for the amplifier's input network.  Two
 * poles alone leave the 250 kHz idle pattern (an alternating 1010.. fill,
 * i.e. a square wave at Fs/2) only 38 dB down, which aliases back into the
 * audio band as hiss between the notes. */
#define RECON_FC2_HZ 40000.0

typedef struct {
    double t0, t1;          /* seconds */
    double freq;            /* carrier, Hz */
    double fm_ratio;        /* modulator = freq * fm_ratio (0 = no FM) */
    uint32_t fm_depth;      /* table steps */
    uint32_t fm_index;      /* 0..65535 */
    uint32_t shape;         /* PION1_SHAPE_* */
    uint32_t shape_param;   /* majority window / comb delay */
    uint32_t level;         /* 0..65535 */
    int restart;            /* reset the carrier phase at the segment start */
    const char *label;
} segment_t;

static const segment_t k_segments[] = {
    /* --- the oscillator on its own ------------------------------------- */
    { 0.30,  1.60, 440.00, 0.00,  0,     0,     PION1_SHAPE_NONE,     0u,
      60000u, 1, "carrier only: the 1-bit sine table" },

    /* --- FM: the ratio is the timbre, the index is the brightness ------ */
    { 1.70,  3.90, 220.00, 1.00,  900,   0,     PION1_SHAPE_NONE,     0u,
      60000u, 1, "FM 1:1, sustained" },

    { 4.00,  5.60, 523.25, 3.51,  700,   0,     PION1_SHAPE_NONE,     0u,
      55000u, 1, "FM 1:3.51, inharmonic bell" },

    /* --- bit-domain wave shaping --------------------------------------- */
    { 5.70,  7.10, 330.00, 0.00,  0,     0,     PION1_SHAPE_MAJORITY, 7u,
      60000u, 1, "majority shaping, 7-bit window" },

    { 7.20,  8.60, 330.00, 0.00,  0,     0,     PION1_SHAPE_COMB,    64u,
      60000u, 1, "comb shaping: XOR edge extraction, octave up" },

    /* --- the voice doing something musical ----------------------------- */
    { 8.80,  9.22, 220.00, 1.00,  500,   30000, PION1_SHAPE_NONE,     0u,
      60000u, 1, "phrase: A3 C4 E4 A4 C5 A5, FM 1:1" },
    { 9.22,  9.64, 261.63, 1.00,  500,   30000, PION1_SHAPE_NONE,     0u,
      60000u, 1, "" },
    { 9.64, 10.06, 329.63, 1.00,  500,   30000, PION1_SHAPE_NONE,     0u,
      60000u, 1, "" },
    { 10.06, 10.48, 440.00, 1.00, 500,   30000, PION1_SHAPE_NONE,     0u,
      60000u, 1, "" },
    { 10.48, 10.90, 659.25, 1.00, 500,   25000, PION1_SHAPE_NONE,     0u,
      55000u, 1, "" },
    { 10.90, 11.60, 880.00, 1.00, 400,   20000, PION1_SHAPE_NONE,     0u,
      50000u, 1, "" },

    /* --- a low note, to show where the 1-bit floor sits ---------------- */
    { 11.80, 14.00,  82.41, 1.00, 350,   40000, PION1_SHAPE_NONE,     0u,
      60000u, 1, "low E2, FM 1:1" },
};

#define N_SEGMENTS (sizeof(k_segments) / sizeof(k_segments[0]))

/* --- one-pole helpers ------------------------------------------------- */

typedef struct { double a, z; } onepole_t;

static void lp_init(onepole_t *f, double fc, double sr)
{
    f->a = exp(-2.0 * M_PI * fc / sr);
    f->z = 0.0;
}

static double lp_step(onepole_t *f, double x)
{
    f->z = (1.0 - f->a) * x + f->a * f->z;
    return f->z;
}

/* --- main ------------------------------------------------------------- */

int main(int argc, char **argv)
{
    double seconds = 14.0;
    const char *out_path = "synth.wav";
    const char *raw_path = NULL;
    uint32_t total_words, w;
    uint32_t *words = NULL;
    int16_t *pcm = NULL;
    uint32_t n_out;
    FILE *f;
    uint32_t i;

    for (i = 1; i < (uint32_t)argc; i++) {
        if (!strcmp(argv[i], "--seconds") && i + 1 < (uint32_t)argc) {
            seconds = atof(argv[++i]);
        } else if (!strcmp(argv[i], "--out") && i + 1 < (uint32_t)argc) {
            out_path = argv[++i];
        } else if (!strcmp(argv[i], "--raw") && i + 1 < (uint32_t)argc) {
            raw_path = argv[++i];
        } else {
            fprintf(stderr,
                    "usage: %s [--seconds N] [--out FILE] [--raw FILE]\n",
                    argv[0]);
            return 1;
        }
    }

    total_words = (uint32_t)(seconds * (double)WORD_HZ);
    if (total_words == 0u) {
        fprintf(stderr, "nothing to render\n");
        return 1;
    }

    words = (uint32_t *)calloc(total_words, sizeof(uint32_t));
    if (!words) {
        fprintf(stderr, "out of memory for %u words\n", total_words);
        return 1;
    }

    /* --- render the bit stream ---------------------------------------- */
    {
        pion1_voice_t v;
        pion1_mixer_t mixer;
        uint32_t seg = 0;
        uint32_t ones = 0;

        pion1_voice_init(&v, PION1_VOICE_OSC);
        /*
         * The idle pattern is the alternating 0x55.. fill, not zero: the
         * analog stage reconstructs *density*, so an all-zero floor sits at
         * -1 and every envelope change becomes a DC step as well as an
         * amplitude change.  The alternating fill puts the floor at 0.
         */
        pion1_mixer_init(&mixer, 1u, 0x55555555u);

        for (w = 0; w < total_words; w++) {
            double t = (double)w / (double)WORD_HZ;
            uint32_t level;
            uint32_t vw[1];

            /* Advance to the segment covering this word. */
            while (seg < N_SEGMENTS && t >= k_segments[seg].t1) {
                seg++;
            }
            if (seg >= N_SEGMENTS) {
                break;              /* finished; the rest stays silent */
            }

            {
                const segment_t *s = &k_segments[seg];
                double t0 = s->t0, t1 = s->t1;
                double len = t1 - t0;
                double lt = t - t0;   /* time *within* the segment */
                double atk = 0.010;                     /* 10 ms */
                double rel = (len > 0.06) ? 0.030 : len * 0.5;
                double gain;

                if (s->restart && w == (uint32_t)(t0 * WORD_HZ)) {
                    v.phase = 0;
                    v.fm_phase = 0;
                    v.shape_hist = 0;
                }

                if (lt < 0.0) {
                    gain = 0.0;
                } else if (lt < atk) {
                    gain = lt / atk;
                } else if (lt > len - rel) {
                    gain = (len - lt) / rel;
                } else {
                    gain = 1.0;
                }
                if (gain < 0.0) {
                    gain = 0.0;
                }
                if (gain > 1.0) {
                    gain = 1.0;
                }

                v.increment = PION1_PHASE_STEP(s->freq, FS_HZ);
                v.fm_increment = PION1_PHASE_STEP(s->freq * s->fm_ratio, FS_HZ);
                v.fm_depth = s->fm_depth;
                v.fm_index = s->fm_index;
                v.shape = s->shape;
                v.shape_param = s->shape_param;

                if (s->label && s->label[0] && w == (uint32_t)(t0 * WORD_HZ)) {
                    printf("%6.2f s  %s\n", t0, s->label);
                }

                level = (uint32_t)(gain * (double)s->level);
                pion1_mixer_set_level(&mixer, 0u, level);
            }

            vw[0] = pion1_voice_osc_word(&v);
            words[w] = pion1_mix(&mixer, vw);
            ones += (uint32_t)__builtin_popcount(words[w]);
        }

        printf("rendered %u words (%.2f s), ones density %.3f\n",
               total_words, seconds,
               total_words ? (double)ones / ((double)total_words * 32.0) : 0.0);
    }

    /* --- decimate through the reconstruction filter -------------------- */
    n_out = (uint32_t)((double)total_words * 32.0 * OUT_HZ / (double)FS_HZ);
    pcm = (int16_t *)calloc(n_out ? n_out : 1u, sizeof(int16_t));
    if (!pcm) {
        fprintf(stderr, "out of memory for %u samples\n", n_out);
        free(words);
        return 1;
    }

    {
        onepole_t lp1, lp2, lp3;
        double dc = 0.0;
        double peak = 0.0;
        const double step = (double)FS_HZ / (double)OUT_HZ;   /* 11.3379 */
        uint64_t nbits = (uint64_t)total_words * 32u;
        uint64_t bit = 0;
        double y_prev = 0.0, y_cur = 0.0;

        lp_init(&lp1, RECON_FC_HZ, (double)FS_HZ);
        lp_init(&lp2, RECON_FC_HZ, (double)FS_HZ);
        lp_init(&lp3, RECON_FC2_HZ, (double)FS_HZ);

        for (i = 0; i < n_out; i++) {
            /*
             * The output rate is not an integer divisor of the bit rate
             * (500000 / 44100 = 11.3379), so the sample position has to be
             * fractional.  Filtering at the bit rate and interpolating
             * between the two nearest filtered values keeps the pitch
             * exact; an integer 11:1 ratio would stretch time by 3 % and
             * put the whole instrument a semitone and a half flat.
             */
            double pos = (double)i * step;
            uint64_t target = (uint64_t)pos;
            double frac, y, sample;

            while (bit <= target && bit < nbits) {
                double x = ((words[bit >> 5] >> (bit & 31u)) & 1u) ? 1.0 : -1.0;
                y_prev = y_cur;
                y_cur = lp_step(&lp1, x);
                y_cur = lp_step(&lp2, y_cur);
                y_cur = lp_step(&lp3, y_cur);
                dc += (y_cur - dc) * 0.0002;   /* ~16 Hz, one pole */
                bit++;
            }

            frac = pos - (double)target;
            y = y_prev + (y_cur - y_prev) * frac;
            sample = y - dc;
            if (fabs(sample) > peak) {
                peak = fabs(sample);
            }
            /* Full-scale reference, clamped: 1.0 is 100 % modulation of
             * the 1-bit stream.  See tools/render_notes.c. */
            {
                double v = sample * 32767.0;

                if (v > 32767.0) {
                    v = 32767.0;
                } else if (v < -32768.0) {
                    v = -32768.0;
                }
                pcm[i] = (int16_t)v;
            }
        }
        printf("reconstruction: 2-pole %.0f Hz + %.0f Hz pole, DC block, "
               "fractional %.4f:1, peak %.2f\n",
               RECON_FC_HZ, RECON_FC2_HZ, step, peak);
    }

    /* --- raw bit stream ------------------------------------------------ */
    if (raw_path) {
        uint64_t nbits = (uint64_t)total_words * 32u;
        uint8_t *buf = (uint8_t *)calloc((size_t)((nbits + 7u) / 8u), 1u);
        uint64_t b;

        if (!buf) {
            fprintf(stderr, "out of memory for the raw stream\n");
            free(words);
            free(pcm);
            return 1;
        }
        for (b = 0; b < nbits; b++) {
            if ((words[b >> 5] >> (b & 31u)) & 1u) {
                buf[b >> 3] |= (uint8_t)(1u << (b & 7u));
            }
        }
        f = fopen(raw_path, "wb");
        if (!f) {
            fprintf(stderr, "cannot open %s\n", raw_path);
            free(buf);
            free(words);
            free(pcm);
            return 1;
        }
        fwrite(buf, 1, (size_t)((nbits + 7u) / 8u), f);
        fclose(f);
        printf("%s: %llu bits, %.3f MB, 1 bit per 2 us at 500 kHz\n",
               raw_path, (unsigned long long)nbits,
               (double)((nbits + 7u) / 8u) / 1e6);
        free(buf);
    }

    /* --- WAV ----------------------------------------------------------- */
    f = fopen(out_path, "wb");
    if (!f) {
        fprintf(stderr, "cannot open %s\n", out_path);
        free(words);
        free(pcm);
        return 1;
    }
    {
        uint32_t data_bytes = n_out * 2u;
        uint32_t riff_size = 36u + data_bytes;
        uint32_t u32;
        uint16_t u16;
        uint8_t hdr[44];

        memcpy(hdr + 0, "RIFF", 4);
        memcpy(hdr + 4, &riff_size, 4);
        memcpy(hdr + 8, "WAVEfmt ", 8);
        u32 = 16u;              memcpy(hdr + 16, &u32, 4);
        u16 = 1u;               memcpy(hdr + 20, &u16, 2);
        u16 = 1u;               memcpy(hdr + 22, &u16, 2);
        u32 = OUT_HZ;           memcpy(hdr + 24, &u32, 4);
        u32 = OUT_HZ * 2u;      memcpy(hdr + 28, &u32, 4);
        u16 = 2u;               memcpy(hdr + 32, &u16, 2);
        u16 = 16u;              memcpy(hdr + 34, &u16, 2);
        memcpy(hdr + 36, "data", 4);
        memcpy(hdr + 40, &data_bytes, 4);

        fwrite(hdr, 1, sizeof(hdr), f);
        fwrite(pcm, 2, n_out, f);
    }
    fclose(f);

    printf("%s: %u samples at %u Hz (%.2f s)\n",
           out_path, n_out, OUT_HZ, (double)n_out / (double)OUT_HZ);

    free(words);
    free(pcm);
    return 0;
}
