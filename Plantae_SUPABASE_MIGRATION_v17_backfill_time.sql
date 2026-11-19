-- v17: rows re-sent from the device's offline journal ("backfilled") are
-- placed at the time they were MEASURED, and a copy of a reading that already
-- arrived live is refused.
--
-- Found 20 Nov 2026: the journal re-sent every reading even while the device
-- was online. 51,962 rows were such copies, stamped with their arrival time
-- (2,076 in ten days arrived over 10 minutes late) and 48,844 duplicated a
-- live row within 30 s. Every chart and analysis buckets by created_at, so
-- they were drawn at the wrong time and counted twice. Firmware from the
-- same day only journals while uploads are failing.

create or replace function private.telemetry_backfill_time()
returns trigger
language plpgsql
set search_path to ''
as $$
begin
  if new.extra is not null and jsonb_typeof(new.extra) = 'object'
     and new.extra->>'backfilled' = 'true' and new.measured_at is not null then
    if exists (select 1 from public.telemetry_logs l
                where l.device_id = new.device_id and l.node_index = new.node_index
                  and coalesce(l.extra->>'backfilled', '') <> 'true'
                  and l.created_at between new.measured_at - interval '30 seconds'
                                       and new.measured_at + interval '30 seconds') then
      return null;                       -- the live copy is already stored
    end if;
    new.created_at := new.measured_at;   -- draw it where it was measured
  end if;
  return new;
end;
$$;

drop trigger if exists telemetry_backfill_time on public.telemetry_logs;
create trigger telemetry_backfill_time
  before insert on public.telemetry_logs
  for each row execute function private.telemetry_backfill_time();

-- Existing copies that are not duplicates: move to their measured time.
update public.telemetry_logs b
   set created_at = b.measured_at
 where b.extra->>'backfilled' = 'true'
   and b.measured_at is not null
   and b.created_at <> b.measured_at
   and not exists (select 1 from public.telemetry_logs l
                    where l.device_id = b.device_id and l.node_index = b.node_index
                      and coalesce(l.extra->>'backfilled', '') <> 'true'
                      and l.created_at between b.measured_at - interval '30 seconds'
                                           and b.measured_at + interval '30 seconds');

-- Then, confirmed by the owner on 20 Nov 2026 ("delete the 48,844"): remove
-- the copies that duplicated a live row. 48,844 rows deleted; every one had a
-- live twin within 30 s, which carries the 10-reading median and was kept.
delete from public.telemetry_logs b
 where b.extra->>'backfilled' = 'true'
   and exists (select 1 from public.telemetry_logs l
                where l.device_id = b.device_id and l.node_index = b.node_index
                  and coalesce(l.extra->>'backfilled', '') <> 'true'
                  and l.created_at between b.measured_at - interval '30 seconds'
                                       and b.measured_at + interval '30 seconds');
