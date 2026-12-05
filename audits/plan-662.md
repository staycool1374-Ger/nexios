# PLAN: #662 — restore cross-arch death-watch registry capacity (r2: S1 pre-latch exclusion + documented id-table residual; Step 7 QE-prerequisite)

## AFFECTED FILES
- `src/kernel/ipc/death_notify.cpp` — `watch()` gains (a) idempotency scan for identical live install, (b) bounded stale-slot reclaim pass before fail-closed tail; new anonymous-namespace side classifier (`Stale`/`Live`/`Ambiguous`) + `slot_reclaimable()`. Production defect: slots whose owner/watch TCB left without the death funnel are never reclaimed; 32-slot registry silently loses capacity (masked on x86 by boundary wipe).
- `src/kernel/ipc/death_notify.hpp` — comment/contract only: idempotent install, three-way staleness classification, TERMINATED/REAPED-matching-generation exclusion (no API/signature change, no new public symbol).
- `src/kernel/daemon/supervisor.cpp` — `snapshot_reset()` releases each role slot's watch via `unwatch(*sup, pid)` (single cached null-guarded `resolve_sup()`) before zeroing; header justification for `s_lock_` at IF=0 (leaf-only, no nesting, no ENSURE, bounded ≤17×32, matches `reconcile_once`).
- `docs/specs/death-notify.md` — "Registry full" → "full of live pairs"; INV bullets (three-way staleness, pre-latch exclusion, unreadable-side default) + idempotent install; pristine-registry premise; boundary-reset parity requirement.
- `src/kernel/test/test_isolate.cpp` — **NOT dev-lane: QE (`testbed`) prerequisite, Step 7.** Arch-neutral move of `DeathNotify::snapshot_reset();` out of the x86_64 block. Dev diff excludes ALL test files.
- `src/kernel/test/test_cap_death.cpp` — **NO EDIT** (QE-owned read-only; nine `cap_death` rows are the asserts).
- `syscall.hpp` / `syscall_handlers_death.cpp` / arch stubs — **verified, no change** (shared table entry 66, zero arch conditionals, direct `handle()` in tests).

## INVARIANTS & CONCURRENCY BOUNDARIES
- **INV-K4 (exactly-once latch) preserved, latch-adjacency excluded**: reclaim only `state := FREE`; never ACTIVE→PENDING; never PENDING + live supervisor. **S1 fix**: TERMINATED/REAPED-with-matching-generation is NOT reclaimable (terminate publishes TERMINATED under `scheduler_lock_`, releases before `publish_task_death`/`on_task_death`; reclaim holds only `s_lock_` — freeing pre-latch drops the record). Only matching-generation-dead keeps the slot (conservative superset: REAPED-same-gen equally latch-adjacent).
- **INV-K7 extended — three-way classification per side**: `STALE` = resolve null or generation mismatch; `LIVE` = magic valid + generation matches + state outside {TERMINATED, REAPED}; `AMBIGUOUS` = unreadable/magic-invalid. AMBIGUOUS and matching-generation-terminated KEEP the slot. No pointer retained past `s_lock_`.
- **Single revalidation boundary (S2 fix)**: idempotency scan + per-slot reclaim re-resolve BOTH ids under held `s_lock_`, compare exact live 4-tuple against lock-time generations (never pre-lock snapshot). Any ambiguity KEEPS the slot; failed actor/supervisor re-validation returns false before mutation.
- **Lock order**: `scheduler_lock_ -> DeathNotify::s_lock_` only; classifier inside `s_lock_`, no other lock, no mutator, no poke.
- **ResourceTracker**: one add per install, one remove per free; idempotent install neither; all serialized by `s_lock_`.
- **Fail-closed**: 32 live slots → `watch()` writes nothing, returns false → `SYS_ERR_GENERIC_FAIL`.
- **Bounded/static**: idempotency + FREE + reclaim + retry-FREE passes, each ≤32, static storage.
- **No new IRQ-off window**; **x86_64 unchanged** (empty/duplicate-free table ⇒ no-ops).

