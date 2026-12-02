# PION/1

**A one-bit oversampled synthesizer on the Raspberry Pi Pico.**

PION/1 is a musical instrument that lives entirely in the 1-bit domain. There
is no 16-bit sample, no 24-bit accumulator, no floating point anywhere in the
signal path. The arrangement is a bank of sine voices whose sum is turned into
one bit every 2 µs by a noise-shaping modulator, and the analog front end
reconstructs the waveform from nothing but the density of ones in that stream.

It runs on an RP2040 at a bit rate of exactly **500 kHz**.

---

## Why 1-bit?

Because it is interesting, and because it turns out to be a surprisingly good
way to build a synthesizer.

A 1-bit signal has no amplitude information at all — only a *density*. The
level of the output is the proportion of bits that are set over time. That
constraint is brutal in the digital domain and completely natural in the
analog one: the comparator and the flip-flop that make up the input stage are
1-bit devices anyway, so working in bits means the software and the hardware
agree on the representation instead of fighting over it.

The consequences ripple through the whole design:

| Concern | 16-bit world | PION/1 |
|---|---|---|
| A voice's amplitude | a fixed-point field | a Q15 sine and an amplitude envelope |
| Mixing | add, then clamp | add the voices, then noise-shape the sum to one bit |
| The output | a 16-bit sample | one bit at 500 kHz, with 12 dB/octave of noise shaping |
| A level control | a multiplier | on the bench path, the number of slots a voice owns |
| Filtering | multiply and accumulate | count the ones in a window |

None of this is a limitation in disguise. It is a different set of tools, and
it produces a sound with a character you cannot easily get otherwise.

---

## Architecture

```
                 ┌──────────────────────────────────────────┐
                 │              RP2040 (Pico)               │
                 │                                          │
   analog in ────▶│  comparator ─▶ D flip-flop ─▶ PIO SM0    │──▶ capture ring
                 │                   ▲            (500 kHz) │    (512 words)
                 │                   │                       │
                 │              side-set clock               │
                 │                   │                       │
                 │  ┌────────────────┴─────────────────┐     │
                 │  │           core 1 (audio)          │     │
                 │  │  MIDI notes ─▶ 3 sine voices     │     │
                 │  │             ─▶ delta-sigma DAC    │     │
                 │  └────────────────┬─────────────────┘     │
                 │                   │                       │
                 │  ┌────────────────┴─────────────────┐     │
                 │  │          core 0 (control)         │     │
                 │  │  console, parameters, watchdog    │     │
                 │  └──────────────────────────────────┘     │
                 │                                          │
                 │  PIO SM1 ◀── playback ring ◀── DAC word   │──▶ GP15 / GP2
                 │  (500 kHz)                                │
                 └──────────────────────────────────────────┘
```

### The bit rate

Everything is derived from one number: **500 000 bits per second**, which is
one bit every 2 µs. The RP2040 runs at 125 MHz, so a PIO state machine
clocked with `clkdiv = 250` executes exactly one instruction per bit.

That gives the project its natural quantum: **a 32-bit word is 64 µs of
audio**, and the word rate is 15 625 words per second.

### The two cores

* **Core 1 (audio)** applies the MIDI events, renders one word every 64 µs
  and pushes it into the playback ring. It has a hard deadline, so nothing
  else is allowed to run on it.
* **Core 0 (control)** owns the parameters, the console UI and the
  housekeeping. It publishes parameter updates through a lock-free
  single-writer block.

The split is not decoration: a USB enumeration or a `printf` on core 0 would
otherwise cause an audible dropout.

The playback ring is 512 words and the DMA wraps it with an **address mask**,
so the array must start on a 2048-byte boundary (`__attribute__((aligned))`
in `src/pio/bitstream.c`). Get that wrong and the hardware reads the bytes in
front of the array instead of the end of it — on this build, the 48-word RAM
vector table, replayed once per revolution at 30.5 Hz. The firmware panics at
boot if a ring is misaligned, and the console banner prints the address so the
check can be made from the host:

```
dma: playback ring 0x20000800, aligned
```

---

## The pieces

### The playback voices: amplitude sine, then a 1-bit DAC

The instrument is three sine voices with FM (src/synth.c), and this is the
part a listener actually hears.  It is worth being precise about the chain,
because the first version of it was wrong in a way that was invisible in the
code and obvious in the ear.

