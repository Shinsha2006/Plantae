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

## Stage A — instrument baseline. Needs no hardware, but is NOT running yet.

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

## Stage B — plants, with the reference channel active. Blocked on two things.

**Both blockers are hardware and both are deferred until the parts arrive
(decided 12 September 2026).** Neither is a fault; neither can be worked around
in firmware.

### Blocker 1 — GPIO 10 has no Rref

Each channel is a divider and needs **two** resistors in different positions:

```
  drive GPIO ──[ Rref 10 kΩ 1% ]──[ C 10 µF ]──┬── Probe A ── AD620 IN+
                                               │
                                             [ load ]
                                               │
                                        Probe B ── AD620 IN-
```

`Rref` sits **between the GPIO and Probe A** and is what carries excitation
into the channel. The load sits **after** Probe A. The firmware states the
value: `AFE_RREF_OHMS` is **10 kΩ, 1 % metal film**.

Do NOT take the value from the calibration fit. Fitting `V = K·R/(Rs+R)` to
the stored curve gives `K = 698.3 mV` and `Rs ≈ 25,117 Ω`, and that `Rs` is an
**effective** parameter absorbing the 330 kΩ bias loading, the AD620 gain and
the LM358 stage — not a physical resistor. An earlier version of this document
said to fit ~25 kΩ on the strength of that fit. That was wrong.

Measured on GPIO 10 with a load fitted but no Rref: `driven_vpp_mv 0.4659`,
`responds: false`, `noise_ratio_pct: 44.7`. The device's own verdict names the
missing part exactly:

> Excitation is not reaching the amplifier. Check Rref from the drive pin to
> Probe A, the 330k bias resistor on EACH AD620 input to AGND, and that pin 5
> (REF) is on the buffered mid-rail.

All channels share one sense input — every measurement is
`ads.readADC_Differential_0_1()`, and nodes are multiplexed by which GPIO is
*driven*. So a channel with a load but no Rref is simply not connected to the
excitation at all, which is what 0.47 mV means.

Check it worked before going further: a correct 33 kΩ channel reads
**~380-400 mV** driven Vpp on `/diag?node=<n>`, matching the 396.4 mV the
stored calibration recorded for 33 kΩ. 90 mV, or 0.5 mV, means it is still
wrong.

### Blocker 2 — the plant is above the calibration ceiling

Calibration version 9 has 4 usable points:

| load | Vpp |
|---|---|
| 22 kΩ | 326.487 mV |
| 33 kΩ | 396.418 mV |
| 47 kΩ | 451.786 mV |
| 68 kΩ | 513.422 mV |

The plant on GPIO 18 reads **~520 mV, implying ~80 kΩ** — above the top anchor,
so the resolver returns `-3.0` and `resolve_method` is `reject`. The instrument
is working; it has no ruler that reaches that far. Extending the curve needs
the **100 kΩ 0.1 % resistor** on the parts list.

**Recalibration is deliberately deferred until then.** Recalibrating mid-run
also invalidates any run in progress — see the last section.

### When the parts are here

1. Fit Rref (10 kΩ 1 %) from GPIO 10 to Probe A, leaving GPIO 18 untouched, and
   confirm `/diag?node=1` reads ~380-400 mV.
2. Recapture calibration including the 100 kΩ point, so the span covers the
   plant.
3. Add the node in the portal, then:

```
curl -X POST "http://<device>/config?ref_node=1&ref_ohms=33000"
```

   `ref_node` is zero-based, so node 2 is `ref_node=1`. Changing it resets
   `driftRefBaseVpp`, `driftGain` and `driftUpdates` deliberately — the old
   baseline was the Vpp of a different resistor and keeping it would apply a
   wild correction to every plant.
4. Confirm `drift_active` goes true and `drift_updates` climbs.
5. Move the plants onto the remaining channels and start the 14 days.

Do not start Stage B until `drift_active` is true. A pilot run without the
reference channel measures the instrument and calls it biology.

## Meanwhile: the device is uploading nothing

With the plant above the ceiling, **every reading is rejected and nothing
reaches the cloud.** Confirmed 12 September 2026:

```
telemetry_state: no_valid_reading    telemetry_idle_s: 254
node 1 (GPIO 18): vpp 520.0 mV   z -3.0   resolve_method: reject
```

This is the failure mode from `plantae-silent-telemetry-stop` — now visible
rather than silent, which is the whole point of the `telemetry_state` work, but
still zero data.

So the 14 days are **not ticking**. To collect anything useful before the parts
arrive, GPIO 18 has to carry a load inside 22-68 kΩ — which is exactly Stage A:
put the 33 kΩ back on GPIO 18, leave it alone, and the instrument baseline runs
itself. That needs no parts, no recalibration and no second channel.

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
