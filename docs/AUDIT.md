# Plantae — Audit & Fix Report

**Date:** 2026-09-04
**Scope:** `Plantae.ino` (4,971 lines), `Plantae_SUPABASE_BIOIMPEDANCE_CALIBRATION_CAPTURE_FINAL.sql` (971 lines), `index.html` (649 lines)

> **COMPILES CLEAN.** Verified with the `arduino-cli` bundled inside Arduino IDE 2.3.10
> (`arduino-cli 1.5.1`, esp32 core 3.3.11):
>
> ```
> "C:\Users\Alec\AppData\Local\Programs\Arduino IDE\resources\app\lib\backend\resources\arduino-cli.exe" compile --fqbn "esp32:esp32:esp32s3:PartitionScheme=min_spiffs" --config-file "%USERPROFILE%\.arduinoIDE\arduino-cli.yaml" "G:\My Drive\PROJECTS\YFC\Plantae"
> ```
>
> Result: **1,390,184 bytes — 70 % of program storage, 17 % of RAM.** Zero errors.
> The only two warnings are pre-existing and harmless: an unused variable `esc` in
> `extractJsonScalar()` and the unused function `precisionGainMaxMv()`.
>
> Not flashed to hardware — behaviour on a live board is still unverified.
> SQL and dashboard JavaScript were machine-checked separately (structure parse;
> `node --check`).

> ### ⚠ You MUST set Partition Scheme = "Minimal SPIFFS"
>
> **Tools → Partition Scheme → "Minimal SPIFFS (1.9MB APP with OTA/128KB SPIFFS)"**
>
> On the default scheme (1.2 MB app) this sketch does not fit — and **it never did.**
> Measured on the same toolchain:
>
> | Build | Size | Default partition |
> |---|---|---|
> | Your original (`docs/Plantae.ino.backup-20260904`) | 1,376,764 B | **105 % — over** |
> | After this fix pass | 1,390,184 B | 106 % — over |
> | After this fix pass, `min_spiffs` | 1,390,184 B | **70 % — fits** |
>
> So the overflow is pre-existing, not introduced here; the fixes added ~13 KB (≈1 %).
> `min_spiffs` is the right choice because it is the only roomy scheme that **keeps
> OTA**, which this firmware uses. Note it leaves 128 KB for LittleFS, so
> `/plantae_log.csv` should be pruned periodically via `/clear_flash_log`.

Original firmware preserved at `docs/Plantae.ino.backup-20260904`.

---

## Severity 1 — security

### S1.1 Device pairing token served to any unauthenticated caller
`handleGetSettings()` returned `"c_tok": "<full SEC- token>"` to anybody who could
reach the device, with `Access-Control-Allow-Origin: *` set on the response.

The AP password is a hardcoded constant (`12345678`) published in the source, so the
practical attack was: join `Plantae-Hub`, `GET /get_settings`, receive the device UUID
and its secret token, then call `push_device_telemetry` and forge readings into the
owner's Supabase account indefinitely.

Worse, the wildcard CORS header meant **any website** open in a browser on the same
LAN could read that endpoint cross-origin and exfiltrate the token silently. No
interaction beyond visiting a page was required.

This defeated the entire point of the SQL layer's careful token-stripping.

**Fixed.** Wildcard CORS removed from all 16 endpoints and replaced with
`sendLocalApiHeaders()` (`no-store`, `nosniff`, `no-referrer` — the built-in dashboard
is same-origin and never needed CORS). The token is now masked (`SEC-1A2B...9F0E`)
unless the caller is on the SoftAP subnet **and** passes `?reveal=1`. The dashboard
shows an explanatory notice when it is masked.

> **Still recommended:** change `AP_PASSWORD` from `12345678`. A per-device password
> derived from the MAC and shown on the OLED would be a real improvement. Left alone
> because it changes your pairing workflow — your call.

### S1.2 `ack_device_command` could retire another device's command
The `UPDATE` matched on command id only. Any device holding valid credentials could
acknowledge a command belonging to a *different* device given its UUID.
**Fixed** in schema v3 — `and c.device_id = v_device_id` added to the predicate.

### S1.3 `/save_nodes` wrote unvalidated request bodies to flash
Unauthenticated, unbounded, no shape check; `/get_nodes` streamed it straight back.
A filesystem-filling and stored-XSS vector.
**Fixed.** Bounded to 4,096 bytes, must parse as a JSON array, and must yield at
least one usable node before anything is written.

---

## Severity 2 — data loss and correctness

### S2.1 Two telemetry fields silently discarded on every push
Firmware sent `calibration_reference_ohms` and `calibration_match_error_pct`; neither
column existed and neither appeared in the RPC's `jsonb_to_recordset` signature.
`jsonb_to_recordset` drops unknown keys **without error** — HTTP 200, data gone. The
lost fields were precisely the calibration-provenance ones, in a migration named
`..._CALIBRATION_CAPTURE_FINAL`.
**Fixed** in schema v3 (columns + recordset entries), plus a generic `extra jsonb`
column so a future firmware field can never be lost this way again.

