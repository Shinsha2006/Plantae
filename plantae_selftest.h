// =====================================================================
//  plantae_selftest.h -- assertions over plantae_math.h
// =====================================================================
//
//  One copy of the checks, two places to run them:
//
//    * the firmware exposes them at GET /selftest, so the instrument can
//      be asked on the bench (or on stage) whether its own arithmetic is
//      still what it was;
//    * tests/test_math.cpp runs the identical list natively and exits
//      non-zero on failure, for when a host compiler is available.
//
//  Every check below corresponds to a bug that actually shipped, or to a
//  property that a future edit could quietly break. A test that has never
//  had a chance of failing is not earning its place -- don't add those.
//
#ifndef PLANTAE_SELFTEST_H
#define PLANTAE_SELFTEST_H

#include "plantae_math.h"

// Reported per check. `detail` is static storage or nullptr -- never a
// pointer into a temporary.
typedef void (*PlantaeCheckFn)(void* ctx, const char* name, bool pass,
                               const char* detail);

static inline bool plantaeApproxEq(float a, float b, float tolFrac) {
  if (!isfinite(a) || !isfinite(b)) return false;
  const float scale = fabsf(b) > 1e-9f ? fabsf(b) : 1.0f;
  return fabsf(a - b) <= tolFrac * scale;
}

