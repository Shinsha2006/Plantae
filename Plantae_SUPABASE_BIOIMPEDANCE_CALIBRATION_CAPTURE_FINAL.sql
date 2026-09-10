-- ============================================================================
-- PLANTAE HUB — FIXED SUPABASE MIGRATION
-- ESP32-S3 <-> Supabase <-> Vercel
--
-- IMPORTANT:
--   Run this entire script once in the Supabase SQL Editor.
--
-- What this migration fixes:
--   • PostgreSQL 42P13 function-return-type errors by DROP/CREATE-ing RPCs whose
--     return signatures changed.
--   • Keeps the ESP32 device token out of telemetry rows.
--   • Keeps device secrets out of the browser-facing device list RPC.
--   • Lets the authenticated Vercel dashboard read telemetry using normal RLS.
--   • Uses an atomic command lease so multiple polls don't return the same
--     command simultaneously.
--   • Gives commands a lease expiry for retry if an ESP32 loses connectivity.
--   • Adds measured_at + device_uptime_ms for more accurate cloud timing.
--   • Enables scoped Realtime telemetry.
-- ============================================================================

begin;

create extension if not exists pgcrypto;

-- ---------------------------------------------------------------------------
-- 1. Core tables
-- ---------------------------------------------------------------------------

create table if not exists public.plantae_devices (
  id uuid primary key default gen_random_uuid(),
  owner_user_id uuid references auth.users(id) on delete cascade,
  device_id text not null,
  device_name text not null default 'Plantae Device',
  device_token text not null,
  status text not null default 'claimed',
  created_at timestamptz not null default now()
);

create table if not exists public.telemetry_logs (
  id uuid primary key default gen_random_uuid(),
  device_id text not null,
  node_index integer not null default 0,
  impedance_z numeric,
  capacitance_cm numeric,
  phase_angle numeric,
  soil_moisture integer,
  anomaly_score numeric,
  z200 numeric,
  z5k numeric,
  z50k numeric,
  measured_at timestamptz,
  device_uptime_ms bigint,
  created_at timestamptz not null default now()
);

create table if not exists public.device_commands (
  id uuid primary key default gen_random_uuid(),
  device_id text not null,
  command text not null,
  payload jsonb not null default '{}'::jsonb,
  created_at timestamptz not null default now(),
  claimed_at timestamptz,
  claim_until timestamptz,
  attempts integer not null default 0,
  processed_at timestamptz,
  result text,
  last_error text
);

-- ---------------------------------------------------------------------------
-- 2. Repair older schemas without replacing user data
-- ---------------------------------------------------------------------------

alter table public.plantae_devices
  add column if not exists owner_user_id uuid;
alter table public.plantae_devices
  add column if not exists device_id text;
alter table public.plantae_devices
  add column if not exists device_name text;
alter table public.plantae_devices
  add column if not exists device_token text;
alter table public.plantae_devices
  add column if not exists status text;
alter table public.plantae_devices
  add column if not exists created_at timestamptz;

alter table public.telemetry_logs
  add column if not exists device_id text;
alter table public.telemetry_logs
  add column if not exists node_index integer;
alter table public.telemetry_logs
  add column if not exists impedance_z numeric;
alter table public.telemetry_logs
  add column if not exists capacitance_cm numeric;
alter table public.telemetry_logs
  add column if not exists phase_angle numeric;
alter table public.telemetry_logs
  add column if not exists soil_moisture integer;
alter table public.telemetry_logs
  add column if not exists anomaly_score numeric;
alter table public.telemetry_logs
  add column if not exists z200 numeric;
alter table public.telemetry_logs
  add column if not exists z5k numeric;
alter table public.telemetry_logs
  add column if not exists z50k numeric;
alter table public.telemetry_logs
  add column if not exists measured_at timestamptz;
alter table public.telemetry_logs
  add column if not exists device_uptime_ms bigint;
alter table public.telemetry_logs
  add column if not exists raw_vpp_mv numeric;
alter table public.telemetry_logs
  add column if not exists raw_vpp_counts integer;
alter table public.telemetry_logs
  add column if not exists calibration_repeat_spread_pct numeric;
alter table public.telemetry_logs
  add column if not exists test_frequency_hz integer;
alter table public.telemetry_logs
  add column if not exists measurement_quality_pct numeric;
alter table public.telemetry_logs
  add column if not exists precision_gain_index integer;
