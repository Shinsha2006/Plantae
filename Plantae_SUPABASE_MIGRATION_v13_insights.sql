-- v13: automatic analysis engine.
--
-- Every hour the database computes every analysis for every active channel
-- and stores the result in plantae_insights, so the dashboard, the judge view
-- and the report read finished numbers instead of recomputing in a browser.
-- Everything here is fixed-rule statistics: no model, nothing estimated that
-- the readings do not support. Each figure carries the sample size behind it,
-- and a section is null when there is not enough data for it.
--
-- Also: plantae_device_status_log keeps every change of the device's own
-- status (from the heartbeat), so a gap in the readings can name its cause.

-- ---------------------------------------------------------------- status log
create table if not exists public.plantae_device_status_log (
  id            bigserial primary key,
  device_id     text        not null,
  at            timestamptz not null default now(),
  status        text        not null,
  afe_offset_mv real,
  restart_reason text
);
create index if not exists plantae_device_status_log_dev_at on public.plantae_device_status_log (device_id, at desc);
alter table public.plantae_device_status_log enable row level security;
create policy "Paired accounts read status log" on public.plantae_device_status_log
  for select to authenticated using ((select private.user_owns_plantae_device(device_id)));
grant select on public.plantae_device_status_log to authenticated;

create or replace function public.device_heartbeat(p_device_id text, p_device_token text, p_info jsonb default '{}'::jsonb)
returns timestamp with time zone
language plpgsql
security definer
set search_path to ''
as $function$
declare
  v_device_id text;
  v_prev      text;
  v_status    text := nullif(trim(coalesce(p_info->>'status', '')), '');
begin
  v_device_id := private.assert_device_credentials(p_device_id, p_device_token);

  select d.device_status->>'status' into v_prev from public.plantae_devices d where d.device_id = v_device_id;

  update public.plantae_devices d
     set last_seen_at     = now(),
         firmware_version = coalesce(nullif(trim(coalesce(p_info->>'firmware_version', '')), ''), d.firmware_version),
         node_count       = coalesce(nullif(p_info->>'node_count', '')::integer, d.node_count),
         device_status    = case when v_status is not null
                                 then (p_info - 'firmware_version' - 'node_count') || jsonb_build_object('at', now())
                                 else d.device_status end
   where d.device_id = v_device_id;

  if v_status is not null and v_status is distinct from v_prev then
    insert into public.plantae_device_status_log (device_id, status, afe_offset_mv, restart_reason)
    values (v_device_id, left(v_status, 40),
            case when jsonb_typeof(p_info->'afe_offset_mv') = 'number' then (p_info->>'afe_offset_mv')::real end,
            nullif(left(coalesce(p_info->>'restart_reason', ''), 40), ''));
  end if;

  return now();
end;
$function$;

-- ---------------------------------------------------------------- insights
create table if not exists public.plantae_insights (
  device_id   text        not null,
  node_index  integer     not null,
  computed_at timestamptz not null default now(),
  data        jsonb       not null,
  primary key (device_id, node_index)
);
alter table public.plantae_insights enable row level security;
create policy "Paired accounts read insights" on public.plantae_insights
  for select to authenticated using ((select private.user_owns_plantae_device(device_id)));
grant select on public.plantae_insights to authenticated;

create or replace function private.plantae_compute_insights(p_device text, p_node integer, p_tz_min integer default 480)
returns jsonb
language plpgsql
security definer
set search_path to ''
as $$
declare
  v_tz        interval := make_interval(mins => p_tz_min);
  v_now       timestamptz := now();
  v_midnight  timestamptz := date_trunc('day', now() + make_interval(mins => p_tz_min)) - make_interval(mins => p_tz_min);
  v_quality   jsonb; v_gaps jsonb; v_rhythm jsonb; v_water jsonb; v_corr jsonb;
  v_events    jsonb; v_trend jsonb; v_findings jsonb := '[]'::jsonb; v_last timestamptz;
  r record;
