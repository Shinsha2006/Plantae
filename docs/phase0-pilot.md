# Phase 0 pilot — protocol and current status

Started 12 September 2026. Device `PLT-441BF6FF3ACC`.

Phase 0 measures the three variances the trial design assumes. It is the
cheapest experiment in the project and it gates every expensive one after it,
because `sigma_slope` decides whether a before/after design works at all.

There is a hardware limit that changes what this pilot can deliver, and it is
stated up front rather than discovered on day 14.

## What the device can actually do

`MAX_PLANTS` is 4. On this OPI build the channels are:

| node | GPIO | state |
|---|---|---|
| 1 | 18 | **wired**, currently the only configured channel |
| 2 | 10 | not wired |
| 3 | 11 | not wired |
| 4 | 12 | not wired |

`ref_node` is `-1`: **there is no reference channel assigned**, `drift_active`
is false and `drift_updates` is 0. A reference channel needs its own physical
channel — it is a resistor the instrument re-measures to separate its own gain
drift from the plant.

So, plainly:

- A reference channel **cannot be active until a second channel is wired.**
- With 4 channels, one spent on the reference leaves **3 plant channels**.
- The design calls for 8–12 plants. The estimator in
  `phase0_analysis.py --validate` treats anything under 8 plants as out of
  scope, and measured `sigma_slope` at **−20 % bias with 4 plants**.

**`sigma_u` and `sigma_slope` will not come out of a 3-plant pilot**, and those
are the two that gate the design. That needs more devices, not more days.

## Stage A — instrument baseline. Running now, needs no hardware.

This is worth doing first regardless, and it follows directly from
`instrument-stability.md`: the instrument drifts about **1.8 % peak-to-peak
within an undisturbed hour on a fixed resistor**, while the ledger assumes
`sigma_d = 4 %` for a plant's day-to-day variation. A large share of that
assumed biological variance may be the instrument.

Fourteen days of a **fixed 33 kΩ resistor and nothing else** settles it. Any
day-to-day movement is instrument by construction — there is no plant.

Result: an `instrument_sigma_d`, the floor under `sigma_d`. If it comes back
near 4 %, the assumed plant variance is mostly instrument and the reference
channel becomes essential rather than nice to have. If it comes back near
0.5 %, the plant really does move and the design assumption stands.

Conditions: leave the resistor connected, do not touch the probe, do not
recalibrate, do not reflash. Every disturbance shows up as a step and costs a
day of the run.

## Stage B — plants, with the reference channel active. Blocked on one wire.

1. Wire a **second 33 kΩ to GPIO 10** (node 2), positioned in the circuit
   exactly as GPIO 18's is. **Do not move the existing one** — GPIO 18 needs
   its own load, and the reference channel needs a resistor of its own. Two
   resistors, not one relocated.

   All channels share one sense input: every measurement is
   `ads.readADC_Differential_0_1()`, and nodes are multiplexed by which GPIO
   is *driven*. So each channel's resistor must sit between its own GPIO and
   the common sense node, with the sense node's return intact.

   Check it worked before going further: a correct 33 kΩ reads
   **~380-400 mV** driven Vpp on `/diag?node=<n>`, matching the 396.4 mV the
   stored calibration recorded for 33 kΩ. Anything near 90 mV means the
   resistor is not completing the divider.
2. Add the node in the portal, then:

```
curl -X POST "http://<device>/config?ref_node=1&ref_ohms=33000"
```

   `ref_node` is zero-based, so node 2 is `ref_node=1`. Changing it resets
   `driftRefBaseVpp`, `driftGain` and `driftUpdates` deliberately — the old
   baseline was the Vpp of a different resistor and keeping it would apply a
   wild correction to every plant.
3. Confirm `drift_active` goes true and `drift_updates` climbs.
4. Move the plants onto the remaining channels and restart the 14 days.

Do not start Stage B until `drift_active` is true. A pilot run without the
reference channel measures the instrument and calls it biology.

## Logging cadence — changed for this run

The live push was a **compile-time** 2 s constant, producing ~1,187 rows/hour.
Over 14 days that is ~399,000 rows, taking `telemetry_logs` from 137 MB past
the **500 MB Supabase free-tier ceiling**. The pilot would have died around
day 10, and the only symptom would have been uploads beginning to fail.

The interval is now a runtime setting, NVS-persisted. **Both** upload paths
have to be slowed: setting only `push_int` changed nothing measurable, because
the store-and-forward journal was still appending every 5 s and draining
continuously. Measured after setting `push_int` alone: 38 rows in 5 minutes,
essentially unchanged.

```
curl -X POST "http://<device>/save_settings?push_int=60&log_int=60"   # pilot
curl -X POST "http://<device>/save_settings?push_int=2&log_int=5"     # bench
```

Measured after both: **1.8 rows/min**, projecting **36,288 rows over 14 days**,
roughly 32 MB. Against 137 MB already stored and a 500 MB ceiling, that is
comfortable. The analysis works on per-minute means so nothing is lost, and
the device portal still updates live — it reads the device directly and only
the cloud push slows.

## Day 14

```
copy (
  select device_id, node_index, measured_at, impedance_z, impedance_z_comp25
    from public.telemetry_settled
   where measured_at >= now() - interval '14 days'
     and impedance_z is not null
     and resolve_method = 'interp'
   order by device_id, node_index, measured_at
) to stdout with csv header;
```

```
python docs/phase0_analysis.py readings.csv
```

`telemetry_settled` already excludes warm-up readings. `resolve_method =
'interp'` excludes anchor-snapped rows, which report an exact calibration
nominal and bias every variance estimate downward — see
`instrument-stability.md`.

The script refuses to give a design verdict below 10 days and says why.

## Things that will invalidate the run

- Reflashing. It reboots the device and restarts the warm-up window; the rows
  are flagged and dropped, but a reflash mid-run is also a good moment for
  something else to change.
- Recalibrating. The curve is the ruler. Changing it mid-run means the before
  and after are in different units.
- Touching the probe or the resistor.
- The drive dropping out. It has happened once; the watchdog now re-attaches
  after 120 rejected cycles, but check `telemetry_state` is `ok` when you walk
  past.