alter table public.telemetry_logs
  add column if not exists precision_calibration_version integer;
alter table public.telemetry_logs
  add column if not exists created_at timestamptz;

alter table public.device_commands
  add column if not exists device_id text;
alter table public.device_commands
  add column if not exists command text;
alter table public.device_commands
  add column if not exists payload jsonb;
alter table public.device_commands
  add column if not exists created_at timestamptz;
alter table public.device_commands
  add column if not exists claimed_at timestamptz;
alter table public.device_commands
  add column if not exists claim_until timestamptz;
alter table public.device_commands
  add column if not exists attempts integer;
alter table public.device_commands
  add column if not exists processed_at timestamptz;
alter table public.device_commands
  add column if not exists result text;
alter table public.device_commands
  add column if not exists last_error text;

update public.plantae_devices
set device_name = coalesce(nullif(trim(device_name), ''), 'Plantae Device'),
    status = coalesce(nullif(trim(status), ''), 'claimed'),
    created_at = coalesce(created_at, now())
where device_name is null
   or trim(device_name) = ''
   or status is null
   or trim(status) = ''
   or created_at is null;

update public.telemetry_logs
set node_index = coalesce(node_index, 0),
    created_at = coalesce(created_at, now())
where node_index is null
   or created_at is null;

-- Do not backfill measured_at for legacy rows: created_at is not proof of when
-- the physical sample was acquired. New ESP32 uploads provide measured_at.

update public.device_commands
set payload = coalesce(payload, '{}'::jsonb),
    created_at = coalesce(created_at, now()),
    attempts = coalesce(attempts, 0)
where payload is null
   or created_at is null
   or attempts is null;

alter table public.plantae_devices alter column device_name set default 'Plantae Device';
alter table public.plantae_devices alter column status set default 'claimed';
alter table public.plantae_devices alter column created_at set default now();

alter table public.telemetry_logs alter column node_index set default 0;
alter table public.telemetry_logs alter column created_at set default now();

alter table public.device_commands alter column payload set default '{}'::jsonb;
alter table public.device_commands alter column created_at set default now();
alter table public.device_commands alter column attempts set default 0;

-- ---------------------------------------------------------------------------
-- 3. Non-destructive sanity constraints
-- ---------------------------------------------------------------------------

do $$
begin
  if not exists (
    select 1 from pg_constraint
    where conname = 'plantae_devices_device_id_format'
      and conrelid = 'public.plantae_devices'::regclass
  ) then
    alter table public.plantae_devices
      add constraint plantae_devices_device_id_format
      check (device_id ~ '^PLT-[0-9A-F]{12}$') not valid;
  end if;

  if not exists (
    select 1 from pg_constraint
    where conname = 'plantae_devices_token_format'
      and conrelid = 'public.plantae_devices'::regclass
  ) then
    alter table public.plantae_devices
      add constraint plantae_devices_token_format
      check (device_token ~ '^SEC-[0-9A-F]{32}$') not valid;
  end if;

  if not exists (
    select 1 from pg_constraint
    where conname = 'device_commands_device_id_format'
      and conrelid = 'public.device_commands'::regclass
  ) then
    alter table public.device_commands
      add constraint device_commands_device_id_format
      check (device_id ~ '^PLT-[0-9A-F]{12}$') not valid;
  end if;

  if not exists (
    select 1 from pg_constraint
    where conname = 'device_commands_command_nonempty'
      and conrelid = 'public.device_commands'::regclass
  ) then
    alter table public.device_commands
      add constraint device_commands_command_nonempty
      check (length(trim(command)) > 0) not valid;
  end if;
end $$;

-- Create the uniqueness index only when the existing data is already unique.
-- If this reports duplicates, clean those duplicate device IDs manually and
-- rerun just this block.
do $$
begin
  if not exists (
    select 1
    from pg_indexes
    where schemaname = 'public'
      and indexname = 'ux_plantae_devices_device_id'
  ) then
    if not exists (
      select device_id
      from public.plantae_devices
      where device_id is not null
      group by device_id
      having count(*) > 1
      limit 1
    ) then
      create unique index ux_plantae_devices_device_id
        on public.plantae_devices(device_id);
    end if;
  end if;
end $$;

-- ---------------------------------------------------------------------------
-- 4. RLS + grants
-- ---------------------------------------------------------------------------

