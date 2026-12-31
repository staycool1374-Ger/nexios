# SIL 3 CODE AUDIT — #801 production token-split + target-fallback fix

- Date (UTC): 2026-12-31T13:28:09Z
- Auditor: nexios-audit (read-only)
- Branch: `main`; baseline/HEAD: `dd9bcb6e6e75b9213fd205b69dc0695ca02c998b` (`main` == HEAD)
- Patch: `audits/pending_patch.diff` (212 lines, 4 files: `src/kernel/task/scheduler_tick.cpp`, `src/kernel/task/scheduler_dispatch.cpp`, `src/kernel/task/scheduler.hpp`, `docs/specs/scheduler.md`)
- Patch integrity: `git diff HEAD -- <4 files>` piped to `diff -u audits/pending_patch.diff -` → **PATCH_IDENTICAL** (byte-identical, 212 lines).
- Plan: `audits/plan-801-strict-floor-qe-handoff.md` (REVISED r3); plan audit **APPROVED** (`audits/report-20261231T131902Z-plan-801-strict-floor-qe-handoff-r3.md`).
- Scope exclusions: `src/kernel/test/*-testhistory.txt` rows (+ untracked `sdf-testhistory.txt` old 2026-12-30 row) are test-run evidence only; `graphify-out/*` dirty files and audit artifacts are out of patch scope.

## DECISION: REJECTED

One blocking doc/code contract finding; code logic and gates are otherwise green.
Apply `audits/rejected_patch.diff` verbatim (line-count neutral: 2304 → 2304, footprint unchanged), then re-audit.

## Finding 1 (blocking) — stale `next_task()` return contract in production header

`src/kernel/task/scheduler.hpp:1057` (unchanged line in the patch hunk, now false):

```
    /// @return Pointer to the next TaskControlBlock, or nullptr if floored.
```

At baseline `dd9bcb6e6`, the floor-reject path did `return nullptr` (`scheduler_dispatch.cpp` old lines 93-95), so this contract was accurate. The patch replaces it with `break;` (line 89) → fall-through to the fallback tail (lines 98-109), which returns either the exact target `t` or `own_idle()`. No path in `next_task()` returns `nullptr` anymore (main loop returns candidate at :93; fallback returns `t` at :107 or `own_idle()` at :109). The `@return` contract is now contradicted by the implementation and by `own_idle()` semantics (`scheduler.hpp:1633-1635`).

This is a SIL 3 public scheduler API contract, and the patch hunk already edits the adjacent `@brief` lines 1054-1056 without correcting the return line. Fix (in `audits/rejected_patch.diff`, 1-for-1 line replacement): `/// @return Next TaskControlBlock, or own_idle() if floored with no target.` (78 cols ≤ 80; header stays 2304 lines).

## Verified checks (all pass; evidence from current source)

