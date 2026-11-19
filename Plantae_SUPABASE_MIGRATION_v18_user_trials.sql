-- v18: trials are kept in the cloud per account, not only in one browser.
-- The website still caches them locally; this row is the copy that survives
-- clearing the browser or opening the site on another device.

create table if not exists public.plantae_user_trials (
  user_id    uuid primary key default auth.uid() references auth.users(id) on delete cascade,
  trials     jsonb not null default '[]'::jsonb,
  updated_at timestamptz not null default now(),
  check (jsonb_typeof(trials) = 'array' and pg_column_size(trials) < 200000)
);
alter table public.plantae_user_trials enable row level security;
create policy "Own trials read" on public.plantae_user_trials for select to authenticated using (user_id = (select auth.uid()));
create policy "Own trials add" on public.plantae_user_trials for insert to authenticated with check (user_id = (select auth.uid()));
create policy "Own trials edit" on public.plantae_user_trials for update to authenticated using (user_id = (select auth.uid())) with check (user_id = (select auth.uid()));
grant select, insert, update on public.plantae_user_trials to authenticated;
