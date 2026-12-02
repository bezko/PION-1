/*
 * PION/1 -- main firmware.
 *
 * The synth is split across the two RP2040 cores:
 *
 *   core 0   the "control" core.  Owns the parameters, the UI and the
 *            housekeeping.  It publishes parameter updates to core 1.
 *
 *   core 1   the "audio" core.  Owns the DSP.  It reads the published
 *            parameters, renders one 32-bit word per 64 us and hands the
 *            word to the playback DMA.
 *
 * The split matters because the audio path has a hard deadline: the
 * playback ring must be refilled before the DMA catches up with it, and
 * any hiccup on core 0 (a USB enumeration, a console write) must not
 * cause an audible dropout.
 *
 * The audio core renders a three-voice sine bank with FM and an amplitude
 * envelope (see src/synth.h).  The only note source is the MIDI input: the
 * board is an instrument and makes no sound until a note event arrives.
 * The console can mute it, change the master level, the FM depth/ratio and
 * the envelope, but never blocks the audio path.
 *
 * The bit rate is exactly 500 kHz, so one output word covers 64 us.  Core 1
 * sleeps on a timer alarm that fires at that rate.
 */
#include <stdio.h>
#include <string.h>

#include "pico/stdlib.h"
#include "pico/time.h"
#include "pico/multicore.h"
#include "pico/stdio_usb.h"
#include "hardware/clocks.h"
#include "hardware/gpio.h"
#include "hardware/watchdog.h"
#include "hardware/structs/sio.h"
#include "hardware/structs/io_bank0.h"

#include "params.h"
#include "synth.h"
#include "midi.h"
#include "sine_amp.h"
#include "pio/bitstream.h"

/* The voice bank and its modulator state live entirely on the audio core. */
static pion1_synth_t g_synth;

/*
 * Voice settings owned by the console.
 *
 * Core 0 writes them; core 1 reads them once per word and applies a change
 * before rendering.  FM retunes the voices that are already sounding, so the
 * change is audible on a held chord; the envelope applies to the next note.
 */
static volatile uint32_t g_fm_ratio = 1u;
static volatile uint32_t g_fm_index_q8 = 90u;   /* 0.35 cycles */
static volatile uint32_t g_env_mode = PION1_SYNTH_ENV_SLOW;

/*
 * Morphing-filter settings owned by the console, applied on the audio
 * core like the FM settings above.  Defaults mirror pion1_fdn_init():
 * the filter is armed but neutral until the console turns it up.
 */
static volatile uint32_t g_fdn_morph;        /* 0..65535, matrix A -> B */
static volatile uint32_t g_fdn_wet;          /* 0..65535 */
static volatile uint32_t g_fdn_lfo_depth;    /* 0..32768 excursion */
static volatile uint32_t g_fdn_env_fade;     /* 0 static, 1 fade preset */

/* LFO rate in phase steps per word (~0.6 Hz at the word rate). */
#define PION1_FDN_LFO_INC 16536u

/* 'y' cycles the LFO excursion through these, in Q15-scaled fractions. */
static const uint32_t k_fdn_lfo_steps[] = { 0u, 8192u, 16384u, 32768u };
#define PION1_N_FDN_LFO \
    ((uint32_t)(sizeof(k_fdn_lfo_steps) / sizeof(k_fdn_lfo_steps[0])))

/* FM index presets, in Q8 cycles.  0 turns the modulator off. */
static const uint32_t k_fm_index_steps[] = { 0u, 32u, 64u, 90u, 128u, 192u, 256u };
#define PION1_N_FM_INDEX \
    ((uint32_t)(sizeof(k_fm_index_steps) / sizeof(k_fm_index_steps[0])))

/*
 * MIDI input for the USB CDC port.
 *
 * The parser state and the event ring belong to the producer side; the
 * audio core only pops events.  See src/midi.h for the threading contract.
 *
 * Running status stays OFF on this shared console port (the default), so
 * ASCII keys keep working between notes.  A future pure-MIDI DIN/USB-MIDI
 * port would call pion1_midi_enable_running_status(&parser, 1) and feed
 * every byte to the parser.
 */
static pion1_midi_parser_t g_midi;

/*
 * Note events parsed since boot, and events the ring had to drop.  Both are
 * useful from the console: a rising count proves the port hears MIDI, and a
 * non-zero drop count means the audio core was not draining fast enough.
 */
static volatile uint32_t g_midi_events;