alter table public.plantae_devices enable row level security;
alter table public.telemetry_logs enable row level security;
alter table public.device_commands enable row level security;

-- The browser should not directly read/write the device registry. It uses
-- safe RPCs instead. This prevents accidental exposure of device_token.
revoke all on table public.plantae_devices from anon, authenticated;

-- Browser reads only its own telemetry.
revoke all on table public.telemetry_logs from anon;
grant select on table public.telemetry_logs to authenticated;

-- ESP32 no longer inserts directly. It inserts through a token-validated RPC.
revoke all on table public.telemetry_logs from anon;
grant select on table public.telemetry_logs to authenticated;

-- Browser can inspect command history but queues commands through an RPC.
revoke all on table public.device_commands from anon;
grant select on table public.device_commands to authenticated;

drop policy if exists "Plantae owners can read telemetry"
  on public.telemetry_logs;

drop policy if exists "Paired Plantae ESP32 can insert telemetry"
  on public.telemetry_logs;

drop policy if exists "Plantae owners can read commands"
  on public.device_commands;

alter table public.telemetry_logs
  drop column if exists device_token;

-- ---------------------------------------------------------------------------
-- 5. Private helper used by RLS (not exposed as a REST RPC)
-- ---------------------------------------------------------------------------

create schema if not exists private;

drop function if exists private.user_owns_plantae_device(text);

create function private.user_owns_plantae_device(p_device_id text)
returns boolean
language sql
stable
security definer
set search_path = ''
as $$
  select exists (
    select 1
    from public.plantae_devices d
    where d.device_id = upper(trim(p_device_id))
      and d.owner_user_id = (select auth.uid())
  );
$$;

revoke all on function private.user_owns_plantae_device(text) from public;
grant execute on function private.user_owns_plantae_device(text) to authenticated;

create policy "Plantae owners can read telemetry"
on public.telemetry_logs
for select
to authenticated
using ((select private.user_owns_plantae_device(telemetry_logs.device_id)));

create policy "Plantae owners can read commands"
on public.device_commands
for select
to authenticated
using ((select private.user_owns_plantae_device(device_commands.device_id)));

-- ---------------------------------------------------------------------------
-- 6. Drop old RPC signatures that cannot be CREATE OR REPLACEd when their
--    OUT/RETURNS TABLE columns changed.
-- ---------------------------------------------------------------------------

drop function if exists public.claim_plantae_device(text, text, text);
drop function if exists public.list_my_plantae_devices();
drop function if exists public.delete_my_plantae_device(text);
drop function if exists public.queue_device_command(text, text, jsonb);
drop function if exists public.push_device_telemetry(text, text, jsonb);
drop function if exists public.get_device_commands(text, text, integer);
drop function if exists public.get_device_telemetry(text, text, integer);
drop function if exists public.ack_device_command(text, text, uuid, text);

-- ---------------------------------------------------------------------------
-- 7. Farmer RPC: claim/link hardware
-- ---------------------------------------------------------------------------

create function public.claim_plantae_device(
  p_device_id text,
  p_device_name text,
  p_device_token text
)
returns table (
  id uuid,
  device_id text,
  device_name text,
  status text,
  created_at timestamptz
)
language plpgsql
security definer
set search_path = ''
as $$
declare
  v_user uuid := (select auth.uid());
  v_device_id text := upper(trim(coalesce(p_device_id, '')));
  v_name text := coalesce(nullif(trim(coalesce(p_device_name, '')), ''), 'Plantae Device');
  v_token text := upper(trim(coalesce(p_device_token, '')));
  v_existing_id uuid;
  v_existing_owner uuid;
  v_existing_token text;
