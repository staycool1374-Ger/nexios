# PLAN #718 — epoch-keyed apply-deferral streak (stale-streak IF=0 `hlt` freeze)

Status: r5 — addresses plan audit r4 (`audits/report-20261220T153628Z-718-apply-streak-plan-r4.md`,
REJECTED: 3 S3 plan-text/cite residuals; S1 mechanism verified sound), r3, r2, r1.
Proposal for re-audit.
Issue: #718 (S2, sil3-relevant, kernel:scheduler). Branch: `fix/722-scheduler-discipline`.
Scope: production fix in `src/kernel/core/global_state.{hpp,cpp}`,
`src/kernel/task/scheduler_switch.cpp`, `src/kernel/task/scheduler_snapshot.cpp` + docs;
QE stub contract (developer lane makes no `src/kernel/test/**` edits). Pre-existing
uncommitted TEMP probe hunks are reverted first (step 0).

## r3 AUDIT FINDINGS — RESOLUTION (r4)

- **[S1 residual] Load ordering: `arm_epoch` must load BEFORE `now`.** RESOLVED: the gate
  block load order is fixed to `arm_epoch` → `now` → `since` → `episode`:
  ```cpp
  const uint64_t cpu = arch::cpu_index() % CONFIG_MAX_CPUS;
  const uint64_t arm_epoch =
      __atomic_load_n(&s_apply_defer_epoch[cpu], __ATOMIC_ACQUIRE);
  const uint64_t now = arch::Timer::ticks();
  const bool own_held = (kernel::scheduler_lock_depth_own() != 0);
  const bool word_held = kernel::Scheduler::scheduler_lock_held();
  ```
  then `since` and `episode` loads in the defer/lock-free branches. Actual closure:
  - CPU0/BSP: `snapshot_restore` runs under `arch::IrqGuard` IF=0 (`test_isolate.cpp:1868-1880`)
    and `restore_state` clears the CPU0 arm atoms + resets all episodes/epochs
    (`scheduler_snapshot.cpp:229-275`, called at `test_isolate.cpp:2705`) before the tick
    rewind (`:2716-2719`); no BSP validator can interleave between that bump and the
    rewind, and no AP validator reads CPU0's slot.
  - APs: the tick rewind happens before `restore_percpu` (`:2782` via `publish_carry_live`
    `:1248`), which re-bumps/clears each AP epoch after the rewind. The load order
    `arm_epoch → now → since → episode` ensures a validator preempted between its loads
    cannot pair a pre-rewind `now` with a post-rewind epoch: if it loaded `arm_epoch`
    before the `restore_percpu` bump, its stored `episode` is the old epoch and mismatches
    the new current epoch; if it loads the epoch after that bump, it then loads `now`
    after the bump too (post-rewind), so `since` and the epoch are consistent. The stale
    key is never trusted.
  The full closure argument (DESIGN / INVARIANTS / SIL3): (a) same-CPU publish is
  IRQ-masked across generation bump -> arm store and bumps the epoch in the same IF=0
  block (`scheduler_switch.cpp:1067-1151`, `:1308-1378`), so the validator observes
  pre-publish (old arm/old epoch) or post-publish (new arm/new epoch); (b) a cross-CPU
  clear-helper/reset orphan stores an old epoch value that is never reused (monotonic
  fetch_add); (c) `restore_percpu` re-bumps/clears every AP after the tick rewind and
  the load order closes the preemption window; (d) any arm publish after restore bumps
  the epoch again.
