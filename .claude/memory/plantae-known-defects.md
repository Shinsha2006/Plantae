---
name: plantae-known-defects
description: Plantae — audit findings from 2026-09-04 and the second pass on 2026-09-05; what was fixed and what is still open.
metadata:
  type: project
---

Full audit + fix pass done 2026-09-04. Findings and fixes are written up in `docs/AUDIT.md` in the repo; original firmware backed up at `docs/Plantae.ino.backup-20260904`.

**Deliverables:** `Plantae_SUPABASE_SCHEMA_v3.sql` (full rewrite, supersedes `..._CALIBRATION_CAPTURE_FINAL.sql`), rewritten `index.html`, ~15 surgical firmware edits.

**Build status:** the firmware COMPILES CLEAN as of 2026-09-04 (70% flash, 17% RAM) — verified with the bundled arduino-cli, see [[plantae-build-toolchain]]. Not yet flashed to hardware, so runtime behaviour is still unverified.

Worst bugs found: (1) `/get_settings` served the full `SEC-` device token to any unauthenticated caller with `Access-Control-Allow-Origin: *`, so any website open on the same LAN could steal it — AP password is a hardcoded `12345678`; (2) the global `Preferences prefs` object was used from both cores with no mutex, corrupting NVS; (3) `numActivePlants` was never assigned anywhere, so `nodes_config.json` was write-only and nodes 3-4 were unreachable.