begin
  if v_user is null then
    raise exception 'authentication required' using errcode = '42501';
  end if;

  if v_device_id !~ '^PLT-[0-9A-F]{12}$' then
    raise exception 'invalid device id: expected PLT-XXXXXXXXXXXX';
  end if;

  if v_token !~ '^SEC-[0-9A-F]{32}$' then
    raise exception 'invalid device token: expected SEC-32-hex-characters';
  end if;

  select d.id, d.owner_user_id, d.device_token
    into v_existing_id, v_existing_owner, v_existing_token
  from public.plantae_devices d
  where d.device_id = v_device_id
  limit 1
  for update;

  if v_existing_id is not null then
    if v_existing_owner is not null and v_existing_owner <> v_user then
      raise exception 'device already claimed by another farmer'
        using errcode = '42501';
    end if;

    if v_existing_owner is null and nullif(trim(coalesce(v_existing_token, '')), '') is null then
      null;
    elsif upper(coalesce(v_existing_token, '')) <> v_token then
      raise exception 'device token does not match existing device';
    end if;

    update public.plantae_devices
    set owner_user_id = v_user,
        device_name = v_name,
        device_token = case when nullif(trim(coalesce(v_existing_token, '')), '') is null then v_token else v_existing_token end,
        status = 'claimed'
    where id = v_existing_id;
  else
    insert into public.plantae_devices
      (owner_user_id, device_id, device_name, device_token, status)
    values
      (v_user, v_device_id, v_name, v_token, 'claimed')
    returning public.plantae_devices.id into v_existing_id;
  end if;

  return query
  select d.id, d.device_id, d.device_name, d.status, d.created_at
  from public.plantae_devices d
  where d.id = v_existing_id;
end;
$$;

revoke all on function public.claim_plantae_device(text, text, text) from public;
grant execute on function public.claim_plantae_device(text, text, text) to authenticated;

-- ---------------------------------------------------------------------------
-- 8. Farmer RPC: safe device list — NEVER returns the secret token
-- ---------------------------------------------------------------------------

create function public.list_my_plantae_devices()
returns table (
  id uuid,
  device_id text,
  device_name text,
  status text,
  created_at timestamptz
)
language sql
stable
security definer
set search_path = ''
as $$
  select d.id, d.device_id, d.device_name, d.status, d.created_at
  from public.plantae_devices d
  where d.owner_user_id = (select auth.uid())
  order by d.created_at asc, d.device_id asc;
$$;

revoke all on function public.list_my_plantae_devices() from public;
grant execute on function public.list_my_plantae_devices() to authenticated;

-- ---------------------------------------------------------------------------
-- 9. Farmer RPC: remove a device
-- ---------------------------------------------------------------------------

create function public.delete_my_plantae_device(p_device_id text)
returns boolean
language plpgsql
security definer
set search_path = ''
as $$
declare
  v_deleted integer;
begin
  if (select auth.uid()) is null then
    raise exception 'authentication required' using errcode = '42501';
  end if;

  update public.device_commands
  set processed_at = now(),
      claim_until = null,
      result = 'device unpaired'
  where device_id = upper(trim(p_device_id))
    and processed_at is null;

  delete from public.plantae_devices
  where device_id = upper(trim(p_device_id))
    and owner_user_id = (select auth.uid());

  get diagnostics v_deleted = row_count;
  return v_deleted > 0;
end;
$$;

revoke all on function public.delete_my_plantae_device(text) from public;
grant execute on function public.delete_my_plantae_device(text) to authenticated;

-- ---------------------------------------------------------------------------
-- 10. Farmer RPC: queue a command
-- ---------------------------------------------------------------------------

create function public.queue_device_command(
  p_device_id text,
  p_command text,
  p_payload jsonb default '{}'::jsonb
)
returns table (
  id uuid,
  device_id text,
  command text,
  payload jsonb,
  created_at timestamptz
)
language plpgsql
security definer
set search_path = ''
as $$
declare
  v_id uuid;
  v_device_id text := upper(trim(coalesce(p_device_id, '')));
begin
  if (select auth.uid()) is null then
    raise exception 'authentication required' using errcode = '42501';
  end if;

  if not exists (
    select 1
    from public.plantae_devices d
    where d.device_id = v_device_id
      and d.owner_user_id = (select auth.uid())
  ) then
    raise exception 'device is not owned by current farmer' using errcode = '42501';
  end if;

  if nullif(trim(coalesce(p_command, '')), '') is null then
    raise exception 'command is required';
  end if;

  insert into public.device_commands (device_id, command, payload)
  values (v_device_id, trim(p_command), coalesce(p_payload, '{}'::jsonb))
  returning public.device_commands.id into v_id;

  return query
  select c.id, c.device_id, c.command, c.payload, c.created_at
  from public.device_commands c
  where c.id = v_id;
end;
$$;

revoke all on function public.queue_device_command(text, text, jsonb) from public;
grant execute on function public.queue_device_command(text, text, jsonb) to authenticated;