```
phase accumulator ─▶ amplitude sine table (Q15, 1024 entries)
                  ─▶ phase modulation (FM, ratio 1..4, index 0..4 cycles)
                  ─▶ amplitude envelope (slow / pluck / pad presets)
                  ─▶ sum of the three voices
                  ─▶ second-order delta-sigma modulator  ─▶ 1 bit at 500 kHz
```

`tools/gen_sine_amp.py` generates the sine as **signed 16-bit amplitudes**,
not as a bit stream.  The 1-bit stream is made at the output rate by a
second-order error-feedback modulator (`src/dsp/dac.c`), whose noise transfer
function is `(1 - z⁻¹)²`: 12 dB per octave of noise shaping, with the audio
band clean and the noise pushed towards Nyquist.

**Why not store the sine as a 1-bit table?** That is what the first version
did: an 8192-bit delta-sigma waveform, replayed faster or slower to set the
pitch.  It looks elegant — the oscillator stays in the bit domain — but the
noise shaping inside that table was designed for 61.04 Hz.  Reading the table
4× or 7× faster scales the *whole spectrum*, including the shaped noise, and
aliases it straight back into the audio band.  Measured on the old path, a
single voice had a signal-to-noise ratio of **+4 dB**, and the three-voice
mix **-1 dB**: white noise with a tone buried in it.  It was indistinguishable
from an FM patch that had gone wrong, which is how it got reported.

Re-measured with the same instrumentation, the new path gives **26 dB** SNR
through an ideal 20 kHz reconstruction filter (fundamental: 99.9 % of the
power), and the 400 Hz–3.2 kHz octave bands sit 60 dB below the fundamental.
Through the two-pole 16 kHz model in `tools/analyse_stream.py` the figure is
15 dB, with everything left over above 6 kHz where the shaping puts it.  A
steeper reconstruction filter buys the rest; the output stage in
[docs/HARDWARE.md](docs/HARDWARE.md#the-output-stage) uses two poles at
8–10 kHz for exactly that reason.

The modulator's input is scaled by the number of sounding voices, so one note
runs at half of full scale and a three-note chord at three quarters, and the
loop is guaranteed to see at most 0.75 of full scale — the deepest it stays
stable at.  Silence is the 1-bit zero, `0x55555555`, with the loop reset, so
a gap between phrases carries no modulator noise at all.

Regenerate the amplitude table with:

```sh
python3 tools/gen_sine_amp.py
```

### The bit-domain sine table is still there

`tools/gen_sine_table.py` generates an 8192-bit delta-sigma waveform and
`src/dsp/sine_table.c` still holds it.  Nothing in the firmware's audio path
uses it any more, but `tools/render_host` and `tools/render_synth` do: they
are the bench for the bit-domain experiments (FM, majority/comb shaping, the
waveguide), and the table is what those experiments were built on.

### The slot mixer is bit-stealing (experimental)

> **Not in the playback path.** The synth does not use this mixer:
> stealing slots costs each voice most of its bits, and the aliasing that
> the rotation spreads out is still noise. It is kept for the bit-domain
> experiments (`tools/render_host`, `tools/render_synth`) and is still
> covered by the test suite.

Each output word has 32 slots. Each voice owns a disjoint set of them, and
the masks rotate right by one bit every word.

Three things fall out of that:

1. **Levels are slot counts.** A voice at 50 % owns 16 of the 32 slots. A
   louder voice takes slots from a quieter one; the slots nobody owns are
   filled with the idle pattern, which is the floor of the signal. This is
   ordinary bit-crusher stealing, and it is the only way to control the
   level of a 1-bit signal without an amplitude field.

2. **Voices never fight.** Because the masks are disjoint, the mix is a
   genuine sum rather than an overwrite.

3. **The rotation kills the aliasing.** A static mask makes each voice's
   contribution land in the same slot every word, which shows up as a
   harsh aliasing tone. Rotating the masks turns that tone into broadband
   noise, because the slot assignment drifts relative to the word boundary
   while the arrangement *between* the voices stays fixed.

The slots are distributed with a deficit scheduler so that each voice's bits
are spread evenly through the word. Clumped bits would reconstruct as a
low-frequency burst rather than as a steady partial.

### The sampler resamples in three tiers

> **Bench only.** The firmware's audio path does not run the sampler; it is
> used by the bench renderers and covered by the tests.

Reading a captured bit stream at an arbitrary rate is the subtle part. Three
quality tiers are available:

* **CRUDE** — take the nearest source bit. Cheap, aliases badly.
* **BOXCAR** — count the ones in a sliding window of *L* bits, then
  re-quantise that count back to a bit with a first-order feedback loop. The
  window kills the aliases; the loop keeps the output a true 1-bit stream.
* **REMOD** — as above, but the window position is interpolated
  fractionally, so the decimation phase is not quantised to whole source
  bits.

The window count is maintained *incrementally*: the bits that leave the
window are subtracted and the bits that enter are added, so a long window is
nearly free when the read rate is close to 1.

The feedback loop is worth spelling out, because it is the heart of the
whole idea:

```
err += (count - L/2) - (out ? +L/2 : -L/2)
out  = (err >= 0)
```

In the count domain a full-scale window of `L` ones is `L`, so the output
bit contributes `±L/2` to the comparison — exactly like the window average
does. Averaged over time, the loop therefore drives the *density* of the
output bits towards the density of the input window. The level is
preserved; only the shape is quantised.

### The capture path

The input stage is a comparator into a D flip-flop, and the flip-flop is
clocked by a PIO side-set pin:

```
.program pion1_capture
.side_set 1
.wrap_target
    set x, 0 side 1     ; CLK high: rising edge latches D
    in pins, 1 side 0   ; CLK low, and sample the settled Q
```

The capture SM runs two instructions per bit at `clkdiv = 125` (1 MHz
instruction rate), which puts the sample exactly 1 µs after the clock edge.
That is far longer than a 74HC74's `t_co` (~40 ns) and than the PIO's
two-stage input synchroniser delay (~24 ns at 125 MHz). The whole loop
latency is one bit period, which is what the analog feedback path has to be
designed around.

The playback SM runs one instruction per bit at `clkdiv = 250`, with autopull
so the DMA can feed it a whole word at a time.

Both state machines are enabled in the same cycle with
`pio_enable_sm_mask_in_sync()`, so the capture and playback paths share one
timebase.

---

## Building

### Firmware

```sh
export PICO_SDK_PATH=~/pico-sdk
cmake -B build -S . -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
```

The result is `build/PION1.uf2`, which you can drag onto the Pico in
BOOTSEL mode.

### Host tests

The DSP core has no Pico SDK dependencies, so it compiles and runs on the
host. This turns "it builds" into "it produces the right numbers", which is
the only way to be confident in a 1-bit signal chain without an oscilloscope
on the bench.

```sh
cmake -B tests/build -S tests -DCMAKE_BUILD_TYPE=Release
cmake --build tests/build -j
./tests/build/test_dsp
```

The suite covers the bit primitives, the sine table (joins and harmonic
purity), the mixer (disjointness, rotation, level-to-slot mapping), the
resampler (density preservation in all three tiers), the FM voice (sidebands
must appear at `fc ± n·fm`), the 1-bit DAC (DC and tone transfer, stability
at full drive) and the synth voices' pitch (the note's fundamental must
dominate the reconstructed word stream, so a regression to noise fails the
build rather than the gig).

