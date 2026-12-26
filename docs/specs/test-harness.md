# Kernel Test Harness & Test-Isolation Specification

**Semantics:** binding contract for writing and running kernel tests: the
driven-test discipline, the snapshot isolation mechanism, the ResourceTracker
leak detector, the registry/class system, and the watchdog/QEMU verdict
protocol.  All file:line anchors verified against the current tree.

```
 qemu_test.py --arch <arch> --build <build> --class <class>
   │ write class → initrd/tests/test-config.txt; build ISO; launch QEMU+expect
   ▼
 kernel_init → Registry::init → parse_test_config → register_class(name)
   ▼
 init_task_main (PID 1, prio raised to 10) → run_registered(0)
   ▼
 run_filtered(0, use_isolation=true)
   ├─ Registry::set_expected_count (PLANNED)
   ├─ inject TestContext + set_test_active(true)  ← BEFORE the monitor/snapshot
   │     (closes the pre-suite monitor-wake starvation window, #280/#299)
   ├─ Scheduler::ensure_monitor()
   ├─ snapshot_create()                    ← ONE full-kernel snapshot
   ├─ loop per test:
   │    watchdog_arm(30000, name)
   │    run_one(tc, class, n, total)
   │      ├─ capture before_rsrc
   │      ├─ tc.factory()->execute() / tc.func()   ← TEST BODY (driven)
   │      ├─ capture after_rsrc; passed = failed()==before_fail
   │      └─ "S: class suite::name n/total: PASS|FAIL"
   │    watchdog_disarm
   │    snapshot_restore("suite::name")     ← per-test isolation
   ├─ snapshot_destroy(); reload_daemon_tasks()
   └─ print_report() → TEST SUMMARY → shutdown_kernel(result)
   ▼
 expect regexes TEST SUMMARY: PASS iff PLANNED==EXECUTED && FAILED==0
```

## 1. The Driven-Test Discipline (INV-4 / trigger-driven cookbook)

**Why:** the scheduler defers every switch to the timer-ISR epilogue
(INV-2/INV-4).  `Semaphore::wait()`/IPC block set `state=BLOCKED` and return
immediately; the physical switch happens later.  A test can therefore not
observe a block inline — it must **spin on observed task state** until the ISR
has applied the switch.  The timer ISR also fires between arbitrary
instructions, so a half-arranged scenario can be dispatched prematurely.

### Mandatory rules (each stopped a real hang)
1. **Create both TCBs first**, set every field/queue, *then* register either.
2. **Register cooperating tasks under ONE `arch::IrqGuard`** (no tick can split
   the registration); the higher-priority task that must BLOCK runs first.
3. **Wait on observed state:** `while (t->state != BLOCKED) asm volatile("pause");`.
4. **Reclaim via `Scheduler::drain_zombie_list()`** — `terminate()` only marks
   TERMINATED + moves to the zombie list; never follow with manual free.
5. **Cleanup BEFORE assert** (assertions `return` on failure — asserting first
   leaks the TCB / hangs the class).
6. **Externally terminating a task blocked in `Semaphore::wait()` is SAFE
   since v0.3.12** — `TaskControlBlock::cleanup()` unlinks the task from the
   semaphore's waiter list via the `waiting_on_semaphore` back-pointer
   (v0.3.9 teardown gap closed).  Verify teardown with
   `semaphore_waiter_teardown_on_terminate`; do not re-add the old workaround
   (avoiding the scenario instead of testing it).
