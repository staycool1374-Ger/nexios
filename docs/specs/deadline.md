# Deadline Detection & Deadline-Monitor Specification

**Semantics:** binding contract for deadline tracking, miss detection, the
deadline-monitor task, WCET overrun detection, and the configurable miss
actions.  Synthesis of the deadline subsystem in `scheduler.cpp`/`task.cpp`,
the deadline test classes, and the resolved dangling-monitor bug.

```
          ┌──────────────┐   ┌─────────────────────────────────────┐
          │  APIC timer  │──▶│ Scheduler::on_tick() (timer ISR,     │
          └──────────────┘   │  scheduler_lock_ via try_lock)       │
                             └───────────────┬─────────────────────┘
                      ┌──────────────────────┼──────────────────────┐
                      │ CONFIG_DEADLINE_     │                      │
                      │ MONITOR_TASK==1      │ ==0 (inline)         │
                      ▼                      ▼                      ▼
             s_scan_requested_=1     trigger_deadline_     deadline_list_.pop_
             (atomic) + wake        monitor_scan() (tests, earliest_if_expired()
             monitor (magic-checked) direct scan)          loop
                      ▼                                     │
             ┌──────────────────────┐                       │
             │ [deadline-mon] task  │ prio 127, NO_PERIOD,  │
             │ monitor_task_entry() │ BLOCKED by default    │
             └──────────┬───────────┘                       │
                        ▼                                   │
             ┌──────────────────────────┐◀──────────────────┘
             │ Scheduler::scan_        │ holds scheduler_lock_, walks all_tasks_
             │ deadlines()             │ predicate: period>0 && dl!=0 && !missed
             └──────────┬───────────────┘              && ticks > deadline_ticks
                        ▼
             capture SS state; missed=true; count++
             deadline_miss_handler(task, now-dl)
             re-arm: deadline_ticks += period_ticks; missed=false
                        │ CONFIG_DEADLINE_ACTION
        ┌───────┬───────┼────────┬────────────┐
        ▼       ▼       ▼        ▼            ▼
   0 LOG_ONLY 1 PANIC 2 DEMOTE 3 KILL      4 NOTIFY_MONITOR
   (log)     (panic)  (prio>>=1+ (TERMINATED (SIGUSR1)
                       move_prio) +defer_kill)
```

## 1. Deadline Model (TCB fields)

| Field | Semantics |
|---|---|
| `period_ticks` | release period; `0` = aperiodic (untracked) |
| `deadline_ticks` | **absolute** deadline tick (init `ticks()+period_ticks`) |
| `deadline_missed` | per-period latch (cleared on re-arm; not a stable signal) |
| `deadline_miss_count` | monotonic miss counter (stable assertion target) |
| `executed_ticks` | ++ per tick while RUNNING/READY |
| `remaining_ticks` | per-period budget; reloaded to `period_ticks` at 0 (I-1) |
| `wcet_ticks` | static WCET config (`0` = implicit 100% load) |
| `wcet_overrun_fired` | one-shot latch per period |
| `ss_state_on_deadline_miss` / `ss_budget_on_deadline_miss` | SS snapshot captured at miss |

**Detection predicate (MC/DC):** a miss fires iff `period_ticks > 0`
`&& deadline_ticks != 0 && !deadline_missed && ticks() > deadline_ticks`
(strictly past — future deadlines never fire, I-3).

## 2. `scan_deadlines()` (scheduler.cpp)

- Runs **in task context** by the monitor task, or directly by tests via
  `trigger_deadline_monitor_scan()`.  (`CONFIG_DEADLINE_MONITOR_TASK=0` uses an
  inline `deadline_list_.pop_earliest_if_expired()` loop in `on_tick`.)
- Walks **`all_tasks_`, not `deadline_list_`** (a deadline can be reconfigured
  after `add_task()`; the list is the O(1) scan path, not the authority).
- On miss: capture SS context → `missed=true; count++` → `deadline_miss_handler`
  → **re-arm** `deadline_ticks += period_ticks; missed=false;
  wcet_overrun_fired=false` (exactly one handler call per period, I-2).
- Integrity: `__atomic_fetch_add(&deadline_detection_integrity,1)` after every
  completed scan (I-7); tests assert it advances by exactly 1.
- Locking: holds `scheduler_lock_` for the whole scan (task-context only — this
  is why a monitor task exists rather than scanning in the ISR).

## 3. `deadline_miss_handler()` — configurable action

| Action | Behavior |
|---|---|
| `0 LOG_ONLY` (default) | `[DMD]` log; optionally "budget exhausted" if captured SS state == EXHAUSTED |
| `1 PANIC` | kernel halt |
| `2 DEMOTE` | `priority >>= 1` (floor 1) + `move_priority` via `effective_priority()` (INV-6) |
| `3 KILL` | TERMINATED + `defer_kill` (reclaimed by `process_deferred_kills`) |
| `4 NOTIFY_MONITOR` | SIGUSR1 to `CONFIG_DEADLINE_MONITOR_PID` / test override |