### Host renderer

The renderer produces a WAV file using exactly the same DSP code as the
firmware, so you can listen to what the hardware will produce before it
exists.

```sh
./tests/build/render_host --freq 440 --seconds 2 --out tone.wav
./tests/build/render_host --freq 440 --fm-freq 100 --fm-depth 200 --out fm.wav
```

The output is 16-bit mono at 44.1 kHz, decimated from the 500 kHz bit stream
by the same boxcar the analog output stage performs.

### Synth audition

`render_host` renders one tone; `render_synth` walks the *instrument* through
its own features — the bare carrier, FM at two ratios, the two bit-domain
shapers, a short phrase, and a low note — so each one can be heard in
isolation.

```sh
./tests/build/render_synth --out synth.wav --raw bitstream.bin
pw-play synth.wav      # or: aplay -D plughw:0,0 synth.wav
```

Two files come out:

* `synth.wav` — the bit stream through the modelled output stage: two RC
  poles at 18 kHz plus a 40 kHz pole and a ~16 Hz DC block, sampled at
  44.1 kHz with a fractional 11.3379:1 step. The fractional step matters:
  an integer 11:1 ratio stretches time by 3 % and puts everything about a
  semitone and a half flat.
* `bitstream.bin` — one bit per 2 µs, LSB first, 500 000 bits per second.
  This is byte-for-byte what the playback pin shifts out, so it can be scoped, replayed,
  or fed to a logic analyser without the board connected.

