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
  (3 FM voices, Q15 `sine_amp` table; each voice's oscillator → its own
  `fdn.c` morphing filter with key-tracked taps → its amp envelope)
  → `dac.c` second-order modulator → playback ring. Bench only:
  `voices.c`, `mixer.c`, `resample.c`, `sine_table.c` (the legacy 1-bit
  table) — exercised by `render_host`/`render_synth` and the tests.
  `resample.c` is also used by `render_notes` to decimate the 500 kHz
  stream to an audio rate. Studio has its own, more accurate output
  stage (`app/pion1_studio/src/analog.c`: Kaiser decimator plus the
  output circuit) and no longer uses it.
- **Cross-core parameters.** Core 0 edits the inactive bank in
  `src/params.c` and publishes it with one atomic store of the bank index;
  core 1 reads the live bank without copying. Keep that single-writer
  double-bank contract when adding parameters.
- **Parameters by number.** Every synth/filter setting has a
  `PION1_PARAM_*` number (`src/synth.h`, set/get in `src/synth.c`). The
  numbers are the SysEx wire protocol (`F0 7D 01 02 ...`, decoded in
  `src/midi.c`, applied on core 1 in `src/main.c`): append, never
  renumber. A new setting needs its number, both `param_set` and
  `param_get` arms (the round-trip test checks they agree), and a binding
  in Studio's `gui.cpp`. Defaults must stay bit-identical: new DSP
  features are neutral until a parameter moves.
- **PION/1 Studio (`app/pion1_studio/`)** is a separate CMake project
  (FLTK + SDL2, C/C++) that links the same `synth.c` + `fdn.c` for local
  preview. Its model is master, mute and the `PION1_PARAM_*` array;
  `transport.c` sends changed parameters as SysEx, notes as raw MIDI, and
  master/mute as console keys over the CDC port. Studio builds with MSVC,
  so shared code it compiles must avoid GCC-only builtins (`midi.c`'s
  atomics are why the SysEx encoder is inline in `midi.h`).
  See `app/pion1_studio/README.md` for per-OS build scripts.

## Further reading

- `docs/ARCHITECTURE.md` — timing derivations, bit ordering (32-bit words,
  LSB-first = earliest bit, no reversal between capture and playback), the
  modulator, the FDN stability contract, and known limitations.
- `docs/BITDOMAIN.md` — the bit-domain (bench) techniques.
- `docs/HARDWARE.md` — pinout, capture front end timing, output stage.
