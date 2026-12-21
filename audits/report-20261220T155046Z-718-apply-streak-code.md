# CODE AUDIT REPORT 20261220T155046Z

ISSUE: #718 — epoch-keyed apply-defer streak (INV-APPLY-2)
BRANCH: `fix/722-scheduler-discipline`, fix commit `73d80aa15` (parent `fda1ecbe9`)
PATCH: `audits/pending_patch.diff` (348 lines) — verified BYTE-IDENTICAL to
`git diff 7db7ce0a9 73d80aa15` restricted to the six production/doc files
(`diff -u` clean); worktree clean vs `73d80aa15` for those six files.
PLAN: `audits/plan-718-apply-streak-episode.md` (r5);
plan audit `audits/report-20261220T153800Z-718-apply-streak-plan-r5.md` (APPROVED).
SCOPE: six files only — `docs/specs/ipc.md`, `docs/specs/scheduler.md`,
`src/kernel/core/global_state.{hpp,cpp}`, `src/kernel/task/scheduler_switch.cpp`,
`src/kernel/task/scheduler_snapshot.cpp`. QE commit `fda1ecbe9`
(`test_s582_park.cpp`, `test_expected_counts.hpp`) excluded as QE-owned.

## FINDINGS

S1: none.
S2: none.

- **[S3-1] Clear-helper contract doc drift (`src/kernel/task/scheduler_switch_internal.hpp:48-59`).**
  The shared declaration's numbered store-order list still reads
  `(1) save_rsp_to=null ... (3) load_*=0 / next_task_id=MAX / force=0 -> (4) generation fetch_add LAST -> (5) save_stack_base/top=0`
  and does not mention the new `kernel::gs::apply_gate_episode_reset_cpu(slot)`
  step (epoch bump + episode clear) executed between `force=0` and the generation
  bump (`scheduler_switch.cpp:167-170`). Plan step 8 required updating the helper
  doc comment; the definition comment in `scheduler_switch.cpp:124-165` was
  updated, the canonical shared contract in the internal header was not.
  WHY: INV-CLR-1's binding row in `docs/specs/scheduler.md:112` is accurate, so
  code/spec are consistent; only the cross-TU contract header is stale (same
  class of S3 as the prior save-owner audit). Non-blocking; fix opportunistically.

- **[S3-2] Evidence summary omits two post-fix `hal` TIMEOUT rows.**
  `src/kernel/test/hal-testhistory.txt` shows `hal PASSED: 0 FAILED: 0 TIMEOUT`
  at 13:43:12 / 13:44:04 / 13:46:33 (pre-fix, as stated) **and** at
  16:42:02 / 16:42:30 (post-fix, inside the debug verification window). The
  dev-reported local `hal` failure (107/135 then `map_page` warning loop) is
  documented as pre-existing and is outside this scheduler-apply patch's
  touched surface; no evidence links it to the epoch change, and all four
  scheduler test classes are green. Recorded as an evidence-reporting gap only
  (the post-fix rows should have been called out as repeats of the pre-existing
  hal failure). Non-blocking.

- **[S3-3] Release-build blocker citation not reproducible from tree.**
  `src/lib/test.hpp:382` is the `TestCase` aggregate descriptor line inside
  `JARVIS_REGISTER_TEST_FLAGS` (last changed `edbb38450`, 2026-11-29) and no
  token `iopub` exists anywhere under `src/`, `tools/` or `docs/`. The file is
  QE-owned and untouched by this patch; the release gate was not independently
  re-run by this read-only audit. Recorded as an unverified evidence cite, not a
  patch defect. Non-blocking.

- Observation (no severity): `Scheduler::restore_state()` calls
  `apply_gate_episode_reset_all()` (`scheduler_snapshot.cpp:285`) and
  `restore_percpu()` calls `apply_gate_episode_reset_cpu(c)` for each AP
  (`:191`), so AP epochs are bumped twice per snapshot restore. Harmless
  (monotonic fetch_add, never reused). Also `apply_gate_reset_for_test()` doc
  (`global_state.hpp:341-342`) does not spell out the episode/epoch reset added
  by the change (code does it via `reset_all`, `global_state.cpp:1767`).

## CHECKS SUMMARY

