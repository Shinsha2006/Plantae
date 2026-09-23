---
name: plantae-measurement-physics
description: "Why Plantae readings jumped, what the lock-in fixed, and the measured frequency/window results that set the current defaults."
metadata: 
  node_type: memory
  type: project
  originSessionId: 4b35c095-5f61-42e7-a85a-ab6fbf340d93
  modified: 2026-09-05T18:36:17.965Z
---

Established by experiment on 2026-09-05 (firmware 4.4.0-dualwin). These numbers were
measured on a fixed resistor via the `rep` / `acc` serial console commands, not estimated.

**The old estimator was the problem.** It sorted 64 samples, split them in half and took
each half's median as a rail. Three faults: no mains rejection at all (the
`PRECISION_MAINS_WINDOW_MS` constant was declared and never used, despite a comment claiming
NPLC-style integration); split-median is biased outward by noise, and the bias grows with
noise; edge samples sort arbitrarily. Replaced by a software lock-in — a single-bin DFT at
the drive frequency using per-sample `micros()` timestamps, so non-uniform sampling is exact.

**The residual is harmonics, not noise.** First analysis called the 60 mV residual "noise";
the sweep disproved it — residual FELL with frequency (95 mV at 30 Hz to 26 mV at 200 Hz),
the opposite of aliasing. At 30 Hz the measured residual was 17.3 % of Vpp against 21.8 %
predicted for an ideal square wave: it is the excitation's own odd harmonics. Fitting them
simultaneously with the fundamental (normal equations, Gaussian elimination) stops them
leaking into the f bin and makes sigma mean something.

**30 Hz is the right primary frequency**, by a factor of two:

    30 Hz  SD 0.325 %   70 Hz  0.777 %   100 Hz  0.673 %   140 Hz  0.551 %   200 Hz  1.521 %

Structural reason: sampling is 860 SPS (continuous mode — single-shot only managed 560).
At 30 Hz every odd harmonic to the 11th (330 Hz) is below Nyquist and can be fitted out;
by 140 Hz only the fundamental is resolvable.

**Longer integration is monotonically better, but drift now dominates.** Two passes of the
window matrix: 100 ms gave 0.448 / 1.188 %, 1200 ms gave 0.047 / 0.282 %. Pass 2 was ~4x
worse than pass 1 at EVERY window and the mean walked ~1.2 % over each two-minute pass —
thermal / contact / dielectric-absorption drift, which no amount of integration fixes.
Hence two windows: `COH_WINDOW_FAST_MS` 200 for the live loop, `COH_WINDOW_PRECISE_MS` 1200
for calibration capture, `/diag` and the dispersion sweep (scoped by `PreciseWindow`).

**R and C** come from `1/|Z|^2 = 1/R^2 + (2.pi.C)^2 . f^2` — a straight line in f^2, so
ordinary least squares. Phase gives an independent C via `-atan(2.pi.f.R.C)`; the two
estimates agreeing is the quality metric. Both need the fixture sweep (`fix <ohms>` with a
known resistor) because the 10 uF coupling cap is 531 ohm at 30 Hz against the 10 k
reference — the same size as the effect being measured. Without it, `log_c`, `dispersion`
and `phase` correctly report "not available".

Remaining hardware lever: an anti-alias RC at the ADS1115 input (the 1 k is already there;
add ~1 uF to AGND) would remove the harmonics before sampling rather than fitting them.

See [[plantae-ledc-drive-bug]] and [[plantae-known-defects]].

**The gain search was broken by the 30 Hz switch (found 2026-09-05, fixed in 4.5.0).**
`precisionSelectGain()` probed with a flat 16 single-shot conversions, about 20 ms. At
100 Hz that was two whole cycles; at 30 Hz the period is 33.3 ms, so it saw SIX TENTHS of a
cycle. It could sit entirely on one half of the square wave, measure almost no span, and
promote the PGA to a range that then clipped during the real acquisition. A clipped waveform
fits to a nearly constant amplitude, which is why every reference below 10 k read back as
roughly the same 75-82 mV. The probe count is now derived from the drive period
(>= 2.5 cycles, clamped 16..96). Any future frequency change must respect this.

**Curve audit (4.6.0).** A calibration curve is only invertible if voltage rises with
resistance. Non-monotonic anchors made the resolver snap a 10 k probe to 330 Ohm. Capture now
refuses points that are non-monotonic or closer than 4 sigma to an existing anchor, and
`precisionAuditCurve()` recomputes the longest strictly-increasing subsequence (by resistance
order) on load and after every change. Only audited points reach the inverse map, the model
fit and anchor snapping. Rejected points are kept and reported, not deleted -- they are
evidence about where the front end runs out of resolution. On the real device it correctly
rejected 1 k, 4.7 k and 330 k, keeping 7 of 10.

