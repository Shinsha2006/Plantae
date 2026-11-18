-- v11: Plantae AI.
--   * telemetry_logs.ai_score: the device's on-chip anomaly score (null while
--     it is still learning), copied from extra by the insert trigger.
--   * plantae_ai_models: models the website trains from this account's own
--     readings (anomaly autoencoder; later the thirst classifier). One row per
--     device, channel and kind; weights, training size and test results in JSON.
--   * 'ai_reset' command: clears what the device has learned (owner only).

alter table public.telemetry_logs add column if not exists ai_score real;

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
    if jsonb_typeof(new.extra->'ai_score') = 'number' then new.ai_score := (new.extra->>'ai_score')::real; end if;
  end if;
  return new;
end;
$$;

create table if not exists public.plantae_ai_models (
  device_id   text        not null,
  node_index  integer     not null default 0,
  kind        text        not null check (kind in ('anomaly', 'thirst')),
  trained_at  timestamptz not null default now(),
  trained_by  uuid        default auth.uid(),
  n_train     integer     not null,
  params      jsonb       not null,
  metrics     jsonb       not null default '{}'::jsonb,
  primary key (device_id, node_index, kind),
  check (pg_column_size(params) < 65536)
);
alter table public.plantae_ai_models enable row level security;
create policy "Paired accounts read models" on public.plantae_ai_models
  for select to authenticated using ((select private.user_owns_plantae_device(device_id)));
create policy "Paired accounts add models" on public.plantae_ai_models
  for insert to authenticated with check ((select private.user_owns_plantae_device(device_id)));
create policy "Paired accounts update models" on public.plantae_ai_models
  for update to authenticated using ((select private.user_owns_plantae_device(device_id)))
  with check ((select private.user_owns_plantae_device(device_id)));
grant select, insert, update on public.plantae_ai_models to authenticated;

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
    'set_healthy_ref', 'soil_answer', 'ai_reset'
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