1. **State/arrays (`global_state.cpp:519-525`):** `s_apply_defer_epoch[]` and
   `s_apply_defer_episode[]` added in `gs::s582` after since/warned, zero-init,
   no NOLINT needed (matches array style). `s_apply_defer_epoch` appears only
   at `:1374` (ACQUIRE load) and `:1733` (`__atomic_fetch_add(..., 1ULL,
   RELEASE)`) — never stored to 0 / rewound — and is absent from
   `SchedPerCpuPod` (`scheduler.hpp:64-85`) and all snapshot files. PASS.
2. **Helpers (`global_state.cpp:1731-1764`):** all normalize
   `slot = cpu % CONFIG_MAX_CPUS`; `reset_all` loops `0..CONFIG_MAX_CPUS-1`;
   bump = RELEASE fetch_add; clear = guarded ACQUIRE-load/RELEASE-store clears
   of since/warned/episode only (no epoch bump, no arm/force/queue mutation);
   reset = bump then clear. Declarations in `kernel::gs` beside
   `apply_gate_reset_for_test()` (`global_state.hpp:343-355`). PASS.
3. **Validator gate (`global_state.cpp:1366-1479`):**
   - Load order `arm_epoch` (`:1373-1374`) -> `now = Timer::ticks()` (`:1375`)
     -> `since` -> `episode`: PASS.
   - Lock-held branch (`:1397-1421`): predicate `since == 0 || episode !=
     arm_epoch`; new episode stores `episode = arm_epoch` RELEASE, `since = now`
     RELEASE, `warned = 0` RELEASE, then `since = now`; streak, fail-closed
     `>=8` (`s582_failclosed`), warn-once per episode, `return 2` unchanged.
     PASS.
   - Lock-free branch (`:1438-1458`): rearm gated on
     `since != 0 && episode == arm_epoch && streak >= 8`; clears since/warned/
     episode, SCHED+19, `rearm_count`, `return 2`. PASS.
   - Healthy apply (`:1461-1479`): clears since, warned, episode independently
     when nonzero, force clear unchanged, `return 1`. PASS.
   - No-arm `id == UINT64_MAX` (`:1160-1166`): calls
     `gs::apply_gate_episode_clear_cpu(arch::cpu_index())`, returns 0. PASS.
   - BSP `drop_arm` (`:1208-1212`): manual clears replaced by
     `gs::apply_gate_episode_clear_cpu(dcpu)`; AP early-return unchanged. PASS.
4. **INV-APPLY-4 return-3 blocks mutation-free:** save-zero/gen-entry
   (`:1180-1191`) and final pre-mutation recheck (`:1345-1354`, `return 3` at
   `:1352`) contain only `H2_REC` debug-ring store + return; zero
   atom/TCB/queue/streak/force mutation. `grep return 3` in the validator shows
   only those two sites. PASS.
5. **Clear helper + publishers (`scheduler_switch.cpp`):**
   `clear_pending_switch_atoms` (`:141-170`) keeps save-first order and calls
   `kernel::gs::apply_gate_episode_reset_cpu(slot)` (`:168`) before the
   generation `fetch_add` LAST (`:169-170`). Both publishers bump the epoch
   immediately after their generation `fetch_add`: `switch_to_task`
   (`:1129-1134`, inside the IF=0 `IrqGuard` around the publish block
   `:1067-1144`) and `switch_away_from_terminating_impl` (`:1325-1329`, inside
   its `IrqGuard` publish block). No other non-test generation fetch_add /
   save_rsp_to writer exists in `src/kernel` (grep). PASS.
6. **Snapshot (`scheduler_snapshot.cpp`):** include added (`:24`);
   `restore_state` calls `apply_gate_episode_reset_all()` after the
   `scheduler_switch_generation[0] = 0` store (`:280-285`);
   `restore_percpu` calls `apply_gate_episode_reset_cpu(c)` per AP after
   restoring generation/arm (`:180-191`) and before the owner re-validation;
   `clear_switch_globals` calls `apply_gate_episode_reset_all()` after the atom
   loop (`:318`). PASS.
7. **Test reset:** `apply_gate_reset_for_test()` (`:1766-1783`) calls
   `apply_gate_episode_reset_all()` then resets all counters/announced flags;
   `Scheduler::scheduler_apply_gate_reset_for_test()` forwards to it
   (`:2183-2184`). PASS.
8. **Unchanged surfaces:** thresholds `kApplyDeferWarnTicks=1` /
   `kApplyDeferFailClosedTicks=8` (`:512-513`), return ABI 0/1/2/3, counter
   names/semantics, force handling, `s582_failclosed` dump/panic, and all asm
   (no arch/asm file in diff) unchanged. PASS.
