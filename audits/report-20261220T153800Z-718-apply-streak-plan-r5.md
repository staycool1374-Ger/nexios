# PLAN AUDIT REPORT 20261220T153800Z
PLAN: audits/plan-718-apply-streak-episode.md (r5) — issue #718, branch fix/722-scheduler-discipline, HEAD 7db7ce0a9
VERDICT BASIS: static re-audit of the r4 S3 fixes + regression check (no tests/builds run; read-only)
SCOPE: verify only the 3 r4 S3 residuals and confirm no regression / no new S1/S2/S3.

## FINDINGS

- **[S3 r4 #1 — RESOLVED] Closure text precision (CPU0/BSP vs AP restore path).**
  VERIFIED against tree:
  - CPU0/BSP: plan :25-29 now states `snapshot_restore` holds `arch::IrqGuard` IF=0
    (`test_isolate.cpp:1868-1880` verified — `arch::IrqGuard guard;` at :1868, IF=0
    invariant comment/log at :1870-1879), `restore_state` clears the CPU0 arm atoms
    (`scheduler_snapshot.cpp:229-234`, :258-268) and the plan's `reset_all` sits after
    the `scheduler_switch_generation[0] = 0` store (:275), called at `test_isolate.cpp:2705`
    (verified `Scheduler::restore_state(...)` at :2705-2706), before the tick rewind
    (`test_isolate.cpp:2715-2720`, `set_ticks_for_test(saved)` at :2719; plan cite
    `:2716-2719` matches the rewind block), and no BSP validator can interleave
    (IF=0 across the whole function; no direct validator call inside `snapshot_restore`;
    AP validators use their own `cpu` slot). Correct.
  - AP: plan :30-37 now states the tick rewind precedes `restore_percpu` (`:2782` verified
    `publish_carry_live(*percpu)` → `:1248` verified `Scheduler::restore_percpu(s_pod)`),
    whose per-AP `reset_cpu(c)` re-bumps/clears each AP epoch after the rewind; the
    load-order argument (`arm_epoch → now → since → episode`) is now correctly scoped:
    pre-bump `arm_epoch` ⇒ stored `episode` is the old epoch and mismatches the
    post-bump current epoch (orphan, never trusted); post-bump `arm_epoch` ⇒ `now` is
    loaded after the acquire load (acquire synchronizes-with the release `fetch_add`
    sequenced after `set_ticks_for_test`), hence post-rewind, consistent with `since`.
    The blanket "loads now after the bump too (post-rewind)" over-claim flagged by r4
    is gone.
  - DESIGN (:208-215) and INVARIANTS (:279-290) and S1 risk (:505-510) now match the
    same closure (CPU0 IF=0 + arm cleared across `restore_state` before the rewind; AP
    `restore_percpu` re-bump after the rewind; publish-after-restore bumps again;
    `quiesce_enter` pre-restore clear). Consistent, no contradiction.

- **[S3 r4 #2 — RESOLVED] INV-APPLY-4 final-recheck cite.**
  VERIFIED: `grep 1354-1358` → 0 hits in the plan. All three places now cite
  `global_state.cpp:1350-1353` (block `:1345-1354`): plan :164, :267-268 (INVARIANTS),
  :515 (S2 mitigation). Source verified: block opens :1345, `final_gen`/`final_save`
  loads :1346-1349, `if (final_save == nullptr || final_gen != captured_gen) { H2_REC;
  return 3; }` :1350-1353, closing brace :1354. Correct.

- **[S3 r4 #3 — RESOLVED] INV-CLR-1 wording qualification + shell caveat in steps 10/13.**
  VERIFIED:
  - Step 10 (plan :383-387): INV-CLR-1 row edit now says "every scheduler runtime arm
    clear (`clear_pending_switch_atoms`) also resets the defer episode/bumps the arm
    epoch before the generation bump, with the `shell.cpp:3534-3537` self-test cleanup
    path noted as benign-by-null-arm + publish-bump (out of scope)".
  - Step 13 (plan :404-408): grep list now includes "the pre-existing
    `shell.cpp:3534-3537` direct clear is documented as benign-by-null-arm +
    publish-bump".
  - INVARIANTS (:272-278), resolution (:63-69) and S3 risk (:533-534) carry the same
    qualification. Tree verified: `shell.cpp:3534-3537` stores `load_rsp_from=0`,
    `load_cr3_from=0`, `next_task_id=0`, `save_rsp_to=nullptr` directly, no bump;
    benign reasoning holds (epilogues call validator only with `save_rsp_to != 0`; a
    direct call sees `id=0/save=null` → return 3; next publish bumps epoch).

- **[S3 r4 #4 — RESOLVED] QE fixture cites + outer task_cleanup null guard.**
  VERIFIED: plan :429 cites `:73` (`test_s582_park.cpp:73` =
  `scheduler_lock_depth[arch::cpu_index()] = 1;` verified); plan :430 cites helper
  `:32-52` (`s582_make_blocked_target()` spans :32-52 verified); outer `task_cleanup`
  bullet (plan :439-441) now states "guard `t != nullptr` before dereferencing; null
  task is a no-op"; :449-451 keeps the `test_s582_park.cpp:39-40,67` precedent
  (verified `:39-40` null return, `:67` `JARVIS_ASSERT(target != nullptr)`).
  Optional fresh defer at `T+20` (:476-478) correctly sets depth 1 before / 0 after.

- **[No new S1/S2/S3 — CONFIRMED]**
  The r4→r5 edits are plan text only; no design/step/scope change. All previously
  verified anchors still match (step 5 load order, step 8 publish/clear sites,
  step 9 snapshot hooks, return ABI/thresholds/counters/force unchanged, probe-revert
  step 0 list, six staged fix files, QE-owned test stub, retrieval artifacts, out-of-
  scope items #730 / INV-GATE-CLOCK-1 / INV-SCHED-LOCK-BOUND). Non-blocking observation
  only: DESIGN :205 says "every scheduler arm clear (`clear_pending_switch_atoms`)"
  without restating the shell caveat inline, but the qualification is in INVARIANTS,
  resolution, step 10, step 13 and S3 risks — the binding sections are consistent.

## CHECKS SUMMARY

1. r4 S3 #1 closure precision — RESOLVED (CPU0 IF=0 `test_isolate.cpp:1868-1880`,
   restore_state arm clear + reset_all `:229-275` at `:2705` before rewind
   `:2716-2719`; AP rewind before `restore_percpu` `:2782`→`:1248`; load order
   `arm_epoch → now → since → episode`; DESIGN/SIL3 aligned).
2. r4 S3 #2 INV-APPLY-4 cite — RESOLVED (`:1350-1353`, block `:1345-1354`, all 3
   occurrences; zero `:1354-1358` hits).
3. r4 S3 #3 step 10 qualified wording + step 13 shell grep — RESOLVED.
4. r4 S3 #4 QE cites `:73` / `:32-52` + explicit null guard — RESOLVED.
5. No regression / no new S1/S2/S3 — CONFIRMED (plan-text-only edits; all prior
   anchors re-verified).

LIMITATION: read-only plan re-audit; no build/test/station execution performed.
DECISION: APPROVED
