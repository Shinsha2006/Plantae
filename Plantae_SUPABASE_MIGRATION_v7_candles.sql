-- v7: candles for the dashboard chart.
--
-- The chart needs open/high/low/close per time slice over days or weeks. At a
-- reading every few seconds a month is ~500,000 rows, far too many to send to
-- a phone, so the database groups them. SECURITY INVOKER: the caller's own row
-- security applies, so an account only ever gets candles for devices it owns
-- or is paired with. Readings taken while warming up are left out, as in
-- telemetry_settled. Nothing is read from the extra JSON: unpacking it for
-- every row made a 30-day query take 4.5 s. plpgsql with coalesce() bounds
-- keeps the (device_id, created_at) index in use: 36 ms for 30 days.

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
  leaf_temp_c numeric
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
    (array_agg(t.impedance_z order by t.created_at asc))[1],
    max(t.impedance_z),
    min(t.impedance_z),
    (array_agg(t.impedance_z order by t.created_at desc))[1],
    count(*)::integer,
    round(avg(t.measurement_quality_pct), 1),
    round(avg(t.temperature_c), 2)
  from public.telemetry_logs t
  where t.device_id = p_device_id
    and t.created_at >= coalesce(p_from, timestamptz '-infinity')
    and t.created_at <  coalesce(p_to,   timestamptz 'infinity')
    and t.node_index = p_node
    and t.impedance_z > 0
    and t.warm_up is not true
  group by 1
  order by 1 desc   -- newest first, so the 5000 cap drops the oldest
  limit 5000;
end;
$$;

revoke all on function public.plantae_candles(text, integer, integer, timestamptz, timestamptz) from public, anon;
grant execute on function public.plantae_candles(text, integer, integer, timestamptz, timestamptz) to authenticated, service_role;
