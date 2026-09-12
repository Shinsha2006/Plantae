// =====================================================================
//  plantae_math.h -- the arithmetic, with no Arduino in it
// =====================================================================
//
//  Every numerical bug this project has shipped was silent. The drift
//  observer invented +16.3 % from disturbed readings. Novelty ran to
//  117 sigma and froze learning. The stored measurement window was
//  333 ms, coherent with nothing, while the compiled default was right.
//  None of these announced themselves; all of them were found on the
//  bench, days later, by noticing a number that felt wrong.
//
//  They are all pure functions of their inputs. Nothing about them needs
//  an ESP32, a plant, or a resistor -- which means they can be checked in
//  a second on a laptop instead of an afternoon at the bench.
//
//  This header holds exactly the functions that are pure. The firmware
//  includes it; so does tests/test_math.cpp. There is one copy, so the
//  test cannot drift away from what actually runs on the device.
//
//  Rule for adding to this file: if it reads a global, touches hardware,
//  or needs millis(), it does not belong here. Pass it in as a parameter
//  or leave it in the .ino.
//
#ifndef PLANTAE_MATH_H
#define PLANTAE_MATH_H

#include <stdint.h>
#include <math.h>

// ---------------------------------------------------------------------
// Calibration model kinds
// ---------------------------------------------------------------------
// DIVIDER  V = K*R/(Rs+R)     the passive divider the hardware started as
// SERIES   V = A/R - B        an inverted variant
// POWER    V = A*R^p          an empirical catch-all
// LINEAR   V = A*R + B        what a Howland current pump produces, and the
//                             only one whose sensitivity does not collapse
//                             at high R
enum PrecisionModelKind : uint8_t {
  PMODEL_NONE = 0, PMODEL_DIVIDER = 1, PMODEL_SERIES = 2, PMODEL_POWER = 3,
  PMODEL_LINEAR = 4
};
#define PMODEL_KIND_COUNT 5     // sizes the per-kind accumulators

// ---------------------------------------------------------------------
// Mains-coherent measurement window
// ---------------------------------------------------------------------
// The window has to span a whole number of cycles of THREE things at once:
// the excitation, 50 Hz, and 60 Hz. Anything less and mains leaks into the
// average as a beat that looks exactly like a slow biological drift.
//
// 50 and 60 Hz are both coherent on any multiple of 100 ms (5 cycles at 50,
// 6 at 60), so the grid is k * 100 ms, and the extra requirement is that
// k * freqHz be a multiple of 10 -- which makes the window an integer number
// of excitation cycles too.
//
// This was not being done. The stored window was 333 ms: 9.99 excitation
// cycles at 30 Hz, 16.65 cycles of 50 Hz, 19.98 of 60 Hz -- coherent with
// nothing. Worse, 333 ms was the preset labelled "Precise" and recommended
// for calibration and overnight logging, while the compiled default of
// 200 ms (6/10/12 cycles) was exactly right.
#define COH_GRID_MS        100UL     // mains-coherent for both 50 and 60 Hz
#define COH_MAX_WINDOW_MS  3000UL

static inline uint32_t coherentWindowMs(uint32_t freqHz, uint32_t wantMs, bool* exact) {
  if (exact) *exact = false;
  if (freqHz == 0 || wantMs == 0) return wantMs;

  uint32_t best = 0, bestErr = 0xFFFFFFFFUL;
  for (uint32_t k = 1; k * COH_GRID_MS <= COH_MAX_WINDOW_MS; ++k) {
    if (((k * freqHz) % 10UL) != 0UL) continue;   // not whole excitation cycles
    const uint32_t t = k * COH_GRID_MS;
    const uint32_t err = (t > wantMs) ? (t - wantMs) : (wantMs - t);
    if (err < bestErr) { bestErr = err; best = t; }
  }
  if (best) { if (exact) *exact = true; return best; }

  // Unreachable for any integer freqHz: k = 10 makes k*freqHz a multiple of
  // 10 whatever freqHz is, so 1000 ms is always coherent with all three.
  // (Discovered by the test that assumed 33 Hz would be awkward -- it is
  // not; 33 Hz snaps to 1000 ms, 33 excitation cycles, 50 and 60 mains.)
  // Kept as a guard for a non-integer or out-of-range frequency, and it
  // leaves `exact` false so the UI never claims mains rejection it lacks.
  const uint32_t per = (1000UL + freqHz / 2) / freqHz;
  if (per == 0) return wantMs;
  uint32_t cycles = (wantMs + per / 2) / per;
  if (cycles == 0) cycles = 1;
  return cycles * per;
}

// ---------------------------------------------------------------------
// Predict R from Vpp using explicit model parameters
// ---------------------------------------------------------------------
// Returns -1 for "cannot", never a plausible-looking number. Callers test
// for > 0; a NaN or a negative root must not reach the caller as a value.
static inline float precisionPredictWith(uint8_t kind, float A, float B, float vppMv) {
  if (!isfinite(vppMv) || vppMv <= 0.0f) return -1.0f;
  float r = -1.0f;
  switch (kind) {
    case PMODEL_DIVIDER:
      if (!(A > vppMv)) return -1.0f;
      r = B * vppMv / (A - vppMv);
      break;
    case PMODEL_SERIES:
      r = (A / vppMv) - B;
      break;
    case PMODEL_POWER:
      if (!(A > 0.0f) || fabsf(B) < 1e-6f) return -1.0f;
      r = powf(vppMv / A, 1.0f / B);
      break;
    case PMODEL_LINEAR:
      if (!(A > 0.0f)) return -1.0f;
      r = (vppMv - B) / A;
      break;
    default: return -1.0f;
  }
  return (isfinite(r) && r > 0.0f) ? r : -1.0f;
}

