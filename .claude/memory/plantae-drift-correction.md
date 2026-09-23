---
name: plantae-drift-correction
description: "Why Plantae's 3% session-to-session drift is an instrument problem, not a temperature-compensation one, and how the reference-channel gain correction fixes it."
metadata: 
  node_type: memory
  type: project
  originSessionId: 4b35c095-5f61-42e7-a85a-ab6fbf340d93
  modified: 2026-09-06T14:32:46.834Z
---

Measured on a fixed 10 kΩ on probe 1, across sessions on 2026-09-06: **9982 Ω → 9777 → 10100 → ~10050**, about ±3%. Within one session the scatter is 0.55% (333 ms window) to 0.97% (200 ms). **The instrument is ~6× more repeatable than it is stable**, and 3% is the same size as the disease signal it is meant to detect. Averaging cannot help — it averages a moving baseline.

Within a *single* session the wander is small: a 5-minute log moved only +0.32%. So the drift is concentrated across reboots / long gaps, not a continuous ramp.

**The trap I fell into first:** I ranked "fit the NTC" as the #1 drift fix. That was wrong, and the code says why. `temperatureCompensate()` applies `tempCoeffPerC = +2%/°C`, which is the tempco of plant **sap** — it corrects the specimen's physiology. The 3% drift was measured on a **metal-film resistor**, which has no sap. Fitting the NTC would not have fixed it. Two different corrections that both say "temperature":
- `tempCoeffPerC` → corrects the **plant**
- reference-channel gain → corrects the **instrument**

**The fix (implemented, in `Plantae.ino`):** everything the resistor is measured *through* is shared by all channels — excitation amplitude, AD620 gain, LM358 stage, ADS1115 reference — so front-end drift is **multiplicative and common**. Wire a known resistor to a spare node, declare it the reference, baseline its Vpp, and `driftGain = baselineVpp / measuredVpp` divides the error back out of every other channel. Cause-agnostic: works for thermal, supply, and ageing alike.

Key invariants, each of which is a bug if violated:
- The reference node is **never corrected by itself** — it is the ruler; correcting it would make the loop circular and gain would converge to 1 while the instrument kept drifting.
- The baseline **must be captured at the same window** as the live loop (`driftRefBaseWindowMs`), because the gain is a *ratio*. Correction is refused when the speed setting changes — the UI asks for a re-baseline. (I have *not* isolated how large the window-dependent bias actually is; the guard is on principle, not a measured number.)
- The baseline **persists to NVS** (`refn`/`refo`/`refb`/`refw`). Session-to-session drift is the failure being corrected, so a baseline that reset on boot would miss the larger error.
- Ratios outside 0.75–1.35 are refused (`driftRefRejected`) — that band means the reference came unplugged, not that the gain moved.
- The reference must be within `numActivePlants`, or the acquisition loop never visits it and gain sits at 1 while claiming to correct.

**Accuracy floor is now the reference resistor.** A 5% carbon film drifts ~250 ppm/°C = 0.25% over 10 °C. A 0.1% metal film (25 ppm) lowers that tenfold — this is the single highest-value component purchase in the build. See [[plantae-measurement-physics]] and the buy list in [[plantae-known-defects]].

Costs one channel until the mux exists, where CH60–63 are already reserved for exactly this.

## Calibration staleness, measured 2026-09-07

The **live reading comes from the precision calibration curve**, not the Cm fixture — an important distinction I got wrong for a while, fixing the fixture while the user's on-screen number stayed wrong.

A curve captured in an earlier session had drifted so far it read **10k as 6,008 Ω (−40%)** and snapped 100k onto its stale 68k anchor. Parts of it were never valid: 1 kΩ had been captured at *lower* mV than 330 Ω (non-monotonic — the firmware had already flagged those points unusable).

Recaptured 10k/22k/47k/68k/100k back-to-back in one sitting (157.9 / 360.0 / 452.8 / 494.5 / 523.4 mV, all usable, monotonic). Capture spread improves sharply with signal size: **8.9% at 10k, 0.28% at 100k**.

**Independent test** at 32 kΩ (10k+22k in series, a value the curve had never seen): reads **29,064 Ω, −9.17%, scatter 0.45%**. The decomposition is the useful part — the curve predicts 409.3 mV for 32k and measured 393.9, i.e. only **−3.8% in millivolts**. Between the 22k and 47k anchors the curve is steep enough to **amplify a voltage error into a resistance error by ~2.4×**. Always quote which one you mean.

Residual accuracy is limited by two things firmware cannot fix: drift accumulating over the ~10 minutes of hand-swapping five references, and 5% resistor tolerance (32k ±5% is 30.4–33.6k). Both need the reference channel and 0.1% metal-film references.

**Out-of-range guard verified:** a 1 kΩ (107.9 mV, below the 10k floor at 157.9 mV) returns `z = -3.0`, the "cannot resolve" code, and the UI shows an em dash. It does not extrapolate — which is what stops a detached probe from feeding a confident wrong value into anomaly scoring.

## Recalibration and instrument floor, 2026-09-09

