-- v8: what the expanded dashboard needs.
--
-- 1. Two new device commands from the website: set_healthy_ref (the
--    "This plant is healthy now" button) and soil_answer ("Soil feels dry /
--    wet"). Paired members may send these two; everything else stays
--    owner-only, as before.
-- 2. Air temperature and humidity as real columns, filled from the device's
--    extra JSON by a trigger, so the candle function can average them without
--    unpacking JSON for every row (that made a 30-day query take 4.5 s).
-- 3. plantae_candles() also returns the average resistance, the 25 C
--    corrected average, and average air temperature and humidity.
-- 4. Read-only share links for a "judge view": an owner creates a link with an
--    expiry; anyone holding the token sees that one plant's status, latest
--    reading and hourly history. Nothing else is reachable through it.

-- 1 ---------------------------------------------------------------------------
create or replace function public.queue_device_command(p_device_id text, p_command text, p_payload jsonb default '{}'::jsonb)
returns uuid
language plpgsql
security definer
set search_path to ''
as $function$
declare
  v_user      uuid := (select auth.uid());
  v_device_id text := upper(trim(coalesce(p_device_id, '')));
  v_command   text := lower(trim(coalesce(p_command, '')));
  v_pending   integer;
  v_id        uuid;
begin
  if v_user is null then
    raise exception 'authentication required' using errcode = '42501';
  end if;

  if v_command in ('set_healthy_ref', 'soil_answer') then
    -- Grower actions about the plant itself: any paired account.
    if not private.user_owns_plantae_device(v_device_id) then
      raise exception 'device not found or not paired with this account' using errcode = '42501';
    end if;
  elsif not exists (
    select 1 from public.plantae_devices d
    where d.device_id = v_device_id and d.owner_user_id = v_user
  ) then
    raise exception 'device not found or not owned by this account' using errcode = '42501';
  end if;

  if v_command not in (
    'set_cloud_sync', 'set_log_interval', 'set_soil_calibration',
    'set_alpha', 'set_temp_coeff', 'set_node_count', 'clear_calibration',
    'request_calibration_upload', 'reboot',
    'set_healthy_ref', 'soil_answer'
  ) then
    raise exception 'unsupported command: %', v_command;
  end if;

  if jsonb_typeof(coalesce(p_payload, '{}'::jsonb)) <> 'object' then
    raise exception 'payload must be a JSON object';
  end if;
  if pg_column_size(coalesce(p_payload, '{}'::jsonb)) > 4096 then
    raise exception 'payload is too large';
  end if;

  select count(*) into v_pending
  from public.device_commands c
  where c.device_id = v_device_id and c.processed_at is null;
  if v_pending >= 20 then
    raise exception 'command queue for this device is full (20 pending); wait for the device to reconnect';
  end if;

  insert into public.device_commands (device_id, command, payload, issued_by)
  values (v_device_id, v_command, coalesce(p_payload, '{}'::jsonb), v_user)
  returning public.device_commands.id into v_id;
  return v_id;
end;
$function$;

-- 2 ---------------------------------------------------------------------------
alter table public.telemetry_logs add column if not exists air_temp_c numeric;
alter table public.telemetry_logs add column if not exists air_rh_pct numeric;

create or replace function private.telemetry_copy_air()
returns trigger
language plpgsql
set search_path to ''
as $$
begin
  if new.extra is not null and jsonb_typeof(new.extra) = 'object' then
    if jsonb_typeof(new.extra->'air_temp_c') = 'number' then new.air_temp_c := (new.extra->>'air_temp_c')::numeric; end if;
    if jsonb_typeof(new.extra->'air_rh_pct') = 'number' then new.air_rh_pct := (new.extra->>'air_rh_pct')::numeric; end if;
  end if;
  return new;
end;
$$;

drop trigger if exists telemetry_copy_air on public.telemetry_logs;
create trigger telemetry_copy_air before insert on public.telemetry_logs
for each row execute function private.telemetry_copy_air();

update public.telemetry_logs
set air_temp_c = (extra->>'air_temp_c')::numeric,
    air_rh_pct = (extra->>'air_rh_pct')::numeric
where air_temp_c is null
  and jsonb_typeof(extra->'air_temp_c') = 'number'
  and jsonb_typeof(extra->'air_rh_pct') = 'number';

-- 3 ---------------------------------------------------------------------------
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
  air_rh_pct  numeric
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
    round(avg(t.temperature_c), 2),
    avg(t.impedance_z),
    avg(nullif(t.impedance_z_comp25, 0))::double precision,
    round(avg(t.air_temp_c), 2),
    round(avg(t.air_rh_pct), 1)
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

-- 4 ---------------------------------------------------------------------------
create table if not exists public.plantae_share_links (
  token       text primary key default (replace(gen_random_uuid()::text, '-', '') || replace(gen_random_uuid()::text, '-', '')),
  device_id   text not null,
  node_index  integer not null default 0,
  created_by  uuid not null default auth.uid() references auth.users(id) on delete cascade,
  created_at  timestamptz not null default now(),
  expires_at  timestamptz not null,
  revoked     boolean not null default false
);
alter table public.plantae_share_links enable row level security;
drop policy if exists "Paired accounts see their links" on public.plantae_share_links;
create policy "Paired accounts see their links" on public.plantae_share_links
  for select to authenticated using ((select private.user_owns_plantae_device(device_id)));
drop policy if exists "Paired accounts revoke their links" on public.plantae_share_links;
create policy "Paired accounts revoke their links" on public.plantae_share_links
  for update to authenticated using ((select private.user_owns_plantae_device(device_id)))
  with check ((select private.user_owns_plantae_device(device_id)));

create or replace function public.create_plantae_share_link(p_device_id text, p_node integer, p_days integer default 7)
returns text
language plpgsql
security definer
set search_path to ''
as $$
declare v_token text;
begin
  if (select auth.uid()) is null then raise exception 'authentication required' using errcode = '42501'; end if;
  if not private.user_owns_plantae_device(upper(trim(p_device_id))) then
    raise exception 'device not found or not paired with this account' using errcode = '42501';
  end if;
  insert into public.plantae_share_links (device_id, node_index, created_by, expires_at)
  values (upper(trim(p_device_id)), greatest(0, least(coalesce(p_node, 0), 15)), (select auth.uid()),
          now() + make_interval(days => greatest(1, least(coalesce(p_days, 7), 30))))
  returning token into v_token;
  return v_token;
end;
$$;
revoke all on function public.create_plantae_share_link(text, integer, integer) from public, anon;
grant execute on function public.create_plantae_share_link(text, integer, integer) to authenticated;

-- Everything a judge view shows, for one valid token, and nothing more.
create or replace function public.plantae_share_view(p_token text)
returns jsonb
language plpgsql
stable
security definer
set search_path to ''
as $$
declare
  v_link   public.plantae_share_links;
  v_name   text;
  v_latest jsonb;
  v_hours  jsonb;
begin
  select * into v_link from public.plantae_share_links
  where token = p_token and not revoked and expires_at > now();
  if not found then return jsonb_build_object('ok', false, 'error', 'This link is invalid or has expired.'); end if;

  select d.device_name into v_name from public.plantae_devices d where d.device_id = v_link.device_id;

  select jsonb_build_object(
           'created_at', t.created_at, 'impedance_z', t.impedance_z, 'temperature_c', t.temperature_c,
           'air_temp_c', t.air_temp_c, 'air_rh_pct', t.air_rh_pct,
           'status', t.extra->'status')
    into v_latest
  from public.telemetry_logs t
  where t.device_id = v_link.device_id and t.node_index = v_link.node_index
  order by t.created_at desc limit 1;

  select coalesce(jsonb_agg(h order by h.bucket), '[]'::jsonb) into v_hours from (
    select date_bin(interval '1 hour', t.created_at, timestamptz '2000-01-01') as bucket,
           round(avg(t.impedance_z)::numeric, 0) as avg_z,
           round(min(t.impedance_z)::numeric, 0) as min_z,
           round(max(t.impedance_z)::numeric, 0) as max_z,
           count(*) as readings
    from public.telemetry_logs t
    where t.device_id = v_link.device_id and t.node_index = v_link.node_index
      and t.created_at >= now() - interval '7 days'
      and t.impedance_z > 0 and t.warm_up is not true
    group by 1
  ) h;

  return jsonb_build_object('ok', true, 'device_name', coalesce(v_name, v_link.device_id),
    'node', v_link.node_index, 'expires_at', v_link.expires_at, 'latest', v_latest, 'hours', v_hours);
end;
$$;
revoke all on function public.plantae_share_view(text) from public;
grant execute on function public.plantae_share_view(text) to anon, authenticated;