**Still open / deliberate:** `AP_PASSWORD` is still `12345678` (changing it alters the user's pairing workflow — needs their decision). Cm and phase angle remain unimplemented on purpose: the sorted-median acquisition path is magnitude-only by construction and the ADS1115's 860 SPS ceiling makes 5k/50k unreachable. Real phase needs an AD5933. See [[plantae-spec-vs-implementation]].

---

**Second audit pass, 2026-09-05** (firmware 3.1.0-cal9, compiled clean with zero warnings at
68 % flash / 17 % RAM and FLASHED to hardware over COM5). Backup at
`docs/Plantae.ino.v9-audit-20260905-*`.

The headline finding is its own note: [[plantae-ledc-drive-bug]] — the excitation square wave
never existed. Everything else found in the same pass:

- **PGA gain never stepped up.** `precisionSelectGain()` required `rawVpp < 2500` counts before
  raising the range, far below what the doubling actually permits, so a signal at 3000 counts
  stayed pinned at a low gain and threw away ~2 bits every reading. Now steps up below half the
  12000-count target.
- **Soil sampling raced the precision burst.** It reconfigured the shared ADS1115 PGA holding
  only `i2cMutex`, which `measurePrecisionVpp()` releases between 16-conversion blocks — so a
  soil read could rescale part of a /diag or calibration measurement. Now holds `hwMutex`.
- **Journal watermark advanced by uploaded rows, not bytes read.** One CRC-failed record made the
  device re-upload the tail of every batch forever.
- **Clearing a node's calibration left the fitted model live**, so the device kept quoting
  resistances from a curve the operator had just deleted.
- **Model-resolved readings carried no uncertainty.** Sigma fell through to the interpolation
  branch, which returns nothing outside the anchor range — exactly the range the model exists for.
  Now derived analytically from dR/dV per model shape.
- Soil `-1` (no probe) was serialised as a number, so the portal printed "-1 %"; now `null`.
  `map()` could divide by zero if dry == wet; both settings paths now reject equal endpoints.
- Unguarded `File` handles passed to `server.streamFile()` in `/get_nodes` and `/download_log`.
- `journalPendingRecords()` ran 20x/s (a LittleFS open+stat each time); throttled to every 2 s.
- The measurement watchdog counted only measurement sequence numbers, so an operator repeatedly
  running `/diag` — which by design makes the acquisition task stand aside — could trip a reboot.
  `hwHandoffCount` now counts as liveness too.

**Hardware:** the user confirmed on 2026-09-05 that their ESP32-S3 board exposes a 5V pin, so the
rev C wiring guide (+5 V analog rail, 2.5 V AREF, AD620 on ±2.5 V) stands as built. The AD620
cannot run from 3.3 V — its minimum supply is 4.6 V total.

## Soil channel: floating-input detection, 2026-09-09

The soil channel reported **100 % moisture with `soil_present: true` from a pin with nothing attached**. The guard was `rawAvg > SOIL_MIN_VALID_COUNTS` (1000), which only catches a pin shorted to ground; a floating A2 sits mid-scale, passes, and `map()` clamps it to a confident percentage. Consequential rather than cosmetic: rising impedance **with wet soil** is the root-rot / vascular-wilt signature, so a channel pinned at 100 % arms that alarm forever on healthy plants.

Level cannot separate floating from connected, but **noise can**. Measured on the real hardware with nothing connected: `soil_raw 4667`, `soil_spread 5016` counts peak-to-peak across one 8-sample burst. A driven divider (a few kΩ output impedance) is quiet at tens of counts. `SOIL_MAX_SPREAD_COUNTS 300` therefore sits ~16× below the floating case. Both `soil_raw` and `soil_spread` are now published so the threshold can be checked against a real probe rather than trusted.

`currentSoilPercent` also initialised to **0**, so a device that had not yet sampled the channel published a confident 0 % — indistinguishable from bone-dry soil. Now `-1`, which the JSON emits as `null`.

**Firmware fabrication audit result: otherwise clean.** No `random()` anywhere, no synthetic data path. `demoMode` and `sweepFreqs` were dead declarations (never referenced) and are removed along with the `"demo":0` telemetry field (nothing consumed it). The only hardcoded literals in published JSON are `needed:3`, `points:0` and two API `p_limit` values — none are measurements. `z200/z5k/z50k` are honestly emitted as `null`.

The contrast with the cloud dashboard is stark and worth remembering: the firmware, written slowly against real hardware, invents nothing; the dashboard, generated fast to look finished, has needed four rounds of de-fabrication.

## Stored calibration has a 33 % discontinuity (found 2026-09-09, OPEN)

The 7-point curve in NVS survives every flash (NVS is untouched by an app-partition write) and
is intact: 4.7 k - 100 k at 30 Hz, version 9. But it does not describe one instrument.

Fit the **upper five** (22 k, 33 k, 47 k, 68 k, 100 k) as a divider and they agree to
**rms 1.18 %** (K = 654 mV, Rs = 19.5 k). That same curve predicts:

| R | measured | upper-curve predicts | error |
|---|---|---|---|
| 4.7 k | 85.22 mV | 127.26 mV | **-33 %** |
| 10 k | 145.69 mV | 222.04 mV | **-34 %** |

Two points low by *the same* factor is not noise - it is a **gain change between captures**.
The low pair was taken with the instrument in a different state from the upper five. (The
4.7 k point also sits at 85 mV, right on the ~90 mV AC noise floor, so it was marginal anyway.)

Consequence: the whole-set divider fit lands at rms 9.9 %, the power law at 17.5 %, the series
model is nonsense - so no model is stored and the resolver falls back to `interp`. Anything
resolved **between 4.7 k and 22 k** interpolates across the discontinuity and is wrong.
Above 22 k it is fine, which is where readings currently sit (~50 k).

**Fix:** re-capture 10 k and 4.7 k in one sitting with the upper five, or drop them and declare
the range 22 k - 100 k. Do it after the reference channel exists, not before - this is exactly
the staleness the reference resistor is meant to prevent. See [[plantae-drift-correction]].

## Duplicate uploads fixed (2026-09-09)

Two causes, and the first fix attempt was wrong - worth remembering why.

`CLOUD_PUSH_INTERVAL_MS` is 2 s but measurements arrive every ~2.6 s, so the live push re-sent
the same reading whenever none had arrived. Fixed by emitting a node only when
`precisionMeasurementSequence` has advanced, tracked in `lastPushedSeq[]` and committed only on
a confirmed 2xx.

The journal then still duplicated it. My first gate skipped the journal only when the current
sequence had *already been pushed* - but the journal ticks every 10 s against a 2 s push, so a
newer measurement had almost always arrived, the guard passed, and the row was journalled and
then pushed anyway. Ratio only moved **1.19 -> 1.15**. The correct rule has no sequence test at
all: while `cloudLiveDelivering()` (a confirmed 2xx within 15 s, not merely "Wi-Fi is up"), the
journal records nothing. It exists for the no-network case.

Measured after: **ratio 1.01, zero backfilled rows.**

Known residual, stated in the code: if the link dies between a confirmed push and the grace
expiring, up to 15 s of readings reach neither Supabase nor the journal. The local CSV keeps
them. Closing it entirely would need server-side de-duplication, which the fixed 28-byte
journal record cannot support.

## The boot loop that survived power cycles (2026-09-10, FIXED)

Cost several hours. The chain:

1. Firmware gained a `model` resolve method; the Supabase CHECK constraint
   `telemetry_resolve_method` still allowed only anchor/interp/pchip/reject.
2. Every model-resolved row was rejected **400, SQLSTATE 23514**.
3. `journalUploadBatch()` deliberately leaves its watermark unmoved on failure,
   so the same batch retried forever.
4. On failure it called `supabaseErrorBody()` -> `HTTPClient::getString()` ->
   `Stream::timedRead()` -> `NetworkClientSecure::available()` ->
   `mbedtls_ssl_read()`. **That path does not yield.** It starved IDLE0 and the
   task watchdog aborted the board.
5. Reboot, retry the same batch, hang again. The backlog lives in LittleFS, so
   it survived power cycles, reflashes and every wiring change.

**Symptom to recognise:** device answers HTTP, Wi-Fi stays up, but `seq` never
leaves 0 and it resets every 20-60 s. `/diag` reports the acquisition task
holding the hardware for tens of seconds.

**Fixes:** `supabaseErrorBody()` is now bounded in time (1.2 s) and length
(320 B) and yields via `vTaskDelay` between polls; a negative HTTP code skips
the body read entirely, since a transport error has no body to read. Migration
`widen_telemetry_resolve_method_allow_model` widened the constraint. Backlog
drained on its own afterwards.

**Three wrong diagnoses before the right one** - an out-of-span load, my own
`hwAcquire` change, transient hardware. Do not guess at a hang; get the
backtrace.

### How to get a serial log from this board

**The application UART is not wired to the USB port** - only the ROM bootloader
appears there, which is why the firmware has looked silent in every session.
Build with `CDCOnBoot=cdc` (default is Disabled) and Serial reaches COM5:

```
--fqbn esp32:esp32:esp32s3:PartitionScheme=min_spiffs,FlashSize=16M,PSRAM=opi,CDCOnBoot=cdc
```

Read with `DtrEnable=$false; RtsEnable=$false`, then pulse RTS to reset.
**Asserting DTR drops the board into ROM download mode** (`waiting for
download`) - that is a mistake, not a fault.

Decode a backtrace with:
`packages/esp32/tools/esp-x32/2601/bin/xtensa-esp32s3-elf-addr2line.exe -pfiaC -e <build>/Plantae.ino.elf <addresses>`

### A watchdog trap worth not repeating

`hwAcquire()` was briefly rewritten to wait in slices calling
`esp_task_wdt_reset()`, to stop an 8 s HTTP-handler wait starving the watchdog.
That put a watchdog call in **every** caller including the measurement task,
which is not subscribed. Reverted. The right fix is to keep loopTask's waits
under the watchdog period: the web handlers now wait 3 s, not 8. Still latent:
the serial-console handlers wait 15-60 s on the same mutex and would trip it
the same way - unreachable in practice because of the UART wiring above.

## Calibration state after 2026-09-10

The old 7-point curve was **deleted** and four points recaptured in one sitting:

| R | Vpp | residual |
|---|---|---|
| 22 k | 326.487 mV | +0.1 % |
| 33 k | 396.418 mV | -0.0 % |
| 47 k | 451.786 mV | -0.7 % |
| 68 k | 513.422 mV | +0.7 % |

Divider fit K = 698.3 mV, Rs = 25.1 k, worst residual **0.7 %** (was 17.9 %).

**That 0.7 % is self-consistency, not accuracy.** With 5 % resistors a nominal
22 k may be 20.9-23.1 k, and the two-parameter fit absorbs that into K and Rs
while still looking perfect. Real accuracy waits on 1 % parts.

**Gain drifted 7.17 % in one session** - measured directly: 22 k read
344.449 mV at capture and 319.742 mV hours later, and the resolved value was
20,008 ohm for a 22 k (-9.1 %, the divider amplifying a 7.2 % voltage error).
This is the hard number justifying the reference channel.

**Open: the sub-22 k departure.** 10 k measured -37 % against the fitted curve;
the *previous* session's stored 10 k was -34 % against its own. Two independent
sessions agreeing means the transfer function genuinely departs from a divider
below ~22 k - not a capture error. Check whether `precision_gain_index`
switches between 10 k and 22 k before blaming physics. 4.7 k is not usable at
all: it lands at ~85 mV against a ~90 mV noise floor.

**Practical capture notes:** wait for genuine settling after every swap - a
40 s window looked stable at 68 k and was still 9 % out; compare consecutive
windows until the mean stops moving. Verify each resistor with a pre-capture
voltage sanity check, because two of the swaps this session were loose or
wrong and one 100 k read as ~51 k effective (a parallel leakage path).

## Compensating from a sensor nobody confirmed exists (2026-09-10, FIXED)

`/live` reported `temperature_c: 64.54`, source `ntc_a3`, with the A3 divider
sitting at 2116 ohm -- while the NTC hardware had not arrived.

Every guard in `readTemperatureNTC()` passed, because every one of them tests
whether the number is POSSIBLE, not whether it is REAL:

- not rail-to-rail (0.576 V, comfortably mid-scale)
- inside the 200 ohm .. 400 k resistance band
- inside the -30 .. +90 degC accept band
- **stable to +/-0.1 degC across 60 consecutive measurements**

That last one is the trap. A drifting fake looks like noise; a *steady* fake
looks like a working sensor. Stability was evidence of nothing.

**Cost:** `temperatureCompensate()` multiplies by `1 + 0.02 * (64.5 - 25)` =
**1.79**, and the 0.2..5.0 plausibility clamp waved that through. Every
`z_comp25` ever published was inflated ~79 % -- 40.1 k read as 71.7 k. The #6
diurnal thermal-share work consumes exactly this value, so it would have
"removed the temperature confound" using a temperature that was never measured.

**Fix:** compensation now requires `cfgTempSensorFitted` (NVS key `ntcfit`,
default **false**, set via `/config?temp_fitted=1`). The reading is still taken
and published as `temperature_candidate_c` with
`temperature_source: "unconfirmed"` -- you need to see the number to decide
whether to trust it -- but `currentTemperatureC` stays NAN until a human
confirms, so `z_comp25` goes **null instead of wrong**. A manual temperature
still outranks the pin.

**The generalisation, which is this project's recurring failure:** `isfinite()`
cannot distinguish a measurement from an artifact, and neither can a range
check. Same shape as `stress_pct` publishing 0.0 with zero samples, soil
moisture pinned at 100 % on a floating ADC, and `Number(null) === 0` on the
dashboard. When a value can be absent, the absence needs its own
representation -- not a plausible default.

**Still unexplained:** what holds A3 at a steady 2116 ohm with no thermistor
fitted. It is not a floating ADS input (those wander and track the previously
converted channel; this does neither -- corr(vpp, temp) was only -0.20).
Worth an actual probe measurement before fitting the real NTC.

## Working directory can vanish mid-build (2026-09-10)

`G:` is Google Drive File Stream. The client exited on its own during a compile
and took the whole drive with it -- `Test-Path G:\` false, GoogleDriveFS not in
the process list. Recovered by launching
`C:\Program Files\Google\Drive File Stream\launch.bat` (there is no
`GoogleDriveFS.exe` at that top level; use launch.bat). The patched source
survived intact.

**Habit worth keeping:** copy `Plantae.ino` to the scratchpad before each patch
run. The source is 500 kB of un-versioned, un-backed-up work on a sync drive
that demonstrably drops out -- and the patch scripts plus a backup made the
outage a non-event.

Note also: `arduino-cli compile --build-path` pointed at a path under
`AppData\Local\Temp\claude\...` works, but pointing it anywhere while the
sketch lives on `G:` once produced
`fatal error: G:\My Drive\PROJECTS\YFC\Plantae/bits/enable_special_members.h`
-- the toolchain resolving a libstdc++ system include against the sketch dir.
Using `C:\Users\Alec\AppData\Local\Temp\claude\plantae_build` is fine.