/*
 * Words the audio core could not push because the playback ring was full.
 * Written by core 1, read by core 0 to report, so it only ever needs to be
 * a single aligned 32-bit word.  Non-zero means the audio core is behind
 * the DMA and audio is being dropped -- the one failure mode that sounds
 * like "nothing is playing".  It is a late signal: the ring only reads as
 * full once the DMA has lapped the writer, i.e. after stale audio played.
 */
static volatile uint32_t g_drop_words;

/*
 * The early signal: how close core 1 runs to its deadline.  g_render_max_us
 * is the worst time spent on one word (the budget is 64 us) and
 * g_fill_min the lowest ring fill seen before a push (the prefill is half
 * the ring; near zero means an underrun is close).  Both are written by
 * core 1 only.  Core 0 asks for a fresh window by bumping
 * g_stats_reset_req, so neither core ever writes the other's variable.
 */
static volatile uint32_t g_render_max_us;
static volatile uint32_t g_fill_min = 0xFFFFFFFFu;
static volatile uint32_t g_stats_reset_req;

/*
 * Diagnostic test tone.
 *
 * A silent board and a quiet passage look identical at the pin, because the
 * synth only sounds while a key is down.  A steady tone at the modulator's
 * maximum stable input removes that ambiguity: it is the loudest thing the
 * 1-bit stream can carry, and it is on continuously.  't' toggles it; the
 * voice bank is frozen while it runs but note events are still tracked,
 * so a chord held across the toggle survives it.
 */
static volatile uint32_t g_test_tone;

/*
 * Transpose, in semitones, applied at note start.
 *
 * 'o' cycles 0 -> +12 -> +24 -> +36 -> 0 so a phrase can be walked up the
 * spectrum by ear while it plays.  If one of those positions is audible and
 * the next is not, the transducer's usable band is known without a scope.
 * Notes already sounding keep their pitch, so the shift arrives at the next
 * note.
 *
 * '4' jumps straight to the 4 kHz preset: +42 semitones (3.5 octaves) puts
 * fundamentals in roughly 3.0-5.0 kHz, with the core of the energy in
 * 3.5-4.5 kHz, where a passive piezo disc is 20-30 dB more efficient than at
 * 262 Hz.  Use this when auditioning on a piezo/buzzer; the +12/+24/+36 walk
 * is still there for step-by-step by-ear checks.
 */
#define PION1_TRANSPOSE_4K 42
static volatile int32_t g_transpose;

/*
 * Test-tone modes.
 *
 * 't' selects the fixed 440 Hz tone, 'g' the sweep, 'l' the pitch ladder.
 * They exist because a passive piezo disc is a resonant transducer: it is
 * 20-30 dB louder at its resonance (typically 3-5 kHz) than at 440 Hz.  If a
 * board is silent on the 440 Hz tone, the sweep crosses every plausible
 * resonance in four seconds; the ladder then says which of six fixed pitches
 * actually comes out, which is the number that decides whether the fix is a
 * transpose, more drive, or a different transducer.
 */
#define PION1_TONE_OFF    0u
#define PION1_TONE_440    1u
#define PION1_TONE_SWEEP  2u
#define PION1_TONE_LADDER 3u

#define PION1_SWEEP_START_HZ 200u
#define PION1_SWEEP_END_HZ   5000u
#define PION1_SWEEP_STEP_HZ  5u

/* The frequency is stepped once every this many words (64 us each), i.e.
 * every 4.1 ms -- fast enough to cross the band in ~4 s, slow enough that
 * each step is a steady tone rather than a chirp. */
#define PION1_SWEEP_WORDS 64u

/* Phase increment per hertz at the 500 kHz bit rate: 2^32 / 500000 = 8590. */
#define PION1_SWEEP_STEP_PER_HZ 8590u

/*
 * Pitch ladder, for when a sweep is not enough of an answer.
 *
 * The sweep says whether *something* in the band gets through.  It does not
 * say which part of the band, because by the time the ear has followed the
 * glide it has forgotten where it started.  The ladder plays six fixed
 * pitches, one at a time, each held with a gap after it, so "which steps do
 * you hear" is an answer with no room for interpretation.
 *
 *   step 0  262 Hz  C4    middle C, no transpose
 *   step 1  523 Hz  C5
 *   step 2 1046 Hz  C6    +24 semitones
 *   step 3 2093 Hz  C7
 *   step 4 3136 Hz  G7    typical 27 mm piezo disc resonance
 *   step 5 4186 Hz  C8
 *
 * Each step is 0.75 s on followed by 0.35 s of silence, so the ear hears
 * six separate tones rather than one broken sweep.  The whole ladder loops.
 */
