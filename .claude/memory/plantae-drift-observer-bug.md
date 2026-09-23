---
name: plantae-drift-observer-bug
description: A drift corrector that learned from post-sweep disturbed readings fabricated a +16.3% gain error — the gating rules that stop it recurring.
metadata: 
  node_type: memory
  type: feedback
  originSessionId: 4b35c095-5f61-42e7-a85a-ab6fbf340d93
  modified: 2026-09-06T17:43:13.269Z
---

I built the reference-channel drift correction (see [[plantae-drift-correction]]) and it fabricated a **+16.3% correction** out of nothing, then applied it to every non-reference node. Caught on 2026-09-07 only because a resistor was swapped and the ratio guard started reporting `drift_rejected: true` while `drift_gain` sat at 1.16296 after 44 updates.

**Why:** `driftObserveReference()` accepted every reading on the reference node, including ones taken immediately after a dispersion sweep. The sweep leaves the channel unsettled — the minute containing one measured **16.9% scatter against ~0.3% either side**. Those disturbed readings sat comfortably inside the 0.75–1.35 acceptance band, so the EMA walked the gain away over 44 updates and never tripped a guard.

**The lesson, which generalises past this project:** an estimator that silently learns is more dangerous than no estimator, because it is *confidently* wrong and its output looks plausible. A wide sanity band does not protect it — 16% passed a ±25/35% band easily. Correctness has to come from refusing bad *inputs*, not from bounding bad outputs.

**Gating now enforced** (`DRIFT_SETTLE_MS 8000`, `DRIFT_MIN_QUALITY 90.0f`):
- `driftMarkDisturbed()` is called at all 12 sites that end a hardware-disturbing operation — every sweep, fixture capture, calibration, node-detection probe, and **channel change** (the coupling network has just been re-energised).
- Observations are refused until `DRIFT_SETTLE_MS` past the last disturbance, and refused unless `quality_pct >= 90`.

**Related unfixed defect:** the post-sweep disturbance itself is still real. Readings right after a sweep are garbage and still get logged and uploaded. They should be discarded or the channel given settle time.

**Sensitivity finding from the same session, worth keeping:** near the top of the divider the instrument loses resolution badly. Calibration gives ~0.0021 mV/Ω around 47 kΩ, so a **6% gain drift (481 → 450 mV) moved a 47 kΩ reading to 40 kΩ — a 14% error**. Verified against the user's own screen recording (40.006 kΩ, 453.757 mV). Low-impedance specimens are inherently more precise; anything near 47 k and above amplifies drift 2–3×. This is why a permanently-connected reference resistor on a spare node is a *prerequisite*, not a nicety — without it both the calibration curve and the fixture go stale within hours.