begin
  select max(created_at) into v_last from public.telemetry_logs
   where device_id = p_device and node_index = p_node and impedance_z > 0;

  -- today's recording quality
  with t as (
    select created_at, impedance_z raw, coalesce(z_median10, impedance_z) z, out_of_cal
      from public.telemetry_logs
     where device_id = p_device and node_index = p_node and created_at >= v_midnight
       and impedance_z > 0 and warm_up is not true
  ), m as (select percentile_cont(0.5) within group (order by z) med from t)
  select case when count(*) = 0 then null else jsonb_build_object(
           'readings', count(*),
           'minutes_covered', count(distinct date_trunc('minute', t.created_at)),
           'minutes_elapsed', greatest(1, floor(extract(epoch from v_now - v_midnight) / 60)),
           'coverage_pct', round(100.0 * count(distinct date_trunc('minute', t.created_at)) / greatest(1, floor(extract(epoch from v_now - v_midnight) / 60)), 1),
           'median_ohm', round(max(m.med)),
           'scatter_pct', round((100.0 * percentile_cont(0.5) within group (order by abs(t.raw - t.z)) / nullif(max(m.med), 0))::numeric, 2),
           'outside_cal_pct', round(100.0 * count(*) filter (where t.out_of_cal) / count(*), 1)) end
    into v_quality from t, m;

  -- gaps over 10 minutes in the last 7 days, with the device's reported state
  with t as (
    select created_at, lag(created_at) over (order by created_at) prev
      from public.telemetry_logs
     where device_id = p_device and node_index = p_node and impedance_z > 0
       and created_at >= v_now - interval '7 days'
  ), g as (
    select prev as gap_from, created_at as gap_to from t where created_at - prev > interval '10 minutes'
    union all
    select v_last, v_now where v_last is not null and v_now - v_last > interval '10 minutes'
  )
  select coalesce(jsonb_agg(jsonb_build_object(
           'from', g.gap_from, 'to', g.gap_to,
           'minutes', round(extract(epoch from g.gap_to - g.gap_from) / 60),
           'ongoing', g.gap_to = v_now,
           'cause', (select l.status from public.plantae_device_status_log l
                      where l.device_id = p_device and l.status <> 'ok'
                        and l.at between g.gap_from - interval '5 minutes' and g.gap_to
                      order by l.at limit 1))
         order by g.gap_from desc), '[]'::jsonb)
    into v_gaps from (select * from g order by gap_from desc limit 30) g;

  -- daily rhythm: each hour as % above/below its own day's mean, 7 days
  with h as (
    select date_trunc('hour', created_at + v_tz) lh, avg(coalesce(z_median10, impedance_z)) z
      from public.telemetry_logs
     where device_id = p_device and node_index = p_node and impedance_z > 0 and warm_up is not true
       and created_at >= v_now - interval '7 days'
     group by 1
  ), d as (
    select lh::date dd, avg(z) dz, count(*) n from h group by 1 having count(*) >= 18
  ), x as (
    select extract(hour from h.lh)::int hr, avg((h.z / d.dz - 1) * 100) dev, count(*) days
      from h join d on d.dd = h.lh::date group by 1
  )
  select case when count(*) < 20 then null else jsonb_build_object(
           'days', (select count(*) from d),
           'hours', jsonb_agg(jsonb_build_object('hour', hr, 'pct', round(dev::numeric, 2), 'days', days) order by hr),
           'high_hour', (select hr from x order by dev desc limit 1),
           'low_hour',  (select hr from x order by dev asc limit 1),
           'swing_pct', round((max(dev) - min(dev))::numeric, 1)) end
    into v_rhythm from x;

  -- watering response: hour before vs 1-3 h after each logged watering, 30 days
  with w as (
    select o.observed_at t from public.plant_observations o
     where o.device_id = p_device and o.node_index = p_node and o.features->>'event' = 'watered'
       and o.observed_at >= v_now - interval '30 days' and o.observed_at < v_now - interval '3 hours'
  ), s as (
    select w.t,
      (select avg(coalesce(z_median10, impedance_z)) from public.telemetry_logs
        where device_id = p_device and node_index = p_node and impedance_z > 0 and warm_up is not true
          and created_at >= w.t - interval '1 hour' and created_at < w.t) before_z,
      (select count(*) from public.telemetry_logs
        where device_id = p_device and node_index = p_node and impedance_z > 0 and warm_up is not true
          and created_at >= w.t - interval '1 hour' and created_at < w.t) before_n,
      (select avg(coalesce(z_median10, impedance_z)) from public.telemetry_logs
        where device_id = p_device and node_index = p_node and impedance_z > 0 and warm_up is not true
          and created_at >= w.t + interval '1 hour' and created_at < w.t + interval '3 hours') after_z,
      (select count(*) from public.telemetry_logs
        where device_id = p_device and node_index = p_node and impedance_z > 0 and warm_up is not true
          and created_at >= w.t + interval '1 hour' and created_at < w.t + interval '3 hours') after_n
    from w
  ), ok as (select * from s where before_n >= 10 and after_n >= 10)
  select case when count(*) = 0 then null else jsonb_build_object(
           'count', count(*),
           'mean_change_pct', round(avg((after_z / before_z - 1) * 100)::numeric, 1),
           'each', jsonb_agg(jsonb_build_object('at', t, 'before_ohm', round(before_z), 'after_ohm', round(after_z),
                     'change_pct', round(((after_z / before_z - 1) * 100)::numeric, 1)) order by t desc)) end
    into v_water from ok;

  -- correlations on hourly means, 14 days
  with h as (
    select date_trunc('hour', created_at) hh, avg(coalesce(z_median10, impedance_z)) z,
           avg(temperature_c) leaf, avg(air_rh_pct) rh
      from public.telemetry_logs
     where device_id = p_device and node_index = p_node and impedance_z > 0 and warm_up is not true
       and created_at >= v_now - interval '14 days'
     group by 1 having count(*) >= 5
  ), hw as (
    select h.*, extract(epoch from h.hh - (select max(o.observed_at) from public.plant_observations o
                 where o.device_id = p_device and o.node_index = p_node and o.features->>'event' = 'watered'
                   and o.observed_at <= h.hh)) / 3600 since_w
      from h
  )
  select jsonb_build_object(
    'hours', count(*),
    'leaf_temp', case when count(leaf) >= 48 then jsonb_build_object('n', count(leaf), 'r', round(corr(z, leaf)::numeric, 2),
                   'pct_per_unit', round((regr_slope(z, leaf) / avg(z) * 100)::numeric, 2)) end,
    'air_rh', case when count(rh) >= 48 then jsonb_build_object('n', count(rh), 'r', round(corr(z, rh)::numeric, 2),
                   'pct_per_unit', round((regr_slope(z, rh) / avg(z) * 100)::numeric, 2)) end,
    'hours_since_watering', case when count(since_w) >= 48 then jsonb_build_object('n', count(since_w), 'r', round(corr(z, since_w)::numeric, 2),
                   'pct_per_unit', round((regr_slope(z, since_w) / avg(z) * 100)::numeric, 2)) end)
    into v_corr from hw;

  -- events: hour-over-hour falls of 8 % or more, last 7 days
  with h as (
    select date_trunc('hour', created_at) hh, avg(coalesce(z_median10, impedance_z)) z, count(*) n
      from public.telemetry_logs
     where device_id = p_device and node_index = p_node and impedance_z > 0 and warm_up is not true
       and created_at >= v_now - interval '7 days'
     group by 1 having count(*) >= 10
  ), d as (select hh, z, lag(z) over (order by hh) pz, lag(hh) over (order by hh) ph from h)
  select coalesce(jsonb_agg(jsonb_build_object('at', hh, 'type', 'sharp_fall',
           'change_pct', round(((z / pz - 1) * 100)::numeric, 1)) order by hh desc), '[]'::jsonb)
    into v_events from d where pz is not null and hh - ph = interval '1 hour' and z / pz - 1 <= -0.08;

  -- trend: last 24 h median vs the 24 h before
  with a as (
    select percentile_cont(0.5) within group (order by coalesce(z_median10, impedance_z)) z, count(*) n
      from public.telemetry_logs where device_id = p_device and node_index = p_node and impedance_z > 0
       and warm_up is not true and created_at >= v_now - interval '24 hours'
  ), b as (
    select percentile_cont(0.5) within group (order by coalesce(z_median10, impedance_z)) z, count(*) n
      from public.telemetry_logs where device_id = p_device and node_index = p_node and impedance_z > 0
       and warm_up is not true and created_at >= v_now - interval '48 hours' and created_at < v_now - interval '24 hours'
  )
  select case when a.n >= 100 and b.n >= 100 then jsonb_build_object(
           'last_24h_ohm', round(a.z), 'prev_24h_ohm', round(b.z), 'n_last', a.n, 'n_prev', b.n,
           'change_pct', round(((a.z / b.z - 1) * 100)::numeric, 1)) end
    into v_trend from a, b;

  -- plain-language findings: fixed templates filled only with the numbers above
  if v_last is null or v_now - v_last > interval '15 minutes' then
    v_findings := v_findings || jsonb_build_object('level', 'bad', 'text',
      'No reading saved for ' || coalesce(round(extract(epoch from v_now - v_last) / 3600, 1)::text || ' h', 'this channel yet') || '.');
  end if;
  if v_quality is not null and (v_quality->>'coverage_pct')::numeric < 80 then
    v_findings := v_findings || jsonb_build_object('level', 'warn', 'text',
      'Recording covered ' || (v_quality->>'coverage_pct') || ' % of today so far.');
  end if;
  if v_quality is not null and (v_quality->>'scatter_pct')::numeric > 5 then
    v_findings := v_findings || jsonb_build_object('level', 'warn', 'text',
      'Raw readings scatter ' || (v_quality->>'scatter_pct') || ' % around the median today; check the needle contact.');
  end if;
  if v_trend is not null and abs((v_trend->>'change_pct')::numeric) >= 5 then
    v_findings := v_findings || jsonb_build_object('level', 'info', 'text',
      'Median resistance ' || case when (v_trend->>'change_pct')::numeric > 0 then 'rose ' else 'fell ' end ||
      abs((v_trend->>'change_pct')::numeric) || ' % over the last 24 h (' || (v_trend->>'n_last') || ' readings).');
  end if;
  if v_water is not null then
    v_findings := v_findings || jsonb_build_object('level', 'info', 'text',
      'After watering, resistance changed ' || (v_water->>'mean_change_pct') || ' % on average (' || (v_water->>'count') || ' watering' || case when (v_water->>'count')::int = 1 then '' else 's' end || ').');
  end if;
  if v_rhythm is not null then
    v_findings := v_findings || jsonb_build_object('level', 'info', 'text',
      'Daily rhythm: highest around ' || (v_rhythm->>'high_hour') || ':00, lowest around ' || (v_rhythm->>'low_hour') ||
      ':00, a ' || (v_rhythm->>'swing_pct') || ' % swing (' || (v_rhythm->>'days') || ' full days).');
  end if;
  for r in select k, v from jsonb_each(coalesce(v_corr, '{}'::jsonb) - 'hours') as e(k, v)
           where jsonb_typeof(v) = 'object' and abs((v->>'r')::numeric) >= 0.5 loop
    v_findings := v_findings || jsonb_build_object('level', 'info', 'text',
      'Resistance tracks ' || replace(r.k, '_', ' ') || ' (r = ' || (r.v->>'r') || ', ' || (r.v->>'n') ||
      ' hours). Correlation, not proof of cause.');
  end loop;

  return jsonb_build_object(
    'version', 1, 'computed_at', v_now, 'tz_offset_min', p_tz_min, 'last_reading_at', v_last,
    'quality_today', v_quality, 'gaps_7d', v_gaps, 'rhythm_7d', v_rhythm, 'watering_30d', v_water,
    'correlations_14d', v_corr, 'events_7d', v_events, 'trend_24h', v_trend, 'findings', v_findings);