static const uint32_t k_ladder_hz[] = {262u, 523u, 1046u, 2093u, 3136u, 4186u};
#define PION1_LADDER_STEPS     6u
#define PION1_LADDER_ON_WORDS  11719u  /* 0.75 s at 15625 words/s */
#define PION1_LADDER_OFF_WORDS 5469u   /* 0.35 s */
#define PION1_LADDER_PERIOD    (PION1_LADDER_ON_WORDS + PION1_LADDER_OFF_WORDS)

/* ------------------------------------------------------------------ */
/* Audio core                                                          */
/* ------------------------------------------------------------------ */

/*
 * The audio core's main loop.
 *
 * It sleeps until the next word deadline, renders a word, and pushes it
 * into the playback ring.  If the ring has overflowed (the CPU could not
 * keep up) it drops the oldest data rather than the newest, so the latency
 * stays bounded.
 */
static void core1_main(void)
{
    const uint32_t word_period_us = 1000000u / PION1_WORDS_PER_SEC; /* 64 us */
    absolute_time_t next = get_absolute_time();

    /* Test-tone state, audio core only. */
    pion1_dac_t tone_dac;
    uint32_t tone_phase = 0;
    uint32_t tone_mode_prev = PION1_TONE_OFF;
    uint32_t sweep_hz = PION1_SWEEP_START_HZ;
    uint32_t sweep_words = 0;
    uint32_t ladder_words = 0;
    uint32_t ladder_step = 0u;
    int32_t transpose_applied = 0;
    uint32_t fm_ratio_applied = 0xFFFFFFFFu;
    uint32_t fm_index_applied = 0xFFFFFFFFu;
    uint32_t env_applied = 0xFFFFFFFFu;
    uint32_t fdn_morph_applied = 0xFFFFFFFFu;
    uint32_t fdn_wet_applied = 0xFFFFFFFFu;
    uint32_t fdn_lfo_applied = 0xFFFFFFFFu;
    uint32_t fdn_env_applied = 0xFFFFFFFFu;
    uint32_t stats_reset_seen = g_stats_reset_req;

    pion1_dac_init(&tone_dac);

    while (1) {
        const uint32_t *p;
        uint32_t word;
        uint32_t tone_mode;
        uint32_t t_start;

        next = delayed_by_us(next, word_period_us);
        sleep_until(next);
        t_start = time_us_32();

        /* Read the settings after the sleep, not before: otherwise every
         * word renders with parameters one word old. */
        p = pion1_params_read();
        tone_mode = g_test_tone;

        /*
         * Drain note events.  Done in both modes so a test tone never
         * starves the ring: notes that arrive while a tone runs are
         * applied to the bank and survive the toggle.  The ring is
         * bounded, so this loop cannot run long: at most 64 events, and
         * normally zero or one.  Draining once per word (64 us) keeps
         * note timing to well under a millisecond from the byte arriving.
         */
        {
            pion1_midi_event_t ev;

            while (pion1_midi_pop(&ev)) {
                switch (ev.kind) {
                case PION1_MIDI_NOTE_ON:
                    pion1_synth_note_on(&g_synth, ev.pitch);
                    break;
                case PION1_MIDI_NOTE_OFF:
                    pion1_synth_note_off(&g_synth, ev.pitch);
                    break;
                case PION1_MIDI_PARAM:
                    /* A SysEx parameter from the editor.  Applied here,
                     * between words, like every other bank change.  A
                     * console key for the same setting overrides it the
                     * next time that key is pressed. */
                    (void)pion1_synth_param_set(&g_synth, ev.param,
                                                ev.value);
                    break;
                case PION1_MIDI_ALL_OFF:
                    pion1_synth_all_notes_off(&g_synth);
                    break;
                }
            }
        }

        if (tone_mode) {
            uint32_t b;
            uint32_t step;

            if (tone_mode != tone_mode_prev) {
                /* Fresh start: a clean phase and a clean loop state. */
                tone_phase = 0;
                pion1_dac_init(&tone_dac);
                sweep_hz = PION1_SWEEP_START_HZ;
                sweep_words = 0;
                ladder_words = 0;
                ladder_step = 0xFFFFFFFFu;   /* force a step reset below */
                tone_mode_prev = tone_mode;
            }

            if (tone_mode == PION1_TONE_SWEEP) {
                if (++sweep_words >= PION1_SWEEP_WORDS) {
                    sweep_words = 0;
                    sweep_hz += PION1_SWEEP_STEP_HZ;
                    if (sweep_hz > PION1_SWEEP_END_HZ) {
                        sweep_hz = PION1_SWEEP_START_HZ;
                    }
                }
                step = sweep_hz * PION1_SWEEP_STEP_PER_HZ;
            } else if (tone_mode == PION1_TONE_LADDER) {
                uint32_t now = (ladder_words / PION1_LADDER_PERIOD) %
                               PION1_LADDER_STEPS;

                if (now != ladder_step) {
                    /* New step: clean phase and clean modulator state, so
                     * each tone starts identically and none carries the
                     * previous step's residue. */
                    ladder_step = now;
                    tone_phase = 0;
                    pion1_dac_init(&tone_dac);
                }
                if ((ladder_words % PION1_LADDER_PERIOD) <
                    PION1_LADDER_ON_WORDS) {
                    step = k_ladder_hz[now] * PION1_SWEEP_STEP_PER_HZ;
                } else {
                    step = 0u;   /* the gap that separates two steps */
                }
                ladder_words++;
            } else {
                step = pion1_note_step[69];
            }

            word = 0;
            for (b = 0; b < 32u; b++) {
                /*
                 * 0.75 of full scale is the deepest the second-order
                 * modulator stays stable at, so this is the loudest clean
                 * tone the pin can carry.  The ladder's silent gap feeds a
                 * true zero rather than a frozen DC level.
                 */
                int32_t x = pion1_sine_amp_at(tone_phase);

                x = (x * 3) >> 2;
                if (step == 0u) {
                    x = 0;
                }
                if (pion1_dac_bit(&tone_dac, x)) {
                    word |= 1u << b;
                }
                tone_phase += step;
            }
        } else {
            if (tone_mode_prev != PION1_TONE_OFF) {
                /* Coming back from a test tone: the bank is up to date
                 * (the ring kept being drained below), so sounding
                 * voices resume.  Force the console settings to be
                 * re-applied; the synth's DAC loop is reset by the
                 * silence path on its first quiet word, so no test-tone
                 * residue crosses over. */
                tone_mode_prev = PION1_TONE_OFF;
                transpose_applied = 0x7FFFFFFF;
                fm_ratio_applied = 0xFFFFFFFFu;
                fm_index_applied = 0xFFFFFFFFu;
                env_applied = 0xFFFFFFFFu;
            }

            /*
             * Follow the console's settings.  They are applied here, on the
             * core that owns the voice bank, so no partial state is ever
             * visible.  FM retunes sounding voices; the envelope is latched
             * at the next note; transpose is applied at note start.
             */
            if (g_fm_ratio != fm_ratio_applied ||
                g_fm_index_q8 != fm_index_applied) {
                fm_ratio_applied = g_fm_ratio;
                fm_index_applied = g_fm_index_q8;
                pion1_synth_set_fm(&g_synth, fm_ratio_applied,
                                   fm_index_applied);
            }
            if (g_env_mode != env_applied) {
                env_applied = g_env_mode;
                pion1_synth_set_env_preset(&g_synth, env_applied);
            }
            if (g_transpose != transpose_applied) {
                transpose_applied = g_transpose;
                pion1_synth_set_transpose(&g_synth, transpose_applied);
            }

            /*
             * The morphing filters' console settings, applied the same
             * way: on the core that owns the networks, one word at a
             * time.  By parameter number, so every voice's filter gets
             * the change.
             */
            if (g_fdn_morph != fdn_morph_applied) {
                fdn_morph_applied = g_fdn_morph;
                (void)pion1_synth_param_set(&g_synth, PION1_PARAM_FDN_MORPH,
                                            (int32_t)fdn_morph_applied);
            }
            if (g_fdn_wet != fdn_wet_applied) {
                fdn_wet_applied = g_fdn_wet;
                (void)pion1_synth_param_set(&g_synth, PION1_PARAM_FDN_WET,
                                            (int32_t)fdn_wet_applied);
            }
            if (g_fdn_lfo_depth != fdn_lfo_applied) {
                fdn_lfo_applied = g_fdn_lfo_depth;
                (void)pion1_synth_param_set(&g_synth, PION1_PARAM_FDN_LFO_RATE,
                                            (int32_t)PION1_FDN_LFO_INC);
                (void)pion1_synth_param_set(&g_synth, PION1_PARAM_FDN_LFO_DEPTH,
                                            (int32_t)fdn_lfo_applied);
            }
            if (g_fdn_env_fade != fdn_env_applied) {
                fdn_env_applied = g_fdn_env_fade;
                (void)pion1_synth_param_set(&g_synth, PION1_PARAM_FDN_TAP_FADE,
                                            fdn_env_applied ? 1 : 0);
            }

            pion1_synth_set_enabled(&g_synth, p[PION1_P_SYNTH_ON] != 0u);
            word = pion1_synth_tick(&g_synth, p[PION1_P_MASTER]);
        }

        {
            uint32_t fill = pion1_playback_fill_words();
            uint32_t took = time_us_32() - t_start;

            if (g_stats_reset_req != stats_reset_seen) {
                stats_reset_seen = g_stats_reset_req;
                g_render_max_us = 0u;
                g_fill_min = 0xFFFFFFFFu;
            }
            if (took > g_render_max_us) {
                g_render_max_us = took;
            }
            if (fill < g_fill_min) {
                g_fill_min = fill;
            }
        }

        if (!pion1_playback_push(word)) {
            /*
             * The ring is full: the DMA is behind.  Pushing a silence word
             * is not possible (the ring is full), so we simply drop this
             * word.  The next push will succeed once the DMA has consumed
             * something.
             */
            g_drop_words = g_drop_words + 1u;
        }
    }
}

