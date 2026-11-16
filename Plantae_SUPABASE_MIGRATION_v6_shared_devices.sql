-- Plantae migration v6: up to five accounts per device.
--
-- Before this, a device belonged to exactly one account and a second account
-- presenting the correct token was refused. Now the first account to pair is
-- the owner and four more may join with the same UUID + token, five in all.
--
--   owner   reads everything, renames, sends commands, unlinks.
--   member  reads telemetry and calibration and can log observations.
--           Cannot rename the device or send it commands.
--
-- An account may pair any number of devices; that was already the case.
-- Applied to project mcwajvtxxkhksbdxnplk on 2026-11-16.

create table if not exists public.plantae_device_members (
  device_id  text        not null references public.plantae_devices(device_id) on delete cascade,
  user_id    uuid        not null references auth.users(id) on delete cascade,
  created_at timestamptz not null default now(),
  primary key (device_id, user_id)
);

create index if not exists plantae_device_members_user_idx
  on public.plantae_device_members (user_id);

alter table public.plantae_device_members enable row level security;

drop policy if exists "Members can read their own membership" on public.plantae_device_members;
create policy "Members can read their own membership"
  on public.plantae_device_members for select to authenticated
  using (user_id = (select auth.uid()));

-- Every read policy already goes through this helper, so widening it here
-- is what gives members their read access.
create or replace function private.user_owns_plantae_device(p_device_id text)
returns boolean
language sql
stable security definer
set search_path to ''
as $function$
  select exists (
    select 1
    from public.plantae_devices d
    where d.device_id = upper(trim(p_device_id))
      and d.owner_user_id = (select auth.uid())
  ) or exists (
    select 1
    from public.plantae_device_members m
    where m.device_id = upper(trim(p_device_id))
      and m.user_id = (select auth.uid())
  );
$function$;

create or replace function public.claim_plantae_device(p_device_id text, p_device_name text, p_device_token text)
returns table(id uuid, device_id text, device_name text, status text, created_at timestamp with time zone)
language plpgsql
security definer
set search_path to ''
as $function$
declare
  v_user           uuid := (select auth.uid());
  v_device_id      text := upper(trim(coalesce(p_device_id, '')));
  v_name           text := coalesce(nullif(trim(coalesce(p_device_name, '')), ''), 'Plantae Device');
  v_token          text := upper(trim(coalesce(p_device_token, '')));
  v_existing_id    uuid;
  v_existing_owner uuid;
  v_existing_token text;
  v_accounts       integer;
  c_max_accounts   constant integer := 5;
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
    -- An unclaimed row with no token yet may adopt the presented token.
    -- In every other case the presented token must match exactly.
    if v_existing_owner is null
       and nullif(trim(coalesce(v_existing_token, '')), '') is null then
      null;
    elsif upper(coalesce(v_existing_token, '')) <> v_token then
      raise exception 'device token does not match the registered device'
        using errcode = '42501';
    end if;

    if v_existing_owner is not null and v_existing_owner <> v_user then
      -- Someone else owns it. Join as a member if a slot is free.
      if not exists (
        select 1 from public.plantae_device_members m
        where m.device_id = v_device_id and m.user_id = v_user
      ) then
        select 1 + count(*) into v_accounts
        from public.plantae_device_members m
        where m.device_id = v_device_id;

        if v_accounts >= c_max_accounts then
          raise exception 'all % pairing slots of this device are in use', c_max_accounts
            using errcode = '42501';
        end if;

        insert into public.plantae_device_members (device_id, user_id)
        values (v_device_id, v_user);
      end if;
    else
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
    end if;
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
$function$;

-- The return type gains two columns, so the function has to be recreated.
drop function if exists public.list_my_plantae_devices();
create function public.list_my_plantae_devices()
returns table(id uuid, device_id text, device_name text, status text, created_at timestamp with time zone,
              last_seen_at timestamp with time zone, last_telemetry_at timestamp with time zone,
              firmware_version text, node_count integer, is_online boolean, telemetry_count bigint,
              my_role text, accounts_used integer, accounts_max integer)
language sql
stable security definer
set search_path to ''
as $function$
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
    (select count(*) from public.telemetry_logs t where t.device_id = d.device_id) as telemetry_count,
    case when d.owner_user_id = (select auth.uid()) then 'owner' else 'member' end as my_role,
    (1 + (select count(*) from public.plantae_device_members m where m.device_id = d.device_id))::integer as accounts_used,
    5 as accounts_max
  from public.plantae_devices d
  where d.owner_user_id = (select auth.uid())
     or exists (
       select 1 from public.plantae_device_members m
       where m.device_id = d.device_id and m.user_id = (select auth.uid())
     )
  order by d.created_at asc;
$function$;

revoke all on function public.list_my_plantae_devices() from public, anon;
grant execute on function public.list_my_plantae_devices() to authenticated;

create or replace function public.delete_my_plantae_device(p_device_id text)
returns boolean
language plpgsql
security definer
set search_path to ''
as $function$
declare
  v_user      uuid := (select auth.uid());
  v_device_id text := upper(trim(coalesce(p_device_id, '')));
  v_next      uuid;
begin
  if v_user is null then
    raise exception 'authentication required' using errcode = '42501';
  end if;

  -- A member leaving only gives up their own slot.
  delete from public.plantae_device_members m
   where m.device_id = v_device_id and m.user_id = v_user;
  if found then
    return true;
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

  -- The owner leaving must not cut the other accounts off. The longest
  -- standing member takes over; the device is removed only when nobody is left.
  select m.user_id into v_next
  from public.plantae_device_members m
  where m.device_id = v_device_id
  order by m.created_at asc
  limit 1;

  if v_next is not null then
    delete from public.plantae_device_members m
     where m.device_id = v_device_id and m.user_id = v_next;
    update public.plantae_devices d
       set owner_user_id = v_next
     where d.device_id = v_device_id;
  else
    delete from public.plantae_devices d
     where d.device_id = v_device_id and d.owner_user_id = v_user;
  end if;

  return true;
end;
$function$;