Note on the shapers: `MAJORITY` is a gentle low-pass that softens the table
edges. `COMB` is `out = in ^ in[n-D]`, which for a 1-bit square wave behaves
as an edge extractor — the fundamental largely cancels and the result sits an
octave above the note with a bright, thin character. That is the effect, not
a bug.

### Measuring the stream

The SNR figures quoted above come from the raw bit stream, not from a WAV
that a decoder has already filtered. `dump_bits` writes one byte per bit at
the 500 kHz rate; `analyse_stream.py` reconstructs it and reports how much of
the power is in the note and where the rest sits:

```sh
./tests/build/dump_bits 400000 synth.bits
python3 tools/analyse_stream.py synth.bits
```

The output on the shipped arrangement, on this machine:

```
  ideal 20 kHz       f0= 260.0 Hz  fundamental   -0.0 dB  SNR  +26.3 dB
  2-pole RC 16k      f0= 260.0 Hz  fundamental   -0.1 dB  SNR  +15.2 dB
```

The `ideal` row is the ceiling with a 20 kHz reconstruction filter; the `rc`
row models the two-pole 16 kHz stage in `docs/HARDWARE.md` and is lower only
because the shaped noise above 6 kHz is still in band for that filter. That
is the argument for two poles at 8–10 kHz, or three at 12 kHz, if you want
the higher number through real hardware.

---

## Wiring

The default pin assignment:

| Pico pin | Function |
|---|---|
| GP0 | capture input (flip-flop Q) |
| GP1 | flip-flop clock (PIO side-set) |
| GP15 (pin 20) | playback output — default; the piezo makes it audible bare |
| GP2 | playback output when built with `-DPION1_PLAYBACK_PIN=2` |
| GP4/GP5 | UART console fallback |

The playback pin is a build-time choice (`src/pinout.h`). The default is
GP15, the piezo pin, because a passive piezo is a capacitor and the 1-bit
stream is audible straight off it — the quickest way to hear the synth
without the analog stage. Use `-DPION1_PLAYBACK_PIN=2` for the documented
output pin.