7. **Join and drain before returning (issue #704):** every AP-affine test must
   join/drain the task it dispatched to the AP (`poll_ap_idle` pattern) before
   it returns.  The boundary quarantine of a foreign live task contains the
   shape - it does NOT license abandoning tasks: an abandoned task keeps its
   block and frames quarantined (a declared bounded leak) and leaves the suite
   in a degraded state.

### Gate-blocked-lambda + post-wait BLOCKED spin (canonical pattern)
```cpp
static void overrun_then_block_body() {
    sync::Semaphore *gate = (sync::Semaphore*)Scheduler::current_task()->user_data;
    ... /* real work (e.g. busy-wait 40 real ticks = genuine overrun) */
    gate->wait();                                   // sets BLOCKED, returns (INV-4)
    while (Scheduler::current_task()->state == TaskState::BLOCKED)
        asm volatile("pause");                      // stay live until harness posts
}
// harness:
auto *t = TaskControlBlock::create(overrun_then_block_body, 11, 2);
t->user_data = &gate;
Scheduler::add_task(*t);
Scheduler::reschedule();
while (t->state != TaskState::BLOCKED) asm volatile("pause");
... assert on post-block state ...
gate.post();
while (t->state != TaskState::TERMINATED) asm volatile("pause");
Scheduler::drain_zombie_list();
```

### Scheduler test helpers (`test_sched_helpers.hpp`)
| Helper | Contract |
|---|---|
| `yield_as(t)` | IrqGuard + set_current + reschedule (atomic, ISR-proof) |
| `yield_to_task(t)` | steers next_task without dequeueing peer; **dequeues the harness** (a current task must never be queued) |
| `ScopedCurrentTask(t)` | RAII set-current; **no blocking ops inside** |
| `create_forever_task(prio,period,name)` | forever-loop task; must be `terminate_and_drain()`'d |
| `terminate_and_drain(t)` | terminate + drain_zombie_list |
| `wait_for_termination(t)` | spin `arch::hlt()` until TERMINATED |
| `trigger_deadline_monitor_scan()` | runs `scan_deadlines()` synchronously (not the fragile monitor wake) |
| `create_test_task(prio,period)` | registers a BLOCKED (non-runnable) TCB — the **only** sanctioned impersonation surface |

## 2. Snapshot Isolation

### 2.1 Contract
- `snapshot_create()`: ONE full-kernel snapshot before the suite; `guard +
  buffer + guard` contiguous PMM frames.
- `snapshot_restore(test_name)`: runs after every test, restores the pre-suite
  state (per-test isolation).
- `snapshot_destroy()`: frees the frames at suite end.

### 2.2 Captured state (layout)
PMM bitmap+owner+free-count · TCB pinning · MemPool PoolMeta+data · scheduler
tasks/id_table/misc/ticks · TaskFields (state, priorities, deadline/executed/
remaining ticks, TaskContext incl. rsp, kstack base/top, RQ pointers +
`in_ready_queue_` + `rq_priority_`) · ReadyQueuePOD · daemons + vfsd/iocd PIDs ·
BufferPool state · ResourceCounters · user pages (canaries `nu`/`nu_copy`) ·
kernel PML4[0..255] · kernel stacks · PtPoolSnapshot · HHDM PD (undo huge splits).

**Four-layer ownership of a live task's footprint (issue #704).** A task that
is executing on another CPU is NOT rewound. Its footprint is owned by four
layers, and the boundary may rewind only tasks in the captured task set
(INV-Q-1): **L1** TCB block (MemPool data + meta) · **L2** kernel-stack slot
(kslot window PTEs + bump/free-list) · **L3** physical stack frames (PMM
bitmap) · **L4** task-private page-table pages (PML4; on riscv64 also the
deep-copied L0[0] subtree). A foreign live task is quarantined across all four
and re-admitted to the registry; its block is never captured, so the
quarantine is re-derived every cycle and never persists (INV-Q-5/6).

The per-task `MessageQueue` is embedded in each TCB block and is therefore
captured/restored with it (byte-exact).  **IPC-quiescence precondition
(issue #321):** every task's inbox MUST be empty when `snapshot_create()` runs —
a message left in flight is captured and resurrected by every
`snapshot_restore` (duplicate IPC delivery).  The boot path settles all inboxes
before the suite snapshot (`kernel.cpp` `init_task_main`); the invariant is
asserted by `ipc_snapshot_baseline_inbox_quiescent`.  Note: on the current tree
the settle is PREVENTIVE — the boot grant is already consumed before the
snapshot (daemons prio 20 > init 10), so it does not reproduce a live defect;
the guard keeps it that way.

### 2.3 Restore order (binding)
The quiesce window spans steps 0 through 22 and closes immediately before
`arch::sti()`.
```
0  quiesce_enter() -> freeze_remote_currents()
   [BINDING PAIR: quiesce_enter() is the first scheduler-touching statement
   (flag + cancel-all); the freeze must sample directly after the cancel-all
   and must not move above it.  INV-SMP-RESTORE-1 (#678)]
   Frozen set = class A (per-CPU registry currents) ∪ class B (every live
   task labelled RUNNING, every idle task, every task queued on an AP).
   EVERY frozen entry gets its freeze-time TaskContext/isr_depth_save
   re-applied (context repair); only class A (and any post-freeze completion,
   class C) is forced RUNNING and dequeued (scheduling repair); class A is
   additionally fail-closed against the snapshot task set.
0b (issue #704) Pass F runs FIRST inside the freeze: foreign tasks (not in
   the captured task array) are classified Z (terminated/reaped: drain owns
   them) / Q (RUNNING: full admission gate, then quarantine) / P (alive, not
   RUNNING, pinned: fail closed) / S (alive, not RUNNING, not pinned: skip
   and reclaim); then Pass A, then Pass B.
   #706: a task that is still a CPU's published current is never reclaimed
   by Row S; it falls through to the Row Q admission gate (quarantine), and
   admission preserves its live scheduling label.  An AP-published
   non-RUNNING current is therefore quarantined, not laundered - the AP
   repairs its own cache on its next tick (INV-1a, scheduler.md) and the
   normal drain frees the task after it leaves; the bounded leak clears
   without a BSP-side write.
0c unpin_stale_exemptions(): the previous cycle's quarantine pins are rolled
   back BEFORE the drain (the drain rotates past pinned corpses forever).
1  canary check (nu region) + PTE-walk dump if corrupt
2  clear deferred-switch globals (load_rsp/load_cr3/next_task_id/save_rsp/nesting)
3  drain_zombie_list()
4  clear FPU owner, test-ctx dummy_save_rsp
5  scheduler_corruption_count → record_failure
6  ResourceTracker::check(baseline) then restore(baseline)
7  HHDM PD restore (only if hhdm_modified; guard pdpt[0]==0x5000; free split PT)
7b pin-holding capability registries: FrameUserMap/MmioUserMap/PagerRegistry
   snapshot_reset() — release registry pins BEFORE the PMM/MemPool rewind
   below (a post-rewind release over-releases → premature dispose of a
   slot-referenced cap; issue #320)
7c stored-claim registries (arch-neutral): derivation/VSpace/Carve/
   ForeignFrame/proc_tcb_caps plus the mem_pressure supervisor slot
   (supervisor_snapshot_reset, #640) — drop stored claims before any
   rewind so a live boot occupant can never fail-close a later test
8  PMM bitmap + owner + free count
9  PtPoolSnapshot restore
10 PMM::rebuild_free_list()
11 kernel PML4[0..255] restore
12 user page content restore
13 MemPool restore (data then meta)
14 Scheduler: restore_state → set_shell_task → set_ticks_for_test →
   restore_task_fields → repair_frozen_entries (validated, dual repair) →
   rebuild_all_tasks → restore_rqpod → rebuild_ready_queue →
   restore_percpu (pod whose current[c] is the LIVE registry value, read at
   publish time)
15 re-identify current task by RSP ownership (else set_current_index(0))
   [BSP last: the local truth is the live RSP, not the snapshot]
16 BufferPool restore
17 ResourceCounters restore
18 kernel-stack restore (skip THIS CPU's current AND every frozen remote
   current; fix live context.rsp to live RSP)
19 current-task state fix (force RUNNING; first switch AWAY, not TO) for the
   local current; frozen remote currents were already forced RUNNING and
   unqueued by the validated repair (INV-SMP-RESTORE-3)
20 conditional daemon restart: g_vfs_touched → reset_and_remount + tmpfs_reset_root
   + reload_daemon_tasks; else just rebuild_ready_queue
21 daemon restore_state (copy + clamp; zero the restart-policy masks and the
   per-entry restart claim word first; reconcile each active entry against the
   restored live task set: a dead/
   absent restored pid is cleared via set_pid_fn(0) then pid=0 and, under
   CONFIG_DAEMON_CRASH_RESTART, its restart-wanted bit is armed; every
   remaining active entry re-derives its proxy PID cell through set_pid_fn —
   the single writer. No TCB adoption/destruction, no log, no dmesg);
   vfsd/iocd PIDs; reset_scan_requested; TSS rsp0 fixup
22 refresh snapshot (post-reload recapture)
23 post-check canaries; quiesce_exit(); arch::sti()
```

**Task-field identity match at step 14 (#718).** `restore_task_fields`
matches each live TCB to its saved entry only by proven identity
(`magic + id + generation`); a matching index is never an identity
substitute and there is no positional or magic-skipping fallback. A
no-write validation pass over the whole task set must succeed (one saved
match per live task, every valid saved entry consumed once, harness live
RSP inside its own kernel stack or the boot stack) before any field or
`context` copy; `context` is copied only after that proof and the harness
live-`context.rsp` re-apply runs only on the matched harness entry. Any
violation emits a bounded `[SNAP-MATCH]` dump, latches
`snapshot_match_failure_count()` and fails closed (`panic`; the weak
`snapshot_match_fail_hook()` is the deterministic test seam). The legacy
`0xDD` bad-magic positional recovery is retired: pinned baseline TCBs, the
preserved pinned bitmap and the lockstep `all_tasks_`/`id_table_` restore
own that case.

**Issue #704 layers in the same order (binding):** L3/L4 quarantine right
after the PtPool restore and before the PMM free-list rebuild · L2 kslot
quarantine right after the kslot restore · L1 MemPool restore carries the
skip list · L0 re-admission after `rebuild_all_tasks` and re-detach/re-admit
around the recapture · the quarantine set is rolled back by the next
boundary's `unpin_stale_exemptions()` before the drain.

**Daemon reconcile at step 21 (issue #707).** The daemon table is restored
*after* the pool/registry rewind, so a restored pid can only name a
snapshot-era task or nothing. `daemon::restore_state()` therefore reconciles:
a dead/absent pid is cleared (proxy cell first, then the table) so the
supervisor re-spawns instead of an RPC talking to a corpse; a live pid (and
a restored pid 0 over post-snapshot cell residue) is re-published to the
proxy cell. Post-snapshot replacement tasks orphaned by the rewind are
disposed *pre-rewind* by the harness (step 7c block, #515) — the kernel
restore never adopts or frees them. I7 snapshot symmetry: the restart
masks are zeroed before the reconcile, which may arm only the entries it
cleared.

**Restart claim at step 21 (issue #719).** `restart_index()` guards
double-spawn between the tick poll and the supervisor with a per-entry RAII
claim word (`RestartClaim`, INV-S2). A claim is owned by an executing call
frame, so a bit set across `snapshot_restore()` belongs to a discarded
post-snapshot holder: the rewind discards its stack/TCB, its destructor can
never run, and the entry would stay claim-busy for the rest of the boot.
`restore_state()` therefore stores 0 to the claim word before the reconcile
(silent: no serial, no dmesg, inside the IF=0 quiesce window). No holder
exists in the restored world, so mutual exclusion is intact afterwards.
`capture_state()` deliberately does not clear it: capture does not discard
execution and a live holder continues after `quiesce_exit()`.

**SMP assumption (binding, #678).** The window stops AP dispatch only.
Pool/PMM/PML4-user byte safety additionally assumes the AP is
non-allocating at the test boundary (poll_ap_idle join discipline); an
AP-allocating test must join before returning or it voids this assumption.

## 3. ResourceTracker — Universal Leak Detector

- `ResourceCounters`: mempool per-pool, `pmm_pages_used`, tasks, bufpool
  entries, msg_queues, notifies, event_groups, drivers, pipe_buffers, vnodes,
  open_fds.
- `track_*_add`/`track_*_remove` called from the real allocators (PMM, MemPool,
  scheduler task add/remove, BufferPool, …).  Real counters under
  `CONFIG_DEBUG`; no-op stubs in release.
- **`check()` semantics:** `any_leak()` flags only **positive deltas**
  (current > baseline); on leak prints the live task list + per-field
  before/after rows + a 5-frame backtrace.
- **WARN vs FAIL:** `snapshot_restore` calls `check()` and **ignores the return
  value** — a leak delta is a **WARN-level diagnostic**, not a direct FAIL.
  Test FAIL comes from `JARVIS_ASSERT*` and the expect `FAILED:` count.
  **Declared bounded leak (issue #704):** a quarantined foreign task's block is
  a leak-not-UAF by design; it is WARN-only and reclaimed at the next boundary
  that observes it dead (`unpin_stale_exemptions`) — never double-counted.
  Counters are re-synced via `restore(baseline)` so the next test's delta is
  accurate.  (Leaks still bite indirectly: a leaked TCB can wedge the next test
  → watchdog/TIMEOUT.)

## 4. Registry / Class System

- `TestCase { suite, name, func, factory, flags }`; flags `TF_KERNEL=0`,
  `TF_RELEASE`, `TF_USER`, `TF_BENCH`.
- Macros: `JARVIS_TEST(name, "PRE:..|POST:..")`, `JARVIS_TEST_SUITE`,
  `JARVIS_ASSERT*`, `JARVIS_REGISTER_TEST`, `TEST_CLASS`+`REGISTER_CLASS`.
- `g_test_classes[]` maps a class name to a `run_*_group()` helper
  (one definition site per `register_*_tests()` call).  Fine-grained file
  classes plus 16 structural aggregates (issue #173: `core ipc capability
  proc_elf storage servers drivers hal smp smp_multicpu deadline ui
  logging_debug random bench testrunner`) plus `safe`; the obsolete `all` /
   `all-1` / `all-2` classes are removed, the scripted full run
   (`scripts/run_all_classes.sh`, one reboot per class) replaces them.
- `parse_test_config`: whitespace/`#`-separated class names; missing file →
  default `["safe"]`.
- Entry points: `run_filtered(flags, isolation)`, `run_all()` (no isolation),
  `run_safe()` (TF_RELEASE), `run_suite(name)`, `run_debug()`,
  `run_release()`.

## 5. Isolation Rules

- **No impersonation / fake ticks / direct `on_tick()`** — these bypass the ISR
  epilogue, strand context-switch globals, desync the ready queue, and force
  the snapshot to repair state the test never legitimately created.  The
  v0.3.10 SIMULATED→DRIVEN rework mandates real dispatched tasks (prio ≥ 11),
  real gates, real timer-based overruns.
- The **only** sanctioned impersonation surface is `create_test_task()`
  (registers a BLOCKED non-runnable TCB for pure field-math unit scenarios).
- **VFS fast-path:** touching VFS marks `g_vfs_touched` → restore pays the
  daemon-kill + ELF reload; otherwise daemons keep running and only the RQ is
  rebuilt.
- **Harness exemption (BUGS.md#021):** init (PID 1) is raised to priority 10
  for the suite (base 0 = background reaper).

### 5.1 Park-test seam (issue #578)
- The suite runs at `irq_guard_depth >= 1` everywhere, so the timed-park
  path is unreachable in-harness (only denied legs are covered). Tests that
  opt in with `TF_PARK_DEPTH0` run inside an armed `ParkSeamScope`.
- The seam is a **waiver, never a depth mutation**: no depth/owner/save
  slot is ever written. Waiver predicate (single definition,
  `kernel/test/park_seam.hpp::park_ctx_waivable`): `CONFIG_DEBUG` +
  armed on this CPU + suite active + live RUNNING non-idle task + marked
  member (`TCB::park_test_member`: harness + tasks created while armed) +
  depth exactly 1 + non-own owner + IF==1 + no held spinlock + not in a
  syscall-trap level. Any conjunct failing => fail-closed denial.
- Membership is creation-time state (`init_task_common`/clone/
  `spawn_thread`/elf finalize read the armed flag); the scope marks the
  harness on arm and unmarks everything on teardown. Snapshot restore
  rewinds the rest. `snapshot_restore` asserts seam-inactive (log-only,
  same shape as the IF=0 invariant). The seam's trap-level conjunct is
  owner-keyed (INV-NEST-3); the predicate form is unchanged.
- The depth-1 suite premise is **unchanged for every unflagged test**; gate
  bits 10 (`all_tasks().size() <= 1`) and 1 (`CONFIG_TICK_HZ == 0`) stay
  premise-pinning negatives (deviation recorded on #578, OQ2).
- OQ1 closed (#583): `resched_park_gate_base()` bit 4 now applies the
  production IF==1 carve-out via the shared predicate
  `arch::isr_context_park_denied(entry_if)` — stale rv64 nesting denies
  only while IF==0, in parity with the lock-park gate. The seam's
  `!waived` conjunct on bit 4 is retained as redundant (the waiver
  requires IF==1, which already clears the predicate). #589 closure
  state: the rv64 baseline is normalized at kernel handover (one BOOT_ONLY
  write plus a read-only `[NEST]` tripwire); the carve-out is retained as
  fail-safe defense-in-depth — redundant, not dead.

### 5.2 Direct-switch seam (issue #556)

- The suite runs at `irq_guard_depth >= 1` everywhere, so the
  direct-switch fast path (`try_direct_switch` depth conjunct) is
  unreachable in-harness (only the refused legs are covered). Tests that
  opt in with `TF_DIRECT_DEPTH0` run inside an armed `DirectSeamScope`.
- `refused_isr` oracle meaning (#645): it counts shared-predicate denials
  only (`arch::isr_context_park_denied`) — a hardware ISR, a nested ISR
  inside a syscall trap, or stale nesting/trap-slot state with IF==0. An
  own syscall-trap level is now admitted (it does not increment the
  oracle). This does not change the suite depth premise above nor the
  waiver contract: the waiver still requires depth exactly 1, a non-own
  owner and "not in a syscall-trap level".
- Same waiver-not-mutation contract as §5.1. Waiver predicate (single
  definition, `kernel/test/park_seam.hpp::direct_switch_ctx_waivable`):
  `CONFIG_DEBUG` + armed on this CPU + suite active + live non-idle task
  + marked member + depth exactly 1 + non-own owner + no held spinlock +
  not in a syscall-trap level. Two deliberate deviations from the park
  predicate: no `IF==1` (the direct switch never enables interrupts and
  never `hlt`s, so the IF-based "no live guard" proof is not the relevant
  one — the owner-token mismatch is) and no RUNNING requirement (the
  direct-switch caller parks BLOCKED+dequeued by construction).
- Membership is creation-time state (same four sites as §5.1 read the
  armed flag through `seam_mark_on_create()`); scopes may nest (park
  outer, direct inner); `snapshot_restore` asserts seam-inactive
  (log-only). Release inertness identical to §5.1.
- Task context reads its own parked-frame count after the #678
  per-task rebase (0 if never suspended in a trap; rv64/x86_64), so the
  direct-switch ISR conjunct needs no seam waiver; §5.2 constraints
  unchanged.
- Tripwire scope (issue #556 F4): the `ds_unexpected_unmarked_` counter is
  PARK-window-scoped by design — it counts only while a park window is open
  on the CPU (`park_ctx_window_open()`), so it is inert in a
  direct-seam-only flow. The structural guarantee is the
  `tcb.park_test_member` conjunct in `direct_switch_ctx_waivable()`
  (`park_seam.hpp`): an unmarked caller can never take the waiver, so the
  bench bar `unmarked_total_delta == 0` reads as no arm by an unmarked task
  under an open park window, with no waiver carried by one.

## 6. Watchdog & QEMU Verdict

- `watchdog_arm(ms, name)`: TSC deadline + PIT channel-0 elapsed baseline +
  PIT channel-1 one-shot (~55 ms) + current task id + name.  Default
  **30 000 ms/test**.
- `watchdog_check_inline()`: on expiry with matching task → `[WATCHDOG]` block
  + `qemu_debug_exit(1)`.
- **QEMU exit:** `shutdown_kernel(result)` — drain serial TX FIFO, `outw`
  ACPI/shutdown ports, `qemu_debug_exit(result)`, keyboard reset, `hlt`.
- **Host verdict** (`tools/run-test.exp`): PASS iff `PLANNED==EXECUTED &&
  FAILED==0`; expected-panic patterns → PASS; unexpected `KERNEL PANIC:` → FAIL;
  timeout (table-driven: `tools/test-policy.tsv`, default 120 s, heavy
  aggregates 250 s, riscv64 400 s; outer 600 s / 1200 s riscv64) → TIMEOUT;
  eof → QEMU_EXIT; host stall-watchdog 220s of no serial growth → pkill.
  Guest serial/verdict output is file-backed into `serial.log` on all arches
  (x86_64 debugcon/COM1; off-x86 `-serial file:serial.log -monitor none`, no
  stdio mux); `recover_summary_from_serial` applies to all arches.  On a
  stall trip the watchdog matches `qemu-system*` tag-anchored argv
  (`[ -]name[ =]jarvis-<tag>` with trailing delimiter, no `nexios-rtos`
  requirement), reads `/proc/<pid>/cmdline` (ps fallback), kills only the
  matched QEMU PID(s), and logs `pid=<n>|none|error=<e>` on the
  `[HOST-WATCHDOG]` line.  `/proc/<pid>/cmdline` (or ps) is read, but only
  processes whose argv[0] basename starts with `qemu-system` qualify, so
  `expect` and the `qemu-file-log.sh` wrapper (whose argv embeds the QEMU
  command line) are never signalled.  `tools/qemu-file-log.sh` runs QEMU in its own
  session via `setsid` when available, so the guarded isolated-pgid fallback
  (`pgid==pid>1 && pgid!=runner pgid`) never targets expect's session;
  expect survives QEMU death, hits its eof arm and writes `RESULT:
  QEMU_EXIT` (a `stall_signatures` token), so stall-retry classification is
  unchanged and a trip ends the attempt in ~220s (+2 s grace), not the outer
  timeout.
  Zero-test registry with `expected_empty=1` → `RESULT: NONE
  (NO_TESTS_REGISTERED)` decided on sight (no retry; row
  `STATUS: NO_TESTS_REGISTERED`, verdict OK) — accepted only when the log
  carries the registry-empty string and no panic signature
  (issue #663); `run-test.exp` argv is `<timeout> <verdict> <serial>
  <empty_ok> <spawn…>`. Every `run_all_classes.sh` log probe is `grep -a`
  and the pump emits replacement-decoded text on stdout while the file
  backend keeps raw serial bytes.

## 7. Invariants (binding)

| # | Invariant |
|---|---|
| Priority | higher numeric = higher priority; idle 0, harness 10, daemons 20, deadline-mon 127 |
| INV-1..7 | scheduler invariants (see `specs/scheduler.md`) |
| D5/D6 | magic stays TCB_MAGIC until unlink; 0xDD poison only by MemPool::free; canonical termination sequence |
| RQ | a current task must never be queued |
| SMP-RESTORE-1 | window-consistent freeze: `quiesce_enter()` → `freeze_remote_currents()` adjacent; frozen set = class A (registry currents) ∪ class B (RUNNING / idle / AP-queued), sampled inside the window, never re-read from the registry (#678) |
| SMP-RESTORE-2 | no live-frame rewind: no restore write touches a frozen task's kernel-stack bytes, `TaskContext` or `isr_depth_save` |
| SMP-RESTORE-3 | every validated class-A frozen task leaves the restore `RUNNING` and unqueued (`in_ready_queue_`/`in_edf_queue_` false) so `rebuild_ready_queue()` cannot enqueue it |
| SMP-RESTORE-3b | class B is read-only for *scheduling* state (it keeps the restored state and stays dispatchable); its context is still repaired (INV-3c) |
| SMP-RESTORE-3c | the context repair (freeze-time `TaskContext` + `isr_depth_save`) applies to EVERY frozen entry — a stack-only skip would pair a live stack with a snapshot rsp |
| SMP-RESTORE-4 | single publish: pod built from the snapshot, every AP `current` overwritten with the LIVE registry value read before the write; BSP RSP-match last |
| SMP-RESTORE-5 | the restore leaves no restore-sourced deferred-switch arm (construction property; see note) |
| SMP-RESTORE-6 | BSP-only writes, no AP-dependent wait; all cross-CPU writes are validated publishes or quiesce atoms |
| SMP-RESTORE-7 | validated mutation: every write to a frozen task (A/B repair, class C, stack-loop belt) is gated by `magic == TCB_MAGIC && find_task(id) == t`; on failure zero mutations |
| SMP-RESTORE-8 | freeze-instant completeness: at the freeze no task is executing outside A ∪ B (a pre-commit incoming is not yet executing; the arm is not actionable until the commit) |
| SMP-RESTORE-9 | post-freeze coverage: a completion after the freeze is detected by class C and the stack-loop belt; RESIDUAL: a completion landing inside one entry's belt-check→memcpy interval is not covered |
| SMP-Q-1 | ownership: the restore may rewind bytes, free-list entries, PTEs or frames ONLY for tasks in the captured snapshot task array (#704) |
| SMP-Q-2 | layer completeness: every quarantined task has all four layers exempted in the same restore, or the shape fails closed at freeze; apply failure is an ENSURE-class panic, never log-and-continue |
| SMP-Q-3 | skipped block state: `!freed ∧ pinned ∧ off-free-list` (clear freed before set pin) |
| SMP-Q-4 | `pin_block()`'s VULN-008 gate is untouched; the exemption uses `pin_block_exempt_locked()` only |
| SMP-Q-5 | the exemption never persists: roll-back, re-derived per cycle, never captured (recapture threads the skip list) |
| SMP-Q-6 | no stale exemption: each installer overwrites its state from the immutable snapshot first |
| SMP-Q-7 | registry coherence: admitted task has valid pri links, cleared runq/edf links, its LIVE scheduling label preserved (RUNNING stays RUNNING; READY/BLOCKED/TERMINATED are never laundered to RUNNING, #706 INV-1b; other labels fail closed), id-table member, below next_task_id_ |
| SMP-Q-8 | accounting: no tracker mutation on the exempt path; the bounded leak is WARN-only, never double-counted |
| SMP-Q-9 | no AP-dependent wait; all_tasks_/id_table_ surgery happens in the BSP IF=0 quiesce window under the healthy-suite premise |
| SMP-Q-10 | stack-loop byte safety: skip any saved kstack VA inside a quarantined task's slot range (frame reuse) |
| SMP-Q-11 | no snapshot layout change: all quarantine state lives in harness .bss |
| SMP-Q-12 | every gate runs before any restore step; an unquarantinable shape panics with the gate named |
| SMP-Q-13 | recapture exclusion: no capture entry point runs between detach and re-admit |
| SMP-Q-14 | capture aliasing: `capture_pool_meta` copies a skipped block's bits from the destination `out` (baseline by induction), never from the live pool, and never drops the copy |
| SMP-Q-15 | state-class stability: a previously quarantined task leaving the RUNNING class fails closed (row P), never a silent rewind |
| SMP-Q-16 | dead-block reclaim: `unpin_stale_exemptions()` runs before the drain; no live foreign block is ever unpinned; no build may exist with pins and no unpin path |
| SMP-Q-17 | single-CPU honesty: no unconditional no-op claim - the foreign set is empty, the mechanism is a behavioural no-op |
| Snapshot | rebuild_ready_queue heals all ready-queue desyncs |
| H2 | deferred-switch race — RESOLVED 2026-08-13/15 (see `specs/ipc.md`) |

Notes: *quiesce != AP parked; the window is a dispatch-only skip* (#678).
*INV-SMP-RESTORE-5 is a construction property; its probe is CONFIG_DEBUG-only
and log-only — release has no enforcement point (R5).*
*The frozen set is a SUPERSET of the registry currents: `cpu_ctx(c).current` is
not the live truth (the apply-side RSP swap precedes the publish,
`isr_stubs.asm` `mov rsp,[load_rsp_from]` vs the `scheduler_on_context_switch`
publish), so a registry-only freeze is a defect — see INV-8.*
*Every frozen entry is context-repaired (INV-3c): skipping only the stack
rewind would leave a live stack paired with a snapshot rsp.*
*The publish carries the LIVE per-CPU current (never the snapshot's or the
freeze-time value); class C + the stack-loop belt cover post-freeze
completions (INV-9, residual stated).*

## 8. Per-arch gate matrix (issue #357)

Authoritative in-repo copy of the v0.5.5 per-arch gates; the Meson flow
owns the lists (`tools/meson/list_tests.py`: per-arch class tuples),
`scripts/run_all_classes.sh` consumes them via `NEXIOS_TEST_CLASSES`.
Per-class rows in `src/kernel/test/<prefix>-testhistory.txt` are canonical
(last 5 rows per exact class; prefix = class up to first `_`/`-`); no
SUMMARY line is stored in history files (the runner prints the tally to
stdout only). Counts are measured, never hand-summed.

### Test taxonomy (4 buckets)

Every class falls in exactly one bucket. `arch_scope` in
`tools/test-policy.tsv` is the execution gate; `scope_cause` records WHY
(printed by `run_all_classes.sh` as `HOLE` vs `UNSUPPORTED`):

- **common** — tests basic Nexios functionality; implementations may differ
  per arch (asm/ISR trampolines, MMIO maps) but the behavior is
  arch-independent. Runs everywhere listed. This is the vast majority.
- **unsupported** — the arch genuinely lacks the function; permanent.
  Current roster: `ahci_live` (no Q35/ICH9 off-x86; pendant: virtio-blk via
  `storage`), `iommu_live` (no VT-d off-x86; pendant: SMMUv3 pending #168).
- **hole** — should run on the arch but can't yet (functionality or test
  bodies missing); each names its work item. Current roster: `smp`,
  `smp_multicpu` on aarch64+riscv64 (PSCI/HSM bodies missing, #525).
  In-scope-but-red classes (aarch64 `core_sched` STALL, `core_memory`
  PANIC, `capability` STALL, `deadline` PANIC, `bench` fails) are holes of
  the same kind — visible as FAILs, owned by QE/arch issues.
- **special-arch** — one arch only, by design; enforced by list membership
  (`list_tests.py`), not scope. Current roster: `arch_riscv64` (rv64-only);
  `process_pml4_clone` stays x86-only (empty class stalls off-x86).

Note (2×3 gate + union resolution): `run_all_classes.sh` now resolves
generic-26 + arch extras minus scopes (x86_64 26, aarch64 28, riscv64
35). The Green column below remains the measured-evidence set; delta
classes run as evidence-gathering — a 0/0 row proves link+boot only, a
FAIL is a work item, neither is a pass claim.

### Debug full gate (`bash scripts/run_all_classes.sh <arch> debug`)

| Arch | Runs | Green (FAILED: 0) | Excluded (with evidence) |
|---|---|---|---|
| x86_64 | 26 | all (incl. smp, ahci_live, iommu_live) | — |
| aarch64 | 21 + testrunner | core_basic, core_sync, core_task, core_syscall, core_tracing, ipc, hal (76), logging_debug, random, task_tcb_log, storage (167), drivers (62), ui (78), servers (66), task_fpu (5), configuration_build (8), task_core (4), process_lifecycle (12), shell_interaction (20), cap_irq (11), cap_irq_notify (6) | core_sched STALL, core_memory PANIC (+ stash-proven pre-existing zero-S-line stall, QE #352), capability STALL, proc_elf partial, deadline PANIC, bench 27/1, smp*/ahci/iommu x86-only, process_pml4_clone x86-only (empty class stalls off-x86) |
| riscv64 | 19 | arch_riscv64 (known-red: 5 QE fixtures + #387), scheduler_zombie, configuration_build (8), memory_vmm (11), memory_page_tables, timing_core, hal_timer, irq_early_std, storage (167), drivers (62), ui (78), servers (66), task_fpu (5), shell_interaction (20), cap_irq (11), cap_irq_notify (6), task_core (4), process_lifecycle (12), hal (78) | proc_elf partial, selftest reds, process_pml4_clone x86-only, core_memory pre-existing stall (same signature as aarch64, QE #352) |

A class enters the green set only with a measured `FAILED: 0` row;
exclusion cites the red row + issue. No blind wiring.
Gate parity landed 2026-10-22 (issue #357 Slice D): aarch64 11→21,
riscv64 8→19 classes, every newly-wired class re-run green on `main`
(counts: task_fpu {0,5,5}, configuration_build {10,8,8}, task_core
{7,4,4}, process_lifecycle {16,12,12}, shell_interaction {20,20,20},
cap_irq {12,11,11}, cap_irq_notify {7,6,6}, drivers {107,62,62},
ui {78,78,78}, servers {66,66,66}, storage {167,167,167}, hal
{—,76,78}). #392 (procfs) and #391 (DMA timing) closed as blockers.

### Release gate

| Arch | Artifact | List |
|---|---|---|
| x86_64 | release ISO from a `-Dbuildtype=release` builddir (`meson compile iso-image -C build/meson-x86_64-release`) | measured 24-class TF_RELEASE set |
| aarch64 | `bash scripts/run_all_classes.sh aarch64 release` = `core_basic storage ui`; release ELF at the builddir root | Measured 2026-10-22: core_basic 17/17, storage 40/40, ui 19/19; H6-release `version` E2E SMOKE: PASS (`Type: release`, shell-smoke.exp unmodified) |
| riscv64 | `bash scripts/run_all_classes.sh riscv64 release` = `storage ui`; release BIN at the builddir root | Measured 2026-10-22: storage 40/40, ui 19/19; H6-release `version` E2E SMOKE: PASS (`Type: release`, shell-smoke.exp unmodified) |

Release stays x86_64-only for the UEFI ISO (an x86 boot concept); off-x86
release boots the kernel ELF/BIN directly via `-kernel`.
Stale baked configs fail loud (`meson configure -Dtest_class=<list>` is
re-asserted before every QEMU boot; never boot the wrong suite).

### Selftest gate (`python3 tools/meson/qemu_test.py --arch <arch> --build <build> --class selftest`)

x86_64 → `safe` class. aarch64/riscv64 → multi-class boot from
`SELFTEST_CLASSES_<arch>` (whitespace-separated `test-config.txt`):
aarch64 `arch_aarch64 configuration_build hal hal_timer
irq_early_std memory_page_tables memory_vmm timing_core`; riscv64
`configuration_build hal_timer irq_early_std memory_page_tables
memory_vmm timing_core scheduler_zombie`.

Release selftest off-x86 fails loud by design: every selftest-listed
class measured PLANNED:0 in release mode on 2026-10-22 (no TF_RELEASE
tests), so `qemu_test.py --arch <arch> --build release --class selftest` errors instead of
printing a vacuous 0/0 PASS — use `bash scripts/run_all_classes.sh <arch> release`.
