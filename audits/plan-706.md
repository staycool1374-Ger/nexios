# PLAN: #706 — Repair the published AP `current` after a quiesce-cancelled switch (stale cache refused `terminate`, blocked teardown)

**REVISION r2** — 2026-12-15, revised against plan audit
`audits/report-20261215T093000Z-plan-706-r1.md` (r1 → **REJECTED**: 1 × S1 P0 = artifact not
on disk; S1 K1/K2/K3 constraints; S2 T1/S1; S3 D1). r2 lands the artifact on disk, keeps
option (a) with the required latch/reconcile/admit specs, and pins the full tally matrix.
Pipeline: full (plan audit → code audit). Production change + QE-lane test-tree items marked
`[QE]`; the operator authorized the dev lane to write both, but the split is kept explicit
(dev `pending_patch.diff` contains production + docs only; no test-tree file in it).

## REVISION LOG (r1 → r2)

| # | Finding (audit r1) | r2 resolution |
|---|---|---|
| P0 | Plan artifact not written to disk (blocking) | **`audits/plan-706.md` written this revision**; issue-thread retrieval dispositions to be posted (check 7); `pending_patch.diff` only after green plan. |
| K1 | `arm_lost` latch ownership / lifetime / snapshot-exclusion unspecified | **§M1 latch spec**: storage outside `SchedPerCpuPod`/`.bss` TU-static per-boot, BSP-only RELEASE set inside `cancel_pending_switch_cpu` for `c>0`, AP-only ACQ_REL exchange-clear in `ap_tick`, survives cancel/restore, never resurrects arm payload, post-depth-0 best-effort kick from task context with no `scheduler_lock_`, bounded-tick residual stated. |
| K2 | Own-CPU reconcile must be AP-side; BSP live-carry only; data-race disposition | **§M2 + INV-1a restated**: only the AP executes the RSP scan on itself; BSP writes to `cpu_ctx(c≥1).current` remain only `publish_carry_live` live-carry + `restore_percpu` validate-install; all `current` accessors converted to `__atomic_*` (§M3); synchronous "never refused from BSP" promise removed — transient refusal remains legal and is consumed by the QE join. |
| K3 | `admit_foreign_task` RUNNING write downstream consumers unenumerated | **§M4 + §M4.1 reliance table**: state write removed (live label preserved); every consumer row (restore_percpu, publish_carry_live, repair_frozen_entries, restore_task_fields, rebuild_ready_queue, next_task/RMS, switch_to_task gate, dispatch-guard, drain/cleanup, terminate, wake/reaper, idle_monitor, liveness) with why safe; test 8 (ii) unchanged (spin task stays RUNNING); `[QE]` new-test expectation stated; admit-false remains fail-closed panic; G12 unchanged. |
| T1 | Test matrix absent/weak | **§TEST MATRIX**: 10× baseline-vs-fixed control, test 8 15× KVM + local TCG 10×, `smp_multicpu` 5×, `tlb_shootdown` 10×, `smp_sched` 10×, 3-arch build+link + `core_sched` (#525 hole cited), history rows; test 8 un-park happens after the r2 code audit (parked with capture reference until then). |
| S1 | SMP-RESTORE-6 / lock order / tracker-zero / quiesce nesting / generation ordering | **§INVARIANTS + steps**: no AP wait in window; latch is a cancel-side atom (not TCB, not `cpu_ctx.current`, not pod); kick post-`quiesce_exit` depth 0 with no `scheduler_lock_` (global→leaf order untouched; `mailbox_drain` global→leaf never inverts); zero tracker mutation; rebuild_ready_queue ordering; INV-197 depth balance; latch-set-before-clear/generation bump. |
| D1 | Retrieval/docs/scope | **§RETRIEVAL** re-run incl. plan-678 INV-SMP-RESTORE-6; docs + vault mirror updates in-cycle; honest-scope note kept (Row S guard defense-in-depth, quarantine branch unfired in tallies; join removes observed shape). |

---

## RETRIEVAL ARTIFACTS (mandatory; re-run for r2 scope)

| Query | Tool | Disposition |
|---|---|---|
| "quiesce_enter cancel_pending_switch_cpu ap_tick quiesce pending switch cancel" | graphify `query_graph` | **used** — `quiesce_enter`→`cancel_pending_switch_cpu` loop, `ap_tick` `sched_quiesced_` gate, `switch_to_task` sole arm publisher. |
| "CpuContext current cache current_on_cpu is_current_on_any_cpu publish RSP ownership switch_to_task" | graphify `query_graph` | **used** — `CpuContext::current` is a cache (cpu_context.hpp:58-62); `is_current_on_any_cpu`/:1515, `current_on_cpu`/:1543; INV-1 scan in switch_to_task. |
| "terminate_err remote-current refusal is_current_on_any_cpu stale published current" | graphify `query_graph` | **used** — refusal predicate scheduler_terminate.cpp:165 and drain spare sites scheduler_lifecycle.cpp:218/301/473/532. |
| "snapshot_restore publish_carry_live restore_percpu admit_foreign_task quiesce_enter cancel_pending_switch" | graphify `query_graph` (r2 re-run) | **used** — confirms the full boundary chain (snapshot_restore → freeze/publish/restore_percpu) has no post-AP repair path; `ResourceTracker` and `drain_zombie_list` sit off the same chain. |
| `shortest_path("quiesce_enter", "ap_tick")` | graphify | **used** — 2 hops via `Scheduler` definitions; only coupling is the `sched_quiesced_` gate. |
| `shortest_path("scheduler_smp.cpp", "test_isolate.cpp")` | graphify (r2) | **used** — 2 hops via `irq_guard.hpp` imports; no direct call edge (test_isolate uses scheduler public seams only). |
| `get_neighbors("admit_foreign_task")` / `get_neighbors("quarantined_is")` | graphify (r2) | **ignored** — no node match (file-static / seam not indexed); adjacency established by direct source read. |
| "plan-678-smp-restore", "INV-SMP-RESTORE-6" | obsidian `search_vault` (r2) | **used** — `audits/plan-678-smp-restore.md` INV-SMP-RESTORE-6: BSP-only writes, AP never waited on, healthy-suite premise + value-idempotence; `scheduler_lock_` rejected because it reintroduces AP-dependent wait. |
| "plan-704", "SMP-RESTORE", "snapshot", "quarantine", "quiesce" | obsidian `search_vault` | **used** — `audits/plan-704.md` (INV-Q-1/5/7/13); generic quiesce hits were mem-mgr/orchestration audits, **ignored** (wrong subsystem). |
| "smp restore remote current", "quarantine foreign current …", "audits/done 678 704 …" | obsidian `search_vault` (r2) | **ignored** — 0 matches for the #706-specific phrasing; in-tree `docs/specs/scheduler.md` §2/§7/§13 and `docs/specs/test-harness.md` §2.2/§2.3/§3/§7 read directly. |
| `prompts/LEARNINGS.md` Active cautions + #661/#464 rows | read | **used** — "gate the invariant, not the claim"; fail closed on unmeasurable inputs; debug/release must not diverge. |

---

## ROOT CAUSE STATEMENT (established evidence — not re-litigated)

Every observed `SCHED_ERR_REMOTE_CURRENT` refusal is BSP-side (`own=0`) against a per-CPU
`cpu_ctx(c).current` naming a task whose state is READY/BLOCKED/TERMINATED. The guard
`is_current_on_any_cpu(&task) && &task != current_task()` (scheduler_terminate.cpp:165, :387)
is fail-closed and correct; the cache is the defect.

1. **Lost dispatch.** `quiesce_enter()` cancels every CPU's pending switch
   (`scheduler_smp.cpp:64-77`, :39-62). An AP with a **due** arm (task blocked/terminated just
   before the boundary; arm aimed at successor) keeps executing in that task's context.
   During the window `ap_tick()` returns on `sched_quiesced_` (:161-168); `quiesce_exit()`
   (:79-88) clears the flag without re-driving the AP. The next boundary
   (`snapshot_restore`) re-quiesces before the AP may tick, so the cache persists.
2. **State laundering hides the escape.** A foreign AP-published task with a non-RUNNING label
   is routed by the #706 Row S guard (test_isolate.cpp:576) into Row Q quarantine, and
   `admit_foreign_task()` (scheduler_registry.cpp:694) unconditionally writes `t.state = RUNNING`.
   The AP's next `rate_monotonic_schedule()` then refuses to dispatch `own_idle()` over a
   current labelled RUNNING (scheduler_tick.cpp:1562-1565), so the AP never leaves it
   (matching persistent `c1=14`, the recurring refusal, and 3× TIMEOUT after the quarantine
   row).
3. **Fail-closed consequence.** `terminate_err` refuses the task; the drain spares it while
   published (`scheduler_lifecycle.cpp` 218/301/473/532); cleanup never frees it
   (Tasks/MemPool/PMM leak rows). The refusal is right; the stale cache is the defect.

**Fix direction:** AP-side own-CPU recovery after `quiesce_exit`: re-drive the lost dispatch
(best-effort kick + per-CPU lost-arm latch), reconcile `cpu_ctx(own).current` from the live
RSP on the owning CPU (INV-1 authority), and stop `admit_foreign_task` from overwriting the
task's live scheduling state. The BSP-side refusal remains legal and transient; the QE join
already consumes it.

## OPTION TABLE

| Option | Mechanism | Verdict | Rationale |
|---|---|---|---|
| **(a) Force/allow the AP dispatch after `quiesce_exit`** + AP-side INV-1 reconcile + no state laundering | Latch a cancelled due arm on the AP; at **outermost** `quiesce_exit` (depth 0, no lock) set `need_resched[c]` + `arch::send_resched_ipi(c)`; in `ap_tick` after the quiesce gate, reconcile the AP's own cache against `current_sp()`; `admit_foreign_task` preserves the live state. | **ACCEPTED** | Bounded, arch-neutral, no wait, no new lock; repair runs on the owning CPU from its own live RSP; never repoints away from a task whose stack holds the live RSP; restores the fail-closed guard to its intended role. |
| (b) Repair the cache at release/cleanup when a CPU publishes a non-live task | BSP clears/repoints `cpu_ctx(c).current` on state evidence. | **REJECTED as standalone** | BSP cannot read another CPU's live RSP; repointing on state alone reintroduces the #197 freed-live-stack hazard. Only the owning CPU may decide (folded into (a)). |
| (c) Do not cancel a due arm — park the AP properly instead | Preserve the arm across the window or bounded-wait for an AP ack. | **REJECTED** | Violates SMP-RESTORE-6 (no AP-dependent wait; an IF=0-wedged AP fail-closes the restore) and risks applying an arm onto a TCB/stack the restore is concurrently rewinding — the reason cancel-all exists at the head of the window. |
| (d) Companion: preserve the quarantined task's live state on admission | Remove `t.state = RUNNING` in `admit_foreign_task`; keep RUNNING for a RUNNING task. | **ACCEPTED (part of (a))** | Eliminates the launder that blocks the idle dispatch; matches INV-Q-1 ("foreign task not rewound") and observed labels; downstream reliance table in §M4.1. |

---

## MECHANISM (normative)

### M1 — `arm_lost` latch (audit K1)

- **Storage:** TU-static per-CPU `constinit uint8_t sched_ap_arm_lost_[CONFIG_MAX_CPUS] = {}`
  in `scheduler_smp.cpp` (reachable via one static accessor declared in `scheduler.hpp` for
  `ap_tick`; no public field). **Not** in `SchedPerCpuPod`, not in the snapshot buffer, not a
  TCB field ⇒ `capture_percpu`/`restore_percpu` and `snapshot_create`/`snapshot_restore` never
  read, write, capture or rewind it; a restore cannot resurrect a stale loss nor clear a
  live one. **Per-boot** lifetime (zero-init at boot; fresh boot per qemu_test.py run).
- **Setter (BSP only):** inside `cancel_pending_switch_cpu(cpu)` before the arm atoms are
  cleared: if `cpu % CONFIG_MAX_CPUS != 0` and the arm is non-empty
  (`__atomic_load_n(&scheduler_save_rsp_to[c], __ATOMIC_ACQUIRE) != nullptr ||
  __atomic_load_n(&scheduler_next_task_id[c], __ATOMIC_RELAXED) != UINT64_MAX`), store
  `__atomic_store_n(&sched_ap_arm_lost_[c], 1, __ATOMIC_RELEASE)`. The latch is **not** one of
  the cleared arm atoms and is never reset by the clear block, the generation bump, or
  `restore_percpu`. Setting it before the clear guarantees an AP that races and observes the
  pre-cancel arm is also covered; the generation bump still makes that apply fail its re-check
  (existing invariant) and the latch persists for the recovery tick.
- **No payload:** the latch carries no `load_rsp_from`/`next_task_id` value and never
  re-arms or resurrects the cancelled arm. Recovery only calls the RSP reconcile (M2) and then
  runs the normal `rate_monotonic_schedule()` (fresh pick, fresh arm).
- **Clearer (AP only):** in `ap_tick()` after the `sched_quiesced_` early return:
  `uint64_t c = sched_cpu() % CONFIG_MAX_CPUS; if (__atomic_exchange_n(&sched_ap_arm_lost_[c],
  0, __ATOMIC_ACQ_REL) != 0) reconcile_own_current_from_rsp();` then
  `rate_monotonic_schedule();`. The BSP never clears an AP slot; no plain non-atomic bool
  read/write anywhere.
- **Kick discipline:** only in `quiesce_exit()` when `__atomic_sub_fetch(&sched_quiesce_depth_,
  1, __ATOMIC_RELEASE) == 0` **after** `sched_quiesced_ = false`: for each `c` in
  `1..CONFIG_MAX_CPUS-1` whose latch is set (ACQUIRE), `__atomic_store_n(&scheduler_need_resched[c],
  true, __ATOMIC_RELEASE); (void)arch::send_resched_ipi(c);`. Called from task context holding
  **no `scheduler_lock_`** (the documented lock order is global→leaf and `mailbox_publish`/
  `mailbox_drain` take global→leaf; the kick takes no lock and publishes no mailbox payload,
  so it cannot invert the order; `sched_ipi_handler` drains the empty mailbox and sets
  `need_resched`). Best-effort: send failure or an un-taken IPI defers to the next AP tick
  because both `need_resched` and the latch persist; never fail-open, never a wait.
  TPR: unchanged — own-CPU re-assert only (INV-TPR1); x86 SCHED_VECTOR is above every raised
  class (INV-TPR5).
- **Bounded-tick residual (stated):** an AP halted with IF=0 in a cancelled-arm context
  cannot take the tick/IPI; the latch stays set, the task stays published, the drain keeps
  sparing it (no UAF), and no BSP-side clear is attempted. Fail-closed by construction; a
  one-shot CONFIG_DEBUG log on an unresolved latch after N ticks is optional and
  control-flow-neutral.
- **No AP-dependent wait in the window:** nothing in `snapshot_restore`/`freeze_remote_currents`/
  `publish_carry_live`/`restore_percpu` reads, clears or waits on the latch; SMP-RESTORE-6
  unchanged.

### M2 — AP-side RSP-authoritative reconcile (audit K2)

- **Only the AP reconciles its own cache.** `Scheduler::reconcile_own_current_from_rsp()`
  (new shared C++ helper in `scheduler_switch.cpp`, all three arches via
  `sched_switch::current_sp()`) is called only from `ap_tick()` (own CPU, timer-ISR context,
  IF=0) and reads `sp = current_sp()`, scans `all_tasks_` (`task_count()` ≤
  `CONFIG_MAX_TASKS`, bounded) for the TCB with `magic == TCB_MAGIC && kernel_stack &&
  kernel_stack_top && sp ∈ [kernel_stack, kernel_stack_top)`:
  - `owner && owner != current_task()` ⇒ `set_current_task(owner)` (atomic publish, RELEASE;
    `running_on_cpu` + `republish_entry_kstack` as existing).
  - `!owner` and the cached current's stack does **not** contain `sp` ⇒
    `set_current_task(own_idle())` (only when the cached task is provably not the physical
    runner).
  - `owner == current_task()` ⇒ leave unchanged (physically running, even if its label is
    non-RUNNING; the normal RMS pick then dispatches a valid successor because the idle
    guard at scheduler_tick.cpp:1562-1565 only blocks a RUNNING-labelled current).
- **BSP boundary (binding):** the BSP never writes `cpu_ctx(c≥1).current` except through the
  existing `publish_carry_live` live-carry (`s_pod.current[c] = live` read from the live
  registry, test_isolate.cpp:822-824) + `restore_percpu` validate-and-install (id-table hit,
  else `idle_tasks_[c]`, scheduler_snapshot.cpp:153-161). Both stay verbatim. No BSP-side
  reconcile, no cross-CPU stack-range guess.
- **INV-1a (new, restated):** *after the outermost `quiesce_exit()`, an AP that had a due arm
  cancelled by the boundary performs, on its own next tick, one RSP-authoritative reconcile of
  its own `current` cache (repointing only to the true stack owner or to own idle when the
  cached task's stack does not hold the live SP), then dispatches normally.* A BSP-side
  `REMOTE_CURRENT` refusal during this transient window is **legal and expected** and is
  consumed by the QE bounded join (`wait_cpu_leaves_current`, test_sched_helpers.hpp:152-169);
  the plan makes no promise of synchronous "never refused from the BSP".
- No lock taken (runs before `rate_monotonic_schedule()`'s `try_lock`; `set_current_task`
  only reads/writes pointers + nested `IrqGuard` in `republish_entry_kstack`); no allocation;
  no logging on the normal path.

### M3 — Atomicity disposition for `CpuContext::current` (audit K2 data-race note)

`cpu_context.hpp:55-57` promises RELEASE/ACQUIRE, but `set_current_ptr` (:1652-1654),
`current_task()` (scheduler_registry.cpp:876), `is_current_on_any_cpu` (:1515-1523),
`current_on_cpu` (:1543-1545) and `capture_percpu`/ `restore_percpu` (snapshot.cpp:129/157/160)
are plain accesses, while AP ISRs still run under quiesce. **Decision: convert all production
accesses to `__atomic_*`** (no behavior change; satisfies CODING_STYLE §11.6 all-or-nothing
per index): `set_current_ptr` stores `__ATOMIC_RELEASE`; `current_task`,
`current_on_cpu`, `is_current_on_any_cpu`, `capture_percpu` load `__ATOMIC_ACQUIRE`;
`restore_percpu` stores `__ATOMIC_RELEASE`; `irq_contract.hpp:44` read → acquire load via
`current_task()`. `SmpSlotGuard` in the test tree does plain slot writes — `[QE]` converts
them to atomic store/load in the same testbed commit.

### M4 — `admit_foreign_task` state preservation + downstream reliance table (audit K3)

Change in `scheduler_registry.cpp:694`: replace `t.state = TaskState::RUNNING;` with a
fail-closed validation that preserves the live label: accept `RUNNING`, `READY`, `BLOCKED`,
`TERMINATED`; otherwise return `false` (caller panics, test_isolate.cpp:2301-2303 unchanged).
No other change: append, id-table insert, next-id bump, runq/edf neutralisation, G12
capacity pre-check all stay; false remains fail-closed panic. Amends INV-Q-7 (test-harness.md)
to "admission preserves the live scheduling state; RUNNING stays RUNNING".

#### M4.1 Downstream reliance table

| Consumer | Why preserving the live label is safe / what changes |
|---|---|
| `restore_percpu` (snapshot.cpp:153-161) | Validates `magic == TCB_MAGIC && id_table_find(t->id) == t`, **not state**; admit ordering L0 before publish (test_isolate.cpp:2297-2334) unchanged; a preserved BLOCKED/TERMINATED task is still accepted as the AP's current exactly as before. |
| `publish_carry_live` (test_isolate.cpp:819-879) | Reads the live registry value and the exempt entry's cpu; a quarantined AP current is the expected steady state (`live == at_freeze`, :832-841) — no class-C repair runs on it. No state assumption. |
| `repair_frozen_entries` (783-809) | Operates only on `g_frozen` A/B entries; Pass F excludes quarantined tasks from A/B (`quarantined_is`, :748), so a quarantined task is never repaired/forced RUNNING here. Unchanged. |
| `restore_task_fields` (2278-2287) | Walks the restored captured task set; a foreign task is admitted after this step and is not in the captured field array, so its live fields (incl. state) are untouched. Unchanged. |
| `rebuild_ready_queue` (step 14, :2310-2316) | Routes on `state == READY`. A preserved BLOCKED/TERMINATED/RUNNING quarantined task is not enqueued (stays out of the runq, INV-3); a preserved READY task is enqueued on its affinity target — the correct dispatchable state. Restored-rqpod runs first; rebuild_ready_queue after admit. |
| `next_task`/peek/EDF selection (INV-4) | Selects READY only; a BLOCKED/TERMINATED preserved task is invisible; a preserved RUNNING current is skipped by the `candidate == current` rule; unchanged. |
| `switch_to_task` next-state gate (switch.cpp:392) | `next` is always READY/idle (READY or RUNNING labelled); the current-state use at :826 (`current->state == RUNNING || cur_is_boot_stack`) now correctly does NOT re-enqueue a preserved BLOCKED/TERMINATED current, and re-enqueues a READY/RUNNING one; this is the desired escape path. |
| Dispatch-guard `next_is_runner` (674-707) | Pointer/RSP based, state-independent; unchanged. |
| `drain_zombie_list`/`flush_zombies`/`cleanup_step`/`cleanup_step_try` (lifecycle 218/301/473/532) | Spare predicate is `is_current_on_any_cpu(task)` (pointer-based, state-independent): a preserved TERMINATED AP-current task stays spared until the AP switches away, then is freed normally — the leak resolves without any guard change. |
| `terminate_err` / `terminate_err_from_trap` (scheduler_terminate.cpp:165, :387) | Predicate is pointer-based; unchanged. Once the AP leaves and the cache is truthful, the BSP terminate returns OK (transient refusal still legal, joined by QE). |
| `wake_waiting_parent` / reaper / `collect_zombie_child` (INV-WAIT-3..6) | Terminal-state checks are on TERMINATED corpses; a preserved TERMINATED task is terminal exactly as before; a preserved BLOCKED task is not woken by these paths. Unchanged. A released-zombie AP current (not in all_tasks_) is caught by the `[QE]` zombie-list enumeration in Pass F. |
| `idle_monitor` (idle_monitor.cpp:51) | `is_current_on_any_cpu(t)` pointer check; unchanged. |
| Liveness ledger / wait ceiling | Reset at restore (`reset_liveness_ledger`, snapshot.cpp:252); a preserved BLOCKED foreign task may accrue wait-ceiling ticks (WARN only, never mutates); benign and bounded. |
| Test assertions (`find_task(id)==t`, `state==RUNNING`) | Test 8's body is a pause-spin task whose live state is RUNNING and is never rewound; preserving it leaves (ii) `state == RUNNING` true. No existing assertion is weakened. `[QE]` new test expects a BLOCKED-before-boundary foreign task to stay BLOCKED and then be repaired by the AP dispatch. |

---

## INVARIANTS & CONCURRENCY BOUNDARIES

- **INV-1 (unchanged, now complete):** `cpu_ctx(c).current` is a cache; RSP-ownership is
  authoritative. Only the owning CPU repoints its own `current` from its live `current_sp()`.
- **INV-1a (new):** as §M2 — post-`quiesce_exit`, own-CPU reconcile + normal dispatch; BSP
  writes to `cpu_ctx(c≥1).current` only via `publish_carry_live`/`restore_percpu`; BSP-side
  `REMOTE_CURRENT` during the transient is legal and QE-joined.
- **INV-1b (new, replaces r1 wording):** `admit_foreign_task` preserves the live scheduling
  label (validated set); no laundering to RUNNING; false = fail-closed panic; G12 unchanged.
- **INV-197 (preserved):** never repoint away from a task whose stack holds the live SP; never
  free a task published as current. Drain/terminate guards unchanged.
- **Quiesce nesting / window (SMP-RESTORE-6):** latch and kick exist only outside the window
  (kick only at depth 0 after `sched_quiesced_ = false`); no AP wait inside `snapshot_restore`;
  `quiesce_depth` balanced via the existing `sub_fetch == 0` pattern; panics halt, no path
  returns early with an unbalanced depth; `restore_percpu`'s mailbox clear (§3.4.5) and
  per-CPU atom restore unchanged; the kick runs **after** `restore_percpu` so a restored
  `need_resched` cannot swallow it.
- **Lock order:** global `scheduler_lock_` → leaf (`wake_mailbox_lock_`/`zombie_lock_`);
  reconcile and kick take no lock; the kick is from task context with no `scheduler_lock_`
  held; `mailbox_drain` order untouched. INV-TPR1 own-CPU re-assert only; INV-TPR5 vector
  class unchanged.
- **Generation ordering:** latch is set before the arm atoms clear and the generation bump;
  any fresh arm published later by `rate_monotonic_schedule` follows the existing
  payload→bump→publish order; the latch never participates in an arm publish.
- **ResourceTracker:** zero mutation added (no alloc/free/task add-remove/cap/VFS/queue
  tracker calls); `check`/`restore` ordering at step 6 unchanged; tests assert zero delta at
  join + boundary.
- **Cross-arch parity:** shared C++ only; `arch::send_resched_ipi` (x86 LAPIC SCHED_VECTOR,
  aarch64 SGI, riscv64 SBI+mailbox) and `sched_switch::current_sp()` on all three arches; no
  asm edits; all three arches build+link.
- **Debug/release:** no `#ifdef CONFIG_DEBUG` around any control-flow path.

---

## AFFECTED FILES

**Production (dev `pending_patch.diff`):**
- `src/kernel/task/scheduler_smp.cpp` — `sched_ap_arm_lost_` TU-static latch; set in
  `cancel_pending_switch_cpu(c)` for `c>0` non-empty arm; kick in `quiesce_exit()` depth 0
  (need_resched + `arch::send_resched_ipi`, no lock); `ap_tick()` exchange-clear + reconcile
  + RMS.
- `src/kernel/task/scheduler.hpp` — declare `reconcile_own_current_from_rsp()`; latch
  accessor; atomic `set_current_ptr`/`current_task`/`current_on_cpu`/
  `is_current_on_any_cpu`; `admit_foreign_task` doc (state preserved, INV-Q-7 reference);
  INV-1a doc.
- `src/kernel/task/scheduler_switch.cpp` — implement `reconcile_own_current_from_rsp()`
  (bounded scan, no lock, no alloc) with the INV-1 comment.
- `src/kernel/task/scheduler_registry.cpp` — `admit_foreign_task` state preservation + atomic
  `current_task()` load.
- `src/kernel/task/scheduler_snapshot.cpp` — atomic `capture_percpu`/`restore_percpu` current
  accesses (no semantic change).
- `src/kernel/sync/irq_contract.hpp` — atomic current read (:44) via `current_task()`.
- `docs/specs/scheduler.md` + vault mirror `jarvis:/specs/scheduler.md` — INV-1a, §6 lifecycle
  note (AP-side repair; BSP never clears another CPU's current; invariant table row), atomic
  accessor contract note.
- `docs/specs/test-harness.md` + vault mirror — §7 INV-Q-7 amended (state preservation);
  §2.3 step 0b/0c note (Row S/Z guard sends AP-published non-RUNNING tasks to quarantine; leak
  clears after AP dispatch); §3 unchanged.
- `audits/plan-706.md` — this artifact.

**Test-tree / QE-lane (testbed branch commits, NOT in the dev diff):**
- `[QE]` `src/kernel/test/test_smp_sched.cpp` — test 8 un-park (after r2 code audit green;
  keep parked with capture-block reference until then); `SmpSlotGuard` atomic slot access;
  new tests `smp_ap_current_repaired_after_cancelled_arm`,
  `smp_quarantine_admit_preserves_blocked_state`.
- `[QE]` `src/kernel/test/test_isolate.cpp` — keep Row S guard (:576); Row Z:
  `is_current_on_any_cpu` foreign TERMINATED/REAPED task routes to Row Q quarantine instead
  of skip; optional bounded `snapshot_zombies()` enumeration for a released-zombie AP current;
  Pass A reason text updated.
- `[QE]` `src/kernel/test/test_sched_helpers.hpp` — keep `wait_cpu_leaves_current` join
  (already landed); no change expected.
- `[QE]` `src/kernel/test/test_expected_counts.hpp` — update `smp_sched` row for the two new
  tests (plus aggregate if applicable).

---

## STEP-BY-STEP CHANGES

1. **`scheduler_smp.cpp`**: add `static constinit uint8_t sched_ap_arm_lost_[CONFIG_MAX_CPUS];`
   + file-static accessor; in `cancel_pending_switch_cpu`: sample arm non-empty for
   `cpu % CONFIG_MAX_CPUS != 0`; if set, `__atomic_store_n(&sched_ap_arm_lost_[c], 1,
   __ATOMIC_RELEASE)` **before** clearing the slots; keep clear + generation bump order.
2. **`scheduler_smp.cpp quiesce_exit()`**: inside the `sub_fetch == 0` branch after
   `sched_quiesced_ = false`, loop `c = 1..CONFIG_MAX_CPUS-1`: if
   `__atomic_load_n(&sched_ap_arm_lost_[c], __ATOMIC_ACQUIRE)`, store
   `scheduler_need_resched[c] = true` (RELEASE) and call `arch::send_resched_ipi(c)`
   (ignore result). Include `<kernel/arch/hal/ipi.hpp>`. No lock held; task context only.
3. **`scheduler.hpp`**: declare `static void reconcile_own_current_from_rsp() noexcept;`
   and private latch accessor; convert `set_current_ptr` to RELEASE atomic store;
   `current_on_cpu`/`is_current_on_any_cpu` to ACQUIRE atomic loads; update
   `admit_foreign_task` doc (preserve live state; valid labels; false fail-closed).
4. **`scheduler_switch.cpp`**: implement `reconcile_own_current_from_rsp()` per §M2
   (current_sp, bounded `task_count()` scan, three cases, `set_current_task`); no lock/alloc.
5. **`scheduler_smp.cpp ap_tick()`**: keep `sched_quiesced_` return; then
   `if (__atomic_exchange_n(&sched_ap_arm_lost_[own], 0, __ATOMIC_ACQ_REL)) reconcile_own_current_from_rsp();`
   then `rate_monotonic_schedule();`.
6. **`scheduler_registry.cpp`**: `admit_foreign_task`: replace `t.state = RUNNING;` with a
   validated preservation (accept RUNNING/READY/BLOCKED/TERMINATED else return false); make
   `current_task()` an ACQUIRE load.
7. **`scheduler_snapshot.cpp`**: atomic loads in `capture_percpu`, RELEASE stores in
   `restore_percpu` for `cpu_ctx(c).current` (no logic change).
8. **`irq_contract.hpp`**: read current via `current_task()` (ACQUIRE) at :44.
9. **Docs**: `docs/specs/scheduler.md` (§2 invariant table: INV-1a; §6 lifecycle; §2 atomic
   accessor note) + vault mirror via `obsidian_edit_note`; `docs/specs/test-harness.md` §7
   INV-Q-7 amendment + §2.3 step 0b/0c note + vault mirror.
10. **`[QE]` `test_isolate.cpp`**: Row Z current-gated; optional bounded zombie enumeration;
    Pass A reason text; keep Row S guard.
11. **`[QE]` `test_smp_sched.cpp`**: atomic `SmpSlotGuard`; add two new test stubs
    (stub-first), then real bodies; update `test_expected_counts.hpp`; un-park test 8 only
    after the r2 code audit is APPROVED (or per operator sequencing) — until then keep the
    parked body + capture-block reference.
12. **`[QE]` tally + canary capture**: run the §TEST MATRIX; capture kernel-stack canary
    evidence (task id, stack base/top, canary words, offset) for #705; post tallies/log paths
    on #706 and #705.
13. **`audits/plan-706.md`**: write this r2 artifact; post retrieval dispositions on the #706
    thread (check 7); production diff via
    `git diff main -- <production files> > audits/pending_patch.diff` only after plan green.

---

## TEST MATRIX (audit T1)

| # | Leg | Arch / Build | Runs | Expectation / evidence |
|---|---|---|---|---|
| C0 | Control: identical binary, baseline (QE join + Row S guard stashed) vs fixed | x86_64 debug TCG | 10× `smp_sched` baseline + 10× fixed | Baseline: 5/10 PASS, 5/10 panic; every baseline panic shows `refused (remote-current)` → `[SMP-RESTORE] live AP task …` → `KERNEL PANIC: snapshot_restore…`. Fixed: 10/10 PASS. Quote counts + log paths. |
| I1 | Identity leg: test 8 un-parked (`smp_restore_remote_current_survives`) | x86_64 debug KVM `-smp 2` on `qe-station` | 15× | 15/15 PASS, 0 refusals/timeouts/panics; boundary 2 asserts reclaimed+unpinned+id gone; logs archived. |
| I2 | Identity leg local | x86_64 debug TCG | 10× `smp_sched` (test 8 enabled) | 10/10 PASS (TCG shape gone, not just KVM). |
| I3 | Original zero-serial chain | x86_64 debug | 5× `smp_multicpu` | 5/5 PASS, no `[SMP-RESTORE] live AP task` / TPANIC. |
| I4 | Isolation leg | x86_64 debug | 10× `tlb_shootdown` | 10/10 PASS (issue's 10/10 baseline preserved). |
| R1 | Scheduler regression | x86_64 debug | `smp_sched` (14+2), `smp` aggregate, `core_sched`, `selftest` | 0 failures; ResourceTracker zero delta at join+boundary; history rows via qemu_test.py. |
| A1 | Arch parity build/link | aarch64 + riscv64 debug (+ x86_64 release) | build+link all | Green; shared C++ only. |
| A2 | Arch parity runtime | aarch64, riscv64 debug | `core_sched` | 155/155 precedent on each; AP/SMP bodies are x86-only by policy — **cite the #525 arch-scope hole explicitly** (no aarch64/riscv64 runtime claim for `smp_sched`). |
| A3 | Release smoke | x86_64 release | build+link + `core_basic` or `storage` per policy | Link green, class green (no CONFIG_DEBUG-only control flow). |

- History rows per run via `qemu_test.py`/test_history.py (never hand-edited); no
  `run_all_classes.sh` until targeted classes are green.
- Honest-scope note: the Row S quarantine guard is defence-in-depth — the join removes the
  observed shape, so the Row S quarantine branch was not observed firing in the QE tallies;
  do not claim Row S coverage the runs did not exercise.
- QE-lane items (`test_sched_helpers.hpp` join, Row S guard, test 8 body/expectations, new
  tests, `SmpSlotGuard` atomics) are committed on `testbed`; the dev diff contains none of
  them; no production semantic change rides in a QE file.

---

## SIL 3 / SAFETY RISKS

- [S1] Repointing `cpu_ctx(c).current` from another CPU on state evidence could free a live
  stack (#197) — Mitigation: repair only on the owning CPU from its own live `current_sp()`;
  BSP writes to `cpu_ctx(c≥1).current` only via `publish_carry_live`/`restore_percpu`;
  INV-197 guard unchanged; transient BSP refusal remains legal and QE-joined.
- [S1] Preserving an arm across quiesce could apply a switch into a stack/TCB being rewound —
  Mitigation: option (c) rejected; cancel-all stays; recovery is a fresh dispatch after
  `quiesce_exit`; latch carries no payload and never re-arms a cancelled target.
- [S1] Stale cache permanently malformed (state laundering) blocks teardown/drain and risks
  a later free-while-live if a guard is weakened — Mitigation: `admit_foreign_task` preserves
  the live label; AP-side reconcile + post-exit kick restore truth; all release guards stay
  fail-closed.
- [S1] Plain `current` accesses racing AP ISRs under quiesce (promised atomics were absent) —
  Mitigation: convert all production accessors to `__atomic_*` (ACQUIRE/RELEASE); QE
  `SmpSlotGuard` converted.
- [S2] Kick/latch racing the next boundary or restore_percpu clobbering `need_resched` —
  Mitigation: kick runs only at depth 0 after `restore_percpu` and `sched_quiesced_ = false`;
  latch is outside the pod/snapshot and per-boot; restore cannot capture/rewind it.
- [S2] Lock-order inversion if kicked under `scheduler_lock_` — Mitigation: kick takes no lock
  and publishes no mailbox payload; global→leaf order unchanged; TPR INV-TPR1/TPR5 unchanged.
- [S2] Debug/release divergence — Mitigation: no `#ifdef CONFIG_DEBUG` control flow; release
  link+smoke in the matrix.
- [S2] IF=0 AP wedged cannot take IPI/tick — Mitigation: latch persists, drain spares (no
  UAF), no BSP clear; fail-closed residual documented.
- [S3] Spurious IPI when no AP is online / transport refuses — Mitigation: latch-gated loop,
  ignore send result, `need_resched` persists for the tick path.
- [S3] ResourceTracker leak rows during the transient — Mitigation: counters restored at
  boundary as before; normal drain frees after AP leaves; tests assert zero delta.

---

## OPEN QUESTIONS

- none