- **[S3 r4] Closure text / return-3 cite / shell note / QE cite nits.** RESOLVED: closure
  rewritten above (CPU0 IF=0 + arm clear across restore_state; AP restore_percpu
  re-bump after tick rewind); the store-free return-3 block cite corrected to
  `global_state.cpp:1350-1353` (block `:1345-1354`) in all three places; step 13 grep
  includes `shell.cpp:3534-3537`; step 10 INV-CLR-1 wording is qualified ("every scheduler
  runtime arm clear") with the shell self-test caveat; QE fixture cites corrected to
  `:73` / `:32-52`, and the outer `task_cleanup` bullet carries an explicit null-task
  guard.
- **[S3] QE assertion 4 optional fresh defer.** RESOLVED: if the optional fresh defer at
  `T+20` is kept, set `scheduler_lock_depth[cpu] = 1` before the call (so it returns 2)
  and clear it back to 0 afterward; or drop the optional step (the mandatory step 4 is the
  lock-free healthy apply returning 1).
- **[S3] QE fixture create-failure guard.** RESOLVED: after
  `TaskControlBlock::create(...)`, assert/guard `t != nullptr` (precedent
  `test_s582_park.cpp:39-40,67`) before touching `t`; teardown handles null.
- **[S3] Helper CPU normalization.** RESOLVED: all four helpers normalize
  `slot = cpu % CONFIG_MAX_CPUS` (and `reset_all` loops `0..CONFIG_MAX_CPUS-1`).
- **[S3] Pre-existing direct arm clear in `src/services/shell.cpp:3534-3537`.** RESOLVED:
  noted in plan/comments as a pre-existing test-cleanup path that nulls
  `load_rsp_from/load_cr3_from/next_task_id/save_rsp_to` directly without a generation/
  epoch bump; it is benign for the episode (arm null so no epilogue calls the validator;
  the next arm publish bumps the epoch), and `shell.cpp` is out of scope. Plan wording is
  adjusted from "every runtime arm clear" to "every scheduler runtime arm clear; the
  shell self-test cleanup path is benign by null-arm + publish-bump".

## r2 AUDIT FINDINGS — RESOLUTION (carried into r4)

- **[S1 residual] Cross-CPU clear race vs snapshot generation rewind.** RESOLVED by the
  never-rewound per-CPU arm epoch: `s_apply_defer_epoch[CONFIG_MAX_CPUS]` is monotonic
  fetch_add only, never stored/zeroed/snapshotted (not in `SchedPerCpuPod`); bumped at
  both publishers (`scheduler_switch.cpp:1127,1319`, after the generation bump), the
  clear helper (`:141-167`, before the generation bump), and snapshot restore/reset
  (`restore_state`, `restore_percpu`, `clear_switch_globals`). `s_apply_defer_episode[]`
  stores the epoch owning the current episode; trusted only while
  `since != 0 && episode == current_epoch`. Generation remains only the INV-APPLY-4 arm
  validity check.
- **[S3] Step-13 diff check / line cites / QE qualification / includes.** RESOLVED: stage
  only the six fix files and check `git diff --cached --name-only`; corrected line cites
  (`kernel.cpp:1974-1976`, `scheduler_switch.cpp:141-167`, `scheduler_snapshot.cpp:291-307`);
  QE calls `gs::scheduler_validate_pending_switch_gen` / `gs::apply_gate_*`; two RAII
  guards (inner IF=0 cleanup, outer terminate/drain after IF restore); helper declarations
  in `namespace kernel::gs` beside `apply_gate_reset_for_test()`; `scheduler_snapshot.cpp`
  adds `<kernel/core/global_state.hpp>` (`scheduler_switch.cpp` already includes it `:31`).

## r1 AUDIT FINDINGS — RESOLUTION (carried into r4)

- **[S1] Snapshot restore rewinds generation/ticks.** RESOLVED by never-rewound epoch +
  episode clears at `clear_pending_switch_atoms` (called by `quiesce_enter` at
  `test_isolate.cpp:1434/1954`), `restore_state`, `restore_percpu`, `clear_switch_globals`;
  no generation-monotonicity claim across the harness.
- **[S2] QE fixture IF=0 window.** RESOLVED: one `arch::IrqGuard` spans publish -> direct
  validator calls -> cancel/clear -> depth/ticks restore; `gen` captured after bump; arm
  atoms cleared under the same guard before IF restore; RAII ordering; `T > 0`;
  `set_ticks_for_test` only with IF=0.
- **[S2] TEMP probe hunks.** RESOLVED: step 0 reverts the nine probe paths to HEAD; fix
  diff limited to the six production/doc files; station acceptance runs the clean fix
  build; captured logs retained in `/tmp/p718-evidence/` and station.
- **[S3] No-arm clear / INV-APPLY-4 / tick==0 / doc drift.** RESOLVED: no-arm clear is
  partial-clear/direct-call defense only (normal epilogues call only when
  `save_rsp_to != 0`); INV-APPLY-4 row notes return-0 clear (return 3 mutation-free);
  healthy lock-free apply clears `since`, `warned`, `episode` independently when nonzero;
  `s_apply_defer_announced` boot-global (SCHED+31 INFO once/boot) vs
  `s_apply_defer_warned` per-episode (SCHED+32 WARN once/episode); stale
  `test_kernel_top.cpp` comment noted for QE; "since=2986 predates test 9" marked
  unverified and replaced by episode/epoch argument.

## RETRIEVAL ARTIFACTS

- `graphify query "scheduler_validate_pending_switch_gen s_apply_defer_since_tick apply defer fail-closed generation"`
  — broad BFS (224 nodes); used to confirm `global_state.cpp`, `Scheduler::on_tick()`,
  `panic()`, `raw_write`/`find_task`/`dequeue_ready` anchors; ignored unrelated
  ELF/statemachine nodes.
- `graphify query "scheduler_lock_ deferred switch apply gate fail-closed streak"`
  — anchored `docs/specs/scheduler.md`, `switch_to_task()`, `scheduler_lock_depth_own()`,
  `panic()`; ignored generic container nodes.
- Obsidian vault `jarvis` searches: `INV-APPLY-2` → `audits/plan-582-final.md:47-50,121`;
  `scheduler_validate_pending_switch` → `audits/design-review-582-r3.md:58`,
  `audits/deep-analysis-h2-ssdeadline-v0.3.9.md:264,401`; `defer streak` → 1 match
  (`audits/plan-582-final.md:394`). No vault note documents the stale-episode defect.

## EVIDENCE (captured on station dev718, KVM, x86_64 debug, HEAD `7db7ce0a9` + TEMP probes)

Captured root cause (run 12 of `smp_sched`; `/tmp/p718-evidence/park6-12.log`,
`/tmp/p718-evidence/com16-12.log`):

```
[S582-APPLY-FAILCLOSED] tick=3018 arm=14 slock_depth=0 irq_depth=0 spl_depth=0 is_locked=1 holder=0xFFFF80000024C8ED if=0 isr_nesting=1 streak=32 force=0 own=0 cur=2
[HLTP] cpu=0x1 caller=0xFFFF800000207165 lk=0x0 isr=0x1 ra1=0xFFFF80000041D949 ra2=0xFFFF80000027121E ra3=0xFFFF800000275A5F
```

Resolved against the station ELF `build/meson-x86_64/src/kernel-debug.elf`
(`addr2line -f -C`):

| address | symbol / source |
|---|---|
| `0xFFFF800000207165` (caller) | `arch::hlt()` — `src/kernel/arch/x86_64/hal/io_impl.hpp:325` |
| `0xFFFF80000041D949` (ra1) | `panic` |
| `0xFFFF80000027121E` (ra2) | `kernel::gs::audit_write` |
| `0xFFFF800000275A5F` (ra3) | `scheduler_validate_pending_switch_gen` |
| `0xFFFF80000024C8ED` (holder) | `SchedulerLockGuard::SchedulerLockGuard(sync::SpinLock&)` |

Path: CPU1 timer-ISR epilogue → `scheduler_validate_pending_switch_gen` lock gate
(`own_held || word_held`; `word_held` true because the BSP holds `scheduler_lock_`)
→ `streak >= kApplyDeferFailClosedTicks` → `s582_failclosed()`
(`src/kernel/core/global_state.cpp:1046`) → `panic("sched: scheduler_lock_ unreleased")`
(`src/kernel/kernel.cpp:1954-1976`; loop `:1974-1976`) → CPU1 permanently halted with
IF=0. Tests 14/15 (`smp_restore_remote_current_survives` `test_smp_sched.cpp:878`,
`smp_quarantine_admit_preserves_blocked_state` `:1024`) then fail `poll_ap_runs` and leak.

Why the streak is stale (verified):

- Static reset gap: `s_apply_defer_since_tick[]` (`global_state.cpp:519`) is reset only in
  the healthy lock-free path (`:1446`), lock-free rearm (`:1431`), BSP `drop_arm`
  (`:1201-1210`, AP early-returns at `:1197`), and `apply_gate_reset_for_test()` (`:1708`).
  It is NOT reset by the single scheduler arm-clear helper
  `sched_switch::clear_pending_switch_atoms(cpu)` (`scheduler_switch.cpp:141-167`,
  generation `fetch_add` LAST at `:165`), nor by validator early returns
  (`id == UINT64_MAX` `:1156-1157`; skip return 3 `:1167-1175` / final recheck
  `:1350-1353` (block `:1345-1354`), where INV-APPLY-4 forbids streak mutation).
- Scheduler arm clears outside the BSP validator — `Scheduler::cancel_pending_switch_cpu`
  (`scheduler_smp.cpp:52-78`), `quiesce_enter` (`:80-89`), RMS tick clear
  (`scheduler_tick.cpp:1451`), task removal (`scheduler_registry.cpp:865,889,1008`),
  snapshot restore via quiesce — bump the generation but do not reset the streak.
  `snapshot_restore` also rewinds `scheduler_switch_generation`
  (`scheduler_snapshot.cpp:179,275`) and `Timer::ticks()` (`test_isolate.cpp:2716-2719`),
  so an episode from an earlier test can survive with a key that collides with a later
  arm's generation and a timestamp numerically below the later test's elapsed offset.
- Captured signature: 8 station logs (`park6-12.log`, `base-13.log`, `base-17.log`,
  `hltp-25.log`, `hmp3-9.log`, `hmp3-17.log`, `i2c-6.log`, `smokeABC2-1.log`) all show
  `[S582-APPLY-FAILCLOSED] ... arm=14 ... own=0 cur=2 streak=8..42` in test 9
  `smp_sched_balancer_moves_nonrt_keeps_rt` (`test_smp_sched.cpp:606`, IrqGuard block
  `:640-667`); several show `is_locked=0 holder=0x0` at dump time (lock released between
  defer check and dump), confirming a transient hold, not a multi-tick lock hold.
- CPU0 IF=0 shape: HMP capture `/tmp/hd.txt` (13:13) shows CPU0 `RIP=arch_hlt`,
  `RFL=00000082` (IF=0), `HLT=1`; the same validator path on CPU0 (`own_held` true when
  the BSP task context holds `scheduler_lock_` and the timer ISR interrupts it) reaches
  the same `panic()` `cli(); for (;;) hlt()` loop. The early-boot stall shape is filed
  separately as #730.

## PROBLEM

The INV-APPLY-2 fail-closed deadline is keyed only by a per-CPU `since` timestamp that is
not tied to the pending arm episode. Arm clear/cancel/consume — and the test-harness
snapshot rewind of generation/ticks — can leave the timestamp stale, so the first deferral
of a new arm computes a bogus multi-tick streak and panics (IF=0 `hlt` on the CPU whose
ISR epilogue observes it).

## DESIGN (root fix)

Make the apply-deferral streak an episode property of a never-rewound per-CPU arm epoch,
and clear the episode at every scheduler arm-clear/epoch-bump site. Per-CPU state in
`gs::s582`:
- `s_apply_defer_epoch[CONFIG_MAX_CPUS]` — monotonic arm epoch counter (fetch_add only;
  never stored/rewound; never in `SchedPerCpuPod`/snapshot).
- `s_apply_defer_episode[CONFIG_MAX_CPUS]` — epoch owning the current defer episode.
- `s_apply_defer_since_tick[]` / `s_apply_defer_warned[]` — existing streak fields.

Episode validity predicate: `since != 0 && episode == current_epoch`. New episode on
`since == 0 || episode != current_epoch`. Epoch bumped (fetch_add RELEASE) on every arm
publish (`scheduler_switch.cpp:1127,1319`), every scheduler arm clear
(`clear_pending_switch_atoms`), and snapshot arm-state restore/reset (`restore_state`,
`restore_percpu`, `clear_switch_globals`); episode state cleared at clear/restore/reset.
The gate block loads `arm_epoch` BEFORE `now` (`Timer::ticks()`), then `since`, then
`episode` — so a validator preempted across a snapshot tick rewind cannot pair a
pre-rewind `now` with a post-rewind epoch. Same-CPU publishes are IRQ-masked across the
generation bump -> arm store and bump the epoch in the same IF=0 block as the arm
publish; a cross-CPU clear/reset orphan stores an old epoch value that is never reused;
for CPU0 the snapshot restore runs under IF=0 with the arm cleared across `restore_state`
(before the tick rewind), for APs `restore_percpu` re-bumps/clears each AP after the tick
rewind, and any publish after restore bumps the epoch again.
The 8-tick fail-closed deadline still bounds continuous deferral of the SAME arm epoch;
thresholds (`kApplyDeferWarnTicks=1`, `kApplyDeferFailClosedTicks=8`, `global_state.cpp:512-513`),
return ABI 0/1/2/3, counters, force semantics, `s582_failclosed` dump and panic are
unchanged. Shared C++ applies to x86_64, aarch64, riscv64; no asm/arch change.

## AFFECTED FILES

- `src/kernel/core/global_state.hpp` — declare in `namespace kernel::gs` next to
  `apply_gate_reset_for_test()` (`:342`):
  `apply_gate_arm_epoch_bump_cpu(uint64_t)`,
  `apply_gate_episode_clear_cpu(uint64_t)`,
  `apply_gate_episode_reset_cpu(uint64_t)`,
  `apply_gate_episode_reset_all()`.
- `src/kernel/core/global_state.cpp` — add `s_apply_defer_epoch[]` and
  `s_apply_defer_episode[]` in `namespace gs::s582` (`:519-520`); implement helpers beside
  the existing `apply_gate_*` definitions; epoch-key the lock-held defer branch
  (`:1364-1419`) and lock-free branch (`:1423-1455`) with load order
  `arm_epoch → now → since → episode`; clear episode in the no-arm return (`:1156-1157`),
  BSP `drop_arm` reset (`:1197-1211`), and `apply_gate_reset_for_test()` (`:1706-1729`).
- `src/kernel/task/scheduler_switch.cpp` — both publish sites (`:1127`, `:1319`) bump the
  arm epoch after the generation fetch_add; `clear_pending_switch_atoms` (`:141-167`)
  calls `gs::apply_gate_episode_reset_cpu(slot)` before its generation fetch_add LAST;
  update comments. (Already includes `global_state.hpp` at `:31`.)
- `src/kernel/task/scheduler_snapshot.cpp` — include `<kernel/core/global_state.hpp>`;
  `restore_state` calls `gs::apply_gate_episode_reset_all()` after the generation[0]
  store (`:275`); `restore_percpu` calls `gs::apply_gate_episode_reset_cpu(c)` per CPU
  after restoring its generation/arm (`:179`); `clear_switch_globals` (`:291-307`) calls
  `gs::apply_gate_episode_reset_all()` after clearing the atoms.
- `docs/specs/scheduler.md` — INV-APPLY-2 row (`:110`), INV-APPLY-4 row (`:114`), INV-CLR-1
  row (`:112`), apply-gate paragraph (`:283-296`): epoch-keyed episode (never-rewound
  per-CPU arm epoch bumped on publish/clear/restore; load order), clear at every scheduler
  arm-clear/rewind site, return-0 clear (partial-clear/direct-call defense only), return-3
  mutation-free, warn-once per episode vs boot-global announced.
- `docs/specs/ipc.md` — apply-gate paragraph (`:203-220`): one sentence pinning
  same-epoch deadline semantics and episode reset on clear/publish/rewind.
- **QE-owned (testbed only, developer lands none):** `src/kernel/test/test_s582_park.cpp`
  (new test + registration in `register_s582_park_tests()` `:228-232`);
  `src/kernel/test/test_expected_counts.hpp:133` (`s582_park` 2 → 3). No
  `test_registry.cpp` change (`s582_park` group already wired at `:932`).

## INVARIANTS & CONCURRENCY BOUNDARIES

- **INV-APPLY-2 (amended, binding):** the deferral streak is an episode property of the
  per-CPU never-rewound arm epoch. Episode validity predicate:
  `since != 0 && episode == current_epoch`. New episode on
  `since == 0 || episode != current_epoch`. Epoch bumped by fetch_add on publish, clear,
  and snapshot arm restore/reset; episode state cleared at clear/restore/apply/rearm/BSP
  drop/no-arm partial-clear/direct-call/test reset. Gate load order:
  `arm_epoch → now → since → episode`. Thresholds, return ABI, counters, force and
  fail-closed panic unchanged. `s_apply_defer_announced` is boot-global (SCHED+31 INFO
  once per boot); `s_apply_defer_warned` is per-episode (SCHED+32 WARN once per episode).
- **INV-APPLY-4 preserved/amended:** return-3 blocks (`:1167-1175` save-zero; `:1350-1353`
  final recheck, block `:1345-1354`) perform zero streak/force/atom mutation. The no-arm `id == UINT64_MAX`
  return 0 (`:1156-1157`) is not return 3 and may clear this CPU's orphaned episode state;
  normal arch epilogues call the validator only when `save_rsp_to != 0`, so this is
  partial-clear/direct-call defense only.
- **INV-CLR-1 extended:** `clear_pending_switch_atoms(cpu)` keeps save-first order and
  generation `fetch_add` LAST; it calls `gs::apply_gate_episode_reset_cpu(slot)` (bump
  epoch + clear episode state) before the generation bump. Publishers bump the arm epoch
  after their generation bump; snapshot restore bumps/reset episodes at its generation
  writes. (Pre-existing `shell.cpp:3534-3537` self-test cleanup nulls arm atoms directly
  without a bump; benign because the arm is null and the next publish bumps the epoch;
  out of scope.)
- **Per-CPU slot ownership / concurrency boundary:** `s_apply_defer_*[cpu]` is written by
  that CPU's validator (IF=0 context), by BSP `drop_arm` (CPU0 only; AP early-return
  unchanged), by `apply_gate_reset_for_test()` in quiesced test context, by the epoch
  bump in publishers (own CPU, under lock/IRQ-guarded publish), by
  `apply_gate_episode_reset_cpu` from `clear_pending_switch_atoms` (possibly cross-CPU),
  and by snapshot restore (IF=0/quiesced). Cross-CPU clear/restore races with the target's
  validator defer branch are safe: epoch counter is monotonic fetch_add and never reused;
  an orphan store carries an old epoch (never matches a later epoch); load order
  `arm_epoch → now → since → episode` prevents a pre-rewind `now` being keyed to a
  post-rewind epoch; any publish after restore bumps again. All accesses use atomic
  load/store/fetch_add builtins; no lock, allocation, logging, or new rank. Normal
  per-CPU hot path adds one acquire load of `s_apply_defer_epoch` in the gate block.
