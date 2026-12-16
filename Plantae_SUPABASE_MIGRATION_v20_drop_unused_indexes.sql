-- Plantae migration v20 (applied 16 Dec 2026)
-- Two indexes on telemetry_logs had never been used since the database
-- started (32 MB together). Their work is covered by
-- idx_telemetry_logs_device_node_measured and idx_telemetry_logs_device_created.
drop index if exists public.idx_telemetry_logs_device_measured;
drop index if exists public.idx_telemetry_logs_device_node_coalesced;

-- To undo:
-- create index idx_telemetry_logs_device_measured on public.telemetry_logs (device_id, measured_at desc, created_at desc);
-- create index idx_telemetry_logs_device_node_coalesced on public.telemetry_logs (device_id, node_index, coalesce(measured_at, created_at) desc);
