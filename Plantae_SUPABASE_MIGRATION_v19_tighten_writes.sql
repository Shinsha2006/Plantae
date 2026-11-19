-- v19: close three small write gaps (20 Nov 2026).
--
-- 1. device_commands: owners could INSERT directly, bypassing
--    queue_device_command's allow-list and 4 kB payload limit. The website
--    only ever uses the function, so the direct route is removed.
-- 2. plant_observations: the observer column was not tied to the caller, so a
--    paired account could file a note under another account's id. Notes are
--    training labels for the thirst model.
-- 3. The unused legacy public.devices table is taken out of the realtime
--    publication (the table itself is left alone).

drop policy if exists "Plantae owners can create commands" on public.device_commands;
revoke insert on public.device_commands from authenticated, anon;

drop policy if exists "Owners can write observations" on public.plant_observations;
create policy "Owners can write observations" on public.plant_observations
  for insert to authenticated
  with check ((select private.user_owns_plantae_device(device_id))
              and (observer is null or observer = (select auth.uid())));

alter publication supabase_realtime drop table public.devices;
