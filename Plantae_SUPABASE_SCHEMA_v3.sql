-- ============================================================================
-- PLANTAE HUB — SUPABASE SCHEMA v3
-- ESP32-S3  <->  Supabase (PostgreSQL 15+)  <->  Vercel dashboard
--
-- Full rewrite of Plantae_SUPABASE_BIOIMPEDANCE_CALIBRATION_CAPTURE_FINAL.sql
-- Run this entire script ONCE in the Supabase SQL Editor.
-- It is idempotent: re-running it is safe and will not destroy telemetry.
--
-- ---------------------------------------------------------------------------
-- WHAT CHANGED FROM THE PREVIOUS MIGRATION
-- ---------------------------------------------------------------------------
--  FIXED  Silent data loss. The firmware sent calibration_reference_ohms and
--         calibration_match_error_pct on every push, but neither column
--         existed and neither appeared in the jsonb_to_recordset signature.
--         jsonb_to_recordset drops unknown keys without error, so these were
--         discarded on every insert while returning HTTP 200.
--
--  FIXED  Duplicated / contradictory GRANT block. The old script revoked
--         telemetry_logs from anon twice and granted select to authenticated
--         twice, in two adjacent blocks with different comments. Consolidated.
--
--  FIXED  No UPDATE/DELETE policies existed on telemetry_logs or
--         device_commands. With RLS on and no policy, those commands silently
--         affect zero rows rather than erroring, which is a confusing failure
--         mode. Now explicit.
--
--  FIXED  ack_device_command could acknowledge a command belonging to a
--         different device if the caller knew the command UUID, because the
--         device_id was not re-checked in the UPDATE predicate.
--
--  FIXED  Command queue had no depth limit, so a disconnected device would
--         accumulate unbounded pending commands and execute all of them at
--         once on reconnect.
--
--  ADDED  Device liveness (last_seen_at, firmware_version, last_ip) so the
--         dashboard fleet grid can show real online/offline state instead of
--         guessing.
--
--  ADDED  Server-side OHLC bucketing RPC (get_device_telemetry_buckets) so the
--         candlestick chart aggregates in Postgres instead of shipping 100k
--         rows to the browser.
--
--  ADDED  Durable calibration curve storage (device_calibration) plus push/get
--         RPCs. Calibration currently lives only in device NVS; if the board
--         is reflashed or replaced, hours of reference-resistor work is lost.
--
--  ADDED  Measurement-accuracy columns: phase angle, per-reading uncertainty,
--         temperature + compensation, contact/electrode quality, saturation
--         and settling diagnostics. See section 1.3.
--
--  ADDED  Retention helper (prune_old_telemetry) for the 2 s push cadence,
--         which produces ~1.3 M rows per device per month.
-- ============================================================================

begin;

create extension if not exists pgcrypto;


-- ===========================================================================
-- 1. CORE TABLES
-- ===========================================================================

-- ---------------------------------------------------------------------------
-- 1.1 Device registry
-- ---------------------------------------------------------------------------
create table if not exists public.plantae_devices (
  id                uuid primary key default gen_random_uuid(),
  owner_user_id     uuid references auth.users(id) on delete cascade,
  device_id         text not null,
  device_name       text not null default 'Plantae Device',
  device_token      text not null,
  status            text not null default 'claimed',
  created_at        timestamptz not null default now()
);

-- Liveness / provenance. Added rather than assumed so older projects upgrade
-- cleanly.
alter table public.plantae_devices
  add column if not exists last_seen_at      timestamptz;
alter table public.plantae_devices
  add column if not exists last_telemetry_at timestamptz;
alter table public.plantae_devices
  add column if not exists firmware_version  text;
alter table public.plantae_devices
  add column if not exists node_count        integer;
alter table public.plantae_devices
  add column if not exists notes             text;


-- ---------------------------------------------------------------------------
-- 1.2 Telemetry
-- ---------------------------------------------------------------------------
create table if not exists public.telemetry_logs (
  id                uuid primary key default gen_random_uuid(),
  device_id         text not null,
  node_index        integer not null default 0,
  impedance_z       numeric,
  capacitance_cm    numeric,
  phase_angle       numeric,
  soil_moisture     integer,
  anomaly_score     numeric,
  z200              numeric,
  z5k               numeric,
  z50k              numeric,
  measured_at       timestamptz,
  device_uptime_ms  bigint,
  created_at        timestamptz not null default now()
);

-- Columns carried over from the previous migration.
alter table public.telemetry_logs
  add column if not exists raw_vpp_mv                    numeric;
alter table public.telemetry_logs
  add column if not exists raw_vpp_counts                integer;
alter table public.telemetry_logs
  add column if not exists calibration_repeat_spread_pct numeric;
alter table public.telemetry_logs
  add column if not exists test_frequency_hz             integer;
alter table public.telemetry_logs
  add column if not exists measurement_quality_pct       numeric;
alter table public.telemetry_logs
  add column if not exists precision_gain_index          integer;
alter table public.telemetry_logs
  add column if not exists precision_calibration_version integer;

-- ---------------------------------------------------------------------------
-- 1.3 Accuracy columns
--
-- These exist because a bio-impedance reading is only interpretable alongside
-- the conditions it was taken under. Without them a 3 % change in Z is
-- ambiguous between "the plant is drying", "the room warmed up 1.5 degrees",
-- and "an electrode is drying out".
-- ---------------------------------------------------------------------------

-- THE SILENT-DATA-LOSS FIX. The firmware has always sent these two.
alter table public.telemetry_logs
  add column if not exists calibration_reference_ohms   numeric;
alter table public.telemetry_logs
  add column if not exists calibration_match_error_pct  numeric;

-- Uncertainty. A reading without an error bar cannot be acted on: the whole
-- anti-synthetic policy is undermined if a poorly-conditioned interpolation
-- and a locked reference anchor are reported identically.
alter table public.telemetry_logs
  add column if not exists impedance_sigma_ohm  numeric;   -- 1-sigma, absolute
alter table public.telemetry_logs
  add column if not exists impedance_sigma_pct  numeric;   -- 1-sigma, relative
alter table public.telemetry_logs
  add column if not exists noise_mv             numeric;   -- MAD-derived
alter table public.telemetry_logs
  add column if not exists snr_db               numeric;

