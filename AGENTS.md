# PION/1 — notes for agents

## Project overview

PION/1 is a one-bit oversampled synthesizer for the RP2040. The bit rate is
exactly 500 kHz, so a 32-bit output word is 64 µs of audio. Three sine voices
are summed in amplitude and quantised to one bit by a second-order
delta-sigma modulator (`src/dsp/dac.c`). See `README.md` for the story and
`docs/ARCHITECTURE.md` for the signal flow.

This is a C project built with CMake; there is no package.json and no JS
toolchain.

## Layout

| Path | Contents |
|---|---|
| `src/dsp/` | portable DSP, no Pico SDK includes — this is what the host tests exercise |
| `src/pio/` | PIO programs and the DMA/capture/playback plumbing |
| `src/main.c` | core split: core 1 renders audio, core 0 runs the console |
| `src/synth*.c` | three-voice FM synth bank and the note table |
| `tests/` | host test suite and renderers (`test_dsp`, `render_*`, `dump_bits`) |
| `tools/` | generators and host helpers (Python + C) |
| `docs/` | architecture, hardware notes, and the GitHub Pages site |

## Code style

- Follow the existing C style: fixed-width types, no floating point in the
  firmware, no SDK dependency in `src/dsp/`.
- Keep comments explanatory ("why"), not a restatement of the code.
- Generated files (`src/dsp/sine_*.c`, `src/synth_table.c`) are written by
  scripts in `tools/`; edit the generator, never the output.
- Builds are warned as errors in the tests (`-Wall -Wextra -Werror`).

## Common workflows

### Build and test

```sh
export PICO_SDK_PATH=~/pico-sdk
cmake -B build -S . -DCMAKE_BUILD_TYPE=Release
cmake --build build -j4

cmake -B tests/build -S tests -DCMAKE_BUILD_TYPE=Release
cmake --build tests/build -j4
ctest --test-dir tests/build --output-on-failure
```

### Flash a connected Pico without the button

```sh
picotool load -f -x build/PION1.uf2
```

- `-f` resets a running PION/1 into BOOTSEL through its USB reset interface.
- `-x` starts the new firmware after flashing.
- Fallback if the application is hung: hold BOOTSEL, press RESET, then
  `picotool load -v -x build/PION1.uf2`.
- Verify with `picotool info -a`, then talk to the console with
  `python3 tools/pion1_console.py`.

### Regenerate a generated file

```sh
python3 tools/gen_sine_amp.py                # src/dsp/sine_amp.c
python3 tools/gen_sine_table.py              # src/dsp/sine_table.c (bench)
python3 tools/gen_note_table.py              # src/synth_table.c
```

`gen_sine_amp.py --check` and `gen_sine_table.py --check` must pass; CI runs
both.  The test suite also checks that `src/synth_table.c` matches
`gen_note_table.py` (the table is exact integer arithmetic).

### Listen without hardware

```sh
./tests/build/render_notes --notes 48,50,52,53,55,57,59,60 --out phrase.wav
./tests/build/render_host --freq 440 --seconds 2 --out tone.wav
./tests/build/dump_bits 400000 synth.bits 69
python3 tools/analyse_stream.py synth.bits
```

## Architecture notes

- **Playback pin is a build option.** `PION1_PLAYBACK_PIN` defaults to 15
  (the piezo pin, audible bare with a 1 kΩ series resistor); 2 is the
  documented output for the reconstruction filter. It is defined once in
  `src/pinout.h`.
- **DMA ring alignment is not optional.** The DMA wraps an address mask, so
  each 512-word ring must start on a 2048-byte boundary. The firmware panics
  at boot if a ring is misaligned.
- **Silence is `0x55555555`**, the 1-bit zero, with the DAC loop reset. Do
  not use all-zero words: they reconstruct to −1 and turn every envelope
  change into a DC step.
- **The bit-domain mixer and sampler are bench code.** The firmware renders
  the FM synth bank in `src/synth.c`; `V_OSC`/`V_SAMP`/`V_WG` and
  `render_synth` exist for the experiments and the tests.
- **One pin, one owner.** There is no buzzer driver; GP15 belongs to the
  playback PIO state machine. `b`/`p` on the console only print a reminder.