- **No dynamic allocation, no logging on the allow path, no new lock, no asm/arch change.**
- **Explicit non-scope:** (a) x86_64 BSP-only `Timer::ticks()` clock substitution
  (INV-GATE-CLOCK-1, `audits/plan-718-bsp-tick.md` F4) is a separate change; (b)
  INV-SCHED-LOCK-BOUND long lock-held I/O/logging (e.g. `Logger::info` inside
  `Scheduler::add_task`, `scheduler_registry.cpp:~783`) is tracked under #722; (c)
  early-boot AP/timer stall shape filed as #730; (d) developer lane makes no
  `src/kernel/test/**` edits.

## STEP-BY-STEP CHANGES

0. Revert the pre-existing uncommitted TEMP probe hunks to HEAD (out of scope; keep the
   captured logs externally): `src/kernel/arch/x86_64/hal/io_impl.hpp`,
   `src/kernel/task/scheduler_debug.cpp`, `src/kernel/task/scheduler_debug_internal.hpp`,
   `src/kernel/task/scheduler_smp.cpp`, `src/kernel/task/scheduler_tick.cpp`,
   `src/kernel/task/scheduler_switch.cpp`, `src/kernel/task/scheduler_registry.cpp`,
   `src/kernel/task/scheduler_queue.cpp`, `tools/sched_lock_scan.py`. (Do not revert
   `audits/plan-718-save-owner-impl.md` or generated test-history rows.)
