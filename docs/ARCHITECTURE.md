# PION/1 — architecture

This document explains how the signal flows through PION/1 and why it is
built the way it is. The README covers the same ground at a higher level.

---

## The one number everything derives from

**500 000 bits per second.**

One bit every 2 µs. The RP2040 system clock is 125 MHz, so a PIO state
machine with `clkdiv = 250` executes one instruction per bit. Everything
else in the project is a multiple of that:

| Quantity | Value | Derivation |
|---|---|---|
| Bit period | 2 µs | 1 / 500 kHz |
| Word | 32 bits | the width of the PIO shift registers |
| Word period | 64 µs | 32 × 2 µs |
| Word rate | 15 625 Hz | 500 kHz / 32 |
| Capture ring | 32.8 ms | 512 words |
| Playback ring | 32.8 ms | 512 words |
| Sine table base note | 61.04 Hz | 500 kHz / 8192 (legacy table only) |

The capture and playback state machines use **different clock dividers** —
the capture SM runs two instructions per bit at `clkdiv = 125`, the playback
SM one instruction per bit at `clkdiv = 250`. Both therefore share the same
bit period, and both are started in the same cycle with
`pio_enable_sm_mask_in_sync()`, so they stay locked together indefinitely.
The dividers are exact integers, so there is no drift.

---

## Bit ordering

Throughout the project a **word is 32 bits, LSB-first**: bit 0 is the
*earliest* sample, bit 31 the latest.

This matches the RP2040 PIO shift direction used in `src/pio/pion1.pio`:

* the capture program uses `in pins, 1` with `shift_right = true`, so the
  first sampled bit ends up at bit 31 and the 32nd at bit 0;
* the playback program uses `out pins, 1` with `shift_right = true`, so bit
  0 is emitted first.

Because both directions agree, **a word captured from the input can be
replayed on the output with no bit reversal anywhere in the chain**. That
saves a whole class of bugs, and it is why the `pion1_popcnt_range()` helper
takes explicit bit offsets rather than assuming a particular alignment.

---

## The signal paths

### Capture (input)

```
analog in ─▶ comparator ─▶ D flip-flop ─▶ GP0 ─▶ PIO SM0 ─▶ DMA ─▶ capture ring
                              ▲
                              │ GP1, PIO side-set
```

The D flip-flop is the important part. It is clocked by a PIO side-set pin,
and the PIO samples its *output*, not the comparator's. That gives a clean
one-bit-per-period sample of a signal that is otherwise asynchronous.

The timing is explicit in the PIO program:

```pio
.program pion1_capture
.side_set 1
.wrap_target
    set x, 0 side 1     ; CLK high: rising edge latches D
    in pins, 1 side 0   ; CLK low, and sample the settled Q
```

At `clkdiv = 125` each instruction is 1 µs, so the sample happens 1 µs
after the rising edge. The budget is comfortable:

| Contribution | Typical |
|---|---|
| 74HC74 `t_co` (clock to Q out) | ~40 ns |
| PIO input synchroniser (2 stages) | ~24 ns |
| Comparator output rise time | ~100 ns |
| **Total** | **~165 ns** |
| **Available** | **1000 ns** |

Six times the margin. See `docs/HARDWARE.md` for the full analysis.

### Playback (output)

```
MIDI notes ─▶ 3 FM voices ─▶ amplitude sum ─▶ delta-sigma modulator
                                                        │ one bit per 2 µs
                                                        ▼
playback ring ─▶ DMA ─▶ PIO SM1 ─▶ GP15 (default) / GP2 ─▶ filter ─▶ amp
```

`out pins, 1` with autopull at 32 bits means the DMA hands over a whole
word at a time and the PIO shifts it out one bit per cycle. The playback
pin is selected at build time (`PION1_PLAYBACK_PIN`, see `src/pinout.h`):
GP15 by default because that is the piezo pin, GP2 for the documented
analog output stage.

### The audio core (core 1)

Core 1 wakes every 64 µs, renders one word and pushes it into the playback
ring. What it renders is the voice bank in `src/synth.c`:

| Piece | Source | Status |
|---|---|---|
| Note source | MIDI input on USB CDC (`src/midi.c`) | complete |
| Three FM voices | Q15 sine + phase modulation + envelope, `src/synth.c` | complete |
| Output DAC | second-order error-feedback modulator, `src/dsp/dac.c` | complete |

A word of silence (no voice sounding) is `0x55555555`, the 1-bit zero, not
a modulator idling pattern, so a gap between phrases carries no shaped
noise at all.

The bit-domain voices (`V_OSC`, `V_SAMP`, `V_WG`) and their slot mixer are
still in the tree and still tested, but the firmware does not run them:
they are the bench for `tools/render_host` and `tools/render_synth`, and
the reason the mixer and resampler sections below exist.

