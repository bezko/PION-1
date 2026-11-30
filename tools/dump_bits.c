#define _POSIX_C_SOURCE 200809L

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "synth.h"

/*
 * Dump the raw 500 kHz bit stream the synth produces, one bit per byte.
 *
 * Plays a note (default A4, 440 Hz) with the default FM and envelope, so
 * the modulated tail is part of the capture:
 *
 *     dump_bits [WORDS] [OUT] [PITCH]
 *
 * Feed the result to tools/analyse_stream.py or a logic analyser.
 */
int main(int argc, char **argv)
{
    uint32_t words = argc > 1 ? (uint32_t)strtoul(argv[1], 0, 0) : 1000u;
    const char *out = argc > 2 ? argv[2] : "synth.bits";
    uint32_t pitch = argc > 3 ? (uint32_t)strtoul(argv[3], 0, 0) : 69u;
    pion1_synth_t s;
    FILE *f = fopen(out, "wb");

    if (!f) {
        return 1;
    }
    pion1_synth_init(&s);
    pion1_synth_note_on(&s, (uint8_t)(pitch & 0x7Fu));
    for (uint32_t i = 0; i < words; i++) {
        uint32_t w = pion1_synth_tick(&s, 65535u);

        for (uint32_t b = 0; b < 32u; b++) {
            fputc((int)((w >> b) & 1u), f);
        }
    }
    fclose(f);
    printf("%s: %u words, pitch %u, default fm/envelope\n", out, words, pitch);
    return 0;
}
