# PLAN: #640 — R-MEM supervisor slot test-isolation seam (mem_handover 12/15 → 14/15)

Source: planner subagent (session ses_dd8c8e0ccffetkhhxRLSUKJgUp), 2026-11-29. Issue #640, branch main, dev lane. Parent context: #575 (R-MEM seam), #191 (M5 supervisor).

Problem (convicted locally): x86_64 debug mem_handover 12/15 on main e81478355; two fails are register_supervisor asserts (test_mem_handover.cpp:1155, :1275) — the M5 boot supervisor (supervisor.cpp:342) holds the single slot, scratch re-register fails closed (mem_pressure_notify.cpp:38). Pre-M5 tree (main 130b4fea3) had no occupant: 14/15 there. The third fail (:1063 watermark, drained=reported-2) is a SEPARATE systematic gap, stays red after this fix (tracked on #575).

## AFFECTED FILES
- `src/kernel/memory/mem_pressure_notify.hpp` — declare `mem_pressure::supervisor_snapshot_reset() noexcept` next to `register_supervisor()`; extend the file-header slot paragraph (seam + test-only scope).
- `src/kernel/memory/mem_pressure_notify.cpp` — define the seam after `register_supervisor()` (Leaf lock, fail-closed wipe order used-first/id/gen/poke-stamp); add `sup_id != 0` guard to the lock-free resolve in `service_pending()`.
- `src/kernel/test/test_isolate.cpp` — call the seam from the arch-neutral outside-snapshot registry block of `snapshot_restore()` (after proc_tcb_caps::snapshot_reset) and from `snapshot_create()` (before MemPool capture); add include; correct the now-false "monotonic by design (no reset seam)" comment at 1939-1943 (keep the latch `snapshot_reset()` call unchanged).
- `docs/specs/oom-rt.md` §6 — Supervisor slot paragraph (single-slot fail-closed; production never releases; boundary-only arch-neutral seam; baseline kept; no auto re-register + race rationale + test-session consequence).
- `docs/specs/test-harness.md` §2.3 — row 7c (mem_pressure supervisor slot, arch-neutral, before PMM/MemPool rewind).
- NOT changed: supervisor.cpp (self-heal re-register REJECTED — would re-take the slot on any death-pulse wake inside test sessions, re-breaking intermittently; contradicts INV-S4), test_mem_handover.cpp (sanctity), mem_pressure.{hpp,cpp} (latch-only contract), no new TU, no TCB fields.

## INVARIANTS
Single-slot unchanged (idempotent occupant / fail-closed other / takeover on death only). Slot mutation only under g_supervisor_lock_ (Leaf, innermost); service_pending stays lock-free (INV-2). Fail-closed publish order (used=false first, then id, gen — mirror of registration); reader guard `used && sup_id != 0` (id 0 is the valid idle TCB). No ISR caller of the Leaf lock (task + harness context only). Seam tier-free (no find_task/reschedule/alloc/log/scheduler). Waterline baseline + latch contract untouched. Clock rewinds at boundaries → g_observed_tick wiped too (else foreign stamp breaks Q4 poll). TCB/ResourceTracker neutral. Idempotent.

## STEPS
1. hpp: declare `supervisor_snapshot_reset()` + Doxygen (test-only, drops occupant + poke stamp, production never calls, baseline kept, arch-neutral).
2. cpp: define seam (Leaf guard; used=false → id=0 → gen=0 → observed_tick=0 with order + clock-rewind + baseline-kept comments).
3. cpp service_pending: `if (used)` → `if (used && sup_id != 0)` + idle-TCB comment.
4. test_isolate includes + `#include <kernel/memory/mem_pressure_notify.hpp>` after mem_pressure.hpp.
5. snapshot_restore: call in arch-neutral registry block after proc_tcb_caps::snapshot_reset + #640 comment.
6. snapshot_create: call before MemPool capture + #640 comment.
7. test_isolate 1939-1944 comment correction (latch reset stays x86-grouped = pre-existing gap → own follow-up; slot/stamp reset arch-neutral).
8. Docs (oom-rt.md §6, test-harness.md §2.3 row 7c).

## TEST STRATEGY (QE owns new tests; dev runs gates)
- No new dev-lane tests. QE follow-ups to file: `mem_pressure_supervisor_slot_seam_isolates`; `inv_s11_pressure_sink_live` (closure condition for the S2 coverage note).
- Gates (record every row auto:<class>): mem_handover x86_64 debug (expect 14/15 — watermark :1063 stays red, attributed on #575); mem_handover aa64 + rv64 debug (arch_scope any, CONFIG_SUPERVISOR=1 debug everywhere → same 2 asserts fail pre-fix); mem_handover x86_64 release (seam inert, CONFIG_SUPERVISOR==0); `all` + run_all_classes x86_64 debug (test_isolate shared). Fails-with/green-with per arch with arch+build named in the issue comment.
- Artifacts: audits/plan-640.md → report plan; diff of the 5 files → pending_patch → report + DECISION comment. check-style Errors 0.

## RISKS
S1: seam omits a word (bug persists — existing asserts are the proof); seam clears slot not stamp (breaks/fakes Q4 — stamp wiped too); self-heal rejected (above). S2: torn read resolves idle TCB (reader guard + order); extending latch reset instead of named seam (separate fn, own TU); x86-only placement trap (arch-neutral block; latch grouping gap → own issue); INV-S11 coverage loss (no assert breaks; QE closure issue filed); lost liveness documented test-only (latch retained, service returns before take_pending). S3: doc drift (steps 7-8); supervisor::snapshot_reset() callerless + latch x86-only observed out of scope (own issues); history hygiene (name arch+build).
