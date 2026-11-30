# PION/1 — hardware

The analog front end is not optional. A 1-bit signal has no amplitude
information, so the analog circuit *is* the amplitude stage: it decides what
"level" means, what the noise floor is, and what the frequency response is.

Everything here is calculated from datasheets, not measured on a bench. The
numbers are called out so they can be checked against real parts.

---

## Pin assignment

| Pico pin | Direction | Function |
|---|---|---|
| GP0 | in | capture input — the flip-flop's Q output |
| GP1 | out | flip-flop clock, driven by PIO side-set |
| GP2 | out | playback output when built with `-DPION1_PLAYBACK_PIN=2` |
| GP3 | out (optional) | modulator clock, for the experiments below |
| GP4/GP5 | UART | console fallback (stdio) |
| GP15 | out | playback output — the 1-bit signal (default) |

The playback pin is selected at build time (`PION1_PLAYBACK_PIN`, see
`src/pinout.h`). It defaults to **GP15**, the pin that carries the
feedback piezo, so the synth is audible on a bare board with no analog
output stage. Build with `-DPION1_PLAYBACK_PIN=2` for the documented GP2
output that feeds the reconstruction filter.

GP1 and GP3 are driven by the PIO, so they must not be used as ordinary
GPIO. `pio_gpio_init()` takes care of the function select.

The console is normally the **USB CDC**, not the UART. GP4/GP5 are a
fallback for a UART adapter, and are set explicitly in `CMakeLists.txt`
because the Pico's board header puts UART0 on GP0/GP1 by default, which
would collide with the capture path.

---

## Reliable connection, flashing and recovery

The firmware talks to the host over USB CDC. `CMakeLists.txt` already
contains the required stdio configuration:

```cmake
pico_enable_stdio_usb(PION1 1)
pico_enable_stdio_uart(PION1 1)
```

USB provides both the CDC console and the RP-series reset interface used by
`picotool`. UART remains enabled as an independent fallback on GP4/GP5; it
can be disabled with `pico_enable_stdio_uart(PION1 0)` when it is not needed.

### Canonical headless sequence

Use this sequence from picoclaw, a script, or a shell. It does not require a
desktop session, an automounted `RPI-RP2` volume, or a fixed `/dev/ttyACM0`
name:

```sh
cmake --build build -j"$(nproc)"
picotool load -f -x build/PION1.uf2
python3 tools/pion1_console.py
```

`-f` asks a running, compatible application to reset into BOOTSEL through
its reset interface. `-x` executes the new image after loading it. A
separate `picotool reboot -u -f` is not needed before this command, although
it is useful when the board should remain in BOOTSEL for inspection:

```sh
picotool reboot -u -f
```

The Pico SDK's 1200-baud reset support is another way to reach BOOTSEL:
opening the CDC port at 1200 baud and closing it again triggers the
Arduino-style reset "touch" when that SDK option is enabled. Prefer
`picotool load -f -x` for automation because it also handles the load,
reboot, and error reporting.

The USB device **will disappear and enumerate again** during this sequence.
That is normal, not a connection failure. Do not cache a tty number across
flashes. `tools/pion1_console.py` waits for initial enumeration and selects
`/dev/serial/by-id/*PION-1*`, which is stable across tty renumbering. Run it
again after a reset; it is not a persistent reconnecting terminal.

List the detected console ports with:

```sh
python3 tools/pion1_console.py --list
```

Once attached, the firmware prints its banner whenever the host asserts
DTR. A host that attaches late therefore gets the same greeting as one that
was present at boot. To use another terminal, pass the reported by-id path,
for example:

```sh
minicom -D /dev/serial/by-id/*PION-1* -b 115200
```

Close other console programs before flashing or opening the port at 1200
baud; two processes must not try to control the same serial connection.

### When software reset does not work

A hung application, an old image without USB stdio, or firmware that has
broken its USB clock cannot honor the reset interface. Use the ROM
bootloader, which does not depend on any application code:

1. Close the console. Hold **BOOTSEL** while pressing **RESET**, or while
   plugging in the USB cable.
2. Check that the bootloader is visible:

   ```sh
   lsusb | grep -i '2e8a:0003'
   picotool info
   ```