### S2.2 NVS corruption — `Preferences` used from two cores with no lock
`executeCloudCommand()` runs on the **cloud task (core 0)** and calls
`prefs.begin("plantae_sys", false)`. The web handlers and calibration capture call
`prefs.begin()` on the same global object from **loop() on core 1**. `Preferences`
holds one internal `nvs_handle_t`; concurrent `begin()`/`end()` pairs corrupt each
other. Symptoms would be lost settings, wrong values after reboot, and occasional
crashes — intermittent and very hard to attribute.
**Fixed.** Added `nvsMutex` with `nvsLock()`/`nvsUnlock()`; all **13** NVS regions
wrapped (verified none contained early returns before wrapping).

### S2.3 Multi-node configuration was entirely non-functional
`numActivePlants` was initialised to `2` and **never assigned anywhere else in 4,971
lines**. `/save_nodes` wrote `nodes_config.json`; nothing ever read it back. So:
node renames and min/max retuning had no effect on firmware behaviour, and nodes 3
and 4 could never be activated — `MAX_PLANTS 4` was dead capacity.
**Fixed.** Added `applyNodeConfigJson()` / `loadNodeConfig()`, called from `setup()`
and from `/save_nodes`. Also added a `set_node_count` cloud command.

> GPIO assignment is deliberately **not** taken from the file. Re-pointing an LEDC
> channel at an arbitrary pin from an unauthenticated web form can attach a PWM
> generator to the flash/PSRAM bus and brick the module. Pinout stays compile-time.

### S2.4 Unsafe GPIO handling in the drive multiplexer
`enablePlantDriveFreq()` applied `plantGpioIsSafe()` only on the attach branch — the
detach branch called `ledcDetach()`/`pinMode()` on reserved pins every cycle. Both
loops also iterated `numActivePlants` rather than `MAX_PLANTS`, so reducing the node
count would leave a channel attached and oscillating into an unread plant.
**Fixed** — guard applied to both branches, loops bounded by `MAX_PLANTS`.

### S2.5 ADC saturation was invisible
`precisionSelectGain()` decided purely on peak-to-peak span. A hard-clipped waveform
has a **plausible, stable, and completely wrong** amplitude — the exact failure the
anti-synthetic policy exists to prevent, and it would have been reported as a
high-quality reading.
**Fixed.** Rail hits (`|raw| >= 32760`) are now counted and force a gain reduction;
persistent saturation at minimum gain sets `adc_saturated` and forces anomaly status
to critical. Also added a second throwaway conversion after each PGA change (the
first completes while the PGA is still settling) and removed a gain-oscillation edge
case around the 2500-count threshold.

### S2.6 Buttons auto-repeated instead of debouncing
`if (digitalRead(pin) == LOW && millis() - last > DEBOUNCE_DELAY)` is level-triggered:
resting a finger on UP scrolled continuously at 5 items/second.
**Fixed** with edge-triggered `buttonPressed()`.

### S2.7 Dashboard read a field the firmware never sends
`d.cloud_key_saved` — firmware sends `cloud_configured`. The Supabase key state always
read "No API key saved" even when one was. **Fixed.**

### S2.8 Command queue was unbounded
A device offline for a day returned to hundreds of queued commands and executed all of
them at once. **Fixed** — 20-pending cap, 5-attempt abandonment, and a command
allow-list (an open command channel to firmware is not something to leave ungated).

---

## Severity 3 — the dashboard was a mockup

`index.html` never queried Supabase at all. Telemetry was `Math.random()`; device
UUIDs were generated client-side; the anon key ended in `.sb_publishable_default`,
which is placeholder text rather than a JWT signature, so every call including OAuth
would have failed. It was also written against a direct-table-query model that the
RLS schema forbids.

**Rewritten** against the real RPCs, preserving your visual design language. Now has:
real email/password **and** Google auth (the spec claimed both; only OAuth existed),
device claim/rename/unlink, live Realtime telemetry, server-side OHLC candles,
command centre with history, CSV/JSON export, calibration-curve viewer, and a visible
configuration guard instead of silent failure.

---

## Accuracy work

Measurement additions, all reported to new schema v3 columns:

| Feature | What it addresses |
|---|---|
| **Uncertainty (σ)** | A resistance without an error bar cannot be acted on. σ is propagated from MAD noise through the local slope of the calibration curve, so a sparse or flat stretch honestly reports a large σ. Anchor locks are bounded by the acceptance window instead. |
| **Resolve method** | Every reading is tagged `anchor` / `interp` / `reject`, so an exact reference lock is never confused with an interpolation across a poorly-conditioned gap. |
| **SNR (dB)** | Direct waveform quality figure. |
| **Electrode drift** | Two-electrode measurement conflates tissue impedance with the electrode–tissue interface. Drying gel presents as a slow one-directional Z climb that mimics dehydration. Tracked as a log-space baseline; `contact_quality_pct` folds drift into the health verdict, so a clean waveform through a failing electrode no longer scores as healthy. |
| **Temperature compensation** | Sap conduction moves ~2 %/°C — the *same order as the dehydration signal*. Uncompensated, a diurnal temperature swing is indistinguishable from a diurnal water swing. Math implemented and correct; reports `temperature_source: "none"` until a sensor exists, and never fabricates a correction. Supply a reading via `set_temp_coeff` to activate it. |
| **Calibration cloud backup** | The 16-point curve lived only in NVS. Reflashing destroyed hours of reference-resistor work. Now upserted to `device_calibration` hourly and on demand. |
| **Saturation flag** | See S2.5. |

### What I did *not* implement, and why

**Membrane capacitance (Cm) and phase angle (θ) remain unimplemented.** They are
assigned literal `0.0f` in every branch and pushed as `null`. I left them that way
deliberately:

1. **The acquisition path is magnitude-only by construction.**
   `measurePrecisionVpp()` sorts 64 samples and takes a median split. Sorting destroys
   temporal ordering, and phase *is* temporal ordering. No post-processing recovers θ
   from that array.
2. **The ADS1115 caps at 860 SPS.** At 100 Hz that is ~8.6 samples/cycle. The `z5k`
   and `z50k` columns imply 5 kHz and 50 kHz, which are far beyond Nyquist here —
   physically unreachable with this ADC.

Emitting a number for Cm or θ from this hardware would mean inventing it, which is
exactly what your anti-synthetic policy forbids. The dashboard now says so plainly
rather than displaying a confident `0.0 nF`.

**The route to real Cm and θ** is phase-sensitive detection: either continuous-mode
sampling with quadrature demodulation against the drive (a substantial firmware
redesign, and marginal at 8.6 samples/cycle), or — far more robustly — an **AD5933**
impedance converter. It sweeps 1–100 kHz, runs an onboard DFT, returns real and
imaginary components directly, and drops onto the I²C bus you already have. That is a
board revision, not a firmware patch.

Note also that any measured phase includes the LM358 bandpass's own phase shift. Since
a resistor is a zero-phase load, your existing reference-resistor calibration flow
would give you the instrument phase to subtract — the `phase_instrument_deg` column is
already there for it.

---

## Schema v3 additions

Beyond the fixes: device liveness (`last_seen_at`, real online/offline instead of
guessing), `device_heartbeat()`, `rename_my_plantae_device()`,
`get_device_telemetry_buckets()` (server-side OHLC — a 30-day chart is one small
response instead of ~1M rows), `device_calibration` + push/get RPCs,
`prune_old_telemetry()` (at 2 s cadence you generate ~2.6M rows/device/month), a
shared `private.assert_device_credentials()` helper with a deliberately identical
error message for "no such device" and "wrong token" so the endpoint cannot enumerate
device IDs, a partial index on pending commands, and constraints added `NOT VALID` so
existing installs adopt them without a table rewrite.

Consolidated the duplicated/contradictory GRANT block (the old migration revoked
`telemetry_logs` from `anon` twice and granted `select` to `authenticated` twice, in
two adjacent blocks with different comments).

**Deliberately not used:** `force row level security`. It would subject the table
owner to RLS, and since every write happens inside a security-definer function running
as the owner with no INSERT policy by design, forcing it would silently block all
telemetry ingest.

---

## Deployment order

1. **Run `Plantae_SUPABASE_SCHEMA_v3.sql`** in the Supabase SQL Editor. Idempotent and
   non-destructive; check the final verification row reads all `true`.
2. **Set the anon key in `index.html`** (line ~`SUPABASE_ANON_KEY`). The page refuses
   to run and tells you so if you skip this.
3. **Set Tools → Partition Scheme → "Minimal SPIFFS (1.9MB APP with OTA/128KB SPIFFS)"**,
   then compile and flash. It builds clean at 70 % flash. On the default scheme it will
   not fit — and would not have fit before these changes either.
4. **Set the Supabase key on the device** via the local portal at `192.168.4.1`.
5. **Pair** using the UUID and token from the device's Cloud tab (join the
   `Plantae-Hub` AP first, or the token shows masked).
6. **Re-verify calibration.** Saturation detection may now legitimately reject
   readings that previously passed while clipping.

## Left alone, as asked

Circuit design, AD620/LM358 front end, pinout, the measurement method itself, the
calibration philosophy, and the visual design language.