/* ------------------------------------------------------------------ */
/* Control core                                                        */
/* ------------------------------------------------------------------ */

static void print_status(void)
{
    uint32_t active = 0u;
    uint32_t i;
    uint32_t idx_q8 = g_fm_index_q8;
    uint32_t idx_pct = idx_q8 * 100u / 256u;
    uint32_t env = g_env_mode;
    const char *env_name;

    if (env >= pion1_synth_env_count) {
        env = PION1_SYNTH_ENV_SLOW;
    }
    env_name = pion1_synth_envs[env].name;

    /*
     * `active` is written by the audio core, so a count that changes between
     * two keystrokes is proof that core 1 is rendering.  `drops` counts
     * words the audio core could not queue.
     */
    for (i = 0; i < PION1_SYNTH_VOICES; i++) {
        if (g_synth.voice[i].active) {
            active++;
        }
    }

    printf("snd=%s voices=%lu/%u fm=%lu:1 idx=%lu.%02lu env=%s "
           "master=%lu buf=%lu drops=%lu notes=%lu midi_drops=%lu\n",
           pion1_params_stage_get(PION1_P_SYNTH_ON) ? "on" : "off",
           (unsigned long)active, (unsigned)PION1_SYNTH_VOICES,
           (unsigned long)g_fm_ratio,
           (unsigned long)(idx_pct / 100u),
           (unsigned long)(idx_pct % 100u),
           env_name,
           (unsigned long)pion1_params_stage_get(PION1_P_MASTER),
           (unsigned long)pion1_playback_fill_words(),
           (unsigned long)g_drop_words,
           (unsigned long)g_midi_events,
           (unsigned long)pion1_midi_dropped());
    printf("fdn: morph=%lu%% wet=%lu%% lfo=%lu%% env=%s\n",
           (unsigned long)(g_fdn_morph * 100u / 65536u),
           (unsigned long)(g_fdn_wet * 100u / 65536u),
           (unsigned long)(g_fdn_lfo_depth * 100u / 32768u),
           g_fdn_env_fade ? "fade" : "static");

    /* Worst case since the previous status line, then start a new window. */
    printf("core1: render max=%lu/%lu us, ring fill min=%lu/%u\n",
           (unsigned long)g_render_max_us,
           (unsigned long)(1000000u / PION1_WORDS_PER_SEC),
           (unsigned long)(g_fill_min == 0xFFFFFFFFu ? 0u : g_fill_min),
           (unsigned)(PION1_PLAYBACK_WORDS - 1u));
    g_stats_reset_req = g_stats_reset_req + 1u;
}