-- How the value was obtained. 'anchor' = exact reference lock,
-- 'interp' = between anchors, 'pchip' = monotone spline, 'reject' = refused.
alter table public.telemetry_logs
  add column if not exists resolve_method       text;
alter table public.telemetry_logs
  add column if not exists reject_code          integer;   -- -1..-4, else null

-- Temperature. Electrolytic conduction moves roughly 2 %/degC, which is the
-- same order as the dehydration signal being hunted. Without compensation a
-- diurnal temperature swing is indistinguishable from a diurnal water swing.
alter table public.telemetry_logs
  add column if not exists temperature_c        numeric;
alter table public.telemetry_logs
  add column if not exists temperature_source   text;      -- 'none'|'onboard'|'manual'
alter table public.telemetry_logs
  add column if not exists impedance_z_comp25   numeric;   -- Z normalised to 25 degC
alter table public.telemetry_logs
  add column if not exists temp_coeff_per_c     numeric;

-- Phase, and the front-end phase that was calibrated out of it. A resistor is
-- a zero-phase load, so any phase measured on a pure reference is instrument
-- phase (LM358 bandpass + cabling) and must be subtracted.
alter table public.telemetry_logs
  add column if not exists phase_raw_deg        numeric;
alter table public.telemetry_logs
  add column if not exists phase_instrument_deg numeric;

-- Electrode / contact health. A two-electrode measurement conflates tissue
-- impedance with the electrode-tissue interface. Drying gel or a loosening
-- clip presents as a slow upward Z drift that mimics dehydration.
alter table public.telemetry_logs
  add column if not exists contact_quality_pct  numeric;
alter table public.telemetry_logs
  add column if not exists electrode_drift_pct  numeric;

-- Acquisition diagnostics.
alter table public.telemetry_logs
  add column if not exists adc_saturated        boolean;
alter table public.telemetry_logs
  add column if not exists settle_ms            integer;
alter table public.telemetry_logs
  add column if not exists coherent_cycles      integer;

-- Free-form escape hatch so a firmware revision can add a field without
-- needing a migration first. Prevents this class of silent loss recurring.
alter table public.telemetry_logs
  add column if not exists extra                jsonb;


-- ---------------------------------------------------------------------------
-- 1.4 Command queue
-- ---------------------------------------------------------------------------
create table if not exists public.device_commands (
  id            uuid primary key default gen_random_uuid(),
  device_id     text not null,
  command       text not null,
  payload       jsonb not null default '{}'::jsonb,
  created_at    timestamptz not null default now(),
  claimed_at    timestamptz,
  claim_until   timestamptz,
  attempts      integer not null default 0,
  processed_at  timestamptz,
  result        text,
  last_error    text
);

alter table public.device_commands
  add column if not exists issued_by uuid;


-- ---------------------------------------------------------------------------
-- 1.5 Durable calibration storage
--
-- The 16-point reference curve currently lives only in ESP32 NVS. Reflashing
-- the board, or swapping it, destroys it. Capturing a full curve by hand is
-- slow and fiddly work, so it is worth persisting off-device.
-- ---------------------------------------------------------------------------
create table if not exists public.device_calibration (
  id                  uuid primary key default gen_random_uuid(),
  device_id           text not null,
  node_index          integer not null,
  point_index         integer not null,
  reference_ohms      numeric not null,
  vpp_mv              numeric not null,
  noise_mv            numeric,
  quality_pct         numeric,
  spread_pct          numeric,
  phase_deg           numeric,
  gain_index          integer,
  temperature_c       numeric,
  calibration_version integer,
  captured_at         timestamptz not null default now(),
  constraint device_calibration_unique unique (device_id, node_index, point_index)
);


-- ---------------------------------------------------------------------------
-- 1.6 Repair older installs (no-ops on a fresh project)
-- ---------------------------------------------------------------------------
alter table public.plantae_devices add column if not exists owner_user_id uuid;
alter table public.plantae_devices add column if not exists device_id     text;
alter table public.plantae_devices add column if not exists device_name   text;
alter table public.plantae_devices add column if not exists device_token  text;
alter table public.plantae_devices add column if not exists status        text;
alter table public.plantae_devices add column if not exists created_at    timestamptz;

alter table public.telemetry_logs add column if not exists device_id        text;
alter table public.telemetry_logs add column if not exists node_index       integer;
alter table public.telemetry_logs add column if not exists impedance_z      numeric;
alter table public.telemetry_logs add column if not exists capacitance_cm   numeric;
alter table public.telemetry_logs add column if not exists phase_angle      numeric;
alter table public.telemetry_logs add column if not exists soil_moisture    integer;
alter table public.telemetry_logs add column if not exists anomaly_score    numeric;
alter table public.telemetry_logs add column if not exists z200             numeric;
alter table public.telemetry_logs add column if not exists z5k              numeric;
alter table public.telemetry_logs add column if not exists z50k             numeric;
alter table public.telemetry_logs add column if not exists measured_at      timestamptz;
alter table public.telemetry_logs add column if not exists device_uptime_ms bigint;

alter table public.device_commands add column if not exists claimed_at   timestamptz;
alter table public.device_commands add column if not exists claim_until  timestamptz;
alter table public.device_commands add column if not exists attempts     integer;
alter table public.device_commands add column if not exists processed_at timestamptz;
alter table public.device_commands add column if not exists result       text;
alter table public.device_commands add column if not exists last_error   text;

-- The device token must never be stored on a telemetry row.
alter table public.telemetry_logs drop column if exists device_token;


-- ===========================================================================
-- 2. CONSTRAINTS
--
-- Added NOT VALID so an existing project with historical rows adopts them for
-- new writes without a full-table rewrite. Validate later at your leisure with
--   alter table public.telemetry_logs validate constraint <name>;
-- ===========================================================================

