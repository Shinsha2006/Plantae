---
name: plantae-ledc-drive-bug
description: The excitation square wave never existed — ESP32-S3 LEDC rejected 100 Hz at 8-bit resolution, so ledcAttach() failed on every cycle.
metadata:
  type: project
---

Fixed 2026-09-05 in firmware 3.0.1-cal8. For the whole life of the project up to that
point the 100 Hz excitation was **never generated**. Serial spewed
`E ledc: requested frequency 100 and duty resolution 8 can not be achieved, div_param=0`
several times a second and nothing in the firmware checked `ledcAttach()`'s return value.

**Why:** the ESP32-S3 LEDC timer divider is 10.8 fixed point, valid range 1.0–1023.0, and
`div = f_clk / (f_out * 2^res)`. At 100 Hz with `PWM_RES 8` that is
`80e6 / (100 * 256) = 3125` — 3x the hardware maximum. Raising the resolution *shrinks*
the divider, which is the opposite of what the ESP-IDF error message suggests: at 14 bits
(the S3 timer width) `div = 48.8`, well in range.

**How to apply:** `ledcResolutionFor()` in Plantae.ino now scans res 14→4 and returns the
first value where div lands in [1, 1023]; duty is `1 << (res-1)` for 50 %. `driveAttachOk`
is checked by `/diag` (field `drive_ok`) and by the calibration capture handler, which
refuses to fold observations into a curve when the drive is dead.

This invalidates every earlier hardware diagnosis on this project — the railed AD620
offset, "does not respond to drive", the 7 % swing for a 10x resistance change. Re-measure
before blaming the analog board. See [[plantae-known-defects]] and
[[plantae-spec-vs-implementation]].

## The clock assumption was wrong too (2026-09-10)

`ledcResolutionFor()` computes its divider from `clk = 80000000.0`. On this
board that is **not the LEDC clock**. Every carrier from 20 kHz to 300 kHz was
refused by `ledcAttach()` at the resolution the function returned, and the
pattern is diagnostic: each of those pairs needs an 80 MHz divider between 1.0
and 2.1 -- i.e. a divider **below 1.0** at 40 MHz, which LEDC refuses.

Confirmed empirically: at a 150 kHz carrier the function wants **9 bits** and
the hardware accepts **8** -- exactly one bit lower, which is what halving the
clock predicts.

The 30-200 Hz measurement frequencies never noticed, because their dividers
are in the tens or hundreds on either clock. It only bites above ~20 kHz.

**Fix applied (in sineStart only):** walk the resolution down from the computed
value until `ledcAttach()` accepts one, floor at `SINE_MIN_BITS` 6, and report
`sine_carrier_bits` alongside `sine_carrier_bits_wanted`. Asking the peripheral
what it can do beats hardcoding a second guess about the clock -- which is how
the original 100 Hz / 8-bit failure survived so long in the first place.

**Still latent:** `ledcResolutionFor()` itself is unchanged and still documents
80 MHz. Anything else that trusts it at high frequency will hit the same wall.
`ledcDetach()` after a failed attach is necessary -- a failed attach can still
leave the pin claimed.