If you drive the piezo directly, **put 1 kΩ in series** with it: a 10 nF
piezo at the 500 kHz bit rate would otherwise exceed the pad's current
rating. Details in [docs/HARDWARE.md](docs/HARDWARE.md#the-synth-on-the-piezo-pin).

A minimal input stage needs a comparator (LM311, or an LM393 for single
supply), a 74HC74 flip-flop, and a feedback resistor to the summing node.
A minimal output stage needs a two-pole RC reconstruction filter, a DC
block, and an op-amp stage to bring the signal up to line level.

Full details, including the timing budget and a bill of materials, are in
[docs/HARDWARE.md](docs/HARDWARE.md).

---

## Running it

The console is USB CDC. For a repeatable headless workflow, including from
picoclaw, flash through `picotool` rather than relying on an automounted
`RPI-RP2` volume:

```sh
cmake --build build -j"$(nproc)"
picotool load -f -x build/PION1.uf2
python3 tools/pion1_console.py
```

`-f` resets a running PION/1 into BOOTSEL through its USB reset interface,
and `-x` starts the new firmware after flashing. The port disappears and
re-enumerates during this process; the console helper waits for it and uses
the stable `/dev/serial/by-id/*PION-1*` path instead of `/dev/ttyACM0`.

If the application is hung or has no working USB interface, hold **BOOTSEL**
while pressing **RESET**, then run `picotool load -v -x build/PION1.uf2`.
`tools/pion1_flash.sh` remains available for the mass-storage workflow on
desktops that mount `RPI-RP2` automatically.

See [Reliable connection, flashing and recovery](docs/HARDWARE.md#reliable-connection-flashing-and-recovery)
for 1200-baud reset, USB keep-alive requirements, recovery, SWD debugging,
and RAM-only iteration.

---

## Playing notes

The firmware boots as a synth: it makes no sound until a note event arrives.
There is no sequencer and no note table in flash — the board is an
instrument, and the only note source is the MIDI input.

MIDI is decoded on the same USB CDC port as the console, so no driver or
ALSA sequencer is needed. Only pitch is decoded for now; velocity and CC
other than all-notes-off are dropped.

```sh
# C major arpeggio (the default), 0.6 s per note
python3 tools/midi/send_notes.py /dev/ttyACM0 --notes 60,62,64,65,67,69,71,72 --hold 0.6
# the same phrase an octave lower
python3 tools/midi/send_notes.py /dev/ttyACM0 --notes 48,50,52,53,55,57,59,60 --hold 0.6
# a chord
python3 tools/midi/send_notes.py /dev/ttyACM0 --chord 48,55,60 --hold 1.5
```

The player puts the port in raw mode first. That matters: with the tty's
default `ECHO` on, the kernel echoes the firmware's own output back into the
RP2040, which then parses the letters in its banner (`fm`, `envelope`,
`mute`) as console keys — a self-sustaining flood. Any serial monitor does
this for you; a raw `cat`/`open()` does not.

The console accepts `m` (mute/unmute), `+`/`-` (master level), `f` (FM index,
cycles 0 → 0.12 → 0.25 → 0.35 → 0.50 → 0.75 → 1.00), `r` (FM ratio 1:1 … 4:1),
`e` (envelope: slow → pluck → pad), `o`/`4` (transpose at note start), `i`/`d`
(filter morph: resonators → diffuse), `j`/`k` (filter wet), `y` (filter LFO
excursion), `x` (filter envelopes: static ↔ fade-on-note), `t`/`g`/`l`
(test tones), `v` (verify the output pad), `h` (banner) and `q` (quit).
There is no buzzer driver: GP15 belongs to the playback PIO state machine,
and `b`/`p` only print a reminder.

The default voice is FM at ratio 1 with an index of 0.35 cycles and the
**slow** envelope: a 250 ms attack and a ~1.5 s release.  `pluck` restores
the old 1 ms / 30 ms shape, and `pad` gives 840 ms / 3 s.

A silent board is ambiguous — no note held looks the same as a dead pin —
so the banner prints the playback ring address and whether the pad is owned
by PIO, and `v` samples the pad back through the GPIO input path. In a 1-bit
stream the instantaneous density of ones *is* the waveform, so the console
prints twenty 32.8 ms windows of popcount spread: every window flat at 0 or
100 % means the firmware side is stuck, while windows swinging around 50 %
mean the pin is carrying audio and the fault is downstream (transducer,
wiring, series resistor).

The output can also be auditioned without the analog front end: the same
voice bank runs on the host and renders a WAV.

```sh
./tests/build/render_notes --notes 48,50,52,53,55,57,59,60 \
        --fm-index 0.35 --fm-ratio 1 --env slow --out phrase.wav
```

The host renderer uses exactly the DSP code the firmware runs, so the pitch,
the FM sidebands and the envelope are the ones the board produces.  A phrase
renders in well under a second on the Pi 400, which leaves the audio core
ample margin for its 64 µs word deadline.

## Status

This is an early release. The playback chain is complete and verified by the
host test suite, but the following are still open:

* The console speaks USB CDC and greets you whenever you attach, but its UI
  is still a few keystrokes rather than a real interface.
* The bit-domain voices (`V_OSC`, `V_SAMP`, `V_WG`) and their mixer are kept
  for the bench renderers and the tests; the firmware itself renders only the
  FM synth bank.
* The waveguide voice is implemented but has not been tuned.
* The analog front end has not been built and measured on real hardware;
  the timing in `docs/HARDWARE.md` is calculated, not verified.
* The capture ring is written but the sampler does not yet track the DMA
  write position, so the bench sampler reads the whole ring rather than the
  newest audio. The synth path does not read the capture ring.

The parts that *are* finished — the output-rate DAC, the synth bank, the sine
table, the mixer, the resampler and the FM voice — are the parts that are
hardest to get right, and they are covered by tests that check the actual
signal rather than just the code paths.

---

## Documentation

* [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md) — how the signal flows, and why
* [docs/HARDWARE.md](docs/HARDWARE.md) — reliable Pico access, analog front end, timing budget, BOM
* [docs/BITDOMAIN.md](docs/BITDOMAIN.md) — notes on working in 1-bit signals

The short version is also published as a web page at
<https://bezko.github.io/PION-1/>, deployed by CI from `docs/site/`.

---

## Licence

MIT. See [LICENSE](LICENSE).

---

## Repository location

The project was requested as `PION/1`. The `pion` GitHub organisation is
the [Pion WeRTC](https://github.com/pion) project — an unrelated Go
WebRTC stack — and this account has no admin rights there, so a repo could
not be created in it.

The repository therefore lives at **`bezko/PION-1`**. When admin access to
the intended organisation is available, it can be moved there with:

```sh
gh repo transfer bezko/PION-1 PION/PION-1
```

The `PION-1` name, the `PION/1` branding and the project structure are all
intended to carry over unchanged.
