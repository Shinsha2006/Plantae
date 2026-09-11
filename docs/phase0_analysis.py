#!/usr/bin/env python3
"""
Phase 0 -- measure the variances the trial design currently assumes.

WHY THIS EXISTS
---------------
The trial design (8-12 plants, before/after, seven days each side) rests on
four numbers. Exactly one of them has been measured:

    sigma_r      1.72 %     MEASURED   reading-to-reading, same plant, same hour
    sigma_d      4 %        ASSUMED    day-to-day, same plant
    sigma_u      20 %       ASSUMED    plant-to-plant
    sigma_slope  5 %/week   ASSUMED    per-plant drift

sigma_slope is the one that decides everything. A before/after design cancels
sigma_u exactly -- each plant is its own control -- but it CANNOT cancel a
per-plant drift, because drift is precisely the thing that makes "after"
differ from "before" with no treatment at all. If sigma_slope really is
5 %/week, a 15 % effect over two weeks is detectable with 8 plants. If it is
12 %, it is not, and the design has to become between-plants with far more
units.

Two weeks of NOTHING -- plants logging, no treatment, no intervention --
measures all four. It is the cheapest experiment in the project and it gates
every expensive one after it.

ESTIMATOR NOTES (validated against synthetic data with known inputs)
-------------------------------------------------------------------
Three corrections are applied, each because the naive version was measurably
biased over 200 simulated runs:

  sigma_r     Pools VARIANCES, not standard deviations. Averaging sample sds
              is biased low -- it read 1.61 % against a true 1.70 % (-5.1 %).
              Pooling variances lands at -0.3 %.

  sigma_d     Uses proper residual degrees of freedom: two per plant spent on
              that plant's trend line, plus (n_days - 1) spent on the common
              day effects. Dividing by (N - 1) instead read 3.57 % against a
              true 4.00 % (-10.9 %). With the df correction, +1.8 %.

  sigma_slope The spread of FITTED slopes contains the real spread plus the
              noise in estimating each slope, Var = sigma_d^2 / Sxx. Over a
              short run that noise dominates: at 7 days the naive figure read
              7.12 % against a true 5.00 % (+42 %). Both the raw and the
              noise-corrected value are reported, because the raw is an upper
              bound and the correction can over-subtract. Under-reporting
              drift is the dangerous direction -- it makes the design look
              better than it is -- so read them as a range, and take the run
              seriously only when they agree.

HOW TO GET THE DATA
-------------------
Run this against Supabase, save as CSV, point the script at it:

    copy (
      select device_id, node_index, measured_at, impedance_z, impedance_z_comp25
        from public.telemetry_settled          -- warm-up rows already excluded
       where measured_at >= now() - interval '14 days'
         and impedance_z is not null
         and resolve_method = 'interp'         -- see below
       order by device_id, node_index, measured_at
    ) to stdout with csv header;

resolve_method = 'interp' matters. About 16 % of logged readings resolve by
'anchor' instead: the value snaps to the nearest stored calibration point and
is reported as that point's exact nominal. Measured on 100,872 real rows,
7,513 of them reported an exact round number while the raw millivolts varied
by up to 15.7 mV either side. Those readings are quantised, not precise, and
including them biases every variance estimate downward -- which is the one
direction that matters here, because these numbers decide how many plants the
trial needs.

USAGE
    python phase0_analysis.py readings.csv
    python phase0_analysis.py --self-test      # synthetic data, known answers
    python phase0_analysis.py --validate       # bias sweep over 200 seeds

Numpy only -- there is no scipy or statsmodels on the development machine.
"""

import csv
import math
import sys
from collections import defaultdict

import numpy as np

# Everything is done in log10(ohms). A percentage change is then a constant
# additive shift regardless of the plant's absolute impedance, which is what
# makes plants with very different baselines comparable at all.
PCT = lambda p: math.log10(1.0 + p / 100.0)
UNPCT = lambda x: (10.0 ** x - 1.0) * 100.0

