-- v16: keep every reading, trim the bulky diagnostics on old rows.
--
-- Each row carried ~1.2 kB of device diagnostics in `extra` (trends, novelty,
-- provenance, ...). On a 500 MB database that ran out in about two weeks.
-- After 30 days only the fields the dashboard, the analysis engine and the
-- CSV actually use are kept; every measured value in its own column is
-- untouched. Chosen by the owner on 20 Nov 2026 over deleting readings.
-- (v15 was the judge view switching to the 10-reading median.)

create or replace function private.plantae_compact_old_extra(p_days integer default 30)
returns integer
language plpgsql
security definer
set search_path to ''
as $$
declare n integer;
begin
  update public.telemetry_logs t
     set extra = (
       select coalesce(jsonb_object_agg(e.key, e.value), '{}'::jsonb)
         from jsonb_each(t.extra) e
        where e.key in ('status', 'z_median10', 'z_median_n', 'out_of_cal', 'cal_min_ohm', 'cal_max_ohm',
                        'air_temp_c', 'air_rh_pct', 'air_vpd_kpa', 'ai_score', 'cal_points', 'cal_rms_pct',
                        'cal_model', 'backfilled')
     ) || jsonb_build_object('compacted', true)
   where t.created_at < now() - make_interval(days => greatest(coalesce(p_days, 30), 7))
     and jsonb_typeof(t.extra) = 'object'
     and not (t.extra ? 'compacted');
  get diagnostics n = row_count;
  return n;
end;
$$;
revoke all on function private.plantae_compact_old_extra(integer) from public, anon, authenticated;

select private.plantae_compact_old_extra(30);

-- Daily at 03:15 UTC, for rows as they pass 30 days.
select cron.schedule('plantae-compact-old-extra', '15 3 * * *', $c$select private.plantae_compact_old_extra(30)$c$);