/*
 * Print the banner.
 *
 * A banner printed once, at enumeration, is invisible: no host process has
 * the port open at that moment, so USB CDC discards it.  So the banner is
 * repeated every couple of seconds until the host sends its first byte,
 * and 'h' prints it again on demand.
 */
static void announce(void)
{
    printf("\nPION/1 ready: %u Hz bit rate, %u words/s, output GP%u (%s)\n",
           PION1_FS_HZ, PION1_WORDS_PER_SEC,
           (unsigned)PION1_PIN_PLAYBACK_OUT,
           gpio_get_function(PION1_PIN_PLAYBACK_OUT) ==
               GPIO_FUNC_PIO0 ? "PIO" : "NOT PIO");
    printf("midi: note on/off on this port (0x90/0x80), pitch only; "
           "no velocity; CC 120/123 = all notes off; "
           "sysex F0 7D 01 02 = set parameter (PION/1 Studio)\n");
    /*
     * The playback ring address, because the DMA's ring wrap is an address
     * mask: a ring that is not 2048-byte aligned silently plays whatever is
     * in front of it.  Printing the low bits makes that checkable from the
     * console instead of audible only as a low pulse.
     */
    printf("dma: playback ring 0x%08lx, %s\n",
           (unsigned long)pion1_playback_ring_addr(),
           pion1_playback_ring_aligned() ? "aligned" : "MISALIGNED");
#if PION1_PIN_PLAYBACK_OUT == 15
    printf("output: GP%u (level: whatever is wired to it)\n",
           (unsigned)PION1_PIN_PLAYBACK_OUT);
#endif
    printf("keys: m=mute t=440Hz g=sweep l=pic ladder o=transpose 4=4kHz "
           "f=fm-index r=fm-ratio e=envelope i/d=filter-morph j/k=filter-wet "
           "y=filter-lfo x=filter-env +/-=master v=verify-pad h=help q=quit\n");
    print_status();
}