-- ---------------------------------------------------------------------------
-- 11. ESP32 RPC: secure telemetry ingestion
--     Device token is validated but NOT stored in telemetry_logs.
-- ---------------------------------------------------------------------------

create function public.push_device_telemetry(
  p_device_id text,
  p_device_token text,
  p_rows jsonb
)
returns integer
language plpgsql
security definer
set search_path = ''
as $$
declare
  v_device_id text := upper(trim(coalesce(p_device_id, '')));
  v_count integer := 0;
begin
  if not exists (
    select 1
    from public.plantae_devices d
    where d.device_id = v_device_id
      and d.device_token = upper(trim(coalesce(p_device_token, '')))
  ) then
    raise exception 'invalid device credentials' using errcode = '42501';
  end if;

  if jsonb_typeof(coalesce(p_rows, '[]'::jsonb)) <> 'array' then
    raise exception 'p_rows must be a JSON array';
  end if;

  if jsonb_array_length(coalesce(p_rows, '[]'::jsonb)) > 64 then
    raise exception 'p_rows contains too many telemetry rows';
  end if;

  if exists (
    select 1
    from jsonb_to_recordset(coalesce(p_rows, '[]'::jsonb)) as r(node_index integer)
    where r.node_index is null or r.node_index not between 0 and 63
  ) then
    raise exception 'telemetry node_index must be between 0 and 63';
  end if;

  insert into public.telemetry_logs (
    device_id,
    node_index,
    impedance_z,
    capacitance_cm,
    phase_angle,
    soil_moisture,
    anomaly_score,
    z200,
    z5k,
    z50k,
    measured_at,
    device_uptime_ms,
    raw_vpp_mv,
    raw_vpp_counts,
    test_frequency_hz,
    measurement_quality_pct,
    precision_gain_index,
    precision_calibration_version,
    created_at
  )
  select
    v_device_id,
    r.node_index,
    r.impedance_z,
    r.capacitance_cm,
    r.phase_angle,
    r.soil_moisture,
    r.anomaly_score,
    r.z200,
    r.z5k,
    r.z50k,
    r.measured_at,
    r.device_uptime_ms,
    r.raw_vpp_mv,
    r.raw_vpp_counts,
    r.test_frequency_hz,
    r.measurement_quality_pct,
    r.precision_gain_index,
    r.precision_calibration_version,
    now()
  from jsonb_to_recordset(coalesce(p_rows, '[]'::jsonb)) as r(
    node_index integer,
    impedance_z numeric,
    capacitance_cm numeric,
    phase_angle numeric,
    soil_moisture integer,
    anomaly_score numeric,
    z200 numeric,
    z5k numeric,
    z50k numeric,
    measured_at timestamptz,
    device_uptime_ms bigint,
    raw_vpp_mv numeric,
    raw_vpp_counts integer,
    test_frequency_hz integer,
    measurement_quality_pct numeric,
    precision_gain_index integer,
    precision_calibration_version integer
  )
  where r.node_index between 0 and 63;

  get diagnostics v_count = row_count;
  return v_count;
end;
$$;

revoke all on function public.push_device_telemetry(text, text, jsonb) from public;
grant execute on function public.push_device_telemetry(text, text, jsonb) to anon, authenticated;

-- ---------------------------------------------------------------------------
-- 12. ESP32 RPC: atomically lease pending commands
-- ---------------------------------------------------------------------------

create function public.get_device_commands(
  p_device_id text,
  p_device_token text,
  p_limit integer default 5
)
returns table (
  id uuid,
  command text,
  payload jsonb,
  created_at timestamptz,
  claim_until timestamptz,
  attempts integer
)
language plpgsql
security definer
set search_path = ''
as $$
declare
  v_device_id text := upper(trim(coalesce(p_device_id, '')));
  v_limit integer := greatest(1, least(coalesce(p_limit, 5), 20));
begin
  if not exists (
    select 1
    from public.plantae_devices d
    where d.device_id = v_device_id
      and d.device_token = upper(trim(coalesce(p_device_token, '')))
  ) then
    raise exception 'invalid device credentials' using errcode = '42501';
  end if;

  return query
  with candidates as (
    select c.id
    from public.device_commands c
    where c.device_id = v_device_id
      and c.processed_at is null
      and (c.claim_until is null or c.claim_until < now())
    order by c.created_at asc
    for update skip locked
    limit v_limit
  )
  update public.device_commands c
  set claimed_at = now(),
      claim_until = now() + interval '45 seconds',
      attempts = coalesce(c.attempts, 0) + 1
  from candidates x
  where c.id = x.id
  returning c.id, c.command, c.payload, c.created_at, c.claim_until, c.attempts;
