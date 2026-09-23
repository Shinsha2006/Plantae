---
name: plantae-instrument-stability
description: Measured from 8 days of logged data - sigma_r is ~0.61 % not 1.72 %, and the instrument itself drifts ~1.8 % an hour on a dead load.
metadata:
  type: project
---

11 Sep 2026, device `PLT-441BF6FF3ACC` node 0, from 100,872 logged readings
over 8 days. No hardware needed - all of it from `telemetry_settled`.
Written up in `docs/instrument-stability.md`.

**Method.** The week contains resistor swaps, a drive dropout and reflashes
(z ranges 330 ohm to 386 kohm), so days are the wrong unit. Cut the stream
into constant-load segments: break wherever consecutive readings differ by
>0.021 in log10 (~5 %). Keep segments of >=200 readings over >=15 min.

**Result** - 11 segments, 262 minutes, loads 10.1 k to 93.6 k, `interp` only:

| timescale | median |
|---|---|
| CV within a minute (sigma_r) | **0.608 %** (IQR 0.532-0.848) |
| CV minute to minute | **0.593 %** |
| peak-to-peak over a segment | **1.81 %** |

Longest run agrees: 1,720 readings, 84 min, ~10.3 kohm, within-minute
0.595 %, whole-run 0.890 %, peak-to-peak 2.64 %.

**sigma_r is ~0.61 %, not the ledger's 1.72 %** - conservative by ~3x. This
does NOT change the plant count: the power table already showed sampling rate
barely moves the answer (1/day 4.370 %, 500/day 4.001 %) because sigma_d and
sigma_u dominate and sigma_r averages away. Improving the smallest term does
not rescue a design limited by the largest.

**The important number is the drift.** ~1.8 % peak-to-peak within an
undisturbed hour ON A FIXED RESISTOR, no plant involved. The ledger assumes
sigma_d = 4 % for a plant's day-to-day variation, so a large share of that may
be instrument. Consequences: the reference-channel drift correction is worth
more than assumed, and **Phase 0 must run with the reference channel active or
it will measure the instrument and call it biology.** See
[[plantae-drift-correction]] and [[plantae-experiment-design]].

**Anchor-snap artifact.** 16,027 of 100,872 rows (15.88 %) resolve by
`anchor`, with only 632 distinct values, and **7,513 report a value exactly
equal to `calibration_reference_ohms`**. Worst case `impedance_z = 100000.0`
exactly, 6,651 times over four days, while `raw_vpp_mv` on those same rows had
sd 15.7 mV. Also 1000.0 x404 and 330.0 x41. The resolver is behaving as
designed and `resolve_method` records it honestly - but it is quantisation,
not precision, and it biases variance estimates toward zero.
`docs/phase0_analysis.py` now filters `resolve_method = 'interp'`.
Aggregate effect is modest (median hourly CV 6.418 % -> 5.948 %) because the
median hour is only 1.33 % anchor rows; the damage is concentrated.

**Traps hit while doing this.** The segment id is a running count over a LIVE
table - re-running the query renumbered every segment, so `seg = 4424` pointed
somewhere else minutes later. Select segments by properties, never by id. A
hand-picked time window also caught 12 rows from the next segment and inflated
whole-run CV from 0.89 % to 7.59 %.

**Caveats to repeat whenever quoting these.** Selection effect: a segment is
by construction a stretch with no >5 % jump, so this is "can hold 0.6 % for an
hour", not "always does". Resistors, not plants - sigma_u and sigma_slope
remain unmeasured. One device, one node. And the naive whole-week query
returns a median hourly CV of **6.4 %**, dominated by real load changes.
