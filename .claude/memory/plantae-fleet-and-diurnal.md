---
name: plantae-fleet-and-diurnal
description: "Tier 0 — how fleet normalisation and the phase-validated diurnal window separate a sick plant from a hot afternoon, and the rules that keep both honest."
metadata: 
  node_type: memory
  type: project
  originSessionId: 4b35c095-5f61-42e7-a85a-ab6fbf340d93
  modified: 2026-09-09T09:57:07.646Z
---

Built 2026-09-09 ("do tier 0"). Neither needs any hardware. Both exist to attack the same
problem from opposite directions: **absolute impedance is the metric the instrument's own
drift and the weather damage most**, and every verdict in the system used to rest on it.

## Fleet normalisation (firmware, `fleetUpdate()`)

Every plant on the device shares one instrument, one excitation, one ambient temperature and
one afternoon. The **median** departure from baseline across plants is that shared cause;
subtracting it leaves what belongs to the plant alone. Verified on synthetic data: three
plants at +14.3 %, +3.7 % and a shared +4.1 % resolve to +9.8 % and **−0.4 %** — the second
plant reads as fine rather than mildly stressed.

Four rules, each of which is load-bearing:

- **Median, never mean.** With 3–4 contributors a mean lets one sick plant subtract a share
  of its own illness. That is the failure mode that matters most.
- **The reference resistor never votes.** It has no weather. Including it drags the common
  mode toward zero and leaves real environmental swing inside every plant's score.
- **A plant votes only with an established baseline (≥200 samples) and a reading newer than
  `FLEET_STALE_MS` (10 min).** A pulled probe must not vote with a stale number.
- **Below `FLEET_MIN_QUORUM` (3) everything publishes as null.** A fleet of one cannot tell a
  plant from the weather. See [[plantae-dashboard-fabrication]] — a zero here would read as
  "no shared movement", which is a different and false claim.

`MAX_PLANTS` is 4, so with a reference resistor fitted the quorum is exactly met and no more.
The mux expansion is what gives this headroom.

## Diurnal window (firmware, `updatePlantTrends()`)

Three defects in the original, all fixed:

1. **The boundary was the UTC day**, which at UTC+8 falls at 08:00 local and cuts the morning
   rise in half. Now local midnight, via `cfgTzOffsetMin` (NVS `tzmin`, default 480, settable
   in the device portal). Timestamps stay UTC everywhere else.
2. **min/max were taken on trust** — a 03:00 noise spike became "the day's maximum" and its
   amplitude was published as a rhythm. The local hour of each extreme is now recorded and a
   day is accepted only when the max is in 11:00–19:00 and the min in 22:00–08:00. Rejected
   days are counted and reported, never reported small.
3. **A partial day after a reboot** could pass the phase test while covering ten hours.
   `diurnalStartHour <= 1` is now also required.

Seven accepted days are kept (`diurnalAmpHist`, `diurnalTroughHist`), **persisted to NVS** —
the habit takes 3+ clean days, so a history that reset on reboot would mean the check never
fires on a field unit. The ratio is deliberately NOT restored: it describes the last completed
day, and after a reboot there is none.

New diagnosis `DX_RECOVERY_LOSS`, checked **before** the novelty gate, because a plant that
has stopped recovering overnight still reads ordinary in the afternoon — hiding it behind a
"healthy" verdict would defeat the point.

**Stated limitation, in the code:** the trough median includes the day just pushed and is only
7 long, so a *slow enough* ratchet drags the median with it and never trips. That case belongs
to the 2500-sample baseline; this number is for the fast one.

## What actually consumes it

`FEAT_LOG_R_FLEET` was **added alongside** `FEAT_LOG_R`, not in place of it — below quorum the
raw departure is all there is. `mlDiagnose` prefers the fleet figure when present.

**Finding worth remembering:** `p.anomalyScore = 100 - contactQuality`. It is measurement
trust only; `noveltyScore` and `plantDx` never reach it. So the biology has never been in
`anomaly_score`, on the device or in Supabase. Left as-is rather than silently redefining a
published column — the dashboard now reads `extra.diagnosis` instead.

Everything rides in the `telemetry_logs.extra` jsonb column, because `push_device_telemetry`
maps a fixed column list and **silently drops unmapped keys**. Adding a top-level field to the
cloud row without putting it inside `extra` is a no-op.