end;
$$;

revoke all on function public.get_device_commands(text, text, integer) from public;
grant execute on function public.get_device_commands(text, text, integer) to anon, authenticated;

-- ---------------------------------------------------------------------------
-- 13. ESP32 RPC: read its telemetry (secure diagnostic path)
-- ---------------------------------------------------------------------------

create function public.get_device_telemetry(
  p_device_id text,
  p_device_token text,
  p_limit integer default 8
)
returns table (
  device_id text,
  node_index integer,
  impedance_z numeric,
  capacitance_cm numeric,
  phase_angle numeric,
  soil_moisture integer,
  anomaly_score numeric,
  z200 numeric,
  z5k numeric,
  z50k numeric,
  measured_at timestamptz,
  device_uptime_ms bigint,
  raw_vpp_mv numeric,
  raw_vpp_counts integer,
  test_frequency_hz integer,
  measurement_quality_pct numeric,
  precision_gain_index integer,
  precision_calibration_version integer,
  created_at timestamptz
)
language plpgsql
security definer
set search_path = ''
as $$
declare
  v_device_id text := upper(trim(coalesce(p_device_id, '')));
  v_limit integer := greatest(1, least(coalesce(p_limit, 8), 50));
begin
  if not exists (
    select 1
    from public.plantae_devices d
    where d.device_id = v_device_id
      and d.device_token = upper(trim(coalesce(p_device_token, '')))
  ) then
    raise exception 'invalid device credentials' using errcode = '42501';
  end if;

  return query
  select
    t.device_id,
    t.node_index,
    t.impedance_z,
    t.capacitance_cm,
    t.phase_angle,
    t.soil_moisture,
    t.anomaly_score,
    t.z200,
    t.z5k,
    t.z50k,
    t.measured_at,
    t.device_uptime_ms,
    t.raw_vpp_mv,
    t.raw_vpp_counts,
    t.test_frequency_hz,
    t.measurement_quality_pct,
    t.precision_gain_index,
    t.precision_calibration_version,
    t.created_at
  from public.telemetry_logs t
  where t.device_id = v_device_id
  order by coalesce(t.measured_at, t.created_at) desc,
           t.created_at desc
  limit v_limit;
end;
$$;

revoke all on function public.get_device_telemetry(text, text, integer) from public;
grant execute on function public.get_device_telemetry(text, text, integer) to anon, authenticated;

-- ---------------------------------------------------------------------------
-- 14. ESP32 RPC: acknowledge command
-- ---------------------------------------------------------------------------

create function public.ack_device_command(
  p_device_id text,
  p_device_token text,
  p_command_id uuid,
  p_result text default 'ok'
)
returns boolean
language plpgsql
security definer
set search_path = ''
as $$
declare
  v_device_id text := upper(trim(coalesce(p_device_id, '')));
  v_updated integer := 0;
begin
  if not exists (
    select 1
    from public.plantae_devices d
    where d.device_id = v_device_id
      and d.device_token = upper(trim(coalesce(p_device_token, '')))
  ) then
    raise exception 'invalid device credentials' using errcode = '42501';
  end if;

  update public.device_commands
  set processed_at = now(),
      result = left(coalesce(p_result, 'ok'), 500),
      claim_until = null
  where id = p_command_id
    and device_id = v_device_id
    and processed_at is null;

  get diagnostics v_updated = row_count;
  return v_updated > 0;
end;
$$;

revoke all on function public.ack_device_command(text, text, uuid, text) from public;
grant execute on function public.ack_device_command(text, text, uuid, text) to anon, authenticated;

-- ---------------------------------------------------------------------------
-- 15. Data-integrity constraints for telemetry
-- ---------------------------------------------------------------------------
do $$
begin
  if not exists (
    select 1 from pg_constraint
    where conname = 'telemetry_logs_node_index_range'
      and conrelid = 'public.telemetry_logs'::regclass
  ) then
    alter table public.telemetry_logs
      add constraint telemetry_logs_node_index_range
      check (node_index between 0 and 63) not valid;
  end if;
end $$;