do $$
begin
  if not exists (select 1 from pg_constraint where conname = 'telemetry_node_range') then
    alter table public.telemetry_logs
      add constraint telemetry_node_range
      check (node_index between 0 and 63) not valid;
  end if;

  if not exists (select 1 from pg_constraint where conname = 'telemetry_gain_range') then
    alter table public.telemetry_logs
      add constraint telemetry_gain_range
      check (precision_gain_index is null or precision_gain_index between 0 and 5) not valid;
  end if;

  if not exists (select 1 from pg_constraint where conname = 'telemetry_soil_range') then
    alter table public.telemetry_logs
      add constraint telemetry_soil_range
      check (soil_moisture is null or soil_moisture between 0 and 100) not valid;
  end if;

  if not exists (select 1 from pg_constraint where conname = 'telemetry_impedance_positive') then
    alter table public.telemetry_logs
      add constraint telemetry_impedance_positive
      check (impedance_z is null or impedance_z > 0) not valid;
  end if;

  if not exists (select 1 from pg_constraint where conname = 'telemetry_phase_range') then
    alter table public.telemetry_logs
      add constraint telemetry_phase_range
      check (phase_angle is null or phase_angle between -180 and 180) not valid;
  end if;

  if not exists (select 1 from pg_constraint where conname = 'telemetry_resolve_method') then
    alter table public.telemetry_logs
      add constraint telemetry_resolve_method
      check (resolve_method is null
             or resolve_method in ('anchor','interp','pchip','reject')) not valid;
  end if;

  if not exists (select 1 from pg_constraint where conname = 'devices_device_id_format') then
    alter table public.plantae_devices
      add constraint devices_device_id_format
      check (device_id ~ '^PLT-[0-9A-F]{12}$') not valid;
  end if;

  if not exists (select 1 from pg_constraint where conname = 'calibration_point_range') then
    alter table public.device_calibration
      add constraint calibration_point_range
      check (point_index between 0 and 63 and node_index between 0 and 63) not valid;
  end if;
end $$;

-- One registry row per physical device.
do $$
begin
  if not exists (
    select 1 from pg_class where relname = 'ux_plantae_devices_device_id'
  ) then
    -- Collapse any pre-existing duplicates before the unique index is built,
    -- keeping the most recently created row for each device_id.
    delete from public.plantae_devices d
    using public.plantae_devices keep
    where d.device_id = keep.device_id
      and d.id <> keep.id
      and (d.created_at, d.id) < (keep.created_at, keep.id);

    create unique index ux_plantae_devices_device_id
      on public.plantae_devices (device_id);
  end if;
end $$;


-- ===========================================================================
-- 3. ROW LEVEL SECURITY AND GRANTS
--
-- Model:
--   * The BROWSER authenticates as a Supabase user. It may read telemetry and
--     command history for devices it owns, and reaches everything else through
--     security-definer RPCs. It can never read plantae_devices directly,
--     because that table holds device_token.
--   * The DEVICE has no Supabase user. It authenticates per-call with
--     (device_id, device_token) inside security-definer RPCs and holds no
--     direct table privileges at all.
-- ===========================================================================

alter table public.plantae_devices   enable row level security;
alter table public.telemetry_logs    enable row level security;
alter table public.device_commands   enable row level security;
alter table public.device_calibration enable row level security;

-- NOTE: deliberately NOT using "force row level security" here. FORCE would
-- subject the table owner to RLS as well, and since every write in this schema
-- happens inside a security-definer function running as the owner, and no
-- INSERT/UPDATE/DELETE policy exists by design, forcing it would silently
-- block all telemetry ingest.

-- The registry is RPC-only for everyone. This is what keeps device_token out
-- of the browser.
revoke all on table public.plantae_devices from anon, authenticated;

-- Consolidated grants (the previous migration issued these twice, in
-- contradictory-looking adjacent blocks).
revoke all on table public.telemetry_logs    from anon, authenticated;
revoke all on table public.device_commands   from anon, authenticated;
revoke all on table public.device_calibration from anon, authenticated;

grant select on table public.telemetry_logs    to authenticated;
grant select on table public.device_commands   to authenticated;
grant select on table public.device_calibration to authenticated;

drop policy if exists "Plantae owners can read telemetry"       on public.telemetry_logs;
drop policy if exists "Paired Plantae ESP32 can insert telemetry" on public.telemetry_logs;
drop policy if exists "Plantae owners can read commands"        on public.device_commands;
drop policy if exists "Plantae owners can read calibration"     on public.device_calibration;


-- ---------------------------------------------------------------------------
-- 3.1 Ownership helper
--
-- Lives in a private schema so PostgREST will not expose it as an RPC.
-- search_path is pinned to '' because a security-definer function with a
-- mutable search_path is a privilege-escalation vector.
-- ---------------------------------------------------------------------------
create schema if not exists private;
revoke all on schema private from anon, authenticated;
grant usage on schema private to authenticated;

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


-- ---------------------------------------------------------------------------
-- 3.2 Read policies
-- ---------------------------------------------------------------------------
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

create policy "Plantae owners can read calibration"
on public.device_calibration
for select
to authenticated
using ((select private.user_owns_plantae_device(device_calibration.device_id)));

-- No INSERT/UPDATE/DELETE policy is defined for any role on these tables, and
-- that is deliberate: every write goes through a security-definer RPC. Stated
-- explicitly here because "RLS on, no write policy" silently affects zero rows
-- rather than raising, which is easy to misdiagnose as a broken client.


-- ===========================================================================
-- 4. DROP PRIOR RPC SIGNATURES
--
-- Required because a function whose RETURNS TABLE shape changes cannot be
-- CREATE OR REPLACE'd; PostgreSQL raises 42P13.
-- ===========================================================================

drop function if exists public.claim_plantae_device(text, text, text);
drop function if exists public.list_my_plantae_devices();
drop function if exists public.delete_my_plantae_device(text);
drop function if exists public.rename_my_plantae_device(text, text);
drop function if exists public.queue_device_command(text, text, jsonb);
drop function if exists public.push_device_telemetry(text, text, jsonb);
drop function if exists public.get_device_commands(text, text, integer);
drop function if exists public.get_device_telemetry(text, text, integer);
drop function if exists public.ack_device_command(text, text, uuid, text);
drop function if exists public.get_device_telemetry_buckets(text, integer, text, timestamptz, timestamptz, integer);
drop function if exists public.push_device_calibration(text, text, jsonb);
drop function if exists public.get_device_calibration(text, text);
drop function if exists public.device_heartbeat(text, text, jsonb);
drop function if exists public.prune_old_telemetry(integer);


-- ===========================================================================
-- 5. FARMER RPCs (browser, authenticated)
-- ===========================================================================