## 4. The Deadline-Monitor Task

- **Creation:** `Scheduler::init()` → `ensure_monitor()` — spawns
  `monitor_task_entry` at **priority 127**, NO_PERIOD; stores `s_monitor_task_`;
  immediately BLOCKED + dequeued under `scheduler_lock_`.
- **Loop:** `dequeue_ready(me); state=BLOCKED; reschedule();` then if
  `s_scan_requested_` exchange → `scan_deadlines()`.
- **Wake:** `on_tick` (when `!is_test_active()`): `s_scan_requested_=1`, then
  `READY + enqueue_ready` — **gated on `magic == TCB_MAGIC`**.
- **Dangling-pointer hazard (RESOLVED):** `reboot_from_table()` kills every
  non-idle/non-current task — including the monitor (not in `g_task_defs`) — so
  `s_monitor_task_` would dangle into a freed/reused MemPool block.  Four
  load-bearing fixes:
  1. `cleanup()` clears the pointer (`reset_monitor_task()`) when the monitor's
     TCB is freed (task.cpp).
  2. `on_tick` wake re-validates `magic` before writing state/enqueue.
  3. `trigger_deadline_monitor_scan()` calls `scan_deadlines()` synchronously
     (the block/wake handshake can strand the monitor READY-but-not-in-runq
     under deferred-switch + snapshot, so tests never rely on it).
  4. `snapshot_restore` resets `s_scan_requested_`; `reload_daemon_tasks` skips
     the live monitor; `ensure_monitor()` re-spawns on the next valid path.

## 5. WCET Overrun Detection

```
on_tick: if (wcet_ticks > 0 && !wcet_overrun_fired && executed_ticks > wcet_ticks) {
             wcet_overrun_fired = true;
             wcet_overrun_handler(task, executed_ticks - wcet_ticks);   // weak, LOG_ONLY
         }
```
Distinct from deadline miss: a blocked task past its real deadline fires the
**deadline** handler but **not** the WCET handler (`DeadlineMissWithinWcet`).

## 6. Invariants (binding)

