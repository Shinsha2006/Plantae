---
name: plantae-silent-telemetry-stop
description: "The device stops uploading entirely, with every status surface still reporting healthy, whenever readings fall outside the calibrated span."
metadata: 
  node_type: memory
  type: project
  originSessionId: 3ee9b47b-cb85-4f65-babf-024368707daa
  modified: 2026-09-11T09:43:09.653Z
---

Found 11 Sep 2026. Telemetry stopped at **08:04 UTC** and nothing surfaced it
for 95 minutes.

**Mechanism.** `pushTelemetryToSupabase()` builds rows only for nodes where
`zValid` (`!calculating && isfinite(z) && z > 0`). When the resolver rejects a
reading it returns `-3.0`, so `emitted == 0` and the function returns early.
The comment says this is deliberate — "a cycle where no node had a valid
reading is normal (mid-calibration, probe out of range, warming up) and is not
an error to report or retry."

**Why that is dangerous.** Every status surface still reads healthy:

- `/journal` -> `records_pending: 0`, `sent_offset == bytes` (nothing queued,
  because nothing was ever enqueued)
- `/wifi_status` -> `cloud_http: 200`, `cloud_error: ""` — **stale values from
  the last success**, not the last attempt
- `telemetry_successes` frozen while `telemetry_attempts` keeps climbing
- Supabase edge logs show `get_device_commands` and `device_heartbeat` every
  ~5 s, all 200, and **zero POSTs to `/rest/v1/telemetry_logs`**

So the device looks online and healthy from the portal, from the cloud, and
from the logs, while uploading nothing. Same signature as every other bug in
this project: nothing looks broken.

**The trigger that day.** `vpp` collapsed to **77.0 mV**. The calibrated span
is 22 k–68 kΩ mapping to **326.5–513.4 mV** (4 usable points, 30 Hz, cal
version 9), so 77 mV is far below the lowest anchor and `resolve_method`
became `reject`. `z_display` kept showing 33,054 Ω — a stale EMA, not a live
value, which is its own trap when eyeballing the portal.

Drive was healthy at the time: `wave: square`, `sine_fail: ok`,
`window_ms: 300`, `window_coherent: true`, `drift_gain: 1.0`. vpp is raw ADC,
so a firmware edit cannot produce it — the load changed, not the code.

**Fixed in firmware 11 Sep 2026** (commit `251567e`), verified on hardware
while the device was still in the failure state:

1. `TelemetryState` enum published as `telemetry_state` on `/live` and
   `/wifi_status`: `ok` / `no_valid_reading` / `offline` / `not_configured` /
   `error`. "No error" and "no data" no longer share a representation.
2. `cloudTelemetryAttempts` now counts HTTP **posts**, not invocations. It
   used to increment on every call including the early return, which is why
   5001 attempts / 1430 successes looked like a flaky network.
3. `telemetry_nodata_cycles` and `telemetry_idle_s`, so the gap is visible as
   data. Plus a red portal banner beside the warm-up bar, shown after 20
   consecutive rejected cycles, naming the probe, the electrodes and the
   reference resistor as what to check.

Readback in the failure state: `no_valid_reading`, 47 cycles, idle -1,
attempts 0.

**Also learned:** the device's LAN IP is DHCP and moved 192.168.0.64 ->
192.168.0.65. When it seems unreachable, check the ARP table — the laptop had
an interface on 192.168.4.2 with gateway 192.168.4.1, which is the device's
own `Plantae-Hub` softAP (softAP MAC = base MAC + 2, matching the
`PLT-441BF6FF3ACC` UUID). `http://192.168.4.1/` works when the LAN IP does
not.

**Reaching the board when the network is down:** the bench console over
COM5 at 115200 answers `help` and is the fastest proof the firmware is alive.
Open the port with `DtrEnable=$false` / `RtsEnable=$false` or you reset it.
Silence alone does not mean a crash — the firmware only prints on command.

See [[plantae-dashboard-fabrication]] and [[plantae-warmup-and-window]].

## The actual root cause: the drive dropped out (11 Sep 2026)

The 95-minute outage was not the load. Sequence, with what each step proved:

1. Steady `vpp` ~71-80 mV, rock stable over 14 samples. Inverting the divider
   model gave ~2.9 kohm, so I told the user to check for a 3.3 kohm resistor.
   **That was wrong** — the inversion is only valid if the drive and the
   series resistor are unchanged, which I had not established.
2. User swapped in a verified 33 kohm. **Nothing changed.** A negative result
   that correctly pointed away from the DUT entirely.
3. User measured GPIO 18 and reported the drive dead.
4. Bench console `sweep` -> **367.2 mV at 30 Hz**, rolling off smoothly to
   241 mV at 200 Hz. `rep 6 30` -> 370.6 mV, sd 0.93 %. Healthy.
5. Immediately afterwards the continuous loop recovered on its own:
   `vpp` 367-368 mV, `resolve_method` interp, `telemetry_state` ok, and
   159 rows in 10 minutes.

**Reading: the LEDC drive really had dropped out, and running `sweep`
re-attached it.** That matches [[plantae-ledc-drive-bug]] exactly — ledcAttach
has failed silently on this board before. The user's GPIO measurement was
right; my DMM-bandwidth caution was a legitimate general point but not what
was happening here.

The 69-80 mV that remained while the drive was dead was residual coupling and
mains, which the lock-in happily reported as a coherent 30 Hz fundamental with
sigma 0.6 mV. **A low sigma says the instrument is precise, not that the
signal is real.**

### Two defects this exposed -- BOTH FIXED 11 Sep 2026 (commit 5035bf7)

- **`drive_ok` reported `true` the entire time the drive was dead.** It means
  only "ledcAttach() succeeded". It now sits beside `drive_output_ok`,
  `drive_last_vpp_mv`, `drive_reattachments` and `drive_reject_streak`; the
  portal says "configured" rather than "running" and prints the millivolts
  that actually came back. The signal-check verdict requires observed output,
  not a successful attach.
- **Nothing recovered the drive automatically.** The cause is the early return
  in `enablePlantDriveFreq()`: it skips the attach when the CACHED state says
  this channel is already driving at this frequency, so a peripheral that
  stops producing output while the cache says "attached" is never
  re-attached. `driveForceReattach` now breaks that early return once, driven
  by `driveObserveCycle()` after 120 consecutive unresolvable readings, at
  most once per 5 min. The predicate `driveShouldReattach()` is pure, lives in
  `plantae_math.h`, and has 5 self-test assertions -- including that it never
  fires while the instrument is resolving.

**Why the existing self-heal never ran:** the periodic dispersion sweep walks
30-200 Hz every `cfgSweepMinutes` (default 10), which WOULD break the cache
check. But it is skipped whenever `hwAcquire()` fails or a web handler holds
the hardware -- and a busy portal starves it. Seen directly afterwards: a
`/diag` call was refused with "the acquisition task did not release the
hardware within 6 s (held 53057 ms)".

**warm_up proven end to end** the same day: 47 rows in 5 min, 25 `true`
(inside the 10-min window after a reboot), 22 `false`, 0 null, and
`telemetry_settled` contained exactly the 22 settled rows.

### Accuracy note

With a nominal 33 kohm fitted the device now resolves ~28.0 kohm, about 15 %
low, via `resolve_method` interp. Either the calibration (version 9) has aged,
the measured gain drift has moved again, or the part is not 33 k. Worth a DMM
check on the resistor and a recapture before trusting absolute ohms.
