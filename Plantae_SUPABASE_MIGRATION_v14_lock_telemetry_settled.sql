-- v14: close a public read hole, add three missing indexes.
--
-- public.telemetry_settled was a SECURITY DEFINER view (it ran as its owner,
-- bypassing row-level security) and the anon role held every privilege on it.
-- Checked 20 Nov 2026: with only the public key the website ships, an
-- unauthenticated client could read all 178,952 readings, and because the
-- view is a simple auto-updatable view it could also accept UPDATE and DELETE.
-- telemetry_logs itself was correctly closed to anon; the view was the gap.
--
-- After this, the view runs with the caller's rights, so each signed-in
-- account sees only its own devices' rows through it, exactly as with
-- telemetry_logs, and nobody can write through it.

alter view public.telemetry_settled set (security_invoker = on);
revoke all on public.telemetry_settled from anon;
revoke insert, update, delete, truncate, references, trigger on public.telemetry_settled from authenticated;
grant select on public.telemetry_settled to authenticated;

-- Foreign keys without a covering index (Supabase performance advisor).
create index if not exists plant_observations_observer_idx on public.plant_observations (observer);
create index if not exists plantae_plant_records_updated_by_idx on public.plantae_plant_records (updated_by);
create index if not exists plantae_share_links_created_by_idx on public.plantae_share_links (created_by);
