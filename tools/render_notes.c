/*
 * PION/1 -- note renderer.
 *
 * Plays a note list through exactly the synth the firmware runs (same
 * voices, same FM, same envelope, same modulator) and writes a 16-bit mono
 * WAV at 44.1 kHz.  This is how a phrase is auditioned and measured without
 * the board: nothing here re-implements the audio path.
 *
 * Usage:
 *     render_notes [--notes 60,64,67] [--hold 0.5] [--gap 0.05]
 *                  [--fm-index 0.35] [--fm-ratio 1]
 *                  [--env slow|pluck|pad] [--transpose SEMITONES]
 *                  [--tail 3.0] [--out FILE]
 */
#define _POSIX_C_SOURCE 200809L

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#include "resample.h"
#include "synth.h"

#define PION1_FS_HZ 500000u
#define PION1_WORDS_PER_SEC 15625u
#define PION1_OUT_HZ 44100u
#define MASTER_FULL 65535u

static void usage(const char *argv0)
{
    fprintf(stderr,
            "usage: %s [--notes 60,64,67] [--hold S] [--gap S] "
            "[--fm-index CYCLES] [--fm-ratio N]\n"
            "          [--env slow|pluck|pad] [--transpose SEMITONES] "
            "[--tail S] [--out FILE]\n",
            argv0);
}

static void put_u32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static void put_u16(uint8_t *p, uint16_t v) { memcpy(p, &v, 2); }

/* Parse "60,64,67" into notes[]; returns the count or -1. */
static int parse_notes(const char *s, uint8_t *notes, int max)
{
    int n = 0;
    char *copy = strdup(s);
    char *tok;
    char *save = NULL;

    if (!copy) {
        return -1;
    }
    for (tok = strtok_r(copy, ",", &save); tok;
         tok = strtok_r(NULL, ",", &save)) {
        long v = strtol(tok, NULL, 0);

        if (n >= max || v < 0 || v > 127) {
            free(copy);
            return -1;
        }
        notes[n++] = (uint8_t)v;
    }
    free(copy);
    return n;
}

static int env_index_from_name(const char *name)
{
    uint32_t i;

    for (i = 0; i < pion1_synth_env_count; i++) {
        if (!strcmp(name, pion1_synth_envs[i].name)) {
            return (int)i;
        }
    }
    return -1;
}

static uint32_t seconds_to_words(double s)
{
    if (s < 0.0) {
        s = 0.0;
    }
    return (uint32_t)(s * (double)PION1_WORDS_PER_SEC + 0.5);
}