MIN_READS_PER_DAY = 3       # below this a day-mean is too noisy to use
MIN_DAYS_PER_PLANT = 5      # below this a per-plant slope is meaningless
MIN_DAYS_FOR_DRIFT = 10     # below this the slope is mostly estimation noise


def load(path):
    """Read the CSV export into {plant_key: [(day_string, log10_ohms), ...]}."""
    rows = defaultdict(list)
    with open(path, newline="", encoding="utf-8") as f:
        for r in csv.DictReader(f):
            z = r.get("impedance_z_comp25") or r.get("impedance_z")
            if not z:
                continue
            try:
                zv = float(z)
            except ValueError:
                continue
            if not zv > 0:
                continue
            ts = (r.get("measured_at") or "").strip()
            if len(ts) < 10:
                continue
            key = (r.get("device_id", "?"), r.get("node_index", "0"))
            rows[key].append((ts[:10], math.log10(zv)))
    return rows


def estimate(rows):
    """-> dict of variance components in log10 units, or None if too little data."""
    # ---- collapse to one mean per plant per day --------------------------
    # The day-mean is the unit of analysis. Readings inside one day are NOT
    # independent draws -- they share that day's conditions -- and treating
    # them as independent is the pseudoreplication that made an earlier naive
    # test report a 4.5 % nominal false-positive rate as 86 %.
    daymean, within_var = {}, []
    for key, obs in rows.items():
        byday = defaultdict(list)
        for day, y in obs:
            byday[day].append(y)
        keep = {}
        for day, ys in byday.items():
            if len(ys) < MIN_READS_PER_DAY:
                continue
            a = np.asarray(ys)
            keep[day] = float(a.mean())
            within_var.append(float(a.var(ddof=1)))
        if len(keep) >= MIN_DAYS_PER_PLANT:
            daymean[key] = keep

    if len(daymean) < 2:
        return None

    all_days = sorted({d for v in daymean.values() for d in v})
    ix = {d: i for i, d in enumerate(all_days)}
    n_plants, n_days = len(daymean), len(all_days)

    # ---- sigma_r : within-day, reading to reading ------------------------
    # Pool variances. Averaging sample sds is biased low by the c4 factor.
    sigma_r = math.sqrt(float(np.mean(within_var))) if within_var else float("nan")

    # ---- sigma_u : plant to plant ----------------------------------------
    plant_means = np.array([np.mean(list(v.values())) for v in daymean.values()])
    sigma_u = float(plant_means.std(ddof=1))

    # ---- the common day effect (the weather everyone shares) -------------
    # Subtracting this is Tier 0 fleet correction. What remains is the part of
    # a day's movement that belongs to THAT plant, which is what sigma_d is
    # meant to be. Skip this step and sigma_d absorbs the weather.
    common = np.zeros(n_days)
    for d, i in ix.items():
        devs = [v[d] - np.mean(list(v.values())) for v in daymean.values() if d in v]
        if len(devs) >= 2:
            common[i] = float(np.mean(devs))

    # ---- sigma_d and sigma_slope -----------------------------------------
    sse, n_pts, slopes, sxx = 0.0, 0, [], []
    for key, v in daymean.items():
        days = sorted(v)
        xs = np.array([ix[d] for d in days], dtype=float)
        ys = np.array([v[d] for d in days], dtype=float) - common[[ix[d] for d in days]]
        b, a = np.polyfit(xs, ys, 1)          # ys ~ a + b*x
        slopes.append(b * 7.0)                # log10 units per WEEK
        resid = ys - (a + b * xs)
        sse += float(resid @ resid)
        n_pts += len(days)
        sxx.append(float(np.sum((xs - xs.mean()) ** 2)))

    # df: 2 per plant to its trend line, (n_days - 1) to the common effects
    df = max(1.0, n_pts - 2.0 * n_plants - (n_days - 1.0))
    var_d = sse / df
    sigma_d = math.sqrt(var_d)

    # The observed spread of fitted slopes is the true spread PLUS the noise
    # in fitting each one. Report both; the raw is an upper bound.
    var_obs = float(np.var(slopes, ddof=1))
    var_noise = float(np.mean([var_d / s for s in sxx if s > 0])) * 49.0
    sigma_slope_raw = math.sqrt(var_obs)
    sigma_slope = math.sqrt(max(0.0, var_obs - var_noise))

    return dict(n_plants=n_plants, n_days=n_days, n_pts=n_pts,
                sigma_r=sigma_r, sigma_d=sigma_d, sigma_u=sigma_u,
                sigma_slope=sigma_slope, sigma_slope_raw=sigma_slope_raw,
                noise_share=(var_noise / var_obs) if var_obs > 0 else float("nan"))


