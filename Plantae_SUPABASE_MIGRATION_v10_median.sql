-- v10: the device's 10-reading median, stored beside every raw reading.
--
-- Raw impedance_z is untouched. Two new columns, filled by the existing
-- insert trigger from the device's extra JSON:
--   z_median10  median of the channel's last 10 readings (null on older rows)
--   out_of_cal  true when the raw reading lies outside the calibration
--               resistors' span, i.e. it was extrapolated
-- Charts and daily summaries use the median where it exists and fall back
-- to the raw value on older rows; they also return the raw average so the
-- two can be compared.

alter table public.telemetry_logs add column if not exists z_median10 double precision;
alter table public.telemetry_logs add column if not exists out_of_cal boolean;

create or replace function private.telemetry_copy_air()
returns trigger
language plpgsql
set search_path to ''
as $$
begin
  if new.extra is not null and jsonb_typeof(new.extra) = 'object' then
    if jsonb_typeof(new.extra->'air_temp_c') = 'number' then new.air_temp_c := (new.extra->>'air_temp_c')::numeric; end if;
    if jsonb_typeof(new.extra->'air_rh_pct') = 'number' then new.air_rh_pct := (new.extra->>'air_rh_pct')::numeric; end if;
    if jsonb_typeof(new.extra->'z_median10') = 'number' then new.z_median10 := (new.extra->>'z_median10')::double precision; end if;
    if jsonb_typeof(new.extra->'out_of_cal') = 'boolean' then new.out_of_cal := (new.extra->>'out_of_cal')::boolean; end if;
  end if;
  return new;
end;
$$;

drop function if exists public.plantae_candles(text, integer, integer, timestamptz, timestamptz);
create function public.plantae_candles(
  p_device_id   text,
  p_node        integer,
  p_bucket_sec  integer,
  p_from        timestamptz default null,
  p_to          timestamptz default null
)
returns table (
  bucket      timestamptz,
  open        double precision,
  high        double precision,
  low         double precision,
  close       double precision,
  readings    integer,
  quality_pct numeric,
  leaf_temp_c numeric,
  avg_z       double precision,
  avg_z25     double precision,
  air_temp_c  numeric,
  air_rh_pct  numeric,
  avg_raw     double precision,
  median_rows integer,
  out_of_cal  integer
)
language plpgsql
stable
security invoker
set search_path = ''
as $$
begin
  return query
  select
    date_bin(make_interval(secs => greatest(p_bucket_sec, 10)), t.created_at, timestamptz '2000-01-01'),
    (array_agg(coalesce(t.z_median10, t.impedance_z) order by t.created_at asc))[1],
    max(coalesce(t.z_median10, t.impedance_z)),
    min(coalesce(t.z_median10, t.impedance_z)),
    (array_agg(coalesce(t.z_median10, t.impedance_z) order by t.created_at desc))[1],
    count(*)::integer,
    round(avg(t.measurement_quality_pct), 1),
    round(avg(t.temperature_c), 2),
    avg(coalesce(t.z_median10, t.impedance_z)),
    avg(nullif(t.impedance_z_comp25, 0))::double precision,
    round(avg(t.air_temp_c), 2),
    round(avg(t.air_rh_pct), 1),
    avg(t.impedance_z),
    (count(*) filter (where t.z_median10 is not null))::integer,
    (count(*) filter (where t.out_of_cal))::integer
  from public.telemetry_logs t
  where t.device_id = p_device_id
    and t.created_at >= coalesce(p_from, timestamptz '-infinity')
    and t.created_at <  coalesce(p_to,   timestamptz 'infinity')
    and t.node_index = p_node
    and t.impedance_z > 0
    and t.warm_up is not true
  group by 1
  order by 1 desc
  limit 5000;
end;
$$;
revoke all on function public.plantae_candles(text, integer, integer, timestamptz, timestamptz) from public, anon;
grant execute on function public.plantae_candles(text, integer, integer, timestamptz, timestamptz) to authenticated, service_role;

drop function if exists public.plantae_daily(text, integer, integer, integer);
create function public.plantae_daily(p_device_id text, p_node integer, p_days integer default 14, p_tz_offset_min integer default 480)
returns table (
  day          date,
  readings     integer,
  avg_z        double precision,
  median_z     double precision,
  p05_z        double precision,
  p95_z        double precision,
  min_z        double precision,
  max_z        double precision,
  outliers     integer,
  leaf_temp_c  numeric,
  air_temp_c   numeric,
  air_rh_pct   numeric,
  out_of_cal   integer,
  median_rows  integer
)
language plpgsql
stable
security invoker
set search_path = ''
as $$
begin
  return query
  with r as (
    select (t.created_at + make_interval(mins => p_tz_offset_min))::date as d,
           t.impedance_z as raw, coalesce(t.z_median10, t.impedance_z) as z,
           t.temperature_c, t.air_temp_c, t.air_rh_pct, t.out_of_cal, t.z_median10
    from public.telemetry_logs t
    where t.device_id = p_device_id
      and t.node_index = p_node
      and t.created_at >= now() - make_interval(days => greatest(1, least(coalesce(p_days, 14), 90)) + 1)
      and t.impedance_z > 0
      and t.warm_up is not true
  ), q as (
    select d,
           percentile_cont(0.25) within group (order by raw) as q1,
           percentile_cont(0.75) within group (order by raw) as q3
    from r group by d
  )
  select r.d,
         count(*)::integer,
         avg(r.z),
         percentile_cont(0.5)  within group (order by r.z),
         percentile_cont(0.05) within group (order by r.z),
         percentile_cont(0.95) within group (order by r.z),
         min(r.raw), max(r.raw),
         count(*) filter (where r.raw < q.q1 - 3 * (q.q3 - q.q1) or r.raw > q.q3 + 3 * (q.q3 - q.q1))::integer,
         round(avg(r.temperature_c), 2), round(avg(r.air_temp_c), 2), round(avg(r.air_rh_pct), 1),
         (count(*) filter (where r.out_of_cal))::integer,
         (count(*) filter (where r.z_median10 is not null))::integer
  from r join q on q.d = r.d
  where r.d >= ((now() + make_interval(mins => p_tz_offset_min))::date - greatest(1, least(coalesce(p_days, 14), 90)) + 1)
  group by r.d
  order by r.d desc;
end;
$$;
revoke all on function public.plantae_daily(text, integer, integer, integer) from public, anon;
grant execute on function public.plantae_daily(text, integer, integer, integer) to authenticated, service_role;