-- ---------------------------------------------------------------------------
-- 5.1 Claim / pair hardware
-- ---------------------------------------------------------------------------
create function public.claim_plantae_device(
  p_device_id   text,
  p_device_name text,
  p_device_token text
)
returns table (
  id          uuid,
  device_id   text,
  device_name text,
  status      text,
  created_at  timestamptz
)
language plpgsql
security definer
set search_path = ''
as $$
declare
  v_user           uuid := (select auth.uid());
  v_device_id      text := upper(trim(coalesce(p_device_id, '')));
  v_name           text := coalesce(nullif(trim(coalesce(p_device_name, '')), ''), 'Plantae Device');
  v_token          text := upper(trim(coalesce(p_device_token, '')));
  v_existing_id    uuid;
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
    raise exception 'invalid device token: expected SEC- followed by 32 hex characters';
  end if;

  select d.id, d.owner_user_id, d.device_token
    into v_existing_id, v_existing_owner, v_existing_token
  from public.plantae_devices d
  where d.device_id = v_device_id
  limit 1
  for update;

  if v_existing_id is not null then
    if v_existing_owner is not null and v_existing_owner <> v_user then
      raise exception 'device already claimed by another account' using errcode = '42501';
    end if;

    -- An unclaimed row with no token yet may adopt the presented token.
    -- Otherwise the presented token must match exactly.
    if v_existing_owner is null
       and nullif(trim(coalesce(v_existing_token, '')), '') is null then
      null;
    elsif upper(coalesce(v_existing_token, '')) <> v_token then
      raise exception 'device token does not match the registered device'
        using errcode = '42501';
    end if;

    update public.plantae_devices
       set owner_user_id = v_user,
           device_name   = v_name,
           device_token  = case
                             when nullif(trim(coalesce(v_existing_token, '')), '') is null
                             then v_token
                             else v_existing_token
                           end,
           status        = 'claimed'
     where public.plantae_devices.id = v_existing_id;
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
-- 5.2 List my devices — never returns device_token
-- ---------------------------------------------------------------------------
create function public.list_my_plantae_devices()
returns table (
  id                uuid,
  device_id         text,
  device_name       text,
  status            text,
  created_at        timestamptz,
  last_seen_at      timestamptz,
  last_telemetry_at timestamptz,
  firmware_version  text,
  node_count        integer,
  is_online         boolean,
  telemetry_count   bigint
)
language sql
stable
security definer
set search_path = ''
as $$
  select
    d.id,
    d.device_id,
    d.device_name,
    d.status,
    d.created_at,
    d.last_seen_at,
    d.last_telemetry_at,
    d.firmware_version,
    d.node_count,
    (d.last_seen_at is not null and d.last_seen_at > now() - interval '90 seconds') as is_online,
    (select count(*) from public.telemetry_logs t where t.device_id = d.device_id) as telemetry_count
  from public.plantae_devices d
  where d.owner_user_id = (select auth.uid())
  order by d.created_at asc;
$$;

revoke all on function public.list_my_plantae_devices() from public;
grant execute on function public.list_my_plantae_devices() to authenticated;


-- ---------------------------------------------------------------------------
-- 5.3 Rename a device
-- ---------------------------------------------------------------------------
create function public.rename_my_plantae_device(
  p_device_id text,
  p_new_name  text
)
returns boolean
language plpgsql
security definer
set search_path = ''
as $$
declare
  v_user      uuid := (select auth.uid());
  v_device_id text := upper(trim(coalesce(p_device_id, '')));
  v_name      text := nullif(trim(coalesce(p_new_name, '')), '');
begin
  if v_user is null then
    raise exception 'authentication required' using errcode = '42501';
  end if;
  if v_name is null then
    raise exception 'device name cannot be empty';
  end if;
  if length(v_name) > 64 then
    raise exception 'device name is too long (max 64 characters)';
  end if;

  update public.plantae_devices
     set device_name = v_name
   where device_id = v_device_id
     and owner_user_id = v_user;

  return found;
end;
$$;

revoke all on function public.rename_my_plantae_device(text, text) from public;
grant execute on function public.rename_my_plantae_device(text, text) to authenticated;


-- ---------------------------------------------------------------------------
-- 5.4 Unlink a device
-- ---------------------------------------------------------------------------
create function public.delete_my_plantae_device(p_device_id text)
returns boolean
language plpgsql
security definer
set search_path = ''
as $$
declare
  v_user      uuid := (select auth.uid());
  v_device_id text := upper(trim(coalesce(p_device_id, '')));
begin
  if v_user is null then
    raise exception 'authentication required' using errcode = '42501';
  end if;

  if not exists (
    select 1 from public.plantae_devices d
    where d.device_id = v_device_id and d.owner_user_id = v_user
  ) then
    return false;
  end if;

  -- Clear any queued work so a device that reconnects after being unlinked
  -- does not execute stale commands.
  delete from public.device_commands c
   where c.device_id = v_device_id and c.processed_at is null;

  delete from public.plantae_devices d
   where d.device_id = v_device_id and d.owner_user_id = v_user;

  return true;
end;
$$;

revoke all on function public.delete_my_plantae_device(text) from public;
grant execute on function public.delete_my_plantae_device(text) to authenticated;


-- ---------------------------------------------------------------------------
-- 5.5 Queue a command for hardware
-- ---------------------------------------------------------------------------
create function public.queue_device_command(
  p_device_id text,
  p_command   text,
  p_payload   jsonb default '{}'::jsonb
)
returns uuid
language plpgsql
security definer
set search_path = ''
as $$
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

  if not exists (
    select 1 from public.plantae_devices d
    where d.device_id = v_device_id and d.owner_user_id = v_user
  ) then
    raise exception 'device not found or not owned by this account'
      using errcode = '42501';
  end if;

  -- Allow-list. An open command channel to firmware is not something to leave
  -- ungated, and an unknown command would sit in the queue being retried
  -- forever because the device can never satisfy it.
  if v_command not in (
    'set_cloud_sync', 'set_log_interval', 'set_soil_calibration',
    'set_alpha', 'set_temp_coeff', 'set_node_count', 'clear_calibration',
    'request_calibration_upload', 'reboot'
  ) then
    raise exception 'unsupported command: %', v_command;
  end if;

  if jsonb_typeof(coalesce(p_payload, '{}'::jsonb)) <> 'object' then
    raise exception 'payload must be a JSON object';
  end if;

  if pg_column_size(coalesce(p_payload, '{}'::jsonb)) > 4096 then
    raise exception 'payload is too large';
  end if;

  -- Bound the queue. Without this a device that is offline for a day comes
  -- back to hundreds of queued commands and executes all of them at once.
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
$$;