end;
$$;
revoke all on function private.plantae_compute_insights(text, integer, integer) from public, anon, authenticated;

create or replace function private.plantae_refresh_all_insights()
returns integer
language plpgsql
security definer
set search_path to ''
as $$
declare r record; n integer := 0;
begin
  for r in
    select distinct t.device_id, t.node_index
      from public.telemetry_logs t
     where t.created_at >= now() - interval '14 days'
  loop
    insert into public.plantae_insights (device_id, node_index, computed_at, data)
    values (r.device_id, r.node_index, now(), private.plantae_compute_insights(r.device_id, r.node_index))
    on conflict (device_id, node_index) do update set computed_at = excluded.computed_at, data = excluded.data;
    n := n + 1;
  end loop;
  return n;
end;
$$;
revoke all on function private.plantae_refresh_all_insights() from public, anon, authenticated;

-- On demand, for the owner's "Recompute now" button.
create or replace function public.plantae_refresh_insights(p_device_id text, p_node integer)
returns jsonb
language plpgsql
security definer
set search_path to ''
as $$
declare v jsonb;
begin
  if not private.user_owns_plantae_device(p_device_id) then
    raise exception 'device not found or not paired with this account' using errcode = '42501';
  end if;
  if exists (select 1 from public.plantae_insights i where i.device_id = p_device_id and i.node_index = p_node
              and i.computed_at > now() - interval '1 minute') then
    select data into v from public.plantae_insights i where i.device_id = p_device_id and i.node_index = p_node;
    return v;
  end if;
  v := private.plantae_compute_insights(p_device_id, p_node);
  insert into public.plantae_insights (device_id, node_index, computed_at, data) values (p_device_id, p_node, now(), v)
  on conflict (device_id, node_index) do update set computed_at = excluded.computed_at, data = excluded.data;
  return v;
end;
$$;
revoke all on function public.plantae_refresh_insights(text, integer) from public, anon;
grant execute on function public.plantae_refresh_insights(text, integer) to authenticated;

-- Hourly, at five past.
create extension if not exists pg_cron;
select cron.schedule('plantae-insights-hourly', '5 * * * *', $$select private.plantae_refresh_all_insights()$$);
