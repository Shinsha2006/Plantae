-- v12: the heartbeat carries WHY a device is or is not recording.
--   p_info.status          'ok' | 'no_valid_reading' | 'electrode_dc' | 'starting'
--   p_info.afe_offset_mv   amplifier output offset when readings are rejected
--   p_info.uptime_s        seconds since boot
--   p_info.restart_reason  'loop_stall' when the device restarted itself
-- Stored as one JSON object so new fields need no further migration.

alter table public.plantae_devices add column if not exists device_status jsonb;

create or replace function public.device_heartbeat(p_device_id text, p_device_token text, p_info jsonb default '{}'::jsonb)
returns timestamp with time zone
language plpgsql
security definer
set search_path to ''
as $function$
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
           d.node_count),
         device_status = case
           when jsonb_typeof(p_info) = 'object' and p_info ? 'status'
             then (p_info - 'firmware_version' - 'node_count') || jsonb_build_object('at', now())
           else d.device_status end
   where d.device_id = v_device_id;

  return now();
end;
$function$;