do $$
begin
  if not exists (select 1 from pg_constraint where conname = 'telemetry_soil_range' and conrelid = 'public.telemetry_logs'::regclass) then
    alter table public.telemetry_logs add constraint telemetry_soil_range check (soil_moisture is null or soil_moisture between 0 and 100) not valid;
  end if;
  if not exists (select 1 from pg_constraint where conname = 'telemetry_quality_range' and conrelid = 'public.telemetry_logs'::regclass) then
    alter table public.telemetry_logs add constraint telemetry_quality_range check (measurement_quality_pct is null or measurement_quality_pct between 0 and 100) not valid;
  end if;
  if not exists (select 1 from pg_constraint where conname = 'telemetry_vpp_nonnegative' and conrelid = 'public.telemetry_logs'::regclass) then
    alter table public.telemetry_logs add constraint telemetry_vpp_nonnegative check (raw_vpp_mv is null or raw_vpp_mv >= 0) not valid;
  end if;
  if not exists (select 1 from pg_constraint where conname = 'telemetry_gain_range' and conrelid = 'public.telemetry_logs'::regclass) then
    alter table public.telemetry_logs add constraint telemetry_gain_range check (precision_gain_index is null or precision_gain_index between 0 and 5) not valid;
  end if;
  if not exists (select 1 from pg_constraint where conname = 'telemetry_frequency_positive' and conrelid = 'public.telemetry_logs'::regclass) then
    alter table public.telemetry_logs add constraint telemetry_frequency_positive check (test_frequency_hz is null or test_frequency_hz > 0) not valid;
  end if;
end $$;

-- ---------------------------------------------------------------------------
-- 16. Indexes
-- ---------------------------------------------------------------------------

create index if not exists idx_telemetry_logs_device_measured
  on public.telemetry_logs (device_id, measured_at desc, created_at desc);

create index if not exists idx_telemetry_logs_device_node_measured
  on public.telemetry_logs (device_id, node_index, measured_at desc, created_at desc);

create index if not exists idx_plantae_devices_owner
  on public.plantae_devices (owner_user_id);

create index if not exists idx_device_commands_pending
  on public.device_commands (device_id, processed_at, claim_until, created_at asc);

create index if not exists idx_device_commands_created
  on public.device_commands (device_id, created_at desc);

-- ---------------------------------------------------------------------------
-- 17. Realtime
-- ---------------------------------------------------------------------------

do $$
begin
  if exists (select 1 from pg_publication where pubname = 'supabase_realtime')
     and not exists (
       select 1
       from pg_publication_tables
       where pubname = 'supabase_realtime'
         and schemaname = 'public'
         and tablename = 'telemetry_logs'
     ) then
    alter publication supabase_realtime add table public.telemetry_logs;
  end if;
end $$;

commit;

-- ---------------------------------------------------------------------------
-- 18. Verification
-- ---------------------------------------------------------------------------

select
  table_name,
  column_name,
  data_type,
  is_nullable,
  column_default
from information_schema.columns
where table_schema = 'public'
  and table_name in ('telemetry_logs', 'plantae_devices', 'device_commands')
order by table_name, ordinal_position;

select
  n.nspname as routine_schema,
  p.proname as routine_name,
  pg_get_function_identity_arguments(p.oid) as arguments,
  pg_get_function_result(p.oid) as result_type
from pg_proc p
join pg_namespace n on n.oid = p.pronamespace
where n.nspname = 'public'
  and p.proname in (
    'claim_plantae_device',
    'list_my_plantae_devices',
    'delete_my_plantae_device',
    'queue_device_command',
    'push_device_telemetry',
    'get_device_commands',
    'get_device_telemetry',
    'ack_device_command'
  )
order by p.proname, pg_get_function_identity_arguments(p.oid);

select
  'PLANTAE_SUPABASE_FINAL_FIXED_OK' as verification_status,
  not exists (
    select 1 from information_schema.columns
    where table_schema = 'public'
      and table_name = 'telemetry_logs'
      and column_name = 'device_token'
  ) as telemetry_token_removed,
  exists (
    select 1 from information_schema.columns
    where table_schema = 'public'
      and table_name = 'telemetry_logs'
      and column_name = 'precision_gain_index'
  ) as precision_gain_column_present,
  exists (
    select 1 from information_schema.columns
    where table_schema = 'public'
      and table_name = 'telemetry_logs'
      and column_name = 'precision_calibration_version'
  ) as precision_calibration_column_present;
