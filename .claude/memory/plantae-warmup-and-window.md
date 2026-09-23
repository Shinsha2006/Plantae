---
name: plantae-warmup-and-window
description: Measured -- the instrument needs ~10 min warm-up before readings are repeatable, and that dominates the mains-coherent window effect.
metadata:
  type: project
---

Measured 2026-09-10 on a 33 k 5 % resistor, 60 readings per run, gain_index
pinned at 3 throughout, `/live` polled and de-duplicated on `sequence`.

| run | window | uptime at start | vpp sd | z sd |
|-----|--------|-----------------|--------|------|
| 1 | 333 ms | 2155 s | 0.999 % | 2.639 % |
| 2 | 300 ms |  189 s | 1.364 % | 3.689 % |
| 3 | 300 ms |  378 s | 0.855 % | 2.234 % |

## Warm-up dominates everything

Runs 2 and 3 differ ONLY in how long the board had been powered. Scatter fell
**37 %** (vpp) and **40 %** (z), F(59,59)=2.60, **p = 0.0003**. Nothing about
the measurement changed -- only the clock.

**Operational consequence: readings taken in the first ~10 minutes after power
-up are not trustworthy**, and the firmware currently gives no sign of this.
Worth a warm-up state that withholds publication, or at least flags it. This
matters for any demo where the board is switched on in front of an audience.

## The mains-coherent window (#11) is NOT proven to help

Run 1 (333 ms, settled) vs run 3 (300 ms, settled-ish): scatter ~15 % lower at
300 ms, but F(59,59)=1.43, **p = 0.17** -- inside the noise at n=60. The
theory (whole cycles of drive AND 50 AND 60 Hz) is sound; the benefit is simply
smaller than the run-to-run spread, and the uptimes were not matched (2155 s vs
378 s), so even the 15 % is not clean.

**Keep the snap anyway** -- see the interleaved result below. To re-run it: `/config?window=333&snap=0` now
restores the incoherent control (deliberately not persisted; the next boot
snaps it back), so an INTERLEAVED A/B/A/B at matched uptime is possible.
Interleaving is required -- time-separated blocks confounded the first attempt.

## A method error worth not repeating

Run 2 looked like "the coherent window made things 37 % WORSE (p=0.024)". The
warm-up confound was suspected, then dismissed after fitting a line to vpp
against time and finding r2 = 0.000, slope +0.1 mV/min.

**That was the wrong test.** A settling instrument shows elevated VARIANCE,
not necessarily a monotonic trend inside a 90-second block. The trend test
cannot see it. What exposed it was simply repeating run 2 later -- the control
that costs 90 seconds. Repeat the measurement before theorising about it.

## Gain drift, again

Mean vpp across the session: 428.8 -> 422.9 -> 418.7 mV, **-2.4 % between the
last two runs, -6.2 % overall**, on a fixed resistor. Same order as the 7.17 %
already recorded in [[plantae-known-defects]]. This is far larger than any
window effect and is the strongest argument for the reference channel --
see [[plantae-drift-correction]].

## The interleaved test (2026-09-10, definitive)

Run after the confounded first attempt. 10 cycles of **A,B,B,A** blocks, 25
readings kept per block (3 discarded after each window change), 1000 readings
total, uptime 1249 s -> 2678 s, `gain_index` pinned at 3 throughout.
`/config?window=333&snap=0` supplied the incoherent control.

ABBA ordering makes the mean *time* of the A blocks equal the mean time of the
B blocks inside every cycle, so drift cannot masquerade as a condition effect.
It worked: mean A vs mean B differed by **+0.02 % (vpp)** and **+0.03 % (z)**.

**Result: B (300 ms, coherent) has ~10-14 % lower scatter, but it is NOT
statistically significant.**

| test | vpp | z |
|---|---|---|
| Welch t on log(block sd) | -10.2 %, CI [-6.6, +24.3], p=0.21 | -13.5 %, CI [-8.0, +30.7], p=0.19 |
| paired by cycle (n=10)   | -10.2 %, p=0.20, 5/10 cycles | -13.5 %, p=0.16, 8/10 cycles |
| median block sd          | -7.9 % | -14.8 % |
| Mann-Whitney on block sds| p=0.28 | p=0.14 |

### The pooled F-test was WRONG and must not be quoted

Pooling all 500 readings per arm gave F(480,480), **p = 1e-06**, and an interim
report went out saying so. That is **pseudoreplication**: readings inside one
block share that block's conditions (the mains that minute, board temperature,
whatever was switched on in the room), so 500 readings are not 500 independent
draws. The independent unit is the **block** -- 20 per arm. Every test that
respects the block structure lands at p = 0.14-0.28.

Tell: RMS block sd improved 16-20 % while MEDIAN block sd improved only
8-15 %. When the pooled statistic beats the typical block by that much, a
minority of high-scatter blocks is carrying the result. Cycle 10 held the worst
block in BOTH arms (A sd=7.02 mV, B sd=4.31 mV) -- something in the room, not
the window.

### What to actually claim

- **Keep the coherent window.** It is free, every estimate points the same way,
  and it is also **51 ms faster** per measurement (640 -> 589 ms mean
  `measure_duration_ms`).
- **Do not claim a proven improvement.** The honest line is "~10-14 % lower
  scatter, 95 % CI spans zero at n=10 cycles".
- Reaching p<0.05 would need roughly **22-25 cycles**; 80 % power needs ~36
  (about 90 min of logging). It would not change the engineering decision.

**Method note for next time:** decide the unit of analysis BEFORE computing a
p-value. Blocked designs need block-level statistics, and a p-value of 1e-06
from n=1000 correlated readings is a red flag, not a triumph.
