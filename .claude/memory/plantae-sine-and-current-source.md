---
name: plantae-sine-and-current-source
description: Firmware for sine excitation (#5) and the linear V=I*Z transfer model (#1) -- built, flashed, and what still needs parts.
metadata:
  type: project
---

Both firmware halves landed 2026-09-10 and are on the board. Neither changes
behaviour until the analog parts are fitted: sine defaults **off**, and the
linear model only wins if the calibration data says it should.

## #5 sine excitation -- WORKING, needs 2R + 2C

A square wave is not one frequency: at 50 % duty it carries every odd harmonic
(3f at 1/3, 5f at 1/5 ...). Tissue impedance is frequency dependent, so a
"30 Hz" square probes 30/90/150/210 Hz at once. The lock-in keeps the harmonics
out of the ANSWER but cannot undo what they did on the way in.

LEDC runs at a high carrier and its DUTY is walked along a sine table by an
`esp_timer` periodic callback (ESP_TIMER_TASK dispatch -- a task, not an ISR,
so plain `ledcWrite()` is legal). A passive 2-stage RC averages the carrier off.

**Enable:** `/config?wave=sine` (`wave=square` to go back). `carrier` sets the
PWM carrier, default 150000.

**Build this:** `/config` computes and reports it -- currently
**R = 1 k, C = 33 nF, two stages**, fc = 4823 Hz, carrier rejection 60.5 dB,
signal loss 0.26 %. Cascaded passive stages load each other
(H = 1/(1 + 3sRC + (sRC)^2)); buffer with the spare LM358 half or make the
second R ~10x the first if you want the corner where the arithmetic says.

**sinePlan()** searches the table size for the smallest frequency error rather
than taking the first that fits, because the timer period is an integer number
of microseconds and the lock-in demodulates at the NOMINAL frequency. Measured
0-160 ppm across the sweep set (30 Hz -> 123 points x 271 us, 10 ppm) against
1600-3500 ppm for a fixed 128-point table. Ties break toward MORE points: at
100 Hz every n dividing 10000 is exact, and taking the first would settle for
16 points where 50 are available.

**Measured with NO filter fitted yet** (expected, not a fault): vpp
418.9 -> 185.8 mV and noise 3.22 -> 13.20 mV. The raw carrier reaches the
ADS1115, which samples it at arbitrary phase. Do not read anything into these
numbers until the RC is built.

**Amplitude will drop when it IS built.** A 0..Vdd square has a fundamental of
2*Vdd/pi = 0.637*Vdd peak; this synthesiser at 90 % depth gives 0.45*Vdd, about
-29 %. So **every calibration point is invalid under the other waveform** --
changing `wave` re-audits the curve exactly as changing frequency does.
Re-capture after fitting the filter. Toggling the waveform does NOT delete the
captured points (verified: all four survived).

## #1 Howland current source -- resolver ready, needs 4R + LM358

Added `PMODEL_LINEAR`: `Vpp = A*R + B`, fitted directly as V against R with
1/V^2 weighting so it minimises relative error like the other three.

**Nothing switches modes.** The fitter tries all four shapes under leave-one-out
cross-validation and takes the best. Build the pump, recapture, and linear
starts winning on its own.

Verified by simulation before flashing:

| offset | linear CV | power CV | divider CV | winner |
|---|---|---|---|---|
| +0.6 mV | 0.571 % | 0.343 % | 0.362 % | power (tie) |
| +10 mV  | 0.595 % | 1.564 % | 3.158 % | **linear** |
| -5 mV   | 0.557 % | 1.339 % | inf     | **linear** |
| -20 mV  | 0.518 % | 4.805 % | inf     | **linear** |

On the REAL 2026-09-10 divider data the divider still wins (3.78 % vs linear
41.8 %) -- no regression. With a negligible offset linear ties with `power`,
harmlessly: a power law with p ~ 1 is the same curve and even has the same
constant sensitivity. Linear is the only one of the four that can represent a
**negative** offset, which is what an op-amp input offset is half the time.

**Why it matters** -- `dR/dV` across the range, fitted divider K=698.3, Rs=25.1k:

| R | divider | vs 10 k | current source |
|---|---|---|---|
| 10 k | 70.3 ohm/mV | 1.00x | flat |
| 33 k | 192.6 ohm/mV | 2.74x | flat |
| 100 k | 892.9 ohm/mV | **12.70x** | flat |

The divider gets 12.7x less sensitive from 10 k to 100 k. That is why a 7.2 %
gain drift became a 9.1 % resistance error and why the high-value calibration
points are the noisy ones. See [[plantae-known-defects]] and
[[plantae-drift-correction]].
