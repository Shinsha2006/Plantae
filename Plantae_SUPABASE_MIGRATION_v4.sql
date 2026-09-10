-- =====================================================================
-- Plantae schema migration v4
--
-- Fixes three classes of problem found by auditing the live database
-- against the deployed dashboard:
--
--   A. A real data exposure. telemetry_logs carried permissive policies
--      granting anon SELECT and INSERT with USING (true) / WITH CHECK
--      (true). Because RLS policies OR together, those completely
--      bypassed the correct owner-scoped policy: anyone holding the
--      publishable key could read every device's telemetry and write
--      arbitrary rows into it.
--
--   B. Four missing functions. The dashboard calls admin_list_fleet,
--      admin_get_device_telemetry, admin_queue_fleet_command and
--      admin_unbind_device. None existed, so every admin feature failed
--      with PGRST202 at runtime.
--
--   C. Performance lint: auth.uid() re-evaluated per row, a duplicate
--      index, and an unindexed foreign key.
--
-- Safe to run more than once.
-- =====================================================================

begin;

-- ---------------------------------------------------------------------
-- A. Close the telemetry_logs exposure
--
-- The ESP32 does NOT need these policies. It writes through
-- push_device_telemetry(), which is SECURITY DEFINER and therefore
-- bypasses RLS entirely, and it authenticates with its own device token
-- rather than with a Supabase session. Dropping them changes nothing for
-- the device and everything for an attacker holding the anon key.
--
-- Signed-in users keep "Plantae owners can read telemetry", which scopes
-- reads to devices they actually own -- which is what the dashboard
-- should have been getting all along.
-- ---------------------------------------------------------------------
drop policy if exists "Allow public read"                 on public.telemetry_logs;
drop policy if exists "Allow anon insert"                 on public.telemetry_logs;
drop policy if exists "Plantae ESP32 can read telemetry"  on public.telemetry_logs;
drop policy if exists "Plantae ESP32 can insert telemetry" on public.telemetry_logs;

-- ---------------------------------------------------------------------
-- C. Performance
-- ---------------------------------------------------------------------

-- auth.uid() called bare in a policy is re-evaluated FOR EVERY ROW.
-- Wrapping it in a scalar sub-select lets the planner hoist it into an
-- InitPlan and evaluate it once per statement.
alter policy "Plantae owners can read devices"   on public.plantae_devices
  using (owner_user_id = (select auth.uid()));
alter policy "Plantae owners can update devices" on public.plantae_devices
  using (owner_user_id = (select auth.uid()))
  with check (owner_user_id = (select auth.uid()));
alter policy "Plantae owners can delete devices" on public.plantae_devices
  using (owner_user_id = (select auth.uid()));
alter policy "Plantae owners can claim devices"  on public.plantae_devices
  with check (owner_user_id = (select auth.uid()));

alter policy "Plantae owners can create commands" on public.device_commands
  with check (exists (select 1 from public.plantae_devices d
                       where d.owner_user_id = (select auth.uid())
                         and d.device_id = device_commands.device_id));
alter policy "Plantae owners can update commands" on public.device_commands
  using (exists (select 1 from public.plantae_devices d
                  where d.owner_user_id = (select auth.uid())
                    and d.device_id = device_commands.device_id))
  with check (exists (select 1 from public.plantae_devices d
                       where d.owner_user_id = (select auth.uid())
                         and d.device_id = device_commands.device_id));

-- Two identical unique indexes on plantae_devices.device_id; the
-- constraint-backed one is the keeper.
drop index if exists public.ux_plantae_devices_device_id;

-- Leftover table from before the v3 schema. It is empty, but its foreign
-- key has no covering index and its policy has the same initplan issue.
do $$
begin
  if to_regclass('public.devices') is not null then
    execute 'create index if not exists idx_devices_user_id on public.devices(user_id)';
    begin
      execute 'alter policy "Users can manage their own devices" on public.devices
                 using ((select auth.uid()) = user_id)
                 with check ((select auth.uid()) = user_id)';
    exception when undefined_object then null;
    end;
  end if;
end $$;

-- ---------------------------------------------------------------------
-- B. Admin control, enforced in the database
--
-- The dashboard decides whether to SHOW the admin tab by reading
-- app_metadata from the session. That is fine for UI, but it is not a
-- security boundary: anyone can call an RPC directly with the anon key.
-- So the gate lives here as well, and this is the one that counts.
--
-- app_metadata is settable only by the service role, never by the user,
-- so trusting the claim inside the JWT is sound.
-- ---------------------------------------------------------------------
create or replace function private.is_master_admin()
returns boolean
language sql
stable
security definer
set search_path to ''
as $$
  select coalesce(
    ((select auth.jwt()) -> 'app_metadata' ->> 'is_master_admin')::boolean,
    false
  )
  or lower(coalesce((select auth.jwt()) -> 'app_metadata' ->> 'role', ''))
       in ('admin', 'master_admin');
$$;

revoke all on function private.is_master_admin() from public, anon, authenticated;

