# PION/1 Studio

A minimal desktop editor for the [PION/1](../../README.md) synthesizer:
FLTK widgets for every console parameter, an onscreen keyboard (plus
computer-key playing), and **local audio preview of the exact firmware
DSP** through SDL2 — with an optional serial link that drives a real
board over its USB CDC console port.

## What it does

- **Edits every synth parameter**, in five tabs:
  - *Voice*: FM index and ratio, transpose, an amplitude ADSR and an FM
    ADSR (attack / decay / release 0-2 s, sustain in %, plus how much of
    the FM index the FM envelope controls), master and mute.
  - *Filter*: the coefficient multiplier (scales the whole morphed
    matrix, 0-200 %), morph, LFO rate and depth, the per-note tap fade,
    and a morph ADSR (plus a signed amount). Each voice has its own
    filter, between its oscillator and its amp envelope, so each note
    opens and releases its own morph envelope.
  - *Taps*: each of the eight delay lines' delay and output volume
    (-100..+100 %), and key tracking (0-100 %; at 100 % an octave up
    halves every delay, so the resonances follow the note). The volumes set the filter's level: Studio pins the
    firmware's wet at 100 % and starts every volume at 100 %, so the
    filter is heard from the start (the board boots with it off; all
    volumes at 0 is that dry sound). On connecting, Studio sends the
    board whatever differs from its boot state.
  - *Matrix A* / *Matrix B*: every entry of both 8×8 reinjection matrices,
    with each row's sum |row| (red at 1.00 or more: that line can ring
    forever), Diagonal / Hadamard / Zero / Copy presets, **Randomize** (a
    new matrix, every row's sum |row| set at random between 0.50 and 0.90)
    and **Mutate** (each entry nudged by up to ±0.10, rows kept under
    0.95). Both keep every row below 1, so the result is always stable.
- **Previews locally**: the audio callback runs the *same* `synth.c` +
  `fdn.c` the firmware runs, one 32-bit word (64 µs of the 500 kHz
  one-bit stream) at a time, so the bit stream is the board's exactly.
  It is then played through an emulation of the board's output stage
  (`src/analog.c`): a clean band limit (no shaped noise folding back
  into the audio band) and the circuit chosen under **Output**:
  - *Ideal*: the stream limited to 20 kHz, nothing else.
  - *RC filter* (default): the documented GP2 reconstruction filter, two
    RC poles at 9 kHz and the ~16 Hz DC block.
  - *Bare piezo*: GP15 through 1 kΩ into a piezo; a typical disc's
    response (weak below ~1 kHz, peaking near 4 kHz), not a measured one.

  Measured on a pure tone, the in-band SNR is ~34.6 dB (Ideal) and
  ~46.5 dB (RC filter) at any host rate; the previous 32-bit boxcar gave
  22-26 dB, depending on the rate, because it folded noise back.
- **Drives a board (optional)**: `--port /dev/ttyACM0` sends each changed
  parameter as one PION/1 SysEx message with its exact value, notes as raw
  MIDI, and master / mute as console keys, all on the CDC console port.
  Needs firmware with the SysEx parameter handler (this repository's).
- **Keyboard**: click/drag the onscreen keys (two octaves from C4), or
  type `A W S E D F T G Y H U J K` for C4…C5.
- **Buttons**: all-notes-off (panic), clear-filter (kills FDN ringing),
  send-to-board (re-send every parameter), reset-to-defaults (the
  firmware's boot sound).

## Build

### Linux

```sh
sudo apt install libfltk1.3-dev libsdl2-dev cmake g++
./scripts/build-linux.sh
```

(Fedora: `fltk-devel SDL2-devel cmake gcc-c++`.)

### macOS

```sh
brew install fltk sdl2 cmake
./scripts/build-macos.sh
```

### Windows (MSVC + vcpkg)

```bat
git clone https://github.com/microsoft/vcpkg C:\vcpkg
C:\vcpkg\bootstrap-vcpkg.bat
C:\vcpkg\vcpkg install fltk:x64-windows sdl2:x64-windows
scripts\build-windows.bat
```

Or use plain CMake anywhere:

```sh
cmake -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j4
```

## Run

```sh
./build/pion1_studio                          # local preview only
./build/pion1_studio --port /dev/ttyACM0      # also drive the board
./build/pion1_studio --no-audio               # GUI only
./build/pion1_studio --hz 48000               # preview sample rate
```

On macOS the port is `/dev/cu.usbmodem*`; on Windows `COM3` (or whichever
the PION/1 enumerates as).

## Layout

| Path | Contents |
|---|---|
| `src/main.cpp` | entry point, CLI, SDL init |
| `src/gui.cpp/h` | FLTK window, widgets, onscreen keyboard |
| `src/model.c/h` | the model: master, mute, and every `PION1_PARAM_*` |
| `src/audio.c/h` | SDL callback running the firmware DSP |
| `src/analog.c/h` | the board's output stage: decimator + circuit model |
| `src/transport.c/h` | SysEx parameter diff + master/mute keys |
| `src/transport_posix.c` | termios serial (Linux, macOS) |
| `src/transport_win32.c` | Win32 serial (Windows) |

## Note on the transport

Synth parameters travel as one SysEx message each:

```
F0 7D 01 02 id1 id0 v4 v3 v2 v1 v0 F7
```

`id` is the 14-bit parameter number (`PION1_PARAM_*` in
`../../src/synth.h`), `v` the 32-bit value in five 7-bit groups. The
board's MIDI parser queues it on the same ring as notes, so a change and
the note after it arrive in order, and the audio core applies it with
`pion1_synth_param_set()` -- the function the preview calls. Only changed
parameters are sent; "Send to board" sends them all.

Master and mute are console-bank settings on the board, not synth
parameters, so they still go out as `+` / `-` / `m` keys (master in the
console's 2048 steps). A console key for a setting the editor also sets
(`e`, `r`, `i`/`d`, ...) overrides the editor's value on the board until
the editor sends that parameter again.

The preview and the board share the same DSP sources
(`../../src/dsp`, `../../src/synth.c`), so parameter edits behave
identically in both paths — including the FDN's exact ring-out and
headroom behaviour.
