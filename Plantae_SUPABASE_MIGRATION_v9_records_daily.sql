-- v9: plant records and a daily summary.
--
-- 1. plantae_plant_records: what was measured and how, one row per device
--    channel: plant name, species, pot, soil, clip spacing, which leaf, when the
--    clips went on. Every paired account can read and edit it. Exports carry it.
-- 2. plantae_daily(): one row per local day with robust statistics. Low and
--    high are the 5th and 95th percentiles, so a single spike (a loose clip, a
--    10 kOhm glitch) does not become "the day's lowest". Outliers are counted
--    with Tukey's fences (more than 3 IQR outside the middle half), not removed.

create table if not exists public.plantae_plant_records (
  device_id       text not null,
  node_index      integer not null default 0,
  plant_name      text,
  species_id      text,
  pot             text,
  soil            text,
  clip_spacing_mm numeric,
  leaf            text,
  clips_on_at     timestamptz,
  notes           text,
  updated_at      timestamptz not null default now(),
  updated_by      uuid default auth.uid() references auth.users(id) on delete set null,
  primary key (device_id, node_index),
  constraint plant_records_lengths check (
    coalesce(length(plant_name), 0) <= 60 and coalesce(length(species_id), 0) <= 40 and
    coalesce(length(pot), 0) <= 120 and coalesce(length(soil), 0) <= 120 and
    coalesce(length(leaf), 0) <= 120 and coalesce(length(notes), 0) <= 1000),
  constraint plant_records_spacing check (clip_spacing_mm is null or (clip_spacing_mm > 0 and clip_spacing_mm < 1000))
);
alter table public.plantae_plant_records enable row level security;
drop policy if exists "Paired accounts read records" on public.plantae_plant_records;
create policy "Paired accounts read records" on public.plantae_plant_records for select to authenticated
  using ((select private.user_owns_plantae_device(device_id)));
drop policy if exists "Paired accounts add records" on public.plantae_plant_records;
create policy "Paired accounts add records" on public.plantae_plant_records for insert to authenticated
  with check ((select private.user_owns_plantae_device(device_id)));
drop policy if exists "Paired accounts edit records" on public.plantae_plant_records;
create policy "Paired accounts edit records" on public.plantae_plant_records for update to authenticated
  using ((select private.user_owns_plantae_device(device_id)))
  with check ((select private.user_owns_plantae_device(device_id)));

create or replace function public.plantae_daily(p_device_id text, p_node integer, p_days integer default 14, p_tz_offset_min integer default 480)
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
  air_rh_pct   numeric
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
           t.impedance_z as z, t.temperature_c, t.air_temp_c, t.air_rh_pct
    from public.telemetry_logs t
    where t.device_id = p_device_id
      and t.node_index = p_node
      and t.created_at >= now() - make_interval(days => greatest(1, least(coalesce(p_days, 14), 90)) + 1)
      and t.impedance_z > 0
      and t.warm_up is not true
  ), q as (
    select d,
           percentile_cont(0.25) within group (order by z) as q1,
           percentile_cont(0.75) within group (order by z) as q3
    from r group by d
  )
  select r.d,
         count(*)::integer,
         avg(r.z),
         percentile_cont(0.5)  within group (order by r.z),
         percentile_cont(0.05) within group (order by r.z),
         percentile_cont(0.95) within group (order by r.z),
         min(r.z), max(r.z),
         count(*) filter (where r.z < q.q1 - 3 * (q.q3 - q.q1) or r.z > q.q3 + 3 * (q.q3 - q.q1))::integer,
         round(avg(r.temperature_c), 2), round(avg(r.air_temp_c), 2), round(avg(r.air_rh_pct), 1)
  from r join q on q.d = r.d
  where r.d >= ((now() + make_interval(mins => p_tz_offset_min))::date - greatest(1, least(coalesce(p_days, 14), 90)) + 1)
  group by r.d
  order by r.d desc;
end;
$$;
revoke all on function public.plantae_daily(text, integer, integer, integer) from public, anon;
grant execute on function public.plantae_daily(text, integer, integer, integer) to authenticated, service_role;
