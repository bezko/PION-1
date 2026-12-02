# PION/1 Studio

A minimal desktop editor for the [PION/1](../../README.md) synthesizer:
FLTK widgets for every console parameter, an onscreen keyboard (plus
computer-key playing), and **local audio preview of the exact firmware
DSP** through SDL2 — with an optional serial link that drives a real
board over its USB CDC console port.

## What it does

- **Edits the full model**: FM index / ratio, envelope preset, transpose,
  master, mute, and the morphing filter's wet / morph / LFO depth /
  per-note fade envelopes.
- **Previews locally**: the audio callback runs the *same* `synth.c` +
  `fdn.c` the firmware runs (one 32-bit word per 64 µs, decimated by the
  same boxcar resampler the host renderers use). What you hear is the
  board's DSP, not an approximation.
- **Drives a board (optional)**: `--port /dev/ttyACM0` sends parameter
  changes as console keys and notes as raw MIDI on the existing CDC port.
  No new firmware needed.
- **Keyboard**: click/drag the onscreen keys (two octaves from C4), or
  type `A W S E D F T G Y H U J K` for C4…C5.
- **Buttons**: all-notes-off (panic), clear-filter (kills FDN ringing),
  send-to-board (re-send the whole model).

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
| `src/model.c/h` | the parameter model (mirrors the firmware console) |
| `src/audio.c/h` | SDL callback running the firmware DSP + resampler |
| `src/transport.c/h` | console-key diff encoder + SysEx scaffold |
| `src/transport_posix.c` | termios serial (Linux, macOS) |
| `src/transport_win32.c` | Win32 serial (Windows) |

## Note on the transport

The editor sends **console keys**, not SysEx, because the firmware's CDC
port already understands every parameter as a key and no SysEx handler
exists on the board. `pion1_sysex_build()` is a scaffolded one-packet
encoding for a future firmware that wants atomic model updates; nothing
sends it yet. The trade-off: key bursts are incremental (a slider drag
emits a short key sequence), so the editor's model is the source of truth
and the board is walked to it.

The preview and the board share the same DSP sources
(`../../src/dsp`, `../../src/synth.c`), so parameter edits behave
identically in both paths — including the FDN's exact ring-out and
headroom behaviour.