9. **Hot-path invariants:** allow path adds one ACQUIRE load of `arm_epoch` and
   one of `episode`; no lock, no allocation, no logging added (dmesg/Logger only
   in pre-existing defer/warn/rearm branches; `apply_gate_arm_epoch_bump_cpu` is
   a single RELEASE fetch_add; reset helper is 1 fetch_add + up to 3 guarded
   atomics). All shared C++ (no arch branch) — applies to x86_64/aarch64/riscv64.
   PASS.
10. **Concurrency analysis:** same-CPU publish is IF=0 across generation bump ->
    epoch bump -> arm PR 545 store, so a validator sees old-epoch/old-arm or
    new-epoch/new-arm; cross-CPU clear/restore can only store an old epoch value
    that is never reused (monotonic fetch_add), so trust predicate fails and the
    next validator starts a fresh episode; load order `arm_epoch -> now` closes
    the snapshot tick-rewind pairing window (acquire on epoch load orders `now`
    after the rewind + `restore_percpu` RELEASE bump); publish after restore
    bumps again. Pure 64-bit epoch 0 sentinel: epoch 0 only exists before any
    publish/reset, where no legitimate arm can exist; first arm always bumps to
    >=1 (the QE fixture also bumps via test reset before fabricating). PASS.
11. **Docs/invariants:** `docs/specs/scheduler.md` INV-APPLY-2 (:110),
    INV-CLR-1 (:112, incl. shell.cpp caveat), INV-APPLY-4 (:114), apply-gate
    paragraph (:290-300) and `docs/specs/ipc.md` (:207-217) match the code and
    plan steps 10-11. Pre-existing `src/services/shell.cpp` direct clear
    (`:3534-3537`: `load_rsp_from=0`, `load_cr3_from=0`, `next_task_id=0`,
    `save_rsp_to=nullptr`, no bump) confirmed out of helper and benign: epilogues
    only validate with `save_rsp_to != 0`; a direct call returns 3 at the
    save-zero check with no episode mutation; next publish bumps the epoch.
    PASS.
12. **Static hygiene / patch scope:** `pending_patch.diff` contains zero
    `src/kernel/test` paths, zero probe/TEMP hunks, no whitespace stray; the QE
    commit `fda1ecbe9` is separate (`test_s582_park.cpp` + `test_expected_counts.hpp`
    `s582_park` 2->3 at :133, new `s582_apply_defer_streak_epoch_keyed` test
    present). Working tree has no modified production source (`git status`
    shows only audits/, testhistory rows, untracked audit files).
13. **Verification evidence checked (read-only):**
    - `validate_style.py` re-run: `Errors: 0`, Warnings 2882, rc 0.
    - `tools/sched_lock_scan.py --root . --gate --baseline audits/sched-lock-baseline-722.txt`:
      `0 new, 0 resolved, 112 baseline, 112 current`, rc 0.
    - History rows: `s582-testhistory.txt` `2026-12-20 16:45:50 s582_park PASSED: 3 FAILED: 0`;
      `smp-testhistory.txt` five retained `smp_sched PASSED: 17 FAILED: 0` rows
      (16:40:21-16:41:04; last-5 trim consistent with 6 runs) and
      `smp_multicpu PASSED: 26 FAILED: 0` (16:43:04); `core-testhistory.txt`
      `core_sched PASSED: 161 FAILED: 0` (16:41:33); `hal-testhistory.txt`
      pre-existing TIMEOUT rows (see S3-2).
    - 3-arch debug compilation corroborated by object mtimes: x86_64
      `global_state/scheduler_switch/scheduler_snapshot.cpp.o` 16:39, aarch64
      and riscv64 16:43 (all after the source edit, before commit 16:46:10).
    - Station dev718 45+45 acceptance logs and release builds not available
      locally (`/tmp/p718-evidence` holds only the two pre-fix root-cause logs
      `park6-12.log`, `com16-12.log`); not independently re-run in this
      read-only audit.

## LIMITATIONS

- Read-only auditor: no builds, QEMU runs, or station runs executed. Release
  gate not re-verified (pre-existing blocker cited as QE-owned test.hpp; see
  S3-3). One bundled read-only shell probe was denied by the sandbox fence;
  the needed facts were obtained via non-shell tools instead.

## DECISION: APPROVED