int main(int argc, char **argv)
{
    uint8_t notes[64];
    int n_notes;
    double hold = 0.5;
    double gap = 0.05;
    double tail = 3.0;
    double fm_index = 0.35;
    uint32_t fm_ratio = 1u;
    int env_index = (int)PION1_SYNTH_ENV_SLOW;
    int32_t transpose = 0;
    const char *out_path = "notes.wav";
    uint32_t hold_words, gap_words;
    uint32_t words_total, ring_words, i;
    uint32_t *words = NULL, *ring = NULL;
    int16_t *pcm = NULL;
    pion1_synth_t synth;
    FILE *f;
    uint32_t n_out;
    int n;

    n_notes = parse_notes("60,64,67", notes, 64);
    for (n = 1; n < argc; n++) {
        if (!strcmp(argv[n], "--notes") && n + 1 < argc) {
            n_notes = parse_notes(argv[++n], notes, 64);
        } else if (!strcmp(argv[n], "--hold") && n + 1 < argc) {
            hold = atof(argv[++n]);
        } else if (!strcmp(argv[n], "--gap") && n + 1 < argc) {
            gap = atof(argv[++n]);
        } else if (!strcmp(argv[n], "--tail") && n + 1 < argc) {
            tail = atof(argv[++n]);
        } else if (!strcmp(argv[n], "--fm-index") && n + 1 < argc) {
            fm_index = atof(argv[++n]);
        } else if (!strcmp(argv[n], "--fm-ratio") && n + 1 < argc) {
            fm_ratio = (uint32_t)strtoul(argv[++n], NULL, 0);
        } else if (!strcmp(argv[n], "--env") && n + 1 < argc) {
            env_index = env_index_from_name(argv[++n]);
        } else if (!strcmp(argv[n], "--transpose") && n + 1 < argc) {
            transpose = (int32_t)strtol(argv[++n], NULL, 0);
        } else if (!strcmp(argv[n], "--out") && n + 1 < argc) {
            out_path = argv[++n];
        } else {
            usage(argv[0]);
            return 1;
        }
    }

    if (n_notes <= 0) {
        fprintf(stderr, "bad note list\n");
        return 1;
    }
    if (env_index < 0) {
        fprintf(stderr, "unknown envelope (slow|pluck|pad)\n");
        return 1;
    }

    hold_words = seconds_to_words(hold);
    gap_words = seconds_to_words(gap);
    if (hold_words == 0u) {
        hold_words = 1u;
    }

    words_total = (uint32_t)n_notes * (hold_words + gap_words) +
                  seconds_to_words(tail);

    words = (uint32_t *)calloc(words_total, sizeof(uint32_t));
    if (!words) {
        fprintf(stderr, "out of memory for %u words\n", words_total);
        return 1;
    }

    /* --- render the bit stream, note by note --- */
    pion1_synth_init(&synth);
    pion1_synth_set_transpose(&synth, transpose);
    pion1_synth_set_fm(&synth, fm_ratio,
                       (uint32_t)lround(fm_index * 256.0));
    pion1_synth_set_env_preset(&synth, (uint32_t)env_index);

    {
        uint32_t w = 0u;
        int k;

        for (k = 0; k < n_notes; k++) {
            uint32_t j;

            pion1_synth_note_on(&synth, notes[k]);
            for (j = 0; j < hold_words; j++) {
                words[w++] = pion1_synth_tick(&synth, MASTER_FULL);
            }
            pion1_synth_note_off(&synth, notes[k]);
            for (j = 0; j < gap_words && w < words_total; j++) {
                words[w++] = pion1_synth_tick(&synth, MASTER_FULL);
            }
        }
        for (; w < words_total; w++) {
            words[w] = pion1_synth_tick(&synth, MASTER_FULL);
        }
    }

    /* --- decimate: 500 kHz bit stream -> 44.1 kHz PCM --- */
    n_out = (uint32_t)((uint64_t)words_total * 32u * PION1_OUT_HZ / PION1_FS_HZ);
    pcm = (int16_t *)calloc(n_out ? n_out : 1u, sizeof(int16_t));
    if (!pcm) {
        fprintf(stderr, "out of memory for %u samples\n", n_out);
        free(words);
        return 1;
    }

    ring_words = 1u;
    while (ring_words < words_total) {
        ring_words <<= 1;
    }
    ring = (uint32_t *)calloc(ring_words, sizeof(uint32_t));
    if (!ring) {
        fprintf(stderr, "out of memory for ring\n");
        free(words);
        free(pcm);
        return 1;
    }
    memcpy(ring, words, (size_t)words_total * sizeof(uint32_t));

    /* The ring is a power of two, so it is longer than the audio.  Pad the
     * remainder with the 1-bit zero (0x55555555), which is what the firmware
     * emits when idle: an all-zero word would be full negative DC and would
     * put a step at the end of the reconstruction. */
    for (i = words_total; i < ring_words; i++) {
        ring[i] = 0x55555555u;
    }

    {
        pion1_resampler_t rs;
        uint32_t step = (uint32_t)(((uint64_t)PION1_FS_HZ << 16) / PION1_OUT_HZ);

        pion1_resampler_init(&rs, PION1_TIER_BOXCAR, 32u, step);
        for (i = 0; i < n_out; i++) {
            double level = pion1_resample_analog(&rs, ring, ring_words * 32u);
            double v = level * 32767.0;

            if (v > 32767.0) {
                v = 32767.0;
            } else if (v < -32768.0) {
                v = -32768.0;
            }
            pcm[i] = (int16_t)v;
        }
    }

    f = fopen(out_path, "wb");
    if (!f) {
        fprintf(stderr, "cannot open %s\n", out_path);
        free(words);
        free(ring);
        free(pcm);
        return 1;
    }
    {
        uint32_t data_bytes = n_out * 2u;
        uint8_t hdr[44];

        memcpy(hdr + 0, "RIFF", 4);
        put_u32(hdr + 4, 36u + data_bytes);
        memcpy(hdr + 8, "WAVEfmt ", 8);
        put_u32(hdr + 16, 16u);
        put_u16(hdr + 20, 1u);              /* PCM */
        put_u16(hdr + 22, 1u);              /* mono */
        put_u32(hdr + 24, PION1_OUT_HZ);
        put_u32(hdr + 28, PION1_OUT_HZ * 2u);
        put_u16(hdr + 32, 2u);              /* block align */
        put_u16(hdr + 34, 16u);             /* bits per sample */
        memcpy(hdr + 36, "data", 4);
        put_u32(hdr + 40, data_bytes);
        fwrite(hdr, 1, sizeof(hdr), f);
    }
    fwrite(pcm, sizeof(int16_t), n_out, f);
    fclose(f);

    printf("%s: %d notes, fm %u:1 @ %.2f cycles, env %s, %u words "
           "(%.2f s)\n",
           out_path, n_notes, fm_ratio, fm_index,
           pion1_synth_envs[env_index].name, words_total,
           (double)words_total / (double)PION1_WORDS_PER_SEC);
    printf("  transpose %+ld semitones, hold %.2f s, gap %.2f s\n",
           (long)transpose, hold, gap);

    free(words);
    free(ring);
    free(pcm);
    return 0;
}