3. Flash directly through the bootloader and start the application:

   ```sh
   picotool load -v -x build/PION1.uf2
   ```

   `-f` is unnecessary when the ROM bootloader is already running. `-v`
   verifies the flash contents before execution.

Copying `build/PION1.uf2` to the `RPI-RP2` mass-storage volume is an
alternative, not the preferred headless path. `tools/pion1_flash.sh` uses
that method and therefore requires the volume to be mounted at
`/media/$USER/RPI-RP2`. With `--reboot` it first tries
`picotool reboot -u -f`; with `--no-build` it flashes the existing UF2.

If even BOOTSEL is absent from `lsusb`, firmware is not the immediate
problem. Use a known USB **data** cable (many cables are charge-only), try a
direct host port instead of a hub, and inspect the kernel log with
`dmesg -w` while replugging. If the device enumerates but cannot be opened,
check serial-device permissions and whether another process has it open.

### Keeping USB alive while the application runs

USB reliability also depends on the application continuing to service its
USB stack:

* Keep USB and console work on **core 0**. PION/1 already puts its DSP loop
  on **core 1** and moves the bit-clock and stream transfers into PIO + DMA,
  so neither the CPU nor USB servicing is in the per-bit path.
* Do not add long interrupt-disabled sections, blocking flash operations,
  or busy loops that never yield on core 0. The control loop currently uses
  nonblocking console input and services the watchdog on every iteration.
* PION/1 does not write flash at runtime. If that changes, stop core 1 with
  `multicore_lockout_start_blocking()` / `multicore_lockout_end_blocking()`
  and follow the Pico SDK's interrupt-safe flash procedure. Otherwise core
  1 can try to execute from XIP while flash is unavailable.
* Keep `clk_usb` at **48 MHz**. `set_sys_clock_khz()` adjusts the dependent
  clocks and is safer than custom `clock_configure()` calls. PION/1 sets
  125 MHz explicitly; changing it also invalidates the PIO timing documented
  below.

The firmware already enables a two-second watchdog and feeds it from core
0. That catches a stuck control loop, but it does not detect a core-1-only
hang while core 0 continues feeding the watchdog. For stronger diagnostics,
check `watchdog_caused_reboot()` during startup and report the reset reason
over UART and over USB after the console connects.

### Software escape hatch

For experimental firmware, reserve an otherwise unused input as a physical
way back to the ROM bootloader. At startup, before entering the main loops:

```c
#include "pico/bootrom.h"

gpio_init(ESCAPE_PIN);
gpio_pull_up(ESCAPE_PIN);
if (!gpio_get(ESCAPE_PIN)) {
    reset_usb_boot(0, 0);
}
```

Holding that pin low at reset then reaches BOOTSEL even if the application
would later hang. Do not use GP0, GP1, GP4, or GP5, which are already
assigned by PION/1. GP2 is free when the playback output is on GP15 (the
default); GP15 is free when the playback output is on GP2.

### Most robust option: SWD plus UART

For repeated firmware development, use a Raspberry Pi Debug Probe or a
second Pico running `debugprobe`. Connect its SWDIO, SWCLK, and ground to
the target's SWD header, following the probe's own pinout. Connect a 3.3 V
UART adapter or the probe's UART to GP4 (target TX), GP5 (target RX), and
ground, crossing TX/RX.

This separates development access from the application's USB state:

* OpenOCD can halt, flash, and debug a target whose application USB stack is
  broken.
* UART logging remains usable when USB enumeration fails or the application
  crashes.
* Breakpoints make a hang inspectable instead of forcing a blind reflash.
* The target's USB port remains available for another function, such as
  audio or MIDI.

With a CMSIS-DAP probe and an OpenOCD installation that includes the RP2040
configuration, flash the ELF directly:

```sh
openocd -f interface/cmsis-dap.cfg -f target/rp2040.cfg \
    -c "program build/PION1.elf verify reset exit"
```

For interactive debugging, start OpenOCD without `-c "program ..."`, then
connect GDB in another shell:

```sh
gdb-multiarch build/PION1.elf \
    -ex 'target extended-remote localhost:3333' \
    -ex 'load'
```

### Faster RAM-only iteration

For a temporary experiment, add this after `add_executable()` and before
`pico_add_extra_outputs()` in `CMakeLists.txt`:

```cmake
pico_set_binary_type(PION1 no_flash)
```

Then configure a separate build directory and load the resulting RAM image:

```sh
cmake -B build-ram -S . -DCMAKE_BUILD_TYPE=Release
cmake --build build-ram -j"$(nproc)"
picotool load -f -x build-ram/PION1.uf2
```

OpenOCD can load the ELF instead. RAM-only iteration avoids flash wear and
shortens the edit/run cycle, but the program must be reloaded after reset or
power-off. Remove the `no_flash` override before producing a firmware image
for the instrument.

---

## The input stage

The job of the input stage is to turn an analog signal into a clean 1-bit
stream at 500 kHz, and to close a feedback loop around it.

```
                      +-----------+
   input ──▶ [preamp]──▶ comparator ├──▶ D ──▶ Q ──▶ GP0
                 ▲        (LM311)       │   (74HC74)
                 │                      │
                 │      GP1 (side-set) ─┴──▶ CLK
                 │
                 └──── feedback resistor
```

### Why a flip-flop?

The feedback loop is the whole point of the design, and a comparator on its
own cannot be latched into a stable state. The D flip-flop sits between
the comparator and the feedback node:

* the comparator decides the *next* bit, continuously;
* the flip-flop holds the *current* bit, stable for a whole bit period;
* the PIO samples the held value.

Without the flip-flop the loop would be combinational and would either
oscillate or latch up. With it, the loop is sampled and stable by
construction — which is what makes the whole thing predictable.

The flip-flop also means the feedback path has a **one bit period** of
latency (2 µs). The analog feedback network has to be designed around
that; see the loop stability note below.

### Comparator

An LM311 is the usual choice: it is open-collector, so the output needs a
pull-up, and it has a wide input range including the ground reference that
makes single-supply operation awkward. The pull-up also gives it a slow
rise time, which is useful here — it limits the edge rate into the
flip-flop.

An LM393 works too, on a single supply, but its input common-mode range
does not include ground, so the input has to be biased above the rail.

### The D flip-flop

A 74HC74 is fine at these speeds. The only timing requirement is `t_co`,
the delay from clock edge to output valid:

| Part | `t_co` (typ) | `t_co` (max) |
|---|---|---|
| 74HC74 | 40 ns | 60 ns |
| 74HCT74 | 25 ns | 40 ns |

A 74HCT74 gives more margin, and the higher noise margin of the HCT
family is helpful when the flip-flop is sitting next to an analog stage.

**Never substitute a 74LS74 here.** The LS family is much slower and much
noisier, and `t_co` can exceed 100 ns.

### The feedback resistor

The feedback path decides how much of the output is fed back into the
summing node, which sets the loop gain and therefore how the circuit
behaves as an oscillator.

A higher feedback ratio makes the circuit oscillate more readily and gives
a stronger fundamental, but it also pushes the loop closer to instability
and lets the noise floor rise. Start around 0.3–0.5 and adjust by ear.

The loop's **one bit period of latency** (2 µs) has to be much shorter
than the period of the frequency being generated. For a 1 kHz note the
period is 1 ms, so 2 µs is 0.2 % — negligible. But at 20 kHz the period is
50 µs and 2 µs is 4 %, which starts to matter. The loop is therefore
usable up to roughly the point where the bit period becomes a significant
fraction of the note period.

---

## The output stage

The 1-bit output has to be turned back into an analog signal. This is a
reconstruction filter: the fundamental plus controlled noise.

```
   GP15 ──▶ [2-pole RC] ──▶ [buffer/amp] ──▶ output
             fc ≈ 8–10 kHz
```

GP15 is the default playback pin (`-DPION1_PLAYBACK_PIN=15`); substitute
GP2 if the build uses `-DPION1_PLAYBACK_PIN=2`. The filter and everything
downstream are identical.

The reconstruction filter's cutoff sets how much of the noise the 1-bit
process generates survives. That noise is **shaped**, not flat: the output
modulator's `(1 − z⁻¹)²` transfer function puts the quantisation error
above the audio band, which is why the filter matters more than its name
suggests.

* **One pole at 5–15 kHz** — not enough. The in-band part is small, but the
  slope above ~6 kHz is only 6 dB/octave and the residual is audible. This
  is the single most common "the pitch is right but it hisses" report.
* **Two poles at 8–10 kHz** — the practical minimum. Measured on the
  rendered stream, two poles at 16 kHz give 15 dB SNR; moving the corner
  down to 8–10 kHz trades a little top octave for a much lower noise floor.