/*
 * 'v' -- verify the playback pad without a scope.
 *
 * A PIO-driven pin still reads back through the GPIO input path, so the
 * firmware can sample its own output.  In a 1-bit stream the instantaneous
 * density of ones *is* the audio waveform, so sampling the pad in short
 * blocks prints a crude oscilloscope trace of what the pin is carrying:
 *
 *   - every block at 0 or 100  -> the pad is stuck (pin direction, PIO,
 *     DMA, or the pad itself).  The fault is in the firmware.
 *   - blocks swinging around 50 -> the pad is carrying audio.  Any
 *     silence after that is downstream: the transducer, its wiring, or the
 *     series resistor.
 *
 * The samples are collected first and printed afterwards, because a printf
 * in the sampling loop would both distort the timing and lengthen the
 * window far beyond one audio period.
 */
#define PION1_VERIFY_BLOCKS 48u
#define PION1_VERIFY_SAMPLES 512u

static void verify_output_pin(void)
{
    static uint32_t ring[PION1_CAPTURE_WORDS];
    uint32_t b;

    printf("pin GP%u: func=%u ctrl=0x%08lx\n",
           (unsigned)PION1_PIN_PLAYBACK_OUT,
           (unsigned)gpio_get_function(PION1_PIN_PLAYBACK_OUT),
           (unsigned long)io_bank0_hw->io[PION1_PIN_PLAYBACK_OUT].ctrl);
    {
        const uint32_t *p = pion1_params_read();
        printf("params seen by core 1: synth_on=%lu master=%lu\n",
               (unsigned long)p[PION1_P_SYNTH_ON],
               (unsigned long)p[PION1_P_MASTER]);
    }
    {
        static uint32_t ring_words[16];
        uint32_t n = pion1_playback_ring_sample(ring_words, 16u);

        printf("playback ring, newest %lu words:\n", (unsigned long)n);
        for (b = 0; b < n; b++) {
            printf("  %08lx  popcount %2lu\n",
                   (unsigned long)ring_words[b],
                   (unsigned long)__builtin_popcount(ring_words[b]));
        }
    }

    /*
     * A single 32.8 ms snapshot is not enough on this material: the
     * arrangement decays each note to near silence, so one window can land
     * in a gap and read exactly like a dead pin.  Take 20 windows spread
     * over ~2 s and report the widest swing in each.
     */
    printf("live capture, 20 x 32.8 ms over 2 s (popcount spread per window):\n");
    for (b = 0; b < 20u; b++) {
        uint32_t lo = 32u, hi = 0u, ones_w = 0u, k;

        if (!pion1_capture_loopback(ring, PION1_CAPTURE_WORDS)) {
            printf("loopback failed\n");
            return;
        }
        for (k = 0; k < PION1_CAPTURE_WORDS; k++) {
            uint32_t pc = (uint32_t)__builtin_popcount(ring[k]);

            ones_w += pc;
            if (pc < lo) {
                lo = pc;
            }
            if (pc > hi) {
                hi = pc;
            }
        }
        printf("  window %2lu: ones %lu.%lu%%, popcount %2lu..%2lu %s\n",
               (unsigned long)b,
               /* Thousandths of a percent, printed as d.d: integer math,
                * because the firmware carries no floating point. */
               (unsigned long)((ones_w * 1000u) /
                               (PION1_CAPTURE_WORDS * 32u) / 10u),
               (unsigned long)((ones_w * 1000u) /
                               (PION1_CAPTURE_WORDS * 32u) % 10u),
               (unsigned long)lo, (unsigned long)hi,
               (hi - lo >= 6u) ? "<- audio" : "");

        /* The probe runs for seconds: keep feeding the watchdog, or the
         * board resets in the middle of the measurement. */
        watchdog_update();
        sleep_ms(100);
    }
    print_status();
}