revoke all on function public.queue_device_command(text, text, jsonb) from public;
grant execute on function public.queue_device_command(text, text, jsonb) to authenticated;


-- ---------------------------------------------------------------------------
-- 5.6 Server-side OHLC bucketing for the candlestick chart
--
-- The dashboard renders OHLC candles. Doing that in the browser means pulling
-- every raw row; at a 2 s push cadence one device-week is ~300k rows per node.
-- Aggregating here turns that into one row per candle.
-- ---------------------------------------------------------------------------
create function public.get_device_telemetry_buckets(
  p_device_id  text,
  p_node_index integer default 0,
  p_bucket     text    default '1 minute',
  p_from       timestamptz default null,
  p_to         timestamptz default null,
  p_limit      integer default 500
)
returns table (
  bucket_start timestamptz,
  sample_count bigint,
  z_open       numeric,
  z_high       numeric,
  z_low        numeric,
  z_close      numeric,
  z_avg        numeric,
  soil_avg     numeric,
  quality_avg  numeric,
  temp_avg     numeric,
  anomaly_max  numeric
)
language plpgsql
stable
security definer
set search_path = ''
as $$
declare
  v_device_id text := upper(trim(coalesce(p_device_id, '')));
  v_interval  interval;
  v_limit     integer := least(greatest(coalesce(p_limit, 500), 1), 5000);
  v_from      timestamptz := coalesce(p_from, now() - interval '24 hours');
  v_to        timestamptz := coalesce(p_to, now());
begin
  if not private.user_owns_plantae_device(v_device_id) then
    raise exception 'device not found or not owned by this account'
      using errcode = '42501';
  end if;

  -- Allow-list the bucket width. Interpolating caller text into an interval
  -- cast is an injection surface, and an arbitrary width lets a caller ask for
  -- something pathological.
  v_interval := case coalesce(p_bucket, '1 minute')
    when '1 second'  then interval '1 second'
    when '5 seconds' then interval '5 seconds'
    when '15 seconds' then interval '15 seconds'
    when '1 minute'  then interval '1 minute'
    when '5 minutes' then interval '5 minutes'
    when '15 minutes' then interval '15 minutes'
    when '1 hour'    then interval '1 hour'
    when '6 hours'   then interval '6 hours'
    when '1 day'     then interval '1 day'
    when '1 week'    then interval '7 days'
    else null
  end;

  if v_interval is null then
    raise exception 'unsupported bucket width: %', p_bucket;
  end if;

  return query
  with src as (
    select
      -- to_timestamp(floor(epoch / width) * width) is the standard way to bin
      -- to an arbitrary width; date_trunc cannot do 5-second or 6-hour bins.
      to_timestamp(
        floor(extract(epoch from coalesce(t.measured_at, t.created_at))
              / extract(epoch from v_interval))
        * extract(epoch from v_interval)
      ) as b,
      coalesce(t.measured_at, t.created_at) as ts,
      t.impedance_z,
      t.soil_moisture,
      t.measurement_quality_pct,
      t.temperature_c,
      t.anomaly_score
    from public.telemetry_logs t
    where t.device_id = v_device_id
      and t.node_index = coalesce(p_node_index, 0)
      and coalesce(t.measured_at, t.created_at) >= v_from
      and coalesce(t.measured_at, t.created_at) <= v_to
      and t.impedance_z is not null
      and t.impedance_z > 0
  )
  select
    s.b,
    count(*),
    (array_agg(s.impedance_z order by s.ts asc))[1],
    max(s.impedance_z),
    min(s.impedance_z),
    (array_agg(s.impedance_z order by s.ts desc))[1],
    round(avg(s.impedance_z), 3),
    round(avg(s.soil_moisture), 2),
    round(avg(s.measurement_quality_pct), 2),
    round(avg(s.temperature_c), 3),
    max(s.anomaly_score)
  from src s
  group by s.b
  order by s.b desc
  limit v_limit;
end;
$$;

revoke all on function public.get_device_telemetry_buckets(text, integer, text, timestamptz, timestamptz, integer) from public;
grant execute on function public.get_device_telemetry_buckets(text, integer, text, timestamptz, timestamptz, integer) to authenticated;


-- ===========================================================================
-- 6. DEVICE RPCs (ESP32, anon role + token authentication)
--
-- Each of these re-verifies (device_id, device_token) on every call. The
-- device holds no table privileges whatsoever.
-- ===========================================================================

-- ---------------------------------------------------------------------------
-- 6.1 Shared credential check
-- ---------------------------------------------------------------------------
drop function if exists private.assert_device_credentials(text, text);

create function private.assert_device_credentials(
  p_device_id text,
  p_device_token text
)
returns text
language plpgsql
stable
security definer
set search_path = ''
as $$
declare
  v_device_id text := upper(trim(coalesce(p_device_id, '')));
  v_token     text := upper(trim(coalesce(p_device_token, '')));
begin
  if v_device_id = '' or v_token = '' then
    raise exception 'invalid device credentials' using errcode = '42501';
  end if;

  if not exists (
    select 1
    from public.plantae_devices d
    where d.device_id = v_device_id
      and d.device_token = v_token
  ) then
    -- Deliberately identical message for "no such device" and "wrong token",
    -- so the error cannot be used to enumerate registered device IDs.
    raise exception 'invalid device credentials' using errcode = '42501';
  end if;

  return v_device_id;
end;
$$;

revoke all on function private.assert_device_credentials(text, text) from public;


-- ---------------------------------------------------------------------------
-- 6.2 Telemetry ingest
-- ---------------------------------------------------------------------------
create function public.push_device_telemetry(
  p_device_id    text,
  p_device_token text,
  p_rows         jsonb
)
returns integer
language plpgsql
security definer
set search_path = ''
as $$
declare
  v_device_id text;
  v_count     integer := 0;
