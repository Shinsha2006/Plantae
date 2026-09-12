# CD74HC4067 mux refactor — plan

Written 12 September 2026, when the mux board arrived. Nothing below is built
yet.

## Why this is worth doing

One line from `phase0-pilot.md` is the whole justification:

> `sigma_u` and `sigma_slope` will not come out of a 3-plant pilot, and those
> are the two that gate the design. That needs more devices, not more days.

That was wrong in one word. It needed more **channels**, not more devices, and
a CD74HC4067 is 16 channels for six pins. With one spent on the reference,
**15 plant channels** — comfortably inside the 8–12 the trial design calls for.
Phase 0 goes from delivering one of its three variances to delivering all
three, on the hardware already on the bench.

The second reason is reliability, and it may matter more. Today the excitation
is `ledcAttach`ed to a different GPIO per channel. Every drive bug this project
has had came out of that one decision:

- the excitation that never existed (`ledcAttach` failing silently at 100 Hz);
- the 95-minute silent outage — the drive dropped out and could not self-heal,
  because `enablePlantDriveFreq()` early-returns on cached state;
- the watchdog built to paper over it, and the phantom-node bug inside the
  watchdog, fixed the same day this was written.

With a mux the drive attaches **once, to one pin, at boot, and never moves.**
Channel selection becomes four `digitalWrite`s. That entire failure class stops
existing rather than being defended against.

## Topology: mux the SENSE, not the drive

Two ways to wire it, and the choice is not cosmetic.

```
  MUX THE DRIVE                        MUX THE SENSE  (recommended)

  LEDC --> [SIG]                       LEDC --+--[Rref]--+--[load]-- GND
             |                                |          |
          C0..C15                             |        [C0..C15]
             |                                +--[Rref]--+--[load]-- GND
         [Rref]--+--[load]-- GND                         |
                 |                                     [SIG] --> AD620
             Probe A --> AD620
```

**Ron is the deciding factor.** The CD74HC4067 is ~70 ohm at 4.5 V, but Ron
rises as VCC falls — at 3.3 V expect roughly **120-250 ohm**, varying channel
to channel and with the signal level across the switch.

- In the **drive** path, Ron adds directly to Rref (`AFE_RREF_OHMS`, 10 kohm
  1 % metal film), landing in the divider as a **1.2-2.5 %** per-channel error.
  That is twice to four times this instrument's measured `sigma_r` of
  **0.608 %** — the switch would dominate the noise floor, not merely compete
  with it.
- In the **sense** path almost no current flows: the AD620 input sits behind
  330 kohm bias resistors, so 250 ohm of Ron is a 0.076 % error. Ron modulation
  with signal level, the switch's ugliest behaviour, also stops mattering when
  there is no current to modulate.

Sensing puts the imperfection where it costs about 13x less. Each channel keeps
its own Rref and load, so the channels stay independent — they are parallel
dividers off one common drive node.

Drive current for 16 parallel channels of ~58 kohm is about 190 uA RMS. A GPIO
sources that without noticing.

### The one thing sense-side makes worse

All 16 channels are excited continuously instead of only during their own
measurement window. At 30 Hz with no DC component that should be benign, but
**continuous current through plant tissue is a change in kind, not degree**,
and electrode polarisation is a failure mode this project has already been
bitten by.

Mitigation, and it costs nothing: gate the LEDC off between whole cycles rather
than between channels. One settle per cycle instead of sixteen — still strictly
better than today.

## A channel is a PAIR, and that decides how many muxes

The AD620 measures **differentially across the tissue**, not from a divider
node to ground:

```
GPIO(sq) --[ Rref 10k 1% ]--+--[ C 10uF ]-- PROBE A --> AD620 IN+
                            |                   |
                            |                 [ Rx ]  tissue
                            |                   |
                         (sense)          PROBE B --> AD620 IN-
```

So switching a channel means switching a pair of wires, and one CD74HC4067 is
a single-ended 16:1.

This also exposes something larger. There is **no analog switching on the board
at all today** — channels are distinguished only by which GPIO is energised,
which is correct only while exactly one channel has a DUT connected. That is
why nothing beyond node 1 has ever worked electrically, and it is not a wiring
mistake: the architecture never had a way to isolate channels. The mux is what
makes multi-channel real for the first time.

Two cases:

- **Shared return electrode** (plants in a common bed, or a common ground bar):
  Probe B is common to every channel and wires straight to AD620 IN-. **One
  mux** switches Probe A. This is what the pin map below assumes.
- **Isolated pairs** (separate pots, no shared electrode): a **second
  CD74HC4067** switches Probe B into AD620 IN-, ganged on the same S0-S3 and
  EN so both switches move together. Needs another board.

Decide this from the physical setup before wiring anything.

### One coupling capacitor per channel

Keep the 10 uF cap where it is today — between each channel's Rref and its own
Probe A — rather than fitting one shared cap after the mux.

Because every channel is driven continuously, a per-channel cap stays charged,
so selecting a channel costs microseconds instead of the 650 ms
`PRECISION_CHANNEL_SETTLE_MS`. One shared cap after the mux re-settles on every
switch: 650 ms x 16 = **10.4 s per cycle floor**, which makes the cycle-time
problem below considerably worse rather than better.

### Power the mux from 3.3 V