// Returns the number of FAILED checks. Zero is a pass.
static inline int plantaeSelfTest(PlantaeCheckFn report, void* ctx) {
  int failed = 0;
  bool ok; const char* d;
  #define CHK(name, cond, detail) do {                        \
      ok = (cond); d = (detail);                              \
      if (!ok) ++failed;                                      \
      if (report) report(ctx, (name), ok, d);                 \
    } while (0)

  // -----------------------------------------------------------------
  // Coherent window. The real bug: 333 ms shipped as the "Precise"
  // preset and was coherent with nothing.
  // -----------------------------------------------------------------
  {
    bool exact = false;
    CHK("window/333ms-at-30Hz-snaps-to-300",
        coherentWindowMs(30, 333, &exact) == 300UL && exact,
        "the shipped bug: 333 ms is 9.99 excitation cycles, 16.65 of 50 Hz");

    CHK("window/200ms-at-30Hz-already-coherent",
        coherentWindowMs(30, 200, &exact) == 200UL && exact,
        "6 excitation, 10 of 50 Hz, 12 of 60 Hz");

    // Property: whatever comes back marked exact MUST be whole cycles of
    // all three. This is the check that a future 'optimisation' trips.
    bool allCoherent = true;
    for (uint32_t f = 10; f <= 200; f += 10) {
      for (uint32_t want = 100; want <= 1000; want += 50) {
        bool ex = false;
        const uint32_t w = coherentWindowMs(f, want, &ex);
        if (!ex) continue;
        if ((w % 100UL) != 0UL) { allCoherent = false; break; }   // 50 and 60 Hz
        if (((w * f) % 1000UL) != 0UL) { allCoherent = false; break; } // excitation
      }
      if (!allCoherent) break;
    }
    CHK("window/exact-implies-whole-cycles-of-all-three", allCoherent,
        "swept 10-200 Hz x 100-1000 ms");

    // There is no awkward frequency. k = 10 makes k*f a multiple of 10 for
    // any integer f, so 1000 ms is coherent with everything. This check was
    // originally written the other way round, assuming 33 Hz would fail --
    // it is the reason the fallback branch is now documented as unreachable.
    bool everyFreqExact = true;
    uint32_t worstFreq = 0;
    for (uint32_t f = 1; f <= 500; ++f) {
      bool ex = false;
      coherentWindowMs(f, 300, &ex);
      if (!ex) { everyFreqExact = false; worstFreq = f; break; }
    }
    (void)worstFreq;
    CHK("window/every-integer-freq-has-a-coherent-window", everyFreqExact,
        "k=10 always works; the fallback branch should be unreachable");

    // The cost of that: an odd frequency can only be coherent at 1 s, so
    // asking for 300 ms at 33 Hz silently buys a 3.3x longer measurement.
    // Worth a test because it is a surprise, not because it is wrong.
    bool ex33 = false;
    CHK("window/33Hz-300ms-request-costs-1000ms",
        coherentWindowMs(33, 300, &ex33) == 1000UL && ex33,
        "33 Hz is coherent only at 1000/2000/3000 ms");
  }

  // -----------------------------------------------------------------
  // Calibration models
  // -----------------------------------------------------------------
  {
    // LINEAR round-trip: a current source at 0.012 mV/ohm with 4 mV offset.
    const float A = 0.012f, B = 4.0f, R = 33000.0f;
    const float v = A * R + B;
    CHK("model/linear-round-trip",
        plantaeApproxEq(precisionPredictWith(PMODEL_LINEAR, A, B, v), R, 1e-4f),
        "V = A*R + B inverted back to R");

    // DIVIDER round-trip, so the comparison below is fair.
    const float K = 900.0f, Rs = 10000.0f;
    const float vd = K * R / (Rs + R);
    CHK("model/divider-round-trip",
        plantaeApproxEq(precisionPredictWith(PMODEL_DIVIDER, K, Rs, vd), R, 1e-3f),
        "V = K*R/(Rs+R) inverted back to R");

    // Refusal, not invention. Every one of these must be -1, never a
    // plausible-looking float. This is the project's oldest failure mode.
    CHK("model/refuses-zero-vpp",
        precisionPredictWith(PMODEL_LINEAR, A, B, 0.0f) < 0.0f, nullptr);
    CHK("model/refuses-negative-vpp",
        precisionPredictWith(PMODEL_LINEAR, A, B, -5.0f) < 0.0f, nullptr);
    CHK("model/refuses-nan-vpp",
        precisionPredictWith(PMODEL_LINEAR, A, B, NAN) < 0.0f, nullptr);
    CHK("model/refuses-vpp-above-divider-rail",
        precisionPredictWith(PMODEL_DIVIDER, K, Rs, K + 1.0f) < 0.0f,
        "V > K is physically impossible for a divider");
    CHK("model/refuses-unknown-kind",
        precisionPredictWith(PMODEL_NONE, A, B, 100.0f) < 0.0f, nullptr);
    CHK("model/linear-refuses-negative-slope",
        precisionPredictWith(PMODEL_LINEAR, -0.01f, B, 100.0f) < 0.0f, nullptr);
  }

  // -----------------------------------------------------------------
  // dR/dV -- the entire case for the current source, pinned
  // -----------------------------------------------------------------
  {
    const float A = 0.012f, B = 4.0f;
    const float s1 = precisionDRdVWith(PMODEL_LINEAR, A, B, 100.0f, 8000.0f);
    const float s2 = precisionDRdVWith(PMODEL_LINEAR, A, B, 900.0f, 74600.0f);
    CHK("sensitivity/linear-is-constant-across-range",
        plantaeApproxEq(s1, s2, 1e-6f) && plantaeApproxEq(s1, 1.0f / A, 1e-6f),
        "a millivolt costs the same ohms at 10 k as at 100 k");

    const float K = 900.0f, Rs = 10000.0f;
    const float d1 = precisionDRdVWith(PMODEL_DIVIDER, K, Rs, 450.0f, 10000.0f);
    const float d2 = precisionDRdVWith(PMODEL_DIVIDER, K, Rs, 818.0f, 100000.0f);
    CHK("sensitivity/divider-runs-away-at-high-R",
        isfinite(d1) && isfinite(d2) && d2 > 10.0f * d1,
        "why the divider cannot measure a dry plant: >10x worse at 100 k");

    CHK("sensitivity/undefined-is-nan-not-zero",
        !isfinite(precisionDRdVWith(PMODEL_LINEAR, 0.0f, B, 100.0f, 1000.0f)),
        "zero would read as 'perfectly certain'");
  }

  // -----------------------------------------------------------------
  // Drive dropout watchdog
  // -----------------------------------------------------------------
  // The device sat dead for hours because nothing re-attached the drive.
  // These pin both halves: it must fire when stuck, and must not thrash.
  {
    const uint32_t STUCK = 120, COOL = 300000;
    CHK("drive/quiet-below-threshold",
        !driveShouldReattach(119, STUCK, false, 0, COOL),
        "one short run of rejects is routine, not a dead drive");
    CHK("drive/fires-at-threshold",
        driveShouldReattach(120, STUCK, false, 0, COOL),
        "first time stuck, nothing to wait for");
    CHK("drive/respects-cooldown",
        !driveShouldReattach(500, STUCK, true, COOL - 1, COOL),
        "re-attach disturbs a 650 ms coupling-cap settle; must not thrash");
    CHK("drive/fires-again-after-cooldown",
        driveShouldReattach(120, STUCK, true, COOL, COOL), nullptr);
    CHK("drive/never-fires-while-resolving",
        !driveShouldReattach(0, STUCK, true, COOL * 10, COOL),
        "a resolving instrument must never be disturbed");

    // Who is allowed to testify that the drive is dead. Node 2 sat
    // configured-but-unwired on 12 Sep 2026 and re-attached the drive twice
    // in 25 min while node 0 was measuring 241 mV perfectly well.
    CHK("drive/uncalibrated-node-cannot-testify",
        driveClassifyObservation(false, false) == DRIVE_OBS_IGNORE,
        "a node with no curve rejects whether or not the drive is alive");
    CHK("drive/calibrated-reject-is-evidence",
        driveClassifyObservation(true, false) == DRIVE_OBS_COUNT, nullptr);
    CHK("drive/resolving-clears-the-streak",
        driveClassifyObservation(true, true) == DRIVE_OBS_CLEAR, nullptr);
    CHK("drive/resolving-outranks-calibration-state",
        driveClassifyObservation(false, true) == DRIVE_OBS_CLEAR,
        "a reading that resolved proves the excitation, whatever else is true");
  }

  // -----------------------------------------------------------------
  // Warm-up gate
  // -----------------------------------------------------------------
  CHK("warmup/at-boot", warmUpAt(0UL), nullptr);
  CHK("warmup/one-ms-before-expiry", warmUpAt(WARMUP_SETTLE_MS - 1UL), nullptr);
  CHK("warmup/exactly-at-expiry-is-clear", !warmUpAt(WARMUP_SETTLE_MS), nullptr);
  CHK("warmup/covers-the-measured-189s-case", warmUpAt(189000UL),
      "189 s uptime measured 37-40 % worse scatter than 378 s");
  CHK("warmup/378s-case-still-flagged", warmUpAt(378000UL),
      "the better of the two measured runs was still inside warm-up");

  #undef CHK
  return failed;
}

#endif // PLANTAE_SELFTEST_H