1. `src/kernel/core/global_state.hpp` (`namespace kernel::gs`, next to
   `apply_gate_reset_for_test()` at `:342`): declare with doc comments:
   `void apply_gate_arm_epoch_bump_cpu(uint64_t cpu) noexcept;`
   `void apply_gate_episode_clear_cpu(uint64_t cpu) noexcept;`
   `void apply_gate_episode_reset_cpu(uint64_t cpu) noexcept;`
   `void apply_gate_episode_reset_all() noexcept;`
   (reset = bump epoch then clear state; clear = state only; all atomic, no arm/force/queue
   mutation, safe in IF=0 ISR/test context; all normalize `slot = cpu % CONFIG_MAX_CPUS`).
2. `src/kernel/core/global_state.cpp` (`namespace gs::s582`, `:519-520`): add
   `uint64_t s_apply_defer_epoch[CONFIG_MAX_CPUS] = {};` and
   `uint64_t s_apply_defer_episode[CONFIG_MAX_CPUS] = {};` directly after
   `s_apply_defer_since_tick` (no NOLINT; arrays `:519-520` carry none) with comments:
   epoch = monotonic arm epoch, fetch_add only, never snapshotted/rewound; episode = epoch
   owning the current defer episode (0 with since==0 = none). Implement helpers beside the
   existing `apply_gate_*` definitions (`:1659+`): bump =
   `__atomic_fetch_add(&s_apply_defer_epoch[slot], 1ULL, __ATOMIC_RELEASE)`; clear =
   guarded ACQUIRE-load / RELEASE-store clears of `s_apply_defer_since_tick[slot]`,
   `s_apply_defer_warned[slot]`, `s_apply_defer_episode[slot]`; reset = bump then clear;
   reset_all loops `0..CONFIG_MAX_CPUS-1` calling reset_cpu.