int main(void)
{
    uint32_t i;

    /* The RP2040's default clock is 125 MHz, which is what the PIO timing
     * assumes.  Set it explicitly so the rate is never in doubt. */
    set_sys_clock_khz(125000u, true);

    /* The watchdog is the only thing that keeps a hung core from taking
     * the whole synth down silently. */
    watchdog_enable(2000, 1);

    stdio_init_all();

    /* --- synth --- */
    pion1_synth_init(&g_synth);

    /* --- MIDI input --- */
    pion1_midi_init(&g_midi);
    pion1_midi_reset_ring();

    /* --- default parameters ---
     * Zero everything the UI owns first, then set the two non-zero
     * defaults.  Order matters: the loop below starts at 2 and would clear
     * the mute/unmute flag if it ran after it was set. */
    for (i = 2; i < PION1_N_PARAMS; i++) {
        pion1_params_stage_set(i, 0u);
    }
    pion1_params_stage_set(PION1_P_MASTER, 65535u);
    pion1_params_stage_set(PION1_P_SYNTH_ON, 1u);
    pion1_params_publish();

    /* --- bitstream --- */
    pion1_bitstream_init();
    pion1_bitstream_start();

    /* --- start the audio core --- */
    multicore_launch_core1(core1_main);

    /*
     * The banner is printed from the control loop rather than here, so
     * that it is re-printed every time the host opens the port.  A host
     * that attaches late, or re-attaches after a disconnect, gets the
     * same greeting as one that was there from the start -- which is
     * what makes "is it connected?" answerable on the host side.
     */
    {
        absolute_time_t next_announce = nil_time;
        bool host_typed = false;

        while (1) {
            int c = getchar_timeout_us(0);
            bool connected = stdio_usb_connected();

            watchdog_update();

            if (connected) {
                if (!host_typed && time_reached(next_announce)) {
                    announce();
                    next_announce = make_timeout_time_ms(2000);
                }
            } else {
                /* The host went away; greet it again when it returns. */
                host_typed = false;
                next_announce = nil_time;
            }

            if (c >= 0) {
                host_typed = true;

                /*
                 * Route the byte: MIDI or console.
                 *
                 * A byte >= 0x80 is a MIDI status byte and can never be a
                 * console key, so it always goes to the parser.  A byte
                 * below 0x80 is MIDI data only while a message is open;
                 * between messages it stays a console key, which is what
                 * keeps 'm', 'o', 's' ... usable while notes stream in.
                 * (The parser does not do running status, precisely so
                 * that it returns to idle after every message.)
                 */
                if (c >= 0x80 || pion1_midi_busy(&g_midi)) {
                    if (pion1_midi_feed(&g_midi, (uint8_t)c) > 1) {
                        g_midi_events++;
                    }
                    continue;
                }

                switch (c) {
                case 'h':
                case '?':
                    announce();
                    continue;
                case 'q':
                    /* There is no OS to return to: core 1 is still
                     * rendering and the DMAs are still running, so the
                     * only clean way out is a reboot.  Let the CDC line
                     * drain first so the farewell is not lost. */
                    printf("bye; rebooting\n");
                    sleep_ms(100);
                    watchdog_reboot(0, 0, 0);
                    while (1) {
                        /* Wait for the watchdog reset. */
                    }
                    break;
                case 'm':
                    pion1_params_stage_set(PION1_P_SYNTH_ON,
                        pion1_params_stage_get(PION1_P_SYNTH_ON) ? 0u : 1u);
                    pion1_params_publish();
                    break;
                case '+':
                    pion1_params_stage_set(PION1_P_MASTER,
                        (pion1_params_stage_get(PION1_P_MASTER) + 2048u > 65535u)
                        ? 65535u : pion1_params_stage_get(PION1_P_MASTER) + 2048u);
                    pion1_params_publish();
                    break;
                case '-':
                    pion1_params_stage_set(PION1_P_MASTER,
                        (pion1_params_stage_get(PION1_P_MASTER) > 2048u)
                        ? pion1_params_stage_get(PION1_P_MASTER) - 2048u : 0u);
                    pion1_params_publish();
                    break;
                case 'b':
                    printf("no buzzer: GP%u carries the synth\n",
                           (unsigned)PION1_PIN_PLAYBACK_OUT);
                    break;
                case 'p':
                    printf("no buzzer: GP%u carries the synth\n",
                           (unsigned)PION1_PIN_PLAYBACK_OUT);
                    break;
                case 't':
                    g_test_tone = (g_test_tone == PION1_TONE_440)
                        ? PION1_TONE_OFF : PION1_TONE_440;
                    printf("test tone: %s\n",
                           g_test_tone == PION1_TONE_440 ? "440 Hz on" : "off");
                    break;
                case 'g':
                    g_test_tone = (g_test_tone == PION1_TONE_SWEEP)
                        ? PION1_TONE_OFF : PION1_TONE_SWEEP;
                    printf("sweep: %s\n",
                           g_test_tone == PION1_TONE_SWEEP
                               ? "200-5000 Hz on" : "off");
                    break;
                case 'l':
                    g_test_tone = (g_test_tone == PION1_TONE_LADDER)
                        ? PION1_TONE_OFF : PION1_TONE_LADDER;
                    printf("ladder: %s\n",
                           g_test_tone == PION1_TONE_LADDER
                               ? "262 523 1046 2093 3136 4186 Hz, 0.75 s each"
                               : "off");
                    break;
                case 'o':
                    g_transpose = (g_transpose >= 36) ? 0 : g_transpose + 12;
                    printf("transpose: %+ld semitones (from the next note)\n",
                           (long)g_transpose);
                    break;
                case '4':
                    g_transpose = PION1_TRANSPOSE_4K;
                    printf("transpose: %+d semitones (4 kHz preset, from the next note)\n",
                           PION1_TRANSPOSE_4K);
                    break;
                case 'f': {
                    uint32_t n = PION1_N_FM_INDEX;
                    uint32_t cur = 0u;
                    uint32_t k;
                    uint32_t pct;

                    for (k = 0; k < n; k++) {
                        if (k_fm_index_steps[k] == g_fm_index_q8) {
                            cur = k;
                        }
                    }
                    g_fm_index_q8 = k_fm_index_steps[(cur + 1u) % n];
                    pct = g_fm_index_q8 * 100u / 256u;
                    printf("fm index: %lu.%02lu cycles (%s)\n",
                           (unsigned long)(pct / 100u),
                           (unsigned long)(pct % 100u),
                           g_fm_index_q8 ? "on" : "off");
                    break;
                }
                case 'r':
                    g_fm_ratio = (g_fm_ratio % PION1_SYNTH_MAX_RATIO) + 1u;
                    printf("fm ratio: %lu:1 (modulator = %lu x carrier)\n",
                           (unsigned long)g_fm_ratio,
                           (unsigned long)g_fm_ratio);
                    break;
                case 'e':
                    g_env_mode = (g_env_mode + 1u) % pion1_synth_env_count;
                    printf("envelope: %s\n", pion1_synth_envs[g_env_mode].name);
                    break;
                case 'i':
                    g_fdn_morph = (g_fdn_morph > 65535u - 8192u)
                        ? 65535u : g_fdn_morph + 8192u;
                    printf("filter morph: %lu%% (%s)\n",
                           (unsigned long)(g_fdn_morph * 100u / 65536u),
                           g_fdn_morph == 0u ? "resonators"
                                             : (g_fdn_morph == 65535u
                                                    ? "diffuse" : ""));
                    break;
                case 'd':
                    g_fdn_morph = (g_fdn_morph > 8192u)
                        ? g_fdn_morph - 8192u : 0u;
                    printf("filter morph: %lu%%\n",
                           (unsigned long)(g_fdn_morph * 100u / 65536u));
                    break;
                case 'k':
                    g_fdn_wet = (g_fdn_wet > 65536u - 8192u)
                        ? 65536u : g_fdn_wet + 8192u;
                    printf("filter wet: %lu%%\n",
                           (unsigned long)(g_fdn_wet * 100u / 65536u));
                    break;
                case 'j':
                    g_fdn_wet = (g_fdn_wet > 8192u)
                        ? g_fdn_wet - 8192u : 0u;
                    printf("filter wet: %lu%%\n",
                           (unsigned long)(g_fdn_wet * 100u / 65536u));
                    break;
                case 'y': {
                    uint32_t n = PION1_N_FDN_LFO;
                    uint32_t cur = 0u;
                    uint32_t t;

                    for (t = 0; t < n; t++) {
                        if (k_fdn_lfo_steps[t] == g_fdn_lfo_depth) {
                            cur = t;
                        }
                    }
                    g_fdn_lfo_depth = k_fdn_lfo_steps[(cur + 1u) % n];
                    printf("filter lfo: %lu%% excursion\n",
                           (unsigned long)(g_fdn_lfo_depth * 100u / 32768u));
                    break;
                }
                case 'x':
                    g_fdn_env_fade = g_fdn_env_fade ? 0u : 1u;
                    printf("filter envelopes: %s (retriggered per note)\n",
                           g_fdn_env_fade ? "fade over 1 s" : "static");
                    break;
                case 'v':
                    verify_output_pin();
                    continue;
                default:
                    break;
                }
                print_status();
            }
        }
    }
}