**Measured usable range on the current fixture: about 3.3 k to 100 k.** Above 100 k the
divider saturates (100 k -> 555.44 mV, 330 k -> 549.95 mV). Below ~3 k resolution collapses.
Fitting the good part of the curve gives an effective series resistance around 19 k and
K around 660 mV, not the nominal 10 k -- worth investigating.

**Temperature is now measured (firmware 5.0.0).** NTC thermistor on the ADS1115's free A3
input, read in the same guarded window as the soil channel. Beta equation, not
Steinhart-Hart -- a single Beta is good to a few tenths of a degree over 0-50 C, far better
than the 2 %/C effect being corrected, and needs one constant instead of three. Chosen over
a DS18B20 because OneWire/DallasTemperature are not installed and adding libraries hurts
reproducibility. `cfgNtcBeta` / `cfgNtcR0` / `cfgNtcSeries` / `tempCoeffPerC` are settable
via `/config`. Reports `temperature_source = "ntc_a3"` when fitted, `"none"` otherwise, and
never holds a stale reading if the part is removed.

After adding it, repeatability measured **0.080 % SD** at the 200 ms fast window (was
0.503 %) -- the temperature read does not disturb the acquisition.

**Two-reference fixture calibration (5.0.0).** `fix <ohms>` then `fix2 <ohms>`. With two
known resistors the divider linearises as `1/V = (Rs/K).(1/R) + 1/K`, so two points give K
AND Rs exactly, per frequency, with nothing assumed. This removes the hard-coded
`AFE_RREF_OHMS = 10000` from the |Z| inversion -- the captured curve implied an effective
series resistance nearer 19 k, which was biasing every absolute R and C. One reference
still works and falls back to the assumption, saying so.

**Anti-alias filter sizing** (computed from the measured 35.6 % THD, R = 1 k already in
series at the ADS1115 input, C from A0 to A1/AREF so it filters the DIFFERENTIAL signal):

    C        fc      fundamental   harmonic RMS   vs none
    1.0 uF   159 Hz     0.983          0.343       -22 %
    2.2 uF    72 Hz     0.924          0.234       -47 %
    3.3 uF    48 Hz     0.849          0.174       -60 %
    4.7 uF    34 Hz     0.749          0.129       -71 %

3.3 uF is the recommended compromise at a 30 Hz drive. Note this optimises for 30 Hz; a
higher drive frequency would want a smaller cap.

## Readout jitter: two real defects, fixed and measured (2026-09-06)

The "jumping mV" (operator saw 154/160/140 on a fixed 10 k) was NOT the
calibration capture -- that path was already sound: 7 repeats, `PreciseWindow`,
median, spread gate, monotonicity guard. Two other things caused it.

1. **Anchor snapping defeated the filter.** When a reading landed inside a
   reference's tolerance the code snapped to the anchor, called
   `precisionResetRHistory()`, and took the `exactAnchor ||` branch that
   bypassed the median+EMA entirely. Measured: fired in 11 of 22 readings, so
   the filter restarted every other cycle and never accumulated. Filtered ohms
   scattered 3.22 % while the raw millivolts they came from scattered 1.96 % --
   the filter was making the number worse. Fix: keep the quantisation, drop the
   history reset, seed only on the first reading. Snaps fell to ~13 %.

2. **The live readout showed unfiltered 200 ms measurements.** 1.8-2.0 % is the
   honest noise floor of that window on this board; nothing was faulty. Added
   `displaySmooth(idx, ch, raw)` (median-5 then EMA) for DISPLAY ONLY -- raw
   `vpp`/`z` still log and upload, since smoothing a stored measurement
   falsifies the dataset.

**Alpha is set by arithmetic, not taste.** An EMA averages ~1/alpha samples and
cuts noise by its square root. alpha 0.35 predicts 1.7x and measured 1.80->1.07 %.
alpha 0.15 predicts 2.58x and measured: vpp 1.605->0.648 %, z 2.596->1.083 %.
Both channels smoothed (DISP_MV, DISP_Z); a >25 % jump snaps instead of easing
so moving a probe does not look like a fault.

**Speed.** `precisionSelectGain()` costs ~87 ms at 30 Hz (56 conversions to span
2.5 cycles) and re-derived the same answer every cycle -- gain index sat at 4 for
22 consecutive readings. `precisionGainNeedsProbe()` now reuses a known-good
range unless it is unset, saturated, outside 8-75 % of full scale, calibration is
running, or every 16th reading. Measurement 512 -> 416 ms.

**Precision is not accuracy.** The 10 k mean wandered 9982 -> 9777 ohm (~2 %)
between sessions. That is the temperature drift; filtering cannot touch it. See
[[plantae-known-defects]].