## STEP-BY-STEP CHANGES
1. `classify_side(t, slot_gen)` → Stale/Live/Ambiguous; `slot_reclaimable(sl)`: `state != FREE` AND (supervisor Stale [ground a], OR state==ACTIVE AND supervisor Live AND watched Stale [ground b]). PENDING+live-supervisor, any Ambiguous side → false. Ground b never reclaims TERMINATED/REAPED-matching-gen or unreadable sides.
2. `watch()`: under held `s_lock_`, after both-sides re-validation with lock-time generations: idempotency scan (ACTIVE + exact 4-tuple == lock-time 4-tuple → return true, no mutation/record/tracking). State-gated (no PENDING/FREE match).
3. `watch()` tail: FREE scan + install unchanged; else one reclaim pass (per-slot lock-time verdicts; zero ids/record + track_remove per true verdict); re-run FREE scan once, install reusing lock-time pointers/generations (same section); else return false.
4. Header doc: install, preconditions, PENDING+live never reclaimed, TERMINATED/REAPED-matching-gen never reclaimed (pre-latch, INV-K4), unreadable ⇒ kept; `live_count()` drops only via no-FREE-slot `watch()`.
5. `supervisor.cpp snapshot_reset()`: cached `resolve_sup()`; per role slot with pid != 0, `unwatch(*sup, pid)` (null-guarded) before zeroing; atomics untouched. IF=0 justification in header.
6. Spec: "full of live pairs" + INV bullets + pristine premise + parity requirement.
7. **QE-lane prerequisite (not dev-executed)**: arch-neutral `snapshot_reset()` move in `test_isolate.cpp` (~1326, after mem_pressure reset, before PMM restore); no duplication. Linked prerequisite: dev diff has no test files; off-x86 triple-green gated on it.
8. **Evidence gate (no code)**: CONFIG_DEBUG one-shot log in `watch()` fail tail (live_count + first 4 slots); aarch64 `capability`; **expected** 32 occupied slots with watched sides null/gen-mismatched. Revert + grep-verify. Non-full registry at rejection → HALT, re-open cause.

## TEST STRATEGY
- New tests: **none** (fix-only; test tree out of lane; nine `cap_death` rows discriminate; fails_closed needs pristine registry → Step 7).
- `capability` aa64/rv64/x86_64 debug: 178+3 red → 0 failed all three after QE Step-7; x86_64 stays green (205/203 drift untouched).
- `servers` all three (83/83/83): reconcile/restart + M1 funnel (only production caller; Step-5 file).
- `ipc` x86_64 only: poke path + ipc_core INV-4b (lock-order net).
- One history row per run, measured TIME.

## SIL 3 / SAFETY RISKS
- [S1] Reclaim frees deliverable record → dangling-handle use. Mitigation: PENDING+live never; ACTIVE needs Live supervisor + Stale watched; TERMINATED/REAPED-matching-gen Ambiguous → kept.
- [S1] Documented residual: `release_zombie()` removes dying TCB from id_table_ at terminate_err:174 BEFORE `publish_task_death()` at :194 — `find_task(watched_id)==null` is observationally identical to orphaned slot for a latch-pending pair. Mitigation: IF=0 straight-line span, reclaim only with zero FREE slots, all mutation under s_lock_, readable-side ambiguity keeps; follow-up issue (filed with diff) to publish death record ahead of id-table removal (structural close).
- [S1] Idempotency on recycled id → Mitigation: lock-time 4-tuple, under-lock re-resolution, ACTIVE-gated.
- [S2] Torn lock-free read → Mitigation: three-way + Ambiguous-keeps; reclaim only at zero FREE; bounded; both ids re-resolved under held s_lock_.
- [S2] Double track_remove → Mitigation: single s_lock_ serializes; zeroing + one remove per slot.
- [S2] Implicit test expectations → Mitigation: side-effects only in no-FREE-slot watch(); documented; no test files touched.
- [S3] `snapshot_reset` unwatch at IF=0 → Mitigation: leaf-only, no nesting/ENSURE/throw, cached resolve, ≤544 compares, reconcile_once precedent.
- [S3] Sibling arch-gated resets — out of scope; separate follow-up.
- [S3] Count drift 203/205 untouched.

## OPEN QUESTIONS
- Sibling resets (`mem_pressure` latch, `debug`, `MsixCap`, `WdogCap`): fold into #662 or standalone? Non-blocking; decides only where the follow-up is filed.

## RETRIEVAL
- (r1 queries retained with updated dispositions.) Deltas: source read of `scheduler_terminate.cpp::terminate_err`/`publish_task_death` + `scheduler_lifecycle.cpp::release_zombie` → USED (TERMINATED-under-lock-then-publish order motivates the S1 exclusion; id-table-removal-before-publish logged as [S1] residual with structural follow-up). Vault INV-K4 re-read as "latch must still find its ACTIVE slot after TERMINATED" → motivates matching-generation-dead keeps. LEARNINGS #320 → directly authorises the Step-7 arch-neutral move.