| # | Invariant |
|---|---|
| I-1 | `remaining_ticks` reloads to `period_ticks` exactly once per period at 0 (`timer_period_reload`) |
| I-2 | One handler invocation per period: re-arm after each miss (`DeadlineRearmOnPeriodRollover`, `timer_deadline_miss_only_once`) |
| I-3 | Strict expiry: `now > deadline_ticks`; future deadlines never fire (`timer_deadline_miss_skips_future`) |
| I-4 | Untracked exclusion: `period_ticks==0` or `deadline_ticks==0` never scanned (`timer_deadline_miss_skips_zero`) |
| I-5 | TERMINATED tasks skipped by the scan |
| I-6 | DEMOTE floor at priority 1; every change re-bucketed via `move_priority` |
| I-7 | Scan integrity counter advances exactly 1 per completed scan |
| I-8 | **Liu-Leyland is enforced at create** (issue #20): `add_task_err()`
  runs WCET-validity + LUB admission BEFORE any table/queue/tracker
  mutation and returns `SCHED_ERR_WCET_INVALID` /
  `SCHED_ERR_ADMISSION_DENIED` fail-closed (zero side effects; the caller
  retries later = defer, or frees the TCB = reject).  Scope: periodic
  non-exempt tasks only (idle, corrupt-magic, edf-exempt, aperiodic /
  NO_PERIOD, zero-deadline excluded).  The void `add_task()` is
  fixtures-only (issue #636): no production caller remains (shell,
  irq-thread, boot-table, elf-loader, monitor, daemon paths migrated to
  `add_task_err()`), enforced by the `admission_path` style gate; gate
  math, numerator and exemption order unchanged.  Wakeups of admitted
  tasks (`set_task_ready`) are never re-gated — the per-tick O(n_tasks)
  scan cost stays bounded.
  Issue #22 addendum: DEFERRABLE/BACKGROUND server budgets plug into the
  numerator identically (`max_budget()==C`, mode-agnostic helper
  `server_budget_for_admission`); exemption-before-WCET and
  boot/wakeup-never-gated are unchanged.  BACKGROUND tasks additionally
  never enter EDF dispatch (idle-time only); per-mode interference and
  starvation contracts are specified in sporadic_server.hpp.
  Issue #23 addendum: partitioned EDF — the gate is evaluated per CPU
  over tasks with `queue_target(t) == cpu`
  (`admission_check_cpu_locked`); the legacy global entry delegates
  keyed on the candidate's own target.  Affinity moves probe the
  destination partition before mutation (`set_affinity_err`,
  fail-closed); the balancer probes before each move (its candidates
  are non-RT/exempt today, so the probe is an invariant point for
  future RT migration and #167 pinning).
  Issue #24 addendum: boot-time + test-class verification closes the
  §5 WCET-overrun / oom-rt §5 verification gap without changing gate
  semantics — `admission_boot_selftest()` (CONFIG_ADMISSION_SELFTEST,
  after Scheduler::init) pins admit-math/WCET/budget/miss-action-range
  through read-only probes (zero alloc, zero table mutation), and the
  `sched_admission_verify` class covers the end-to-end journeys.
  Issue #312 addendum (**fork inheritance rule, no gate change**): a child
  forked from a **user** parent (`parent->is_user_`) is aperiodic
  (`period_ticks=0`, `deadline_ticks=0`, `remaining_ticks=0`
  in `TaskControlBlock::clone`) and therefore admission-exempt (I-4) — a
  runelf-launched user process must be able to spawn children (otherwise
  the parent's own implicit-100 % periodic window makes
  `1.0 + 1.0 = 2.0 > bound(2)=0.828`).  A child forked from a **kernel**
  parent inherits the parent's periodic window exactly as before, so the
  `admission_fork_denied_no_leak` overfull-fork contract is preserved. |
| I-9 | Monitor `dequeue+BLOCKED` and on_tick `READY+enqueue_ready` are mutually exclusive under `scheduler_lock_` (no INV-5 violation) |
| I-10 | No dangling monitor pointer (cleanup clear + magic check + direct-scan test hook) |

## 7. Gaps / Non-Goals

- **`deadline_rush` is NOT implemented** — deadline-awareness is **post-facto
detection only**; there is no deadline-aware *pre-emptive* scheduling
(rush-preemption design retained as `specs/rms-rework.md` Phase 4, deferred).
- **SS exhaustion as deadline** (`CONFIG_SPORADIC_SERVER_EXHAUSTION_IS_DEADLINE`)
  is off by default.
- **`CONFIG_DEBUG_IPC_SCHED`** (`ipc_sched_trace.hpp`) must be **undefined** for
  release gates: the `[TICK]`/`[SW]`/`[APPLY]`/`[RMS]` traces perturb
  timing-sensitive tests.
- **TCG wall-time truth (issue #359, decided DOCUMENT, 2026-10-18):**
  no in-guest wall reference finer than the 1 s RTC exists, and the TCG
  TSC rate is workload-dependent (PIO exits retard it, pause-spins yield
  the vCPU), so no boot-time scalar can be wall-true for all regimes —
  and a tick-servo would chase the wrong target (ticks and ns run in
  *divergent* virtual clock domains: periodic-APIC bus vs PIT-calibrated
  TSC). APIC-bus circularity reviewed: TSC calibrates via PIT before any
  APIC use and the TSC-deadline path never touches `bus_freq_hz_`
  (correct order, no code). Tick-0.8x verdict: TCG-wide virtual-time
  dilation + workload-dependent TSC rate, not a kernel miscalibration
  (bus≈TSC≈666–672 MHz intra-evening; wider variance across days/loads).
  CPUID 0x15/0x16 dropped: absent-or-static under TCG, cannot track a
  dynamic rate. Consequences: `hrt_wall_accuracy_bound` warn-skips on
  hypervisor; `OVERALL_CAP_S` stays 3600; suite summaries carry
  `TSC_CYCLES` (rewind-proof, unlike snapshot-rewound `ticks_`) for
   host-side guest-vs-wall analysis. Accuracy gate is KVM/HW.
- **Per-arch verdict (issue #384, 2026-10-19):** aarch64 (`cntpct_el0`
  @ 62.5 MHz) and riscv64 (`rdtime` @ 10 MHz) reproduce the TCG
  unenforceability (`hrt_wall_accuracy_bound` +28%/+27.6% over the
  ±25% band where x86 warn-skips); no CPUID hypervisor-bit
  equivalent exists off-x86 (QE: per-arch skip design on `testbed`).
  No kernel timer stubs on any arch (`calibrate`/`raw_counter`/
  `rdtsc`/oneshot all real; riscv64 `remaining_ns()` hard-0 is an
  S-mode hardware constraint, documented as specified behavior).
  Bare metal is the only wall-accuracy gate on all arches, no TCG
  accuracy enforcement anywhere. `timing_core` off-x86 is blocked
  by the #356 task-spawn fault (ELR/sepc=0 at first test-task
  spawn, daemons degraded).
- **HRT cycle-cap platform relativity (issue #652):** `k_pathological_cap`
  (20M, `test_scheduler_hrt.cpp:58` / `test_stress_hrt.cpp:63`) is
  cycle-domain, calibrated at ~362 MHz TCG ("10 ms tick = 3.6M cycles",
  `test_stress_hrt.cpp:54-60`) — so 20M is ~55 ms there but ~6.7 ms on a
  ~3 GHz host TSC, and a 194M stress max (~65 ms) sits below the intended
  wall threshold while tripping the cycle bound. A p100 over 500 samples
  is not wall-bounded under virtualization; the leg is a wedge detector
  (class timeout + `deadline_recovery` remain), so it is exempted on
  hardware-virtualized (KVM) guests with the max still printed, while the
  relative (avg/p95/nz/fail) legs stay strict on every platform. See
  #319 (warn-skip precedent), #384 (virtualized wall gates nothing), and
  the measured tail-budget follow-up (telemetry `g_stress_over_cap`,
  threshold from N>=6 station runs).