begin
  v_device_id := private.assert_device_credentials(p_device_id, p_device_token);

  if jsonb_typeof(coalesce(p_rows, '[]'::jsonb)) <> 'array' then
    raise exception 'p_rows must be a JSON array';
  end if;

  if jsonb_array_length(coalesce(p_rows, '[]'::jsonb)) > 64 then
    raise exception 'p_rows contains too many telemetry rows (max 64)';
  end if;

  if exists (
    select 1
    from jsonb_to_recordset(coalesce(p_rows, '[]'::jsonb)) as r(node_index integer)
    where r.node_index is null or r.node_index not between 0 and 63
  ) then
    raise exception 'telemetry node_index must be between 0 and 63';
  end if;

  insert into public.telemetry_logs (
    device_id, node_index,
    impedance_z, capacitance_cm, phase_angle,
    soil_moisture, anomaly_score,
    z200, z5k, z50k,
    measured_at, device_uptime_ms,
    raw_vpp_mv, raw_vpp_counts,
    test_frequency_hz, measurement_quality_pct,
    precision_gain_index, precision_calibration_version,
    calibration_reference_ohms, calibration_match_error_pct,
    calibration_repeat_spread_pct,
    impedance_sigma_ohm, impedance_sigma_pct, noise_mv, snr_db,
    resolve_method, reject_code,
    temperature_c, temperature_source, impedance_z_comp25, temp_coeff_per_c,
    phase_raw_deg, phase_instrument_deg,
    contact_quality_pct, electrode_drift_pct,
    adc_saturated, settle_ms, coherent_cycles,
    extra,
    created_at
  )
  select
    v_device_id, r.node_index,
    r.impedance_z, r.capacitance_cm, r.phase_angle,
    r.soil_moisture, r.anomaly_score,
    r.z200, r.z5k, r.z50k,
    r.measured_at, r.device_uptime_ms,
    r.raw_vpp_mv, r.raw_vpp_counts,
    r.test_frequency_hz, r.measurement_quality_pct,
    r.precision_gain_index, r.precision_calibration_version,
    r.calibration_reference_ohms, r.calibration_match_error_pct,
    r.calibration_repeat_spread_pct,
    r.impedance_sigma_ohm, r.impedance_sigma_pct, r.noise_mv, r.snr_db,
    r.resolve_method, r.reject_code,
    r.temperature_c, r.temperature_source, r.impedance_z_comp25, r.temp_coeff_per_c,
    r.phase_raw_deg, r.phase_instrument_deg,
    r.contact_quality_pct, r.electrode_drift_pct,
    r.adc_saturated, r.settle_ms, r.coherent_cycles,
    r.extra,
    now()
  from jsonb_to_recordset(coalesce(p_rows, '[]'::jsonb)) as r(
    node_index                    integer,
    impedance_z                   numeric,
    capacitance_cm                numeric,
    phase_angle                   numeric,
    soil_moisture                 integer,
    anomaly_score                 numeric,
    z200                          numeric,
    z5k                           numeric,
    z50k                          numeric,
    measured_at                   timestamptz,
    device_uptime_ms              bigint,
    raw_vpp_mv                    numeric,
    raw_vpp_counts                integer,
    test_frequency_hz             integer,
    measurement_quality_pct       numeric,
    precision_gain_index          integer,
    precision_calibration_version integer,
    -- These two were being dropped silently by the previous migration.
    calibration_reference_ohms    numeric,
    calibration_match_error_pct   numeric,
    calibration_repeat_spread_pct numeric,
    impedance_sigma_ohm           numeric,
    impedance_sigma_pct           numeric,
    noise_mv                      numeric,
    snr_db                        numeric,
    resolve_method                text,
    reject_code                   integer,
    temperature_c                 numeric,
    temperature_source            text,
    impedance_z_comp25            numeric,
    temp_coeff_per_c              numeric,
    phase_raw_deg                 numeric,
    phase_instrument_deg          numeric,
    contact_quality_pct           numeric,
    electrode_drift_pct           numeric,
    adc_saturated                 boolean,
    settle_ms                     integer,
    coherent_cycles               integer,
    extra                         jsonb
  )
  where r.node_index between 0 and 63;

  get diagnostics v_count = row_count;

  update public.plantae_devices d
     set last_seen_at      = now(),
         last_telemetry_at = now()
   where d.device_id = v_device_id;

  return v_count;
end;
$$;

revoke all on function public.push_device_telemetry(text, text, jsonb) from public;
grant execute on function public.push_device_telemetry(text, text, jsonb) to anon, authenticated;


-- ---------------------------------------------------------------------------
-- 6.3 Lightweight heartbeat
--
-- Lets a device report liveness and firmware version without pushing a
-- telemetry row, so "online" stays meaningful while cloud sync is disabled or
-- every node is mid-calibration.
-- ---------------------------------------------------------------------------
create function public.device_heartbeat(
  p_device_id    text,
  p_device_token text,
  p_info         jsonb default '{}'::jsonb
)
returns timestamptz
language plpgsql
security definer
set search_path = ''
as $$
declare
  v_device_id text;
begin
  v_device_id := private.assert_device_credentials(p_device_id, p_device_token);

  update public.plantae_devices d
     set last_seen_at     = now(),
         firmware_version = coalesce(
           nullif(trim(coalesce(p_info->>'firmware_version', '')), ''),
           d.firmware_version),
         node_count = coalesce(
           nullif(p_info->>'node_count', '')::integer,
           d.node_count)
   where d.device_id = v_device_id;

  return now();
end;
$$;

revoke all on function public.device_heartbeat(text, text, jsonb) from public;
grant execute on function public.device_heartbeat(text, text, jsonb) to anon, authenticated;


-- ---------------------------------------------------------------------------
-- 6.4 Device reads back its own recent telemetry
-- ---------------------------------------------------------------------------
create function public.get_device_telemetry(
  p_device_id    text,
  p_device_token text,
  p_limit        integer default 20
)
returns table (
  id                       uuid,
  node_index               integer,
  impedance_z              numeric,
  soil_moisture            integer,
  anomaly_score            numeric,
  measurement_quality_pct  numeric,
  precision_gain_index     integer,
  precision_calibration_version integer,
  temperature_c            numeric,
  measured_at              timestamptz,
  created_at               timestamptz
)
language plpgsql
stable
security definer
set search_path = ''
as $$
declare
  v_device_id text;
  v_limit     integer := least(greatest(coalesce(p_limit, 20), 1), 200);
begin
  v_device_id := private.assert_device_credentials(p_device_id, p_device_token);

  return query
  select
    t.id, t.node_index, t.impedance_z, t.soil_moisture, t.anomaly_score,
    t.measurement_quality_pct, t.precision_gain_index,
    t.precision_calibration_version, t.temperature_c,
    t.measured_at, t.created_at
  from public.telemetry_logs t
  where t.device_id = v_device_id
  order by coalesce(t.measured_at, t.created_at) desc
  limit v_limit;
