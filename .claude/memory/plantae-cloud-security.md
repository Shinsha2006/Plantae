---
name: plantae-cloud-security
description: "Plantae Supabase — the cross-tenant RLS hole fixed in v4, the four missing admin RPCs, and why anon must keep executing the device RPCs."
metadata: 
  node_type: memory
  type: project
  originSessionId: 4b35c095-5f61-42e7-a85a-ab6fbf340d93
  modified: 2026-09-05T18:36:44.682Z
---

Migration `v4_close_telemetry_exposure_add_admin_rpcs` applied 2026-09-05. Source kept at
`Plantae_SUPABASE_MIGRATION_v4.sql`. Project `mcwajvtxxkhksbdxnplk`.

**The real hole was cross-tenant, not public.** `telemetry_logs` carried
`"Allow public read"` granted to `{anon, authenticated}` with `USING (true)`. RLS policies
OR together, so it completely bypassed the correct owner-scoped policy. Because `anon` has
NO table grant on `telemetry_logs` (only `authenticated` holds SELECT), it was never open to
the world — but **any signed-in user could read every other user's telemetry**. The matching
INSERT policies were fully vestigial since neither role has INSERT. Do not overstate this as
a public leak; check `information_schema.role_table_grants` before claiming severity.

**Four RPCs the dashboard calls never existed**: `admin_list_fleet`,
`admin_get_device_telemetry`, `admin_queue_fleet_command`, `admin_unbind_device`. Every
admin feature failed with PGRST202. Now created, each gated by `private.is_master_admin()`,
which reads `app_metadata` out of `auth.jwt()` — that claim is settable only by the service
role, so it is safe to trust server-side. The dashboard's own `userHasAdminRole()` check is
UI-only and is not a boundary.

**Do NOT revoke anon EXECUTE on the device RPCs.** `push_device_telemetry`,
`device_heartbeat`, `get_device_commands` and `ack_device_command` must stay anon-callable:
the ESP32 has no Supabase session and authenticates with its own `SEC-` device token. The
30-odd "anon can execute SECURITY DEFINER" advisor warnings on those are expected and
correct. The user-facing RPCs (claim/rename/delete/list/queue/prune/buckets) had anon
EXECUTE revoked as defence in depth; they already self-check `auth.uid()`.

**Why dropping the policies did not break the device:** all tables are owned by `postgres`
with `relforcerowsecurity = false`, so SECURITY DEFINER functions bypass RLS entirely.
Verified empirically — telemetry kept arriving through the migration (382 rows in the
following 10 minutes, newest 0.14 s old).

Still open: leaked-password protection is disabled in Auth settings (one toggle, needs the
user). The stale empty `public.devices` table survives from before schema v3; it was
indexed rather than dropped.

---

**Dashboard index.html: the duplicate functions are NOT dead code.** 2026-09-06. The file
carries 22 duplicated function definitions (a whole second chart engine, the AI audit, the
chart loader). It is tempting to delete the first copy of each on the reasoning that
JavaScript hoisting makes the last definition win. That reasoning is WRONG here and I
removed 576 lines on it before the browser caught the mistake.

The file has THREE separate `<script>` blocks (currently 1592-2466, 2468-2934, 2937-3045).
Block 1 ends with `(function init(){ ... })();` -- an IIFE that runs immediately, and it
calls `initTradingViewChart()`. Definitions in block 2 do not exist yet at that moment, so
block 1 genuinely needs its own copy. Deleting it gives
`ReferenceError: initTradingViewChart is not defined` at startup and the app never boots.

Note also that `init` is a named function EXPRESSION inside the IIFE, so it is never a
global -- do not treat its absence from `window` as evidence of anything.

If this is ever cleaned up properly, the safe order is: turn the IIFE into a plain named
function, move the call into a `DOMContentLoaded` listener in the LAST script block, verify
startup, and only then remove the earlier copies. Reverted for now; the duplication is ugly
but load-bearing.

**Admin sign-in (fixed 2026-09-06, migration v5).** `userHasAdminRole()` reads
`app_metadata.is_master_admin` or a `role` of admin/master_admin. No account had either and
`app_metadata` is service-role-only, so admin sign-in returned "Access denied" for every
user with no way to fix it from the UI. Granted to the device owner only. The claim enters
the JWT on the NEXT sign-in, so an existing session must sign out and back in.

**The duplicate cleanup IS possible -- done 2026-09-06, commit cd3060d.** The earlier note
that it was load-bearing was right about the CAUSE but wrong to stop there. The fix is not
to delete the copies but to move the startup: turn the block-1 IIFE into a named
`plantaeBoot()` and invoke it from a `DOMContentLoaded` listener in the LAST script block.
Every override is then in place before it runs, the earlier copies become genuinely dead,
and 522 lines come out. Verified: 68 functions resolve, no exceptions across every tab and
chart control, no console errors.

Two checker lessons worth keeping. `window.foo = function` is a definition -- a scan that
only looks for `function name(` will report working handlers as missing, which is what
produced my false "13 dead buttons" claim. And a named function EXPRESSION inside an IIFE
(`(function init(){...})()`) never becomes a global, so its absence from `window` proves
nothing.

