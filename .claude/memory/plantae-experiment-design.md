---
name: plantae-experiment-design
description: #12 done on simulated data -- how many plants, which design, and why the naive analysis is wrong 86% of the time.
metadata:
  type: project
---

Built 2026-09-10 with simulated data, before any treated plant exists. Code in
the session scratchpad: `lmm.py` (random-intercept REML, numpy only -- no scipy
or statsmodels on this machine), `validate12.py`, `power12b.py`, `sens12.py`.

## Why the naive analysis cannot be used

Treatment is assigned **per plant**, so the effective sample size is PLANTS, not
readings. Measured false-positive rate when the treatment does nothing:

| plants | readings each | mixed model | naive per-reading |
|---|---|---|---|
| 4 | 5 | 5.3 % | 52.1 % |
| 4 | 60 | 4.5 % | **86.0 %** |
| 20 | 60 | 5.5 % | 81.1 % |

More readings make the naive test WORSE. They sharpen each plant's own mean
while adding nothing about plants in general, and the naive test mistakes that
precision for evidence. Same error as the pooled F-test in
[[plantae-warmup-and-window]] -- decide the unit of analysis first.

The fitter was validated before use: on 40x40 data it recovers beta, sigma_u
and sigma_e with bias under 1.5 % of truth, and it agrees with an exact
per-plant t-test in 98.5 % of simulated experiments.

## The design finding

**Before/after beats between-plants by roughly a factor of five in plant count.**
Power to see a 15 % impedance change, 7 days x 20 readings/day:

| plants | between-plants | before/after |
|---|---|---|
| 6 | 7.0 % | **93.6 %** |
| 8 | 12.3 % | 99.8 % |
| 40 | 63.5 % | 100 % |

Between-plants has to fight sigma_u (plants differ ~20 % in baseline). In a
before/after design each plant is its own control and sigma_u cancels.

**More readings per day buy almost nothing.** The SD of a plant-day mean is
floored by day-to-day variation: 1 reading/day gives 4.37 %, 500 readings/day
gives 4.001 %, against a 4.00 % floor. Sampling faster is not a substitute for
more plants or more days.

## What it depends on -- and the pilot that would settle it

Only **sigma_r = 1.72 %** is measured (pooled within-block, 33 k, 2026-09-10).
`sigma_d` (day-to-day) and `sigma_slope` (per-plant drift) are ASSUMED, and
`sigma_slope` decides the answer, because it is the one thing before/after
cannot remove. Power at 8 plants, 15 % effect:

| per-plant drift | 2 % | 5 % | 10 % | 20 % |
|---|---|---|---|---|
| power | 100 % | 99.8 % | 85.1 % | 37.7 % |

**Recommendation: 8-12 plants, before/after, 7 days each side.** Robust for
drift up to ~10 %; needs 16+ if drift is really 20 %.

**Do the pilot first.** A few plants logging for two weeks with NO treatment
measures sigma_d and sigma_slope directly and collapses the whole uncertainty.
It costs only time, and it is the single highest-value experiment available
right now.

Smallest effect detectable at 80 % power, before/after, 7+7 days:

| plants | drift 5 % | drift 10 % | drift 20 % |
|---|---|---|---|
| 6 | 12.2 % | 20.3 % | 38.6 % |
| 8 | 8.4 % | 14.5 % | 26.5 % |
| 16 | 5.2 % | 8.2 % | 14.9 % |

## Two corrections made along the way

1. The first before/after simulation gave 98-100 % power everywhere. That was
   an artefact: plants had perfectly stable baselines, so the contrast
   cancelled everything. Adding per-plant drift fixed it. **A power result
   that looks too good is a bug report about the simulation.**
2. The LMM's t-test for the difference-in-differences was conservative (1.5 %
   against a nominal 5 %) because a within-plant contrast was tested on
   between-plant df. Rather than argue about degrees of freedom, both designs
   now reduce each plant to ONE number and run a two-sample t on those --
   exact by construction. At 4 plants it is still conservative (2.5 %), which
   is the known behaviour of Welch's t at df ~ 2.