---

## The output voice: amplitude sine, then one bit

The arrangement that ships is three sine voices summed in the amplitude
domain and quantised to one bit at the output rate:

```
phase accumulator ─▶ sine_amp table (Q15, 1024 entries)
                  ─▶ amplitude envelope (1 ms attack, 16.16 decay)
                  ─▶ sum of the voices            (±0.75 full scale)
                  ─▶ second-order error-feedback modulator
                  ─▶ one bit at 500 kHz
```

`src/dsp/dac.c` is the modulator. Its error feedback is

```
v  = x + 2·e1 − e2
q  = sign(v)              (+1 or −1, i.e. one bit)
e1 = v − q
e2 = previous e1
```

which is a noise transfer function of `(1 − z⁻¹)²`: 12 dB per octave, with
the quantisation noise pushed up towards Nyquist and the audio band left
clean. The input is clamped to ±24576 (0.75 of full scale), the deepest
the loop stays stable at, and the sum is scaled by the number of sounding
voices so a single note runs at half scale and a three-note chord at three
quarters.

**Why not a 1-bit wavetable, replayed faster?** That was the first
implementation: an 8192-bit delta-sigma sine, read at a variable rate. The
noise inside that table had been shaped for 61.04 Hz. Replaying it 4× or
7× faster scales the *whole spectrum*, including the shaped noise, and
aliases it back into the audio band. Measured, a single voice had a
signal-to-noise ratio of +4 dB and the three-voice mix −1 dB — white noise
with a tone buried in it. Modulating at the output rate keeps the shaping
tied to 500 kHz, so the in-band noise floor is roughly 65 dB down at every
pitch.

---

## The synth

`src/synth.c` is a three-voice sine bank with phase modulation and an
amplitude envelope. Voice allocation matches the pitch first (a repeated
note restarts the voice it left behind), then steals the quietest voice.

FM is applied as a phase offset on the carrier: a modulator sine at
`ratio ×` the carrier frequency is scaled by the index and added to the
carrier phase before the table lookup. Index 0 skips the second lookup
entirely. The index is in Q8 cycles, so 256 is one full cycle of carrier
phase deviation — the classic FM index in radians is `2π × index / 256`.

The envelope is an amplitude envelope, not a density. Attack, decay and
release are voice settings latched at note start; the presets are slow
(250 ms attack, ~1.5 s release, the default), pluck (1 ms, 30 ms) and pad
(840 ms, 3 s). A held note sustains at full level; note off starts the
release, and an attack still in progress is cut short so a key released
mid-ramp never finishes it.

All three envelopes (amplitude, FM, morph) are ADSRs. After the attack, a
held note decays from full scale towards a sustain level: the distance
above the sustain falls like a release (`decay_words` is its −60 dB time),
so the level settles exactly on the sustain and the release then starts
from there. The default sustain is full scale, which makes the decay a
no-op and keeps the presets' sound bit-identical.

The editor can set attack and release directly instead (in words; release
is the time to fall 60 dB). Every editor-set exponential stage (the
amplitude release, and the decay and release of all three envelopes)
falls by `k = 2^32 · (1 − 10^(−3/words))` of its remaining distance per
word, computed in integers at setting time because the firmware has no
floating point. The level carries 15 fraction bits below its 16-bit
value, and the per-word product is the high word of a 32 × 32 multiply
built from 16-bit pieces (`src/dsp/env.h`), so the audio core never calls
a 64-bit helper. Both matter for long stages: with a 16-bit level and a
16.16 multiplier, a 3 s decay rounds its step to zero below −18 dB and
turns into a straight line (an audible second, faster decay), and the
multiplier alone is up to 30 % off at 20 s. The presets keep their
original arithmetic, so the default sound is unchanged.

Each voice also has an **FM envelope** with its own ADSR times. It
scales the FM index by `1 − amount · (1 − env)`, recomputed once per word
and only while it moves; at amount 0 (the default) the index is constant
and the output is bit-identical to the bank without it.

Every setting is addressable by number through `pion1_synth_param_set()`
(`PION1_PARAM_*` in `synth.h`). The board's SysEx handler and PION/1
Studio's preview both go through it, so they cannot disagree about units.

>When no voice is sounding for a whole word, `pion1_synth_tick()` returns
`0x55555555`, the 1-bit zero, and the modulator loop is reset — so silence
is silent rather than shaped noise. Muting returns the same word rather
than 0, which in this density domain is full negative DC.

### The morphing filter (fdn.c)

