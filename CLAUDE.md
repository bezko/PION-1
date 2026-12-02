# CLAUDE.md

This file provides guidance to Claude Code (claude.ai/code) when working with code in this repository.

The project's agent notes live in `AGENTS.md` (overview, layout, code style,
build/flash/regenerate workflows, architecture rules). They are imported here
and are authoritative; this file only adds what they leave out.

@AGENTS.md

## Testing notes

- There is one ctest target (`dsp`), backed by the single binary
  `tests/build/test_dsp`. It has no filter flag: every `test_*()` group is
  called in sequence from `main()` at the bottom of `tests/test_dsp.c`. To
  run one group, run the binary directly and temporarily comment out the
  other calls; a failure prints the failing check and the run ends with
  `N checks, M failures`.
- The host tests need only a native C compiler and CMake (no Pico SDK).
  The firmware build needs `PICO_SDK_PATH`, `gcc-arm-none-eabi` and
  `picotool` (CI pins SDK and picotool 2.3.1).
- CI (`.github/workflows/build.yml`) runs the firmware build, the host
  tests, and the three generators' `--check`; the docs site in `docs/site/`
  is static HTML deployed to GitHub Pages after the tests pass.
- Firmware-only code paths can't be exercised by the host tests: the
  `PION1_FIRMWARE` define (RAM placement via `src/dsp/ramfunc.h`) and
  everything in `src/main.c` / `src/pio/`. Changes there need a firmware
  build and, ideally, the console's `core1:` status line on a board.

## Things that span several files

- **Host-portable code is wider than `src/dsp/`.** `src/synth.c`,
  `src/synth_table.c`, `src/midi.c` and `src/params.c` are also compiled on
  the host (tests, renderers, Studio), so they must stay free of Pico SDK
  headers too. Only `src/main.c` and `src/pio/` touch the SDK. Code that
  runs every output bit on core 1 is tagged `PION1_RAMFUNC` /
  `PION1_RAMDATA` (`src/dsp/ramfunc.h`) so it runs from RAM, not XIP flash.
- **Source lists are duplicated by hand.** A new DSP/synth source file must
  be added to the root `CMakeLists.txt` (`PION1_DSP_SOURCES`), to each
  relevant target in `tests/CMakeLists.txt` (`test_dsp`, `render_*`,
  `dump_bits` each list their own sources), and to
  `app/pion1_studio/CMakeLists.txt` if the Studio preview needs it.
- **The firmware path vs the bench path.** Firmware: MIDI → `synth.c`
  (3 FM voices, Q15 `sine_amp` table, envelopes) → `fdn.c` morphing filter
  → `dac.c` second-order modulator → playback ring. Bench only:
  `voices.c`, `mixer.c`, `resample.c`, `sine_table.c` (the legacy 1-bit
  table) — exercised by `render_host`/`render_synth` and the tests.
  `resample.c` is also used by `render_notes` and Studio to decimate the
  500 kHz stream to an audio rate.
- **Cross-core parameters.** Core 0 edits the inactive bank in
  `src/params.c` and publishes it with one atomic store of the bank index;
  core 1 reads the live bank without copying. Keep that single-writer
  double-bank contract when adding parameters.
- **PION/1 Studio (`app/pion1_studio/`)** is a separate CMake project
  (FLTK + SDL2, C/C++) that links the same `synth.c` + `fdn.c` for local
  preview. Its `model.c` mirrors the firmware console parameters and
  `transport.c` drives a board by sending console keys and raw MIDI over
  the CDC port — so a new console parameter or key usually needs a matching
  change in `src/main.c`/`src/params.c` and in the Studio model/transport.
  See `app/pion1_studio/README.md` for per-OS build scripts.

## Further reading

- `docs/ARCHITECTURE.md` — timing derivations, bit ordering (32-bit words,
  LSB-first = earliest bit, no reversal between capture and playback), the
  modulator, the FDN stability contract, and known limitations.
- `docs/BITDOMAIN.md` — the bit-domain (bench) techniques.
- `docs/HARDWARE.md` — pinout, capture front end timing, output stage.
