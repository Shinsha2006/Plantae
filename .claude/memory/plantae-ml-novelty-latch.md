---
name: plantae-ml-novelty-latch
description: "The novelty score ran to 117 sigma and froze learning forever — the collapsed-variance latch, why the obvious culprit was innocent, and the fix that was verified by simulation."
metadata: 
  node_type: memory
  type: project
  originSessionId: 4b35c095-5f61-42e7-a85a-ab6fbf340d93
  modified: 2026-09-09T14:46:22.423Z
---

Found 2026-09-09 in live Supabase telemetry, after Tier 0 put `diagnosis` on the dashboard
and made it visible. See [[plantae-fleet-and-diurnal]].

## The symptom, straight from the data

```
ml_samples   691 -> 691 -> 691 ...        frozen for 3 solid hours
novelty      82.05 -> 83.0 -> 108.7 -> 116.88    monotonic, never recovers
diagnosis    "unusual", 59.4 % confidence
```

A novelty of 117 sigma is not a measurement. `baseline_samples` reached 5649 while
`ml_samples` stayed at 691, which pins the moment learning stopped.

## The mechanism

`mlObserve()` set `learn = !(worstZ > ML_FREEZE_Z)` for the **whole vector**. The freeze was
meant to stop a slow failure becoming the new normal. But the statistics are the only thing
that could bring a z-score back down, so once frozen they could never adapt: **a one-way
latch**. It is self-sustaining the moment it is entered.

What *enters* it is a **collapsed variance**: a sd learned over a stretch where the feature
barely moved, followed by a regime change. On this device the likely trigger is `FEAT_LOG_R`
learning while the probe sat on a stable reference — anchor snapping makes the value literally
constant, see [[plantae-drift-correction]] — and then a plant being attached, stepping 33 k to
53 k. Divide a real 0.2 change by a sd of 4e-05 and you get thousands of sigma.

## I was wrong about the cause first, and the simulation is what caught it

I reported `FEAT_DIURNAL` (`cos(2*pi*h/24)`) as the culprit: it sweeps its whole range daily,
so scoring it looked like it would report "unusual" because time passed. **Simulating it showed
that is false** — its sd grows with the learning window, so its z self-corrects and sits around
1.7 indefinitely. It never latches. Do not accept a plausible mechanism for this class of bug
without running it.

Dropping diurnal from *scoring* is still right on principle (time of day is a covariate, not an
anomaly) but it was **not** what broke.

## The fix, and its verification

Three changes, all in `mlObserve()`:

1. **Per-feature freeze**, not global — one bad feature no longer stops the others learning.
2. **A slow lane instead of a stop**: an anomalous feature still folds in 1 sample in
   `ML_SLOW_LANE` (20), so a genuine regime change is followed eventually.
3. **`ML_MAX_Z` 12.0 clamp** on each feature's contribution, so no collapsed variance can
   dominate without bound. `z_raw` is published unclamped for diagnosis.

Plus `mlFeaturesJson()` on the node-detail endpoint (name/scored/valid/n/skips/value/mean/sd/
z/z_raw/clamped) and compact `ml_worst` + `ml_worst_z` everywhere including the cloud `extra`.
**The aggregate alone was undiagnosable** — that is why the first hypothesis was a guess.

**A bug in the fix, caught by simulating it:** the slow lane was first keyed on `s.n`. While a
feature is stalled `s.n` does not advance, so `s.n % 20` is a constant — and a non-zero
remainder means it never learns again. The same latch in a new costume. It now counts `skips`,
which always advances.

Verified on identical data (an early version reseeded between runs and compared two different
streams — a real flaw, worth watching for):

| | old | new |
|---|---|---|
| peak score | 6644 | **12.0** (clamped) |
| learned | 690 / 8000 | **8000 / 8000** |
| final sd | 3.92e-05 (frozen) | **4.36e-02** (relearned) |
| back under 3 sigma | only after the baseline EMA caught up, ~5 h | **23 min** |

The old run latching at n=689 against the field's 691 is what confirms the scenario is the
right one.

## The other half: sweep features observed at reading rate

Found on 2026-09-09 through the new `/ml` endpoint, which is the whole point of having built
it. `FEAT_PHASE` read exactly **150.7409 for n = 101 consecutive samples with sd = 0**.

`log_c`, `dispersion` and `phase` all come from the **dispersion sweep**, which runs every
`cfgSweepMinutes` (10 min). `mlObserve()` runs on every reading (~2.6 s). So one real
measurement was folded into Welford about **230 times**: the variance collapses to zero and a
single sweep is weighted like a whole afternoon of evidence. This is the same
collapsed-variance hazard as the latch, arriving by a different road.

Fixed with `FEATURE_FROM_SWEEP[]` plus a `featFresh[][]` gate: a sweep feature is learned only
when its value has actually changed. Keyed on the **value**, not on `tissueAtMs` - that
timestamp is set by `extractTissueRC()` while the phase is set by `runDispersionSweep()`, and
the two diverge whenever the RC fit fails.

`featValid` still governs reporting and scoring, so a diagnosis does not flicker between
sweeps; only learning is gated.

Verified on hardware after 89 observations:

| feature | rate | n |
|---|---|---|
| log_r, diurnal | per reading | 88, 89 |
| log_c, dispersion, phase | per sweep | **1** |

Sweep features now need ~40 sweeps (about 7 h) to become scoreable. That is honest: a
distribution cannot be learned faster than it is sampled.

## The phase value itself was also wrong

150.74 deg is not physical here. At 30 Hz, through tissue, measured against the fixture's own
phase at the same frequency, the difference is small - a couple of degrees. Beyond +/-90 the
load would have to be more reactive than resistive, which neither the tissue nor this front
end can be at this frequency, so it means a stale or wrong fixture reference.

`TISSUE_PHASE_MAX_DEG` (90) now refuses such a value to NAN and counts it
(`phase_rejected`, `phase_last_rejected_deg` on `/ml`), rather than publishing a number that
gets learned, scored and charted. After a clean boot the same channel reads **0.906 deg** with
zero rejections - so the 150.74 came from stale fixture state, not from the tissue.
