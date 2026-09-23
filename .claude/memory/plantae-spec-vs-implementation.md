---
name: plantae-spec-vs-implementation
description: Plantae (IoP plant bio-impedance platform) — architecture, and which spec'd features are aspirational vs actually implemented.
metadata:
  type: project
---

Plantae is Alec's "Internet of Plants" precision biophysical analytics platform: ESP32-S3 firmware + Supabase backend + Vercel dashboard. Goal is detecting dehydration, xylem cavitation and tissue decay in vivo before visible wilting.

Files in `G:\My Drive\PROJECTS\YFC\Plantae` (no git, no subfolders as of 2026-09-04):
- `Plantae.ino` — 4,971 lines. Lines 351-2199 are a whole dashboard embedded as a PROGMEM string.
- `Plantae_SUPABASE_BIOIMPEDANCE_CALIBRATION_CAPTURE_FINAL.sql` — 971-line Supabase migration.
- `index.html` — 649-line Vercel fleet dashboard, currently a mockup.

A spec doc ("PLANTAE HUB: COMPLETE SYSTEM ARCHITECTURE", v2.4-FINAL) exists but was pasted into chat on 2026-09-04 and is NOT on disk. It documents the AD620 + LM358 analog front end and full pinout — information not recoverable from the source.

**Critical: the spec is partly aspirational.** Of the four headline measurements, only Vascular Bio-Impedance (Z) and soil moisture are implemented. Membrane Capacitance (Cm) and Phase Angle (θ) are assigned literal `0.0f` in every branch of `hardwareMeasurementTask` and never computed; the firmware pushes them to the cloud as `null`. Also unimplemented despite being spec'd: captive portal (no DNSServer anywhere), email/password auth (OAuth only), multi-frequency sweep (`sweepFreqs` marked "legacy display only", only 100 Hz used).

**Why:** the acquisition path is magnitude-only by construction — it sorts 64 samples and subtracts median-low from median-high, which discards all phase/timing information. And the ADS1115 caps at 860 SPS, so the `z5k`/`z50k` schema columns are physically unreachable. Getting Cm and θ needs phase-sensitive detection (quadrature demodulation) or a dedicated impedance converter like the AD5933.

**How to apply:** don't assume a spec'd feature is working — verify against source before building on it. See [[plantae-known-defects]].
