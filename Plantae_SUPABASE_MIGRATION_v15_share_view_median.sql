-- v15: the judge view uses the same basis as the owner's dashboard.
-- Hourly values and the latest reading now use the device's 10-reading
-- median where it exists (raw before that), instead of raw averages, and the
-- latest row must be a valid reading. Applied 20 Nov 2026.

create or replace function public.plantae_share_view(p_token text)
returns jsonb
language plpgsql
stable
security definer
set search_path to ''
as $function$
declare
  v_link public.plantae_share_links; v_name text; v_latest jsonb; v_hours jsonb;
begin
  select * into v_link from public.plantae_share_links where token = p_token and not revoked and expires_at > now();
  if not found then
    return jsonb_build_object('ok', false, 'error', 'This link is invalid or has expired.');
  end if;
  select d.device_name into v_name from public.plantae_devices d where d.device_id = v_link.device_id;
  select jsonb_build_object('created_at', t.created_at, 'impedance_z', t.impedance_z, 'z_median10', t.z_median10,
           'temperature_c', t.temperature_c, 'air_temp_c', t.air_temp_c, 'air_rh_pct', t.air_rh_pct, 'status', t.extra->'status')
    into v_latest
    from public.telemetry_logs t
   where t.device_id = v_link.device_id and t.node_index = v_link.node_index and t.impedance_z > 0
   order by t.created_at desc limit 1;
  select coalesce(jsonb_agg(h order by h.bucket), '[]'::jsonb) into v_hours from (
    select date_bin(interval '1 hour', t.created_at, timestamptz '2000-01-01') as bucket,
           round(avg(coalesce(t.z_median10, t.impedance_z))::numeric, 0) as avg_z,
           round(min(coalesce(t.z_median10, t.impedance_z))::numeric, 0) as min_z,
           round(max(coalesce(t.z_median10, t.impedance_z))::numeric, 0) as max_z,
           count(*) as readings
      from public.telemetry_logs t
     where t.device_id = v_link.device_id and t.node_index = v_link.node_index
       and t.created_at >= now() - interval '7 days' and t.impedance_z > 0 and t.warm_up is not true
     group by 1) h;
  return jsonb_build_object('ok', true, 'device_name', coalesce(v_name, v_link.device_id), 'node', v_link.node_index,
    'expires_at', v_link.expires_at, 'latest', v_latest, 'hours', v_hours);
end;
$function$;