**Frequency had been changed to 100 Hz** while the stored curve was captured at 30 Hz — a curve belongs to its frequency, so it was stale *and* mismatched. Reverted to 30 Hz (the firmware's own note records 30 Hz giving twice the repeatability of 100 Hz here). Device DHCP had also moved from .66 to **192.168.0.64**.

**The instrument has a hard low-end floor at ~4.7 kΩ, discovered by the firmware refusing points.** 680 Ω → 93.72 mV, 1 kΩ → 90.17, 1.5 kΩ → 93.03, 2.2 kΩ → 92.81 — a 3.2× resistance range landing inside a 3.5 mV window against ~1 mV uncertainty, and not monotonic. That ~90 mV is not signal, it is the front end's **AC floor** (amplifier noise, coupling residue, common-mode). `measureOffsetBaseline()` removes the DC offset; nothing subtracts the AC floor from Vpp. The `indistinguishable` guard rejected each one with the arithmetic spelled out — good error design worth keeping.

4.7 kΩ reads 84.55 mV ±1.82 (below the floor cluster, i.e. **non-monotonic across 2.2k→4.7k**) but is 4σ clear of it and reproducible, so it is kept as the bottom anchor. Consequence to remember: a genuine 1–2 kΩ load resolves to ~5–6 kΩ instead of being refused.

**Curve (7 points, 30 Hz, 333 ms window):** 4.7k→85.225, 10k→145.689, 22k→344.449, 33k→415.871, 47k→466.086, 68k→512.847, 100k→536.828 mV. Capture spread falls with signal size: 5.3% at 10k → 0.6% at 47k.

**Drift confirmed again:** the same 10 kΩ read 157.936 mV two days earlier vs 145.689 now — **−7.8% in 48 hours**.

**Two genuinely independent tests** (18k and 39k are NOT on the firmware ladder so cannot have been captured):
- 18 kΩ → 17,588.6 Ω, **−2.29%**, scatter 0.33%
- 39 kΩ → 38,549.3 Ω, **−1.16%**, scatter 1.53%

Versus −9.17% at 32k on the previous curve: **~4× better**. Both errors negative → a systematic ≈−1.7% bias consistent with drift during the ~8-minute session; the 1.1 pp difference between them is within 5% resistor tolerance.

**The scatter difference is predicted exactly by curve slope**, and is the clearest demonstration of the amplification effect: at 18k the local slope is 0.0166 mV/Ω, at 39k it is 0.0036 — a ratio of 4.6, and the scatter ratio is 1.53/0.33 = 4.6. Accuracy is worst where the curve is flattest.

**We are now at the reference-tolerance floor.** −2.29% on a 5% resistor (true value 17.1–18.9 k) cannot be distinguished from a perfect instrument. Further gains need the reference channel (kills the systematic drift) and 0.1% metal films (lowers the floor) — not firmware.

A single +3.15% excursion appeared in the 39k run: still the unfixed post-sweep disturbance.

## Anchor snapping, and the final characterisation — 2026-09-09

**The reference lock was quietly replacing measurements with calibration values.** On a 33 kΩ reference, **17 of 46 readings (37%) resolved by `anchor` rather than measurement** — `raw_z` came back as exactly `33000.0` every time. The snap window is ±0.75% of the anchor voltage while Vpp noise is ~1%, so readings drift in and out of it at random.

It was also **flattering the numbers**: apparent error `−1.02%` including snaps versus `−1.59%` measured. About 0.6 points of accuracy that was not real.

Harmless on a known resistor — a connected 10 k *should* read 10 k. **Harmful on a plant**: tissue sitting near any calibration point has a third of its readings quantised onto that point, flattening exactly the small slow variation the instrument exists to detect.

Now a persisted setting, `cfgAnchorSnap` (`/config?anchor_snap=0|1`, NVS key `snap`, **defaults ON** so upgrades change nothing). Config → Measurement → "Reference lock". Only the **main** lock is gated; the two fallback paths (ambiguous inverse map, too few calibration points) still fire, because disabling those would make the device refuse rather than answer — losing a safety net without gaining honesty. `resolve_method` (`anchor`/`interp`/`model`/`reject`) is now published in `/data` so a substituted value is distinguishable from a measured one.

**Final characterisation, 45 readings, lock OFF, 30 Hz, 333 ms window, on the 33 k:**

| | value |
|---|---|
| raw z | 32,476 Ω · **−1.59%** · sd **1.82%** |
| display z | 32,475 Ω · sd **1.33%** (EMA earning its place) |
| vpp | 412.93 mV · sd **0.74%** |
| quality | 97.9% (min 95.0) |
| resolve | `interp` × 45, zero snaps |

**The amplification model is confirmed:** voltage scatter 0.74% → resistance scatter 1.82%, a ratio of **2.46×**. From the local slope between the 22 k and 47 k anchors, theory predicts **2.57×**. The error budget is now understood rather than guessed — the noise is *voltage* noise, geometrically magnified by position on the curve.

The −1.59% is **drift since calibration** (33 k is itself a calibration point, captured ~2.5 h earlier), roughly 1%/hour. Not curve error.

**Operating procedure that follows:** recalibrate the morning of anything that matters, leave the reference lock OFF for plants, and quote **±2%** — a figure the working now supports. The remaining lever is unchanged: a permanently-connected reference resistor (CD74HC4067 ordered) removes the drift term, which is the largest single error.

**Device address moved to 192.168.0.64** (DHCP, was .66). It also silently ran at **100 Hz** for a while, which invalidates a 30 Hz curve — check `freq_hz` before trusting any calibration.