end;
$$;

revoke all on function public.get_device_telemetry(text, text, integer) from public;
grant execute on function public.get_device_telemetry(text, text, integer) to anon, authenticated;


-- ---------------------------------------------------------------------------
-- 6.5 Atomically lease pending commands
--
-- FOR UPDATE SKIP LOCKED plus a lease expiry means two concurrent polls can
-- never receive the same command, and a device that dies mid-command releases
-- it for retry once the lease lapses.
-- ---------------------------------------------------------------------------
create function public.get_device_commands(
  p_device_id    text,
  p_device_token text,
  p_limit        integer default 5
)
returns table (
  id          uuid,
  command     text,
  payload     jsonb,
  created_at  timestamptz,
  claim_until timestamptz,
  attempts    integer
)
language plpgsql
security definer
set search_path = ''
as $$
declare
  v_device_id text;
  v_limit     integer := least(greatest(coalesce(p_limit, 5), 1), 20);
begin
  v_device_id := private.assert_device_credentials(p_device_id, p_device_token);

  update public.plantae_devices d
     set last_seen_at = now()
   where d.device_id = v_device_id;

  return query
  with claimed as (
    select c.id
    from public.device_commands c
    where c.device_id = v_device_id
      and c.processed_at is null
      and (c.claim_until is null or c.claim_until < now())
      and c.attempts < 5          -- stop retrying a command that never succeeds
    order by c.created_at asc
    limit v_limit
    for update skip locked
  )
  update public.device_commands c
     set claimed_at  = now(),
         claim_until = now() + interval '45 seconds',
         attempts    = c.attempts + 1
    from claimed
   where c.id = claimed.id
  returning c.id, c.command, c.payload, c.created_at, c.claim_until, c.attempts;
end;
$$;

revoke all on function public.get_device_commands(text, text, integer) from public;
grant execute on function public.get_device_commands(text, text, integer) to anon, authenticated;


-- ---------------------------------------------------------------------------
-- 6.6 Acknowledge a command
--
-- The previous version matched only on command id, so a device holding valid
-- credentials could acknowledge (and thereby retire) another device's command
-- if it knew the UUID. device_id is now part of the predicate.
-- ---------------------------------------------------------------------------
create function public.ack_device_command(
  p_device_id    text,
  p_device_token text,
  p_command_id   uuid,
  p_result       text
)
returns boolean
language plpgsql
security definer
set search_path = ''
as $$
declare
  v_device_id text;
  v_result    text := left(coalesce(p_result, ''), 500);
  v_ok        boolean := false;
begin
  v_device_id := private.assert_device_credentials(p_device_id, p_device_token);

  if p_command_id is null then
    raise exception 'command id is required';
  end if;

  update public.device_commands c
     set processed_at = now(),
         result       = v_result,
         claim_until  = null
   where c.id = p_command_id
     and c.device_id = v_device_id       -- the fix
     and c.processed_at is null;

  v_ok := found;

  update public.plantae_devices d
     set last_seen_at = now()
   where d.device_id = v_device_id;

  return v_ok;
end;
$$;

revoke all on function public.ack_device_command(text, text, uuid, text) from public;
grant execute on function public.ack_device_command(text, text, uuid, text) to anon, authenticated;


-- ---------------------------------------------------------------------------
-- 6.7 Back up / restore the calibration curve
-- ---------------------------------------------------------------------------
create function public.push_device_calibration(
  p_device_id    text,
  p_device_token text,
  p_points       jsonb
)
returns integer
language plpgsql
security definer
set search_path = ''
as $$
declare
  v_device_id text;
  v_count     integer := 0;
begin
  v_device_id := private.assert_device_credentials(p_device_id, p_device_token);

  if jsonb_typeof(coalesce(p_points, '[]'::jsonb)) <> 'array' then
    raise exception 'p_points must be a JSON array';
  end if;

  if jsonb_array_length(coalesce(p_points, '[]'::jsonb)) > 256 then
    raise exception 'too many calibration points';
  end if;

  insert into public.device_calibration (
    device_id, node_index, point_index, reference_ohms, vpp_mv,
    noise_mv, quality_pct, spread_pct, phase_deg, gain_index,
    temperature_c, calibration_version, captured_at
  )
  select
    v_device_id, r.node_index, r.point_index, r.reference_ohms, r.vpp_mv,
    r.noise_mv, r.quality_pct, r.spread_pct, r.phase_deg, r.gain_index,
    r.temperature_c, r.calibration_version, coalesce(r.captured_at, now())
  from jsonb_to_recordset(coalesce(p_points, '[]'::jsonb)) as r(
    node_index          integer,
    point_index         integer,
    reference_ohms      numeric,
    vpp_mv              numeric,
    noise_mv            numeric,
    quality_pct         numeric,
    spread_pct          numeric,
    phase_deg           numeric,
    gain_index          integer,
    temperature_c       numeric,
    calibration_version integer,
    captured_at         timestamptz
  )
  where r.node_index between 0 and 63
    and r.point_index between 0 and 63
    and r.reference_ohms is not null and r.reference_ohms > 0
    and r.vpp_mv is not null and r.vpp_mv > 0
  on conflict (device_id, node_index, point_index) do update
    set reference_ohms      = excluded.reference_ohms,
        vpp_mv              = excluded.vpp_mv,
        noise_mv            = excluded.noise_mv,
        quality_pct         = excluded.quality_pct,
        spread_pct          = excluded.spread_pct,
        phase_deg           = excluded.phase_deg,
        gain_index          = excluded.gain_index,
        temperature_c       = excluded.temperature_c,
        calibration_version = excluded.calibration_version,
        captured_at         = excluded.captured_at;

  get diagnostics v_count = row_count;
  return v_count;
end;
$$;

revoke all on function public.push_device_calibration(text, text, jsonb) from public;
grant execute on function public.push_device_calibration(text, text, jsonb) to anon, authenticated;


create function public.get_device_calibration(
  p_device_id    text,
  p_device_token text
)
returns table (
  node_index          integer,
  point_index         integer,
  reference_ohms      numeric,
  vpp_mv              numeric,
  noise_mv            numeric,
  quality_pct         numeric,
  phase_deg           numeric,
  gain_index          integer,
  calibration_version integer,
  captured_at         timestamptz
)
language plpgsql
stable
security definer
set search_path = ''
as $$
declare
  v_device_id text;