-- --- fleet register --------------------------------------------------
create or replace function public.admin_list_fleet()
returns table (
  device_id        text,
  device_name      text,
  owner_email      text,
  status           text,
  last_telemetry_at timestamptz,
  node_count       integer,
  telemetry_count  bigint
)
language plpgsql
stable
security definer
set search_path to ''
as $$
begin
  if not private.is_master_admin() then
    raise exception 'master administrator privileges required'
      using errcode = '42501';
  end if;

  return query
  select d.device_id,
         d.device_name,
         u.email::text,
         d.status,
         -- The table carries both. last_telemetry_at is what the operator
         -- actually cares about ("is data arriving?"); last_seen_at only
         -- means a heartbeat got through.
         coalesce(d.last_telemetry_at, d.last_seen_at),
         d.node_count,
         (select count(*) from public.telemetry_logs t where t.device_id = d.device_id)
    from public.plantae_devices d
    left join auth.users u on u.id = d.owner_user_id
   order by coalesce(d.last_telemetry_at, d.last_seen_at) desc nulls last, d.device_id;
end;
$$;

-- --- telemetry for any device ---------------------------------------
create or replace function public.admin_get_device_telemetry(
  p_device_id text,
  p_limit     integer default 500
)
returns setof public.telemetry_logs
language plpgsql
stable
security definer
set search_path to ''
as $$
declare
  v_limit integer := least(greatest(coalesce(p_limit, 500), 1), 5000);
begin
  if not private.is_master_admin() then
    raise exception 'master administrator privileges required'
      using errcode = '42501';
  end if;

  return query
  select *
    from public.telemetry_logs t
   where t.device_id = upper(trim(coalesce(p_device_id, '')))
   order by coalesce(t.measured_at, t.created_at) desc
   limit v_limit;
end;
$$;

-- --- broadcast a command to the whole fleet --------------------------
create or replace function public.admin_queue_fleet_command(
  p_command text,
  p_payload jsonb default '{}'::jsonb
)
returns integer
language plpgsql
security definer
set search_path to ''
as $$
declare
  v_command text := lower(trim(coalesce(p_command, '')));
  v_count   integer := 0;
begin
  if not private.is_master_admin() then
    raise exception 'master administrator privileges required'
      using errcode = '42501';
  end if;

  -- Same allow-list the per-device path uses. An open command channel to
  -- every device at once is not something to leave ungated, and an unknown
  -- command would sit in the queue being retried forever because no device
  -- can ever satisfy it.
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

  insert into public.device_commands (device_id, command, payload)
  select d.device_id, v_command, coalesce(p_payload, '{}'::jsonb)
    from public.plantae_devices d
   where d.owner_user_id is not null;

  get diagnostics v_count = row_count;
  return v_count;
end;
$$;

-- --- force-unbind a device -------------------------------------------
create or replace function public.admin_unbind_device(p_device_id text)
returns boolean
language plpgsql
security definer
set search_path to ''
as $$
declare
  v_device_id text := upper(trim(coalesce(p_device_id, '')));
begin
  if not private.is_master_admin() then
    raise exception 'master administrator privileges required'
      using errcode = '42501';
  end if;

  -- Clear queued work first, so a device that reconnects after being
  -- unbound does not execute commands aimed at its previous owner.
  delete from public.device_commands c
   where c.device_id = v_device_id and c.processed_at is null;

  update public.plantae_devices
     set owner_user_id = null,
         status        = 'unbound'
   where device_id = v_device_id;

  return found;
end;
$$;

-- Only signed-in users may even attempt these; the functions then check
-- the admin claim themselves.
revoke all on function public.admin_list_fleet()                          from public, anon;
revoke all on function public.admin_get_device_telemetry(text, integer)   from public, anon;
revoke all on function public.admin_queue_fleet_command(text, jsonb)      from public, anon;
revoke all on function public.admin_unbind_device(text)                   from public, anon;

grant execute on function public.admin_list_fleet()                        to authenticated;
grant execute on function public.admin_get_device_telemetry(text, integer) to authenticated;
grant execute on function public.admin_queue_fleet_command(text, jsonb)    to authenticated;
grant execute on function public.admin_unbind_device(text)                 to authenticated;

-- ---------------------------------------------------------------------
-- Defence in depth on the user-facing RPCs.
--
-- Each of these already raises 'authentication required' when auth.uid()
-- is null, so anon gains nothing by calling them. Revoking EXECUTE means
-- a future edit that drops that check does not silently open a hole.
-- The DEVICE-facing functions are deliberately left callable by anon:
-- the ESP32 has no Supabase session and authenticates with its own token.
-- ---------------------------------------------------------------------
revoke execute on function public.claim_plantae_device(text, text, text)   from anon;
revoke execute on function public.delete_my_plantae_device(text)           from anon;
revoke execute on function public.rename_my_plantae_device(text, text)     from anon;
revoke execute on function public.list_my_plantae_devices()                from anon;
revoke execute on function public.queue_device_command(text, text, jsonb)  from anon;
revoke execute on function public.prune_old_telemetry(integer)             from anon;
revoke execute on function public.get_device_telemetry_buckets(
         text, integer, text, timestamptz, timestamptz, integer)           from anon;

commit;