* **Three poles at 12 kHz** — the best of the simple options. Against an
  ideal 20 kHz limit the same stream measures 26 dB.

AC-couple the output as well: a 1 µF capacitor into 10 kΩ is a ~16 Hz DC
block. It matters because a constant word is a DC level, not silence —
muting the synth holds the pin at the 1-bit zero (50 % density), and without a block that
step would end up in the amplifier.

The host renderer models two RC poles at 18 kHz, a 40 kHz pole and the
~16 Hz DC block (`tools/render_synth.c`); `tools/analyse_stream.py` models
two poles at 16 kHz. Both are there so a filter change can be auditioned
and measured before it is soldered.

---

## Timing budget

The capture path's timing has to fit inside one bit period (2 µs).

| Contribution | Typical | Worst case |
|---|---|---|
| 74HC74 `t_co` | 40 ns | 60 ns |
| PIO input synchroniser (2 stages @ 125 MHz) | 24 ns | 32 ns |
| Comparator (LM311 with pull-up) | 100 ns | 300 ns |
| PCB and connector | 5 ns | 20 ns |
| **Total** | **~170 ns** | **~410 ns** |
| **Available (1 µs from edge to sample)** | **1000 ns** | **1000 ns** |
| **Margin** | **~5.9×** | **~2.4×** |

The margin is comfortable, which is the point of using the two-instruction
capture program: the sample happens a full microsecond after the clock
edge, so the circuit does not have to be fast, only *predictable*.

### A note on the modulator clock SM

`pion1_modclock` generates a free-running square wave for experiments
where the modulator needs a symmetric drive rather than the capture SM's
one-shot-per-bit clock. It is not used by the default path.

---

## The synth on the piezo pin

The default build drives the 1-bit playback stream out on **GP15** —
physical pin **20** — which is also where the feedback piezo sits. It is the
shortest path to hearing the synth: a passive piezo is a capacitor, so it
acts as a crude reconstruction filter and the audio band comes out with no
analog stage at all.

Two cautions, both about the pad:

* **Put 1 kΩ in series with the piezo.** The stream can toggle every bit
  period (500 kHz), and for a capacitive load the average current is
  `I = C·V·f`. A 10 nF piezo at a 500 kHz toggle rate draws ≈16.5 mA,
  far above the RP2040 pad's ~4 mA continuous / 12 mA absolute maximum.
  1 kΩ caps it at ≈3.3 mA and, together with the piezo's own capacitance,
  gives a ≈16 kHz low-pass — close to the filter the analog stage would
  have provided. Without the resistor the pad is overstressed.
* **Level.** This is a bench-level whisper, not line level. It is for
  "is the synth running, and does the tune sound right", not for listening.

The console banner says which pin carries the output and whether the PIO
owns it. Build with `-DPION1_PLAYBACK_PIN=2` to move the synth to GP2 for
the analog output stage.

### Reading a level out of the host renderers

The renderers write WAVs scaled so that **1.0 = 100 % modulation** of the
1-bit stream (32767.0). Until this was fixed they used 20000.0, which made
every "peak % FS" reading 4.3 dB pessimistic and sent two debugging passes
after a level problem that was half as large as it looked. If a level is
quoted in a log, check which scale produced it.

The modulator's own ceiling is `PION1_DAC_MAX_INPUT` (24576, 0.75 of full
scale). A render that peaks above 75 % is being *clamped*, not just loud:
`render_notes` clamps on write, so an overload appears as a flat top.

### The envelope release used to underflow

`voice_tick`'s release branch was `p->env -= (p->env >> 3) + 1u`. When the
decay step had already brought the envelope to zero, that became `0 - 1`,
i.e. `0xFFFFFFFF`, which the next word read as a full-scale level. On the
shipped arrangement that was **36 one-word full-scale transients** — a click
on the tail of about a third of the notes, and the spike the renderer's peak
was reporting instead of the note. The release is a saturating subtract now,
and `level` is clamped as a second line of defence.

### Two listening tests, and what a silence means

The console has two steady stimuli that freeze the synth and drive the same
delta-sigma modulator at 0.75 full scale:

| Key | Stimulus | Use |
|---|---|---|
| `t` | 440 Hz | plain "is anything coming out" test |
| `g` | 200 → 5000 Hz sweep, 5 Hz every 4.1 ms | finds the transducer's resonance |
| `l` | 262 523 1046 2093 3136 4186 Hz, 0.75 s on / 0.35 s off, looping | says *which* pitches come out |
| `o` | transpose incoming notes 0 → +12 → +24 → +36 semitones | moves a phrase into the audible band while it plays |

A passive piezo disc is a resonant transducer. Off resonance — 440 Hz is
well below it — it can be 20-30 dB quieter than at its 3-5 kHz peak, so a
silent `t` is not proof that the pad is dead. `g` crosses the whole band
in about four seconds; if the sweep is audible and `t` is not, the
transducer is fine and the *notes* are simply too low to hear.

If `g` is also silent while `v` still reports full-scale modulation
(popcount 3..29 per word, ~50 % ones), the firmware path is closed and the
fault is downstream of the pad:

* an **active buzzer** — it has its own oscillator, so a 50 % density
  stream only moves its average DC and it will not track the audio;
* a **moving-coil speaker** — 1 kΩ in series is a 42 dB attenuator;
  a speaker needs the GP2 output and the analog stage, not this pin;
* **no transducer, or a transducer on the wrong pin** — GP15 is physical
  pin 20, ground is pin 18 (or 23), and the 1 kΩ must be in series.

---

## GP15 is the playback pin, and only that

There is no buzzer driver. The pin has exactly one owner — the playback
PIO state machine — so nothing in the firmware can take GP15 away from the
1-bit stream. The console `b` and `p` keys remain as no-ops that print a
reminder rather than doing anything.

---

## The clock

The PIO timing assumes a 125 MHz system clock. That is the RP2040's
default, but it is worth being explicit about it:

* `set_sys_clock_khz(125000u, true)` is called at startup, and the `true`
  means *fail rather than fall back* if the clock cannot be set.
* The PIO dividers are integer, so the bit rate is exact.

If you change the system clock, the bit rate changes with it: it is
`clk_sys / clkdiv`, and the project assumes `125 MHz / 250 = 500 kHz`.

---

## Bill of materials

| Qty | Part | Purpose | Notes |
|---|---|---|---|
| 1 | Raspberry Pi Pico | the synth | RP2040, plain Pico is fine |
| 1 | LM311 | comparator | open-collector, needs a pull-up |
| 1 | 74HCT74 | D flip-flop | one half used; the other half is spare |
| 1 | 74HC14 | hex inverter | useful for clock conditioning |
| 2 | 100 nF ceramic | decoupling | close to the ICs |
| 1 | 10 kΩ | comparator pull-up | value sets the edge rate |
| 1 | 100 kΩ | feedback resistor | start value, tune it |
| 2 | 10 kΩ + 100 nF | reconstruction filter | one pole each; two stages, fc ≈ 8–10 kHz |
| 1 | 1 µF | output DC block | into 10 kΩ it gives ≈16 Hz |
| 1 | TL072 or similar | output buffer | dual op-amp |
| — | 100 nF ceramic | decoupling | close to the ICs |

---

## Bring-up order

Do it in this order, and check each stage before moving on. The signal
chain is short enough that a single mistake is hard to find later.

1. **Clock.** Flash the firmware and confirm it boots and prints over the
   console (`python3 tools/pion1_console.py`). If there is no output,
   check the USB cable — many are charge-only.