begin
  v_device_id := private.assert_device_credentials(p_device_id, p_device_token);

  return query
  select c.node_index, c.point_index, c.reference_ohms, c.vpp_mv,
         c.noise_mv, c.quality_pct, c.phase_deg, c.gain_index,
         c.calibration_version, c.captured_at
  from public.device_calibration c
  where c.device_id = v_device_id
  order by c.node_index, c.point_index;
end;
$$;

revoke all on function public.get_device_calibration(text, text) from public;
grant execute on function public.get_device_calibration(text, text) to anon, authenticated;


-- ===========================================================================
-- 7. RETENTION
--
-- At the 2 s push cadence with 2 nodes this table grows by roughly 2.6 M rows
-- per device per month. Call this from a pg_cron job or the dashboard.
-- ===========================================================================

create function public.prune_old_telemetry(p_keep_days integer default 90)
returns bigint
language plpgsql
security definer
set search_path = ''
as $$
declare
  v_user uuid := (select auth.uid());
  v_days integer := greatest(coalesce(p_keep_days, 90), 7);
  v_deleted bigint := 0;
begin
  if v_user is null then
    raise exception 'authentication required' using errcode = '42501';
  end if;

  delete from public.telemetry_logs t
  where t.device_id in (
          select d.device_id from public.plantae_devices d
          where d.owner_user_id = v_user
        )
    and coalesce(t.measured_at, t.created_at) < now() - make_interval(days => v_days);

  get diagnostics v_deleted = row_count;

  delete from public.device_commands c
  where c.device_id in (
          select d.device_id from public.plantae_devices d
          where d.owner_user_id = v_user
        )
    and c.processed_at is not null
    and c.processed_at < now() - interval '30 days';

  return v_deleted;
end;
$$;

revoke all on function public.prune_old_telemetry(integer) from public;
grant execute on function public.prune_old_telemetry(integer) to authenticated;


-- ===========================================================================
-- 8. INDEXES
-- ===========================================================================

create index if not exists idx_telemetry_logs_device_measured
  on public.telemetry_logs (device_id, measured_at desc, created_at desc);

create index if not exists idx_telemetry_logs_device_node_measured
  on public.telemetry_logs (device_id, node_index, measured_at desc, created_at desc);

-- Supports the bucketing RPC, which filters on coalesce(measured_at, created_at).
create index if not exists idx_telemetry_logs_device_node_coalesced
  on public.telemetry_logs (device_id, node_index, (coalesce(measured_at, created_at)) desc);

create index if not exists idx_plantae_devices_owner
  on public.plantae_devices (owner_user_id);

-- Partial index: the command poller only ever looks at unprocessed rows.
create index if not exists idx_device_commands_pending
  on public.device_commands (device_id, created_at asc)
  where processed_at is null;

create index if not exists idx_device_commands_created
  on public.device_commands (device_id, created_at desc);

create index if not exists idx_device_calibration_device
  on public.device_calibration (device_id, node_index, point_index);


-- ===========================================================================
-- 9. REALTIME
-- ===========================================================================

do $$
begin
  if exists (select 1 from pg_publication where pubname = 'supabase_realtime')
     and not exists (
       select 1 from pg_publication_tables
       where pubname = 'supabase_realtime'
         and schemaname = 'public'
         and tablename = 'telemetry_logs'
     ) then
    alter publication supabase_realtime add table public.telemetry_logs;
  end if;
end $$;

commit;


-- ===========================================================================
-- 10. VERIFICATION
--
-- Everything below runs outside the transaction and only reports. If the
-- final row shows all_ok = true, the migration applied correctly.
-- ===========================================================================

select
  'PLANTAE_SCHEMA_V3' as verification,
  -- the silent-data-loss fix
  exists (select 1 from information_schema.columns
          where table_schema='public' and table_name='telemetry_logs'
            and column_name='calibration_reference_ohms')  as cal_reference_column,
  exists (select 1 from information_schema.columns
          where table_schema='public' and table_name='telemetry_logs'
            and column_name='calibration_match_error_pct') as cal_error_column,
  -- token never on a telemetry row
  not exists (select 1 from information_schema.columns
          where table_schema='public' and table_name='telemetry_logs'
            and column_name='device_token')               as token_stripped,
  -- accuracy columns
  exists (select 1 from information_schema.columns
          where table_schema='public' and table_name='telemetry_logs'
            and column_name='temperature_c')              as temperature_column,
  exists (select 1 from information_schema.columns
          where table_schema='public' and table_name='telemetry_logs'
            and column_name='impedance_sigma_pct')        as uncertainty_column,
  -- durable calibration
  exists (select 1 from information_schema.tables
          where table_schema='public' and table_name='device_calibration') as calibration_table,
  -- RLS active on all four tables
  (select count(*) from pg_tables
    where schemaname='public'
      and tablename in ('plantae_devices','telemetry_logs','device_commands','device_calibration')
      and rowsecurity) = 4                                as rls_enabled_all;

-- The browser must not be able to touch the registry directly.
select
  'REGISTRY_PRIVILEGES' as check_name,
  coalesce(
    (select string_agg(distinct privilege_type, ', ')
     from information_schema.role_table_grants
     where table_schema='public' and table_name='plantae_devices'
       and grantee in ('anon','authenticated')),
    'none (correct)') as browser_privileges;

-- Full RPC inventory with argument and return types.
select
  p.proname                                   as routine_name,
  pg_get_function_identity_arguments(p.oid)   as arguments,
  case when p.prosecdef then 'definer' else 'invoker' end as security,
  coalesce(array_to_string(p.proconfig, ', '), '(none)')  as config
from pg_proc p
join pg_namespace n on n.oid = p.pronamespace
where n.nspname in ('public','private')
  and p.proname in (
    'claim_plantae_device','list_my_plantae_devices','rename_my_plantae_device',
    'delete_my_plantae_device','queue_device_command','push_device_telemetry',
    'device_heartbeat','get_device_commands','get_device_telemetry',
    'ack_device_command','push_device_calibration','get_device_calibration',
    'get_device_telemetry_buckets','prune_old_telemetry',
    'user_owns_plantae_device','assert_device_credentials'
  )
order by p.proname;
