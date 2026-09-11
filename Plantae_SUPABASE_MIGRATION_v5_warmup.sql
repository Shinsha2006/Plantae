-- ===========================================================================
--  Migration v5 -- warm-up flag and provenance
-- ===========================================================================
--
--  The firmware now sends two things this table cannot store, and PostgREST
--  drops unknown keys silently. That is the same silent-data-loss shape as
--  calibration_reference_ohms in v3: the device had "always sent these two"
--  and nobody noticed for weeks. Add the columns before trusting the flag.
--
--  warm_up
--    True for any reading taken within 10 minutes of power-up. Measured, not
--    assumed: the same 300 ms coherent window on a fixed 33 k reference gave
--    37-40 % worse scatter at 189 s uptime than at 378 s (F = 2.60 and 2.88,
--    p = 3.0e-4 and 7.7e-5). Nothing in the reading itself shows it.
--
--  provenance (inside the existing `extra` jsonb -- no column needed)
--    One word per published quantity: measured / derived / degraded /
--    warming_up / not_yet / no_sensor / unavailable. null already meant
--    "not a measurement"; this says WHY, so the dashboard stops guessing.
-- ---------------------------------------------------------------------------

alter table public.telemetry_logs
  add column if not exists warm_up boolean;

comment on column public.telemetry_logs.warm_up is
  'Reading taken within WARMUP_SETTLE_MS (10 min) of device power-up. '
  'Measured to carry 37-40 % worse scatter. Exclude from trend analysis.';

-- Partial index: the analysis path almost always wants the settled rows.
create index if not exists telemetry_logs_settled_idx
  on public.telemetry_logs (device_id, node_index, measured_at desc)
  where warm_up is not true;

-- ---------------------------------------------------------------------------
--  The view the dashboard and every analysis should read instead of the
--  raw table. Rows with warm_up = true are still stored -- a suppressed
--  reading is an invisible gap, and an invisible gap gets explained away
--  later -- they are simply not in this view.
--
--  warm_up IS NOT TRUE, not = false: rows written before this migration
--  have NULL there and predate the flag, so they are treated as settled
--  rather than silently vanishing from every historical chart.
-- ---------------------------------------------------------------------------
create or replace view public.telemetry_settled as
  select * from public.telemetry_logs
   where warm_up is not true;

comment on view public.telemetry_settled is
  'telemetry_logs minus warm-up readings. Default source for trends and '
  'for the Phase 0 variance estimates. Pre-migration rows (warm_up NULL) '
  'are included.';

-- ---------------------------------------------------------------------------
--  v5b -- the ingest path, applied 11 Sep 2026
--
--  Adding the column was only half the job. The device does not INSERT; it
--  calls push_device_telemetry(p_device_id, p_device_token, p_rows), and that
--  function's jsonb_to_recordset(...) column list is the real schema as far
--  as ingest is concerned. A key absent from that list is discarded with no
--  error and no warning.
--
--  Symptom: telemetry_logs.warm_up existed, the firmware was sending the
--  flag, rows arrived -- and every warm_up was NULL.
--
--  This is the THIRD time this shape has bitten the project. The function
--  already carried a comment about calibration_reference_ohms being "dropped
--  silently by the previous migration".
--
--  RULE: when the firmware starts sending a new field, change BOTH
--        1. the table   (alter table ... add column)
--        2. the RPC     (jsonb_to_recordset list + insert + select)
--        and then verify a real row carries it, rather than assuming.
--
--  The full CREATE OR REPLACE is applied as migration
--  v5b_push_device_telemetry_accepts_warm_up; it adds exactly three things
--  to push_device_telemetry:
--      insert column list ... device_uptime_ms, warm_up,
--      select list        ... r.device_uptime_ms, r.warm_up,
--      recordset          ... warm_up  boolean,
-- ---------------------------------------------------------------------------