// ---------------------------------------------------------------------
// dR/dV -- how many ohms one millivolt of noise is worth
// ---------------------------------------------------------------------
// This is the whole argument for the current source. The DIVIDER case
// squares (A - V) in its denominator, so the uncertainty runs away exactly
// where the readings are largest -- a millivolt is worth far more ohms at
// 100 k than at 10 k. The LINEAR case is a constant 1/A: the same millivolt
// costs the same ohms everywhere.
//
// Returns NaN when the slope is undefined. NaN here means "no uncertainty
// figure", which is honest; a zero would mean "perfectly certain", which
// would be a lie.
static inline float precisionDRdVWith(uint8_t kind, float A, float B,
                                      float vppMv, float resolvedOhms) {
  switch (kind) {
    case PMODEL_DIVIDER: {          // R = B*V/(A-V)   -> dR/dV = A*B/(A-V)^2
      const float d = A - vppMv;
      if (d > 1e-6f) return (A * B) / (d * d);
      return NAN;
    }
    case PMODEL_SERIES:             // R = A/V - B     -> dR/dV = -A/V^2
      if (vppMv == 0.0f) return NAN;
      return -A / (vppMv * vppMv);
    case PMODEL_POWER:              // R = (V/A)^(1/B) -> dR/dV = R/(B*V)
      if (fabsf(B) > 1e-6f && vppMv != 0.0f) return resolvedOhms / (B * vppMv);
      return NAN;
    case PMODEL_LINEAR:             // R = (V-B)/A     -> dR/dV = 1/A
      if (A > 0.0f) return 1.0f / A;
      return NAN;
    default: return NAN;
  }
}

// ---------------------------------------------------------------------
// Warm-up gate
// ---------------------------------------------------------------------
// Measured, not assumed. The same 300 ms coherent window on a fixed 33 k
// reference gave 37-40 % worse scatter at 189 s uptime than at 378 s
// (F = 2.60 and 2.88, p = 3.0e-4 and 7.7e-5). The instrument is still
// settling and NOTHING IN THE READING SHOWS IT: vpp looks clean, sigma
// looks plausible, isfinite() passes. Only the clock knows.
// ---------------------------------------------------------------------
// Drive dropout watchdog: should we force a re-attach?
// ---------------------------------------------------------------------
// Pure so the cooldown can be tested without waiting five minutes. The
// caller supplies the clock.
//
// Re-attaching is not free -- it restarts the LEDC timer and disturbs the
// operating point the coupling capacitor spent 650 ms settling into -- so
// this must fire rarely: only after a long run of unresolvable readings,
// and never more often than the cooldown.
static inline bool driveShouldReattach(uint32_t rejectStreak,
                                       uint32_t stuckCycles,
                                       bool     everReattached,
                                       uint32_t msSinceLastReattach,
                                       uint32_t cooldownMs) {
  if (rejectStreak < stuckCycles) return false;
  if (everReattached && msSinceLastReattach < cooldownMs) return false;
  return true;
}

// Which nodes are allowed to testify about the excitation.
//
// The watchdog above counts unresolvable readings as evidence that the drive
// has died. That inference is only valid from a node that WOULD resolve if the
// drive were healthy. A channel with no usable calibration curve cannot resolve
// under any circumstances, so its rejections say nothing about the drive -- and
// counting them is a category error that manufactures a dead-drive verdict out
// of a channel nobody has wired yet.
//
// Observed 12 Sep 2026: node 2 was configured but had no Rref fitted, so every
// cycle it contributed a rejection. driveRejectStreak reached 41 and the drive
// was re-attached twice in 25 minutes while node 0 was measuring 241 mV
// perfectly well. Each re-attach restarts the LEDC timer and disturbs the
// coupling-cap settle, so the phantom channel was adding noise to the real one.
typedef enum {
  DRIVE_OBS_IGNORE = 0,   // cannot testify -- leave the streak untouched
  DRIVE_OBS_CLEAR  = 1,   // resolved, so the excitation is demonstrably alive
  DRIVE_OBS_COUNT  = 2    // a witness rejected -- evidence of a dead drive
} DriveObservation;

static inline DriveObservation driveClassifyObservation(bool calibrationReady,
                                                        bool resolved) {
  // Order matters: resolving proves the drive regardless of anything else.
  if (resolved)          return DRIVE_OBS_CLEAR;
  if (!calibrationReady) return DRIVE_OBS_IGNORE;
  return DRIVE_OBS_COUNT;
}

#define WARMUP_SETTLE_MS     600000UL   // 10 min
static inline bool warmUpAt(uint32_t uptimeMs) { return uptimeMs < WARMUP_SETTLE_MS; }

#endif // PLANTAE_MATH_H