Ron drops sharply at 5 V and it is tempting. But 74HC inputs need
Vih = 0.7 x VCC = 3.5 V, and the ESP32 drives 3.3 V logic — the address lines
would sit below threshold. Run it at 3.3 V and accept the higher Ron; in the
sense path it costs 0.076 % regardless.

## Pin map

Only six ESP32 pins are in use today: 8/9 for I2C, and 18/10/11/12 for the four
node drives. Soil and the NTC sit on the ADS1115's own A2/A3, not on GPIOs.

| function | pin | note |
|---|---|---|
| LEDC drive | **18** | unchanged, already wired and working |
| mux S0 | **10** | freed node-2 pin |
| mux S1 | **11** | freed node-3 pin |
| mux S2 | **12** | freed node-4 pin |
| mux S3 | **13** | new |
| mux EN | **14** | new; can be tied to GND if never floated |
| mux SIG | — | analog, goes to the AD620 input, not a GPIO |
| mux VCC | — | 3.3 V. Ron is VCC-dependent; do not run it lower |

Net cost: two additional pins. GPIO 15/16/17 stay forbidden — they are bonded
to the octal PSRAM die on an N16R8, which is why nodes 3 and 4 never worked
before `PSRAM=opi` moved them.

## Measured costs

Built the whole sketch at `MAX_PLANTS 16` to find out rather than estimate:

| | flash | internal SRAM |
|---|---|---|
| `MAX_PLANTS 4` | 1,511,378 (76 %) | 77,676 (23 %) |
| `MAX_PLANTS 16` | 1,514,462 (77 %) | **93,900 (28 %)** |
| delta | +3.0 KB | **+16.2 KB** |

**No PSRAM migration is needed.** 233,780 bytes remain for locals. Across all
163 `MAX_PLANTS`-dimensioned arrays the cost is ~1,352 B per extra channel, and
it simply fits.

The cloud needs no migration either:

```sql
check (node_index between 0 and 63) not valid
```

## The two real problems

Everything above is easy. These are not.

### 1. Payload size

`/live` is 3,617 B with 2 nodes. Extrapolated to 16 that is **~20 KB**, built
as one `String` in ESP32 RAM and polled continuously by the portal. Not viable
as-is.

Fix it before scaling, not after: split the per-node detail out of the polled
endpoint so `/live` carries a compact per-node summary, and fetch the full
block for one node on demand. The ML, diurnal and fleet fields are the bulk of
it and almost none of them change between polls.

### 2. Calibration burden

Sixteen channels each need a calibration curve. At four points per channel that
is 64 resistor swaps, and `phase0-pilot.md` already warns that recalibrating
mid-run invalidates the run.

This is where the dedicated reference channel earns its place. Per-channel Ron
differences are **constant offsets**, so the plan is one full multi-point curve
on a golden channel plus a single-point trim per channel against a shared
reference — not sixteen full captures. That needs designing before any wiring;
it is the item most likely to make this refactor unpleasant.

## Work order

Each stage leaves the device working and is independently verifiable.

1. **`MAX_PLANTS` 4 -> 16, and the payload split.** No hardware. Compile, flash,
   confirm `/selftest` is still 30/30 and the portal still renders. Does nothing
   visible; makes everything after it possible.
2. **Mux driver.** `muxSelect(ch)` writing S0-S3, EN handling, and a settle
   constant measured rather than guessed. Add self-test assertions for the
   address encoding — a transposed address line is a silent wrong-channel read,
   exactly the kind of bug this project keeps finding late.
3. **Replace `enablePlantDriveFreq()`.** One permanent `ledcAttach` at boot,
   channel selection via `muxSelect`. Delete the cached-state early return, the
   `driveForceReattach` override and most of the watchdog — they exist only to
   defend against per-channel attach, which will no longer happen. Keep
   `driveClassifyObservation`: a witness rule is still right.
4. **Rework node presence.** `nodeProbeLooksConnected()` returns UNKNOWN without
   a calibration and `applyNodePresence()` early-returns on UNKNOWN, so an
   uncalibrated channel can never be added or removed. Tolerable at 4 channels;
   not at 16.
5. **Calibration strategy** — the golden-channel-plus-trim scheme above.
6. **Wire two channels and prove it** before building out all 16: a reference
   resistor on one, a known load on the other, and both must agree with the
   direct-wired result to within Ron.

## What this does not fix

- **Each channel still needs its own Rref.** The mux routes excitation; it does
  not create the divider. GPIO 10's missing Rref is unchanged.
- **The 40 % amplitude loss** open as of today — a verified 33 kohm reading
  ~220 mV where it read 367.2 mV on 11 September — is inside the instrument and
  untouched by any of this. It blocks all data collection and is the higher
  priority.
- **The 68 kohm calibration ceiling.** Still needs the 100 kohm resistor.

## Open question to settle before wiring

Cycle time. A `/diag` refusal today reported the acquisition task holding the
hardware for **56,894 ms** with only two nodes configured, and identical `vpp`
values persisted across 60 s of polling — which does not match the ~2.6 s
per-reading cadence recorded in `plantae-warmup-and-window`. Either the cadence
has regressed or that hold figure means something other than one cycle.

**Measure the real per-node cycle time before committing to 16 channels.** If a
node genuinely costs 28 s, sixteen of them is a 7.5-minute cycle, and that
changes the sampling design rather than just the wiring.