Each voice has its own eight-line feedback delay network
(`src/dsp/fdn.c`). Every word, the mean of the voice's raw oscillator
(before its amplitude envelope) feeds its network: 32-word lines read
through fractional taps and cross-coupled by a signed 8x8 matrix. The
network's output is added to the voice's oscillator in the next word, as
a constant across its bits, and the voice's amplitude envelope scales the
two together, so the VCA comes after the filter. When the envelope ends,
the voice is silent filter and all. A silent voice's network does not
run, and it is cleared when the voice starts its next note (a retrigger
of a sounding voice keeps its ringing). The settings are shared: a
filter parameter is applied to all three networks, which differ only in
state (lines, envelopes) and in their tracked taps. Taps of 32, 29, 23,
19, 17, 13, 11 and 7 words put inharmonic resonances from ~488 Hz to
~2.2 kHz, and the matrix morphs between two endpoints — diagonal
(eight independent resonators) and scaled-Hadamard (one diffuse ringing
mass) — under a console knob plus a shared LFO that wiggles the effective
morph position. The morph is recomputed every 16th word, because a filter
shape is a slow gesture, not a per-word signal.

Each line's tap has a one-stage envelope (start, length in words, end,
signed, unity = 32768) that retriggers on every note on; the `fade` preset
blooms each note's resonance and decays over a second. Stability is a
row-sum contract: each matrix row's coefficients are clamped to ±1.0 in
16.16, and rows summing to less than unity keep every convex crossfade a
contraction too. The reinjection product truncates toward zero — an
arithmetic shift floors negatives toward −∞ and a ringing line settling
from below would stick at −1 instead of reaching the exact 1-bit zero.

A **morph envelope** adds a signed amount to the morph position (on top
of the manual position and the LFO). Each voice's network has its own: the
voice's note on opens it and its note off releases it. Like the LFO it is
sampled by the relerp, every 16th word.

**Keyboard tracking** (0–100 %, default 0) scales every tap delay of a
voice's network by 2^(−(note − 60)/12 · tracking), with the note after
transpose. At 100 % an octave up halves the delays, so the resonances
follow the pitch. Lengthened taps clamp at the 32-word line. The factor is
computed at note on, and again when tracking or a tap changes; it is never
computed per word. The tap parameters read back the base delays. At 0 the
taps are exactly as set.

The output is `wet · Σ tap · envelope · volume / √8`, with a signed volume per
tap (unity by default). A **coefficient multiplier** (0–2.0, default 1.0)
scales the live matrix after the A/B lerp, at relerp time; each scaled
coefficient is clamped to the same −65535..+65536 range as the matrices,
so the tick's overflow bounds still hold. At their defaults both are
exact no-ops.

Each network costs ~300–400 cycles per sounding voice per word (~4 % of
the audio core each, so up to ~12 % with three voices) and 512 bytes of
line state. The networks are armed-but-neutral by default (wet 0, static
envelopes, no tracking), so the synth's default sound is unchanged until
the console turns them up.

---

## The mixer in detail (bench path)

> This mixer is **not** in the playback path. It is kept for the bit-domain
> experiments and the tests. The note about bit-stealing and rotation below
> is why the synth does not use it: stealing slots costs each voice
> most of its bits, and the aliasing the rotation spreads out is still
> noise.

The mixer is the piece that makes the 1-bit approach work across multiple
voices, so it is worth describing precisely.

### Slot ownership

Each output word has 32 slots. Each voice owns a **disjoint** set of them.
Disjointness is what makes the mix a true sum: two voices never fight over
the same bit, so there is no ordering artefact and no clipping.

### Level as slot count

A voice's level is the number of slots it claims, out of the 32 available:

```
slots(v) = round(level(v) × 32 / 65535)
```

The allocation is *absolute* — a voice at 50 % wants half of the word
whatever else is playing. When the voices ask for more slots than exist,
the request is scaled down so the masks stay disjoint.

The slots nobody owns are filled with the **idle pattern**, which is the
floor of the signal. So the idle pattern is not a silent default but a
real part of the sound: a quiet voice genuinely hands its slots back to it.

### Even distribution

The slots of each voice are spread evenly through the word using a deficit
scheduler, rather than handed out in contiguous blocks. Two reasons:

* the analog front end reconstructs the signal from the *density* of the
  bits, so a voice whose bits are clumped together appears as a
  low-frequency burst rather than as a steady partial;
* the masks rotate by one bit per word, and a blocky allocation would
  rotate as a block, leaving the slot assignment effectively fixed.

### Rotation

Every word, every mask is rotated right by one bit. The *relative*
arrangement between the voices is preserved — they all rotate by the same
amount — but their absolute position in the word drifts.

