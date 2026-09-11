# Instrument stability, measured from logged data

11 September 2026. Device `PLT-441BF6FF3ACC`, node 0.

Until now the protocol's variance ledger had exactly one measured entry,
`sigma_r = 1.72 %`, from a single bench session. By this date the device had
quietly accumulated **100,872 readings over 8 days** and nobody had looked at
them. This is what they say.

Nothing here needed hardware. It is all from `telemetry_settled`.

## Method

The week is not a clean stability run — it contains resistor swaps, plants,
disconnections, a drive dropout and several reflashes, with `impedance_z`
ranging from 330 Ω to 386 kΩ. Days are therefore the wrong unit.

Instead the stream is cut into **constant-load segments**: walking in time
order, a break is marked wherever consecutive readings differ by more than
0.021 in log10 (about 5 %). Segments of at least 200 readings spanning at
least 15 minutes are kept. Within each, three timescales are computed:

| timescale | what it estimates |
|---|---|
| within one minute | `sigma_r`, reading to reading |
| minute to minute | short-term instrument drift |
| peak-to-peak over the segment | total wander while undisturbed |

Only `resolve_method = 'interp'` rows are used. See the anchor section below
for why that matters.

## Result

**11 segments, 262 minutes, loads from 10.1 kΩ to 93.6 kΩ:**

| quantity | median | IQR |
|---|---|---|
| CV within a minute (`sigma_r`) | **0.608 %** | 0.532 – 0.848 % |
| CV minute to minute | **0.593 %** | |
| peak-to-peak drift over a segment | **1.81 %** | |

The longest single undisturbed run agrees: 1,720 readings over 84 minutes on
a ~10.3 kΩ load, no anchor rows, within-minute 0.595 %, minute-to-minute
0.655 %, whole-run 0.890 %, peak-to-peak 2.64 %.

## What this changes

**`sigma_r` is about 0.61 %, not 1.72 %.** The ledger figure is conservative
by roughly a factor of three, and is now backed by 262 minutes across eleven
runs and a decade of load rather than one session.

This does **not** meaningfully change the recommended plant count. The power
table already showed sampling rate barely moves the answer — 1 reading/day
gives 4.370 % and 500 readings/day gives 4.001 % — because `sigma_d` and
`sigma_u` dominate and `sigma_r` is averaged away. Improving the smallest
term in the stack does not rescue a design limited by the largest.

**The number that should change the thinking is the drift.** The instrument
wanders about **1.8 % peak-to-peak within an undisturbed run of tens of
minutes**, on a fixed resistor, with no plant involved. The ledger assumes
`sigma_d = 4 %` for day-to-day variation of a plant. An instrument that moves
1.8 % in an hour on a dead load puts a large fraction of that 4 % on the
instrument rather than the plant.

Two consequences:

- The reference-channel drift correction is worth more than assumed. It is
  the only mechanism that removes this term, and it is currently the
  difference between measuring a plant and measuring the afternoon.
- Phase 0 must be run with the reference channel active, or it will measure
  the instrument and call it biology.

## The anchor-snap artifact

While segmenting, 12 candidate runs appeared; one had a CV of **exactly
0.000 %** across 378 readings. That is not a measurement.

Across all 100,872 readings on node 0:

| resolve_method | rows | share | distinct values |
|---|---|---|---|
| `interp` | 83,415 | 82.66 % | 63,040 |
| `anchor` | 16,027 | 15.88 % | **632** |
| `model` | 52 | 0.05 % | 31 |

**7,513 of the anchor rows report a value exactly equal to
`calibration_reference_ohms`** — the stored nominal of the nearest
calibration point. The worst case: `impedance_z = 100000.0` exactly, **6,651
times over four days**, while `raw_vpp_mv` across those same rows had a
standard deviation of **15.7 mV**. Also `1000.0` exactly 404 times, and
`330.0` exactly 41 times.

This is the snap-to-anchor resolver behaving as designed, and `resolve_method`
records it honestly. The problem is downstream: anyone plotting `impedance_z`
sees a flat line on a round number and reads it as extraordinary precision,
and any variance estimate over those stretches is biased toward zero. It is
quantisation wearing the clothes of accuracy.

In aggregate the effect is smaller than it first looks — median hourly CV is
6.418 % with anchors and 5.948 % without, because the median hour is only
1.33 % anchor rows. The damage is concentrated in the stretches where snapping
dominated, which is exactly where a stability analysis would want to look.

`docs/phase0_analysis.py` now filters `resolve_method = 'interp'` for this
reason.

## Limits, stated plainly

- **Selection effect.** A segment is by construction a stretch with no >5 %
  jump, so these figures describe the instrument *when undisturbed*, not
  typical operating variance. The honest reading is "it can hold 0.6 % for an
  hour", not "it always does".
- **Resistors, not plants.** No biological variance is included. `sigma_u`
  and `sigma_slope` remain unmeasured and still require Phase 0.
- **One device, one node.** Everything here is `PLT-441BF6FF3ACC` node 0.
- Median hourly CV across the whole 8 days is 6.4 %, far above these segment
  figures. That is dominated by real load changes, not by instrument noise —
  but it is the number a naive query would return, which is worth knowing
  before anyone quotes it.

## Reproducing

Every figure above comes from SQL over `public.telemetry_settled`, the
change-point segmentation described in Method. Re-running it on new data is
one query; the segment ids are a running count over a live table and **are not
stable between runs**, so select segments by their properties, never by id.