def analyse(rows):
    e = estimate(rows)
    if e is None:
        print("Need at least 2 plants with >= %d usable days (>= %d readings each)."
              % (MIN_DAYS_PER_PLANT, MIN_READS_PER_DAY))
        return 1

    print("Phase 0 -- %d plants, %d days, %d plant-days"
          % (e["n_plants"], e["n_days"], e["n_pts"]))
    print()
    print("  %-14s %10s   %s" % ("", "measured", "previously"))
    print("  %-14s %8.2f %%   %s" % ("sigma_r", UNPCT(e["sigma_r"]), "1.72 %  (measured)"))
    print("  %-14s %8.2f %%   %s" % ("sigma_d", UNPCT(e["sigma_d"]), "4 %     (assumed)"))
    print("  %-14s %8.2f %%   %s" % ("sigma_u", UNPCT(e["sigma_u"]), "20 %    (assumed)"))
    print("  %-14s %8.2f %%   %s" % ("sigma_slope", UNPCT(e["sigma_slope"]), "5 %/wk  (assumed)"))
    print("  %-14s %8.2f %%   %s" % ("  (raw spread)", UNPCT(e["sigma_slope_raw"]),
                                     "upper bound, includes fitting noise"))
    print()

    # ---- is this run even long enough to see drift? -----------------------
    lo, hi = UNPCT(e["sigma_slope"]), UNPCT(e["sigma_slope_raw"])
    if e["n_days"] < MIN_DAYS_FOR_DRIFT or e["noise_share"] > 0.5:
        print("WARNING -- this run cannot measure drift.")
        print("  %.0f %% of the spread in fitted slopes is fitting noise, not drift."
              % (100.0 * e["noise_share"]))
        print("  %d days is too few. Keep logging to at least %d before deciding"
              % (e["n_days"], MIN_DAYS_FOR_DRIFT))
        print("  anything about the design. Every other number above is usable.")
        print()
        return 0

    # ---- what it means for the design -------------------------------------
    print("Design consequence  (drift is somewhere in %.1f-%.1f %%/week)" % (lo, hi))
    if hi <= 6.0:
        print("  Before/after holds. Per-plant drift stays well below the 15 %")
        print("  effect being looked for; 8-12 plants remains the right size.")
    elif hi <= 12.0:
        print("  Before/after is marginal. Drift over two weeks is the same order")
        print("  as the effect being looked for. Keep the design, but add a")
        print("  concurrent untreated control group -- difference-in-differences")
        print("  removes the COMMON drift, though not the per-plant spread.")
    else:
        print("  Before/after does NOT hold. Drift swamps a 15 % effect. Switch to")
        print("  a between-plants design with a concurrent control, and re-run the")
        print("  power calculation from these numbers.")
    print()
    print("These replace the ASSUMED rows in the protocol's variance ledger.")
    print("Re-run the power table with them before committing to a plant count.")
    return 0


# ---------------------------------------------------------------------------
#  Synthetic data, for checking the estimator rather than the plants
# ---------------------------------------------------------------------------
TRUE = dict(r=1.7, d=4.0, u=20.0, slope=5.0)