3. `src/kernel/core/global_state.cpp` (validator entry, `:1156-1157`): inside
   `if (id == UINT64_MAX)` and before `return 0;`, call
   `gs::apply_gate_episode_clear_cpu(arch::cpu_index())` (partial-clear/direct-call
   defense; normal no-arm epilogues do not call the validator). Touch nothing else.
4. `src/kernel/core/global_state.cpp` (`drop_arm`, `:1197-1211`): in the existing BSP-only
   reset block replace the manual since/warned clears with
   `gs::apply_gate_episode_clear_cpu(dcpu)` (epoch is bumped by the `cancel_pending_switch`
   clear helper in `drop_arm`). Leave the AP early return (`:1197`) unchanged.
5. `src/kernel/core/global_state.cpp` (gate block, `:1364-1419`): set the load order
   `arm_epoch` → `now` → `since` → `episode`:
   ```cpp
   const uint64_t cpu = arch::cpu_index() % CONFIG_MAX_CPUS;
   const uint64_t arm_epoch =
       __atomic_load_n(&s_apply_defer_epoch[cpu], __ATOMIC_ACQUIRE);
   const uint64_t now = arch::Timer::ticks();
   const bool own_held = (kernel::scheduler_lock_depth_own() != 0);
   const bool word_held = kernel::Scheduler::scheduler_lock_held();
   ```
   In the lock-held defer branch load `since` (`:1389`) then
   `episode = __atomic_load_n(&s_apply_defer_episode[cpu], __ATOMIC_ACQUIRE)`.
   `const bool new_episode = (since == 0) || (episode != arm_epoch);`. If `new_episode`:
   store `s_apply_defer_episode[cpu] = arm_epoch` (RELEASE), then
   `s_apply_defer_since_tick[cpu] = now` (RELEASE), then `s_apply_defer_warned[cpu] = 0`
   (RELEASE); set `since = now`. Keep `streak = (now >= since) ? (now - since) : 0`, the
   `>= kApplyDeferFailClosedTicks` fail-closed call (`:1400`), the warn-once block
   (`:1403-1417`) and `return 2` unchanged.