### 1. INVs and dispatch semantics
- **INV-TICK-FLOOR-1**: `scheduler_tick.cpp:1524-1545` — `next_floor = effective_priority(current)` only when `!yield_any && current->state == RUNNING`; test carve-out `is_test_active()` READY harness sets `next_floor = 0` (pre-existing #021/#764); call is `next_task(next_floor, yield_target)` (:1541). `yield_hint` no longer appears in floor/guard paths.
- **INV-801-TOKEN-1**: `explicit_yield = yield_any || yield_target != 0` (:1317); harness guard :1408-1419 is `harness_nonpreempt && !explicit_yield && edf_preempt_candidate() == nullptr && !edf_yield_release_armed()`, with body `highest_ready < cur_prio` strict (equal-prio RR preserved); `request_yield_any()` (:1575-1583) sets `need_resched=true, yield_any=true, yield_target=0` under IrqGuard; `request_yield_to(id)` (:1585-1593) sets `need_resched=true, yield_target=id, yield_any=false` under IrqGuard; floor unchanged for target-only token; `yield_any` lifts floor (floor 0).
- **INV-801-FALLBACK-1**: `scheduler_dispatch.cpp:86-89` floor check rejects `< floor_prio` only when `candidate->id != yield_target_id`, using `break` — **no `dequeue_highest()` on the rejected head** (main-loop dequeue at :91 is bypassed). Tail :97-109: `find_task(yield_target_id)` only if nonzero; predicate checks `t`, `TaskControlBlock::is_valid(t)` (range-first + magic, `task.hpp:360-363`), `t != current_task()`, `t->in_ready_queue_`, `sched_policy != EDF`, `state READY|RUNNING`, `queue_target(*t) == sched_cpu()` — exact spec set; dispatch order `Select` → `dequeue_ready(*t)` → `Dequeue` matches main loop (:90-92); else `own_idle()`.
- **EDF scope**: `edf_preempt_candidate()` / yield-release (:61-73) run before bitmap logic and are unchanged; fallback rejects `sched_policy == EDF` (EDF-only token inert, strict floor retained); EDF remains bitmap-blind.
- **Lock precondition / callers**: `next_task` called in production only at `scheduler_tick.cpp:1541` (inside `rate_monotonic_schedule`, under `SchedulerLockGuard` acquired :1338-1342) and `scheduler_switch.cpp:1214`, `:1500` (both under `SchedulerLockGuard`, passing no target → floor 0, target 0; no behavior change for voluntary/termination switches). No other production callers.
- **dequeue_ready symmetry / no allocation / no spin**: `scheduler_queue.cpp:586-604` removes EDF if flagged, `rq_task(task).remove(...)` → `ReadyQueueManager::remove` (`ready_queue_manager.cpp:121-170`) hint-bucket unlink with bounded level scan and bitmap clear; `TaskQueue::try_unlink` (`task_queue.cpp:118-...`) links-authoritative splice, clears `in_ready_queue_ = false`, `rq_priority_ = 0`, nulls links, decrements count; clears `ready_deferred_`, `invalidate_pending_switch_to`; no allocation, no ResourceTracker delta (queue membership is not a tracked resource; no `track_*` in queue paths), no spin. `find_task` → `id_table_find` bounded `ID_TABLE_SIZE` probe loop (`scheduler_id_table.cpp:122-135`); `is_valid` range+magic only.
- **INV-801-READY-1**: blocked/terminated current yields in `needs_switch()` (:40-43, comment updated) and via floor 0 for non-RUNNING current (:1530).
- **Priority sentinel**: priority 0 is idle/lowest; `floor_prio != 0` off-sentinel is semantically equivalent (all candidates ≥ 0 allowed when floor is off).

### 2. Original #801 aarch64 KVM invariant preserved
Plain tick / bare `need_resched` (`yield_hint`) with RUNNING current: `yield_any=false`, `yield_target=0` → floor = `effective_priority(current)`; lower-priority FIXED head hits `effective_priority(candidate) < floor_prio` → `break`, head stays queued, tail returns `own_idle()`, and switch condition (:1554-1556) refuses own_idle for RUNNING current (and for `harness_current`). Lower-prio FIXED task can never preempt RUNNING higher-prio current via polling hint. D2 station verdict (#801 comment 8255005700): `testrunner` PASS, 0 `0xdddd5dddddddd000` crashes. Remaining `ipc`/`ipc_timeout`/`core_memory` failures are the expected test-side bare-`need_resched` loops awaiting the QE handoff (`audits/qe-801-handoff.md` exists, 5404 bytes).

### 3. Cross-arch parity, token lifecycle, tests, docs, gates, process
- **Cross-arch**: token split/floor lives in shared `scheduler_tick.cpp` + `scheduler_dispatch.cpp`; `on_tick()` snapshots all tokens at entry (:97-103) and AP branch :111-114 passes all four to `ap_tick`; x86_64 APIC AP handler (`arch/x86_64/hal/timer.cpp:120-135`) loads all three + hint and calls `ap_tick(y, true, ya, yt)`; aarch64/riscv timer handlers enter `Scheduler::on_tick()` (`arch/aarch64/timer.cpp:54`, `arch/riscv64/timer.cpp:60`) → same snapshot. Shared RMS, no arch divergence.
- **Token lifecycle**: snapshot load-only at `on_tick()`; cleared only at RMS tail `consume_need_resched` (:1562-1569) — `need_resched`, `yield_any`, `yield_target` under RELEASE; snapshot restore clears per-CPU tokens (`scheduler_snapshot.cpp:179-181`, `:270-272`); arm publishes clear only `need_resched` (`scheduler_switch.cpp:1091`, `:1330`); IPI `sched_ipi_handler` → `ap_tick(false, false)` (`scheduler_smp.cpp:336-341`) consume=false, never clears tokens; early returns preserve tokens; `scrub_tick_body_hint` clears only `need_resched` when `consume && !yield_hint` (:1323-1328).
- **Docs alignment**: `docs/specs/scheduler.md:106` (INV-TICK-FLOOR-1 / INV-801-TOKEN-1 / INV-801-FALLBACK-1 incl. required literal `floor = effective_priority(current)` for RUNNING current **without `yield_any`**) and `:108` (INV-YIELD-LATCH-1) match code; §3.2 prose updated. Only exception: Finding 1 header `@return`.
- **Test sanctity**: `git status --porcelain src/kernel/test/` shows only `*-testhistory.txt` (auto rows as evidence; new untracked `sdf-testhistory.txt` is a 2026-12-30 `sdf_bounds ... NO_SUMMARY` evidence row). No test source edits; patch is 4 files.
- **Footprint/style**: `python3 tools/meson/check_footprint.py --root . --manifest tools/meson/footprint-manifest.txt` → `footprint gate OK: files=506 lines=151089`, rc 0. Manifests: `scheduler.hpp 2304/2304`, `scheduler_dispatch.cpp 141/138`, `scheduler_tick.cpp 2010/2008` — all within ceiling. `python3 tools/validate_style.py --severity error --quiet` → `Errors: 0 Warnings: 0` rc 0 (full unfiltered run: 0 errors, 2991 warnings repo-wide — warnings are non-blocking per project policy; note new/touched warnings at `scheduler.hpp:1788` (103 cols), `scheduler_dispatch.cpp:85` (81 cols), `scheduler_dispatch.cpp:107` var `t`; advisory only).
- **Debug residue**: added lines in the 4-file diff contain no `printf`/`Logger`/`IPC_SCHED_TRACE`/`TODO`/`FIXME`/`#if DEBUG`; the `CONFIG_DEBUG_IPC_SCHED` `[RMS]` block in tick is pre-existing unchanged context.
- **Process**: retrieval dispositions present in #801 comment 8253063006 (graphify query + graphify path + obsidian note substitution noted) and plan header; D2 verdict in comment 8255005700; plan audit APPROVED r3; `audits/qe-801-handoff.md` present; `audits/pending_patch.diff` regenerated and byte-identical to `git diff HEAD` on the 4 files.
- **Validation evidence**: 3-arch ninja logs timestamped 14:22:20–14:23:29, all newer than last source edits (14:19:53–14:21:44); auto test rows 2026-12-31 14:23:10 selftest 151/151, 14:23:22 scheduler_dispatch_path 4/4, 14:23:41 ipc_core 41/41.

## Limitations
- `gh api` shell invocation was denied by the audit permission cage; GitHub issue comments were instead retrieved read-only via the GitHub MCP `issue_read` tool.
- Builds/tests were not re-executed by the auditor (read-only audit); evidence is verified from artifacts, testhistory rows, and the dev/D2 validation records above. Static verification covered all source hunks and call sites.
