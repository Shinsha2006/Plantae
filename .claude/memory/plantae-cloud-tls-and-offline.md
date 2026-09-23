---
name: plantae-cloud-tls-and-offline
description: Plantae — the TLS root-CA fix that unblocked all cloud sync, and how the offline store-and-forward journal works.
metadata:
  type: project
---

**TLS was completely broken and silently so.** The firmware embedded only "GTS Root R1" as a trust anchor. Every Supabase request failed at connect with HTTPClient -1 (0 successes out of every attempt ever made) — no HTTP exchange, so no error body to diagnose from.

The live wire chain for `*.supabase.co` (captured 2026-09-05) is:
```
[0] CN=supabase.co        issued by WE1
[1] CN=WE1 (Google Trust) issued by GTS Root R4      (ECC)
[2] CN=GTS Root R4        cross-signed by GlobalSign Root CA
[3] CN=GlobalSign Root CA self-signed RSA   <-- real anchor
```
GTS Root R1 is RSA and signs a different hierarchy, so it can never validate this. Fixed by embedding **GTS Root R4 + GlobalSign Root CA** (both captured off the wire) plus **ISRG Root X1** as a rotation fallback. After the fix: `transport=tls_verified`, telemetry 16/16.

**How to diagnose this class of bug:** don't trust the OS-completed chain (Windows chains WE1 to "GlobalSign ECC Root CA - R4" via cross-signing, which is NOT what the server sends). Capture the chain the server actually puts on the wire via SslStream's validation callback — mbedTLS on the device only ever sees that. `/cloud_pull` on the device runs `probeSupabaseTransport()` and separates DNS / NTP / TLS failures; the normal path never calls it, so `transport` reads "unknown" until you hit that endpoint.

**Offline store-and-forward** (`/telemetry.jrn`): append-only 28-byte CRC16 records on LittleFS, sent-watermark in NVS namespace `plantae_jrn`. Backlog uploads oldest-first in batches of 32; the watermark advances only on a confirmed write, so an interrupted upload re-sends rather than loses. Timestamps for records captured before NTP are reconstructed from the uptime delta. `GET /journal` reports fill, pending and dropped counts. Verified end-to-end: 68 pending drained to 0, 260 rows landed in Supabase tagged `extra.backfilled=true`.

**Partition scheme changed to `no_ota`** (2 MB app / 1.92 MB filesystem) — min_spiffs' 128 KB gave only ~1.6 days of field storage; no_ota gives ~25 days at 2 nodes/60 s. This supersedes the min_spiffs note in [[plantae-build-toolchain]]. Trade-off: no OTA, which matters little for a device that is offline by design.
