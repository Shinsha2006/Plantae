---
name: plantae-membrane-capacitance
description: "The four stacked reasons Plantae's cell-membrane capacitance always read null, what was fixed, and the two-resistor step only the user can do."
metadata: 
  node_type: memory
  type: project
  originSessionId: 4b35c095-5f61-42e7-a85a-ab6fbf340d93
  modified: 2026-09-06T14:56:26.096Z
---

`cm` and `phase` returned `null` forever. There was no single cause — **four independent blockages stacked**, and fixing any one alone would have changed nothing. Fixed 2026-09-06:

1. **Hardcoded null in the JSON.** Both `/data` and `/live` literally emitted `",\"cm\":null,\"phase\":null"`. Even a perfect extraction could never have reached the dashboard.
2. **Nothing published the result.** `extractTissueRC()` computed `tissueCnF[]`, but `p.membraneCapCm_nF` was only ever *assigned 0.0f* — no code path copied the extraction into the struct the JSON reads.
3. **The extraction was gated on the fixture.** `if (fixtureValid[sn]) extractTissueRC(...)` in `hardwareMeasurementTask`.
4. **The fixture could only be captured over serial.** `fix` / `fix2` were console verbs hardcoded to node 0, so in practice nobody ever ran them.

Now exposed as `/fixture_capture?node&slot=a|b&ohms=`, `/fixture_status?node=`, `/sweep_now?node=`, plus a card in the Calibration view.

**Why two resistors, not one.** The sweep measures Vpp, not impedance. Converting needs the instrument's own K(f) and Rs(f). One reference forces assuming `Rs = AFE_RREF_OHMS` (10 k), but a real captured curve implied an effective Rs nearer **19 k** — that error lands straight in every absolute |Z|, and from there in R and C. Two references make `1/V = (Rs/K)(1/R) + 1/K` a line through two known points, so both fall out exactly per frequency. The handler refuses references closer than 2× apart, because a shallow slope makes both wildly noise-sensitive.

**Validation on a bare 10 kΩ (fixture A only, not solved):** `tissue_r = 9395.8 Ω` ✓, but `cm = 35.76 nF` from magnitude vs `0.301 nF` from phase — **197% disagreement, R² 0.537**. That is the *correct* result: a resistor has no membrane, so C must come out as noise, and the quality gates correctly refuse it. Per-frequency |Z| came out 9416 / 9335 / 8845 / 9444 / 8541 where all five should read 10000 — that 6–15% scatter is exactly what the two-point solve exists to remove.

**Still needed (hardware, only the user can do):** connect a second resistor ≥2× different (10 k then 47 k), capture as B, then re-test.

**Honest limit to state at defence:** 30–200 Hz reaches only the bottom of the beta dispersion; full Cole–Cole needs kHz–MHz, which the ADS1115's 860 SPS ceiling forbids. What comes out is a first-order R and C, sound for **trending one plant against its own history**, not an absolute F/cm². The firmware comment already says this — do not overclaim it.

**Separate defect found while measuring:** the scheduled dispersion sweep (every `cfgSweepMinutes`, default 10) leaves the channel disturbed — the minute containing a sweep showed **z sd 16.9%** against ~0.3% either side, and produced the largest drift-correction excursion. Readings taken just after a sweep should be discarded or the channel given settle time. Not yet fixed. See [[plantae-drift-correction]].