6. `src/kernel/core/global_state.cpp` (lock-free branch, `:1423-1455`): load `since` then
   `episode` (after the gate block's `arm_epoch`/`now`); gate the rearm path on
   `since != 0 && episode == arm_epoch && streak >= kApplyDeferFailClosedTicks`; inside it
   clear `s_apply_defer_episode[cpu]` to 0 alongside since/warned (keep SCHED+19,
   `s_apply_defer_rearm_count`, `return 2`). In the healthy-apply fall-through, clear each
   of `since`, `warned`, and `episode` independently when nonzero; force clear and
   `return 1` unchanged.
7. `src/kernel/core/global_state.cpp` (`apply_gate_reset_for_test()`, `:1706-1729`): call
   `gs::apply_gate_episode_reset_all()` (or per-CPU reset inside the existing loop) so the
   test reset clears state and bumps epoch; keep the existing counter resets.
8. `src/kernel/task/scheduler_switch.cpp`:
   - `clear_pending_switch_atoms` (`:141-167`): call
     `kernel::gs::apply_gate_episode_reset_cpu(slot)` before the generation `fetch_add`
     LAST (`:165`), after `force_apply=0`; update the helper doc comment.
   - both publish sites (`:1127` and `:1319`): immediately after the generation
     `__atomic_fetch_add(..., RELEASE)`, call
     `kernel::gs::apply_gate_arm_epoch_bump_cpu(Scheduler::SwSlots::this_cpu())`; update
     comments (new arm epoch; never-rewound; in-flight stale epoch cannot match).
9. `src/kernel/task/scheduler_snapshot.cpp`: add `#include <kernel/core/global_state.hpp>`;
   in `restore_state` call `gs::apply_gate_episode_reset_all()` after the
   `scheduler_switch_generation[0] = 0` store (`:275`); in `restore_percpu` call
   `gs::apply_gate_episode_reset_cpu(c)` per CPU in the loop after restoring the CPU's
   generation/arm fields (`:179`); in `clear_switch_globals` (`:291-307`) call
   `gs::apply_gate_episode_reset_all()` after clearing the atoms.
10. `docs/specs/scheduler.md`: update INV-APPLY-2 row (`:110`) with epoch/episode wording
    (never-rewound per-CPU arm epoch bumped on publish/clear/restore; episode keyed to it;
    gate load order; new epoch/clear/rewind starts fresh episode; 8-tick deadline bounds
    continuous same-epoch deferral; resets on clear, snapshot restore, apply, abort,
    rearm, no-arm partial-clear/direct-call, test reset; warn-once per episode vs
    announced boot-global); INV-APPLY-4 row (`:114`) for return-0 no-arm episode clear
    (return 3 mutation-free; normal epilogues call only with an arm); INV-CLR-1 row
    (`:112`) to note every scheduler runtime arm clear (`clear_pending_switch_atoms`)
    also resets the defer episode/bumps the arm epoch before the generation bump, with
    the `shell.cpp:3534-3537` self-test cleanup path noted as benign-by-null-arm +
    publish-bump (out of scope); apply-gate paragraph (`:283-296`) with the
    per-CPU `(since_tick, owning_epoch)` episode, clear/rewind resets and why a stale
    streak from an abandoned arm cannot fire fail-closed on a later short hold.
11. `docs/specs/ipc.md` (`:203-220` apply-gate paragraph): add one sentence: "The deferral
    streak is an episode property of the never-rewound per-CPU arm epoch and resets on
    apply/abort/rearm/no-arm/new epoch and on every scheduler arm clear/snapshot restore;
    fail-closed (>=8 held ticks) applies only to continuous same-epoch deferral."
12. `src/kernel/core/global_state.cpp`: update inline comments at the lock-held defer
    branch and lock-free branch to state the episode/epoch contract and load order (epoch
    mismatch = abandoned episode = never trusted; return-3 blocks remain mutation-free per
    INV-APPLY-4).
13. Verify: `tools/meson/build.sh` debug+release for x86_64, aarch64, riscv64;
    `python3 tools/validate_style.py` Errors 0; stage only the six fix files and check
    `git diff --cached --name-only` is limited to `src/kernel/core/global_state.hpp`,
    `src/kernel/core/global_state.cpp`, `src/kernel/task/scheduler_switch.cpp`,
    `src/kernel/task/scheduler_snapshot.cpp`, `docs/specs/scheduler.md`,
    `docs/specs/ipc.md`; pre-existing modified audit/testhistory files are not staged;
    reverted probe paths show empty `git diff --name-only`; grep confirms epoch arrays
    are never stored to 0/reset except fetch_add and not in `SchedPerCpuPod`, the gate
    load order is `arm_epoch` before `now` before `since` before `episode`, and the
    pre-existing `shell.cpp:3534-3537` direct clear is documented as benign-by-null-arm +
    publish-bump.

## BEHAVIORAL DELTA TABLE

1. Same-epoch continuous deferral, lock held: unchanged (warn >=1, fail-closed >=8).
2. Same-epoch deferral, lock free, streak >=8: unchanged rearm (SCHED+19, return 2, now
   also clears `episode`).
3. Stale-epoch episode, lock held, new arm: was fail-closed panic (bug); now fresh
   episode, returns 2, no panic.
4. Stale-epoch streak, lock free, new arm: was potential spurious rearm (return 2); now
   healthy apply (return 1, clears since/warned/episode/force).
5. No-arm validator call (partial-clear/direct-call): was no-op; now clears this CPU's
   orphaned episode state, returns 0.
6. Arm clear / publish / snapshot restore: episode state reset and/or epoch bumped at the
   site (was stale).
7. Return-3 skip paths: byte-identical (no mutation).

## QE STUB CONTRACT (QE lane implements on testbed; developer lands none)

New test `s582_apply_defer_streak_epoch_keyed` in
`src/kernel/test/test_s582_park.cpp` (reuse justified: same #582 gate/park state family,
existing fixture pattern `scheduler_lock_depth[arch::cpu_index()] = 1` at `:73`,
`TaskControlBlock::create`/`add_task` helper `:32-52`, reset helper declared
`scheduler.hpp:452`; `s582_park` group already wired at `test_registry.cpp:932`).
Registered in `register_s582_park_tests()` (`:228-232`); expected count row
`test_expected_counts.hpp:133` `s582_park` 2 → 3. Note for QE: `test_kernel_top.cpp`
`global_diag_hooks_safe` doc comment "side-effect-free when no deferred switch is armed"
is stale after the no-arm episode clear (now clears orphaned per-CPU episode state; still
returns 0/1).

Fixture:
- Outer `ScopeGuard task_cleanup` (declared first): after IF is restored, terminates the
  task (guard `t != nullptr` before dereferencing; null task is a no-op) and calls
  `Scheduler::drain_zombie_list()`.
- `arch::IrqGuard irq;` (declared second): spans the whole fabricated-arm sequence
  (publish -> direct validator calls -> cancel/clear -> depth/ticks restore).
- Inner `ScopeGuard episode_cleanup` (declared third, runs before `irq` dtor): clears lock
  depth 0, calls `Scheduler::cancel_pending_switch_cpu(cpu)` (clears arm atoms + bumps
  gen/epoch + clears episode), restores `arch::Timer::set_ticks_for_test(orig)`, calls
  `Scheduler::scheduler_apply_gate_reset_for_test()`.
- Before/inside the guard: create a kernel task via
  `TaskControlBlock::create(entry, prio, 0)` (period 0 → not EDF eligible) before the
  guard; guard `t != nullptr` (precedent `test_s582_park.cpp:39-40,67`) before touching
  it; inside the guard `Scheduler::add_task(*t)` (existing `test_s582_park.cpp`
  precedent), set `state = RUNNING`, `Scheduler::dequeue_ready(*t)` (ensures
  `in_ready_queue_ == false`, `in_edf_queue_ == false`, invalidates any arm for its id).
- `Scheduler::scheduler_apply_gate_reset_for_test()`; save `orig = arch::Timer::ticks()`;
  use `T > 0` (e.g. `T = 100`) via `arch::Timer::set_ticks_for_test(T)`; publish a
  fabricated valid arm on the current CPU (`cpu = arch::cpu_index() % CONFIG_MAX_CPUS`,
  `Scheduler::SwSlots::this_cpu() == arch::cpu_index()`) using public accessors:
  `save_rsp_to() = &static_save_word` (non-null), `load_rsp_from()` inside
  `[t->kernel_stack, t->kernel_stack_top)`, `next_task_id() = t->id`, bump `generation()`
  with `fetch_add(1, RELEASE)`, capture `gen = SwSlots::generation()` AFTER the bump;
  set `scheduler_lock_depth[cpu] = 1`.
Assertions:
1. `gs::scheduler_validate_pending_switch_gen(gen)` at tick `T` returns 2 and
   `gs::apply_gate_defer_count()` increments (episode armed, since=T).
2. `set_ticks_for_test(T+5)`; same-gen call returns 2 (streak 5 < 8, no panic).
3. `Scheduler::cancel_pending_switch_cpu(cpu)` (clears arm/episode, bumps gen+epoch);
   republish a new arm at `set_ticks_for_test(T+10)`, bump generation, capture
   `gen2 = SwSlots::generation()` after bump, lock depth still 1; call
   `gs::scheduler_validate_pending_switch_gen(gen2)` → returns 2 with
   `gs::apply_gate_failclosed_count() == 0` and no panic. (Unfixed tree computes since=T,
   streak 10 >= 8 → `s582_failclosed` → IF=0 `hlt` panic; the test is NOT in the
   expected-panic set.)
4. Clear lock depth (`scheduler_lock_depth[cpu] = 0`, ensure `scheduler_lock_held()`
   false), republish a new arm (new generation, capture `gen3` after bump), call validator
   → returns 1 (apply, not rearm) with `gs::apply_gate_rearm_count()` unchanged and
   `gs::apply_gate_failclosed_count() == 0`. Optional fresh defer at `T+20`: set
   `scheduler_lock_depth[cpu] = 1` before the call (expects return 2) and clear it back
   to 0 afterward.
5. Teardown: inner `episode_cleanup` clears arm via
   `Scheduler::cancel_pending_switch_cpu(cpu)` (clears `save_rsp_to`, `next_task_id`,
   `load_*`, `force_apply`), depth 0, restores ticks, resets apply gate; then `irq`
   restores IF; outer `task_cleanup` terminates task and drains zombies.

## TEST STRATEGY

- New QE test above (assertion body pins the fix).
- Developer local debug x86_64 (record rows via `qemu_test.py`): `smp_sched` (test 9 +
  tests 14/15), `core_sched`, `hal`, `smp_multicpu`. After QE lands the stub: `s582_park`
  (x86_64 debug+release; aarch64/riscv64 debug per parity).
- Station acceptance (dev718, clean fix build with TEMP probes reverted): 45 + 45 runs of
  `smp_sched` + `smp_multicpu`; zero `[S582-APPLY-FAILCLOSED]`, zero `[HLTP]`, zero test
  14/15 timeouts/leaks; re-run the captured scenario shape.
- Builds/gates: `tools/meson/build.sh` debug+release x86_64/aarch64/riscv64;
  `python3 tools/validate_style.py` Errors 0; staged dev diff name-only limited to the six
  listed production/doc files; no `src/kernel/test/**` in dev diff.

## SIL 3 / SAFETY RISKS

- [S1] Weakening the fail-closed deadline could let a genuinely wedged `scheduler_lock_`
  holder run unbounded — mitigation: fail-closed still fires at >=8 ticks of continuous
  deferral of the SAME arm epoch (lock held); epoch changes only on publish/clear/restore
  and is monotonic; every clear/rewind resets the episode; QE case (3) pins the boundary
  (new epoch -> 2, no panic); existing expected-panic test
  `s582_park_tripwire_still_fires` remains exercised.
- [S1] Snapshot-restore generation/tick rewind reusing an old episode key / pairing
  pre-rewind `now` with post-rewind epoch — mitigation: never-rewound monotonic per-CPU
  arm epoch (fetch_add only, not in snapshot pod) bumped on publish/clear/restore; explicit
  episode clears at `clear_pending_switch_atoms`, `restore_state`, `restore_percpu`,
  `clear_switch_globals`; gate load order `arm_epoch → now → since → episode`; QE case
  (3) + station 45+45.
- [S1] Cross-CPU clear/restore race with target validator defer branch — mitigation:
  epoch fetch_add monotonic never reused; orphan stores carry old epoch; load order;
  publish-bump after restore; all accesses atomic; no lock/alloc/log; station 45+45.
- [S2] INV-APPLY-4 violation (mutation on return 3) — mitigation: no store added inside
  `:1167-1175` or `:1350-1353`; stores live only in no-arm return-0, lock-held defer,
  lock-free branch, BSP drop_arm reset, clear/rewind helpers, test reset; comments record
  this.
- [S2] Warn-once behavior change — `s_apply_defer_warned` cleared per episode (SCHED+32
  WARN once per episode), `s_apply_defer_announced` boot-global (SCHED+31 INFO once per
  boot); documented in INV-APPLY-2/ipc.md.
- [S2] QE fixture live-arm race — mitigation: single `arch::IrqGuard` spans the fabricated
  arm window; arm cleared under the same guard before IF restore; two RAII guards order
  cleanup (inner IF=0 state, outer terminate/drain); `T > 0`; `set_ticks_for_test` only
  with IF=0; create-failure null guard.
- [S2] Test isolation — `test_isolate.cpp` does not call
  `scheduler_apply_gate_reset_for_test()`; mitigation: QE teardown calls it (now resets
  episode + bumps epoch) and clears lock depth under RAII; snapshot restore resets
  episodes.
- [S3] Style/lint: new arrays follow existing array style (no NOLINT), 80-column;
  `validate_style.py` Errors 0 gate.
- [S3] Cross-arch: shared C++ in `global_state.cpp`/`scheduler_switch.cpp`/
  `scheduler_snapshot.cpp`, no arch branch; verified by 3-arch debug+release builds.
- [S3] Stale docs/comments: update scheduler.md/ipc.md/inline comments; QE notes stale
  `test_kernel_top.cpp` comment; note `shell.cpp:3534-3537` pre-existing direct clear.

## ROLLBACK

Revert `src/kernel/core/global_state.{hpp,cpp}`, `src/kernel/task/scheduler_switch.cpp`,
`src/kernel/task/scheduler_snapshot.cpp`, and the two spec files (plus QE test on testbed)
to restore prior behavior; no ABI, asm, snapshot format, config knob or persistent state
changes.

## OPEN QUESTIONS

- none blocking.