def simulate(seed, n_plants=10, n_days=14, n_reads=6):
    rng = np.random.default_rng(seed)
    t = dict(r=PCT(TRUE["r"]), d=PCT(TRUE["d"]),
             u=PCT(TRUE["u"]), slope=PCT(TRUE["slope"]) / 7.0)
    rows = defaultdict(list)
    day_common = rng.normal(0, PCT(3.0), n_days)      # weather everyone shares
    for p in range(n_plants):
        base = 4.5 + rng.normal(0, t["u"])
        drift = rng.normal(0, t["slope"])
        for d in range(n_days):
            level = base + drift * d + day_common[d] + rng.normal(0, t["d"])
            for _ in range(n_reads):
                rows[("dev", str(p))].append(
                    ("2026-09-%02d" % (d + 1), level + rng.normal(0, t["r"])))
    return rows


def self_test():
    print("self-test: 10 plants x 14 days x 6 reads")
    print("           true inputs: sigma_r %.2f %%, sigma_d %.2f %%, "
          "sigma_u %.2f %%, sigma_slope %.2f %%/wk"
          % (TRUE["r"], TRUE["d"], TRUE["u"], TRUE["slope"]))
    print()
    return analyse(simulate(7))


def validate(n_seeds=200):
    """Bias sweep. This is what the ESTIMATOR NOTES above are derived from."""
    designs = [(10, 14, 6), (4, 14, 6), (20, 14, 20), (8, 7, 6), (8, 21, 6)]
    keys = ["sigma_r", "sigma_d", "sigma_u", "sigma_slope", "sigma_slope_raw"]
    truth = [TRUE["r"], TRUE["d"], TRUE["u"], TRUE["slope"], TRUE["slope"]]
    # The pass criterion covers the design space the protocol actually
    # recommends: 8+ plants, 10+ days. The other rows are printed because
    # they show where the estimator stops working -- 4 plants gives a
    # variance estimate 3 degrees of freedom, and 7 days cannot separate
    # drift from fitting noise at all. Those are real limits of the data,
    # not defects to tune away, so they are shown and excluded.
    print("%d seeds per design; bias against known inputs\n" % n_seeds)
    print("%-26s %s" % ("design", "  ".join("%-18s" % k for k in keys)))
    worst, worst_at = 0.0, "-"
    for np_, nd, nr in designs:
        in_scope = (np_ >= 8 and nd >= MIN_DAYS_FOR_DRIFT)
        vals = [v for v in (estimate(simulate(s, np_, nd, nr))
                            for s in range(n_seeds)) if v]
        cells = []
        for k, tv in zip(keys, truth):
            m = float(np.mean([UNPCT(v[k]) for v in vals]))
            bias = 100.0 * (m - tv) / tv
            if in_scope and abs(bias) > worst:
                worst, worst_at = abs(bias), "%s at %d plants x %dd" % (k, np_, nd)
            cells.append("%6.2f %% (%+5.1f%%)" % (m, bias))
        label = "%d plants x %dd x %dr" % (np_, nd, nr)
        print("%-26s %s" % (label if in_scope else label + "  *", "  ".join(cells)))
    print("\n*  outside the recommended design space -- shown to mark the limits,")
    print("   not counted below. 4 plants leaves a variance estimate 3 df;")
    print("   7 days cannot separate drift from fitting noise.")
    print("\nworst in-scope bias: %.1f %% (%s)" % (worst, worst_at))
    return 0 if worst < 10.0 else 1


if __name__ == "__main__":
    if len(sys.argv) == 2 and sys.argv[1] == "--self-test":
        sys.exit(self_test())
    if len(sys.argv) == 2 and sys.argv[1] == "--validate":
        sys.exit(validate())
    if len(sys.argv) != 2:
        print(__doc__)
        sys.exit(2)
    sys.exit(analyse(load(sys.argv[1])))