This is the point. With a static mask, a voice's contribution lands in the
same slot every word, which is a periodic pattern at the word rate and
shows up as a harsh, pitched aliasing artefact. Rotating the mask turns
that into broadband noise, which is far less objectionable and is the
standard trick in 1-bit synthesis.

---

## The resampler in detail (bench path)

> Not in the playback path. The firmware does not read the capture ring;
> the sampler is used by the bench renderers and the tests.

Reading a captured stream at a rate that is not a multiple of the capture
rate is the hardest part of the project.

### Position bookkeeping

The resampler keeps a **16.16 fixed-point** source position. The integer
part advances by a varying amount and the fractional part carries the
remainder, so the *average* rate is exact even when the step is fractional.

### The boxcar

The boxcar tier counts the ones in a window of `L` source bits. The count
is maintained **incrementally**: bits leaving the window are subtracted,
bits entering are added. The cost is proportional to how far the window
moved, not to `L`, so a long window is nearly free at rates close to 1.

### The re-modulator

The boxcar count is a number in `0..L`. Turning it back into a single bit
is where the first-order feedback loop comes in:

```
err += (count - L/2) - (out ? +L/2 : -L/2)
out  = (err >= 0)
```

The reasoning: in the count domain, a full-scale window of `L` ones is `L`,
so the output bit contributes `±L/2` to the comparison — exactly the same
magnitude as the window average does. Over time the loop therefore drives
the *density* of the output bits towards the density of the input window.

That is the whole trick. The output is a genuine 1-bit stream, the level is
preserved, and the only thing lost is the fine structure of the waveform,
which is replaced by shaped noise. The width of the noise band is set by
`L`: longer windows give narrower bands and more latency.

The **REMOD** tier adds fractional interpolation of the window position, so
the decimation phase is not quantised to whole source bits. The difference
between the two window counts is available almost for free:

```
count(pos+1) - count(pos) = bit[pos+L] - bit[pos]
```

so the blend costs two extra bit reads and no extra bookkeeping.

---

## The legacy bit-domain sine table (bench path)

The shipped oscillator reads `src/dsp/sine_amp.c`: 1024 signed Q15 entries,
indexed by `phase >> 22`. This section describes the older bit-domain table
that is still in the tree for the bench renderers.

The waveform is a **2048-bit quarter cycle** — 64 words — that is mirrored
and inverted to make the full 8192-bit cycle.

It is generated by running a first-order delta-sigma modulator over a
quarter sine. A first-order DSM produces a 1-bit stream whose running
average tracks the input, which is exactly what is wanted: the "level" of
the oscillator lives in the density of ones, not in any amplitude field.

### The join check

Mirroring a quarter cycle to make a full one creates three joins. A click
at a join happens when the density steps discontinuously. The generator
measures the density in a 64-bit window on each side of every join and
fails if the difference exceeds 2 % of full scale.

It also checks the harmonic purity of the reconstructed waveform: the
second and third harmonics must sit below 5 % of the fundamental.

### Phase arithmetic

A phase is a 32-bit accumulator whose top 13 bits select the bit position
within the 8192-bit cycle:

```
a = ph >> 19        /* 0 .. 8191 */
```

The frequency of a note is the phase step:

```
step = f_hz × 2³² / fs
```

and two useful properties fall out of the layout:

* adding `0x40000000` advances a **quarter cycle** — quadrature is free;
* adding `0x80000000` advances a **half cycle**, which inverts the
  waveform.

---

## Parameter passing

Core 0 writes parameters; core 1 reads them. There are two banks: core 0
edits the inactive one in full and then publishes it with a single atomic
store of the bank index, so core 1 never sees a half-updated set of
parameters:

```c
__atomic_store_n(&live_bank, staged_bank, __ATOMIC_RELEASE);
```

A snapshot taken by core 1 stays valid and untouched until the publish
*after* next (the bank only becomes the staging target on the following
round), so the audio loop can read the live bank directly without
copying. On the RP2040 an aligned 32-bit store is atomic with respect to
the other core, so this is sufficient without any lock.

---

## Known limitations

These are the things that are not finished yet, stated plainly:

* **The sampler does not track the DMA write position.** It reads the whole
  capture ring rather than the newest audio, so the bench sampler will
  play a stale buffer. The DMA's current read address gives the position
  directly and the fix is small, but it is not done. The synth path
  does not touch the capture ring.
* **The console UI is a placeholder.** A handful of serial keys, not a
  real interface.
* **The waveguide voice is untuned.** It produces plausible output but the
  feedback model is crude.
* **The analog front end has not been built.** All the timing in this
  repository is calculated, not measured.
* **The capture ring's read position is not tracked** on the DSP side, so
  the bench sampler has no idea how much valid data there is.