2. **Playback.** Without any input hardware, connect the playback pin —
   GP15 by default, GP2 with `-DPION1_PLAYBACK_PIN=2` — through a 100 nF
   capacitor to a scope or to the reconstruction filter. Press `t` on the
   console for the steady 440 Hz test tone: the pin should carry a 500 kHz
   stream whose density traces 440 Hz. (Without the tone, the density is
   whatever the synth's envelope is doing, which is harder to trigger on.)
   If the pin is dead, the problem is in the firmware or the PIO, not the
   analog side; `v` reports whether the pad is actually toggling.

3. **Output filter.** Build the reconstruction filter and confirm the
   square wave becomes a sine. This is where a wrong RC value shows up
   first.

4. **Comparator.** Feed a low-frequency sine (100 Hz) into the
   comparator input and look at the output on a scope. It should be a clean
   square wave.

5. **Flip-flop.** Clock the flip-flop from a signal generator at 500 kHz
   and check that Q follows D with the expected delay.

6. **Feedback.** Close the loop with the feedback resistor. The circuit
   should start oscillating. This is the moment the instrument becomes
   alive.

7. **Audio in.** With the loop closed, feed a signal into the summing
   node and the output should track it.

---

## Debugging

A logic analyser on GP0 and GP1 is the single most useful tool here, and
any analyser that can trigger on a rising edge will do. Look for:

* **GP1 not toggling** — the PIO is not running, or the side-set pin is
  misconfigured. Check that `pion1_bitstream_start()` was called and that
  the SM is enabled.
* **GP0 static** — the comparator or the flip-flop is not working. This is
  an analog problem, not a firmware one.
* **GP0 toggling but the output is silent** — the playback path. Check the
  playback ring is being filled: `pion1_playback_push()` returns 0 when the
  ring is full.
* **The output is noisy but the pitch is right** — the reconstruction
  filter is too shallow. The playback path is a second-order delta-sigma
  modulator: its noise is *shaped*, so the in-band part is small but the
  part above ~6 kHz is not. One RC pole at 16 kHz is not enough to remove
  it; use two poles at 8–10 kHz, or three at 12 kHz.
* **A steady low thump at the ring rate** (~30 Hz, i.e. 15 625/512) — the
  playback ring is not aligned to its size. The DMA's ring mode wraps an
  *address mask*, not the array that was passed to it, so a 512-word ring
  must start on a 2048-byte boundary. Misaligned, the DMA reads whatever
  sits in front of the array (on this build, the 48-word RAM vector table)
  once per revolution. The firmware panics at boot if it is misaligned and
  the console banner prints the ring address and its alignment.
* **The pitch drifts** — the two PIO state machines are not running in
  sync. They must be enabled with `pio_enable_sm_mask_in_sync()`, never
  with separate `pio_sm_set_enabled()` calls.

---

## Known issues

* The capture ring's write position is not tracked by the DSP, so the
  bench sampler plays a stale buffer rather than the newest audio. The
  synth path does not read the capture ring.
* There is no input protection on the analog front end. Do not connect
  the Pico's GPIO to anything above 3.3 V.
* The comparator's input range does not include ground on the LM393; the
  LM311 does, but needs a pull-up.

---

### Why a sweep is not enough, and what the ladder adds

A sweep answers "is anything getting through", not "which band gets
through": the ear follows the glide and by the end it has forgotten where
the glide started, so a sweep that is loud only above 1.5 kHz still gets
reported as "audible". That is exactly the report that arrived — "clean
whistle across the whole 4 s" — and it does not distinguish a transducer
that reproduces 200 Hz from one that only rings at 3 kHz.

`l` removes the ambiguity: six fixed pitches, each held 0.75 s with a gap
after it, 262 Hz to 4186 Hz. The answer is a list of steps, not an
impression, and the list maps directly onto the fix:

| Steps heard | Diagnosis | Fix |
|---|---|---|
| 1-2 only | transducer radiates only above ~1 kHz | transpose +24, or accept that it is a tweeter |
| all 6 | band is fine, the arrangement is just quiet | more sustain, less peak headroom loss |
| 5-6 only | narrow resonance, no bass at all | not a music transducer; move to GP2 + analog stage |
| none, but `g` audible | contradiction — re-run `g`, then suspect the ladder path | reflash |

`o` is the same experiment applied to a phrase: it cycles the whole line
0 → +12 → +24 → +36 semitones, so the tune can be walked up the spectrum by
ear while it plays. Notes already sounding keep their pitch; the change
lands on the next note.

`render_notes --transpose N` renders the same shift on the host, so the
spectrum can be checked without ears. Measured energy distribution of the
shipped arrangement:

| Band | no transpose | +24 semitones |
|---|---|---|
| 100-300 Hz | 34.5 % | 0.1 % |
| 300-600 Hz | 59.4 % | 5.2 % |
| 600-1200 Hz | 0.2 % | 31.7 % |
| 1200-2500 Hz | 0.3 % | 59.2 % |

Peak and RMS are unchanged (-3.25 dBFS peak, -17.7 dBFS RMS), which is the
point: transposing moves the same energy into a band the transducer can
radiate, without touching the level, the envelope or the headroom logic.
