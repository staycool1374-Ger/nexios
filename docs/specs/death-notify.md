# Asynchronous Task-Death Notification — Crash Supervisor (issue #105 Part B)

## Purpose

Let a user-space supervisor detect when a server task dies (clean exit or
crash), learn *which* task died and *why*, reclaim the dead task's leaked
capabilities, and restart the failed server.  This is the kernel-side death
notification mechanism behind the "Crash Supervisor" fault-isolation story of
issue #105; the External Pager protocol (issue #105 Part A) is explicitly out
of scope and deferred to a separate design paper.

## Motivation & Non-Goals

- **Motivation:** the existing `daemon_mgr` restart is kernel-internal and only
  covers the two system daemons.  User-space supervisors need the same
  catch-crash / reclaim / restart loop for arbitrary servers.
- **Non-goals:** no external pager (#105 Part A), no `daemon_mgr` change, no
  signal-handler semantics change, no change to the #106 shared-memory ring
  itself (this mechanism is the *wakeup trigger* that pairs with it).

## Syscall ABI

Numbers 66–68 (all NON-FAST — they take the registry lock and DEATH_RECV writes
user memory; see syscall-fastpath.md §4 discipline).

| Syscall | arg0 | arg1 | Return |
|---|---|---|---|
| `SYS_DEATH_WATCH` (66) | watched pid | supervisor pid (0 = caller) | 0 on success, -1 on invalid pair / not authorized / registry full |
| `SYS_DEATH_RECV` (67) | `DeathRecord*` out | — | 1 (record copied), 0 (none pending, never blocks), -1 (bad pointer) |
| `SYS_DEATH_UNWATCH` (68) | watched pid | — | 0 |

### `DeathRecord` layout

```c
struct DeathRecord {
    uint64_t dead_id;    // task that died
    uint64_t dead_gen;   // TCB generation at death (recycled-id guard)
    uint64_t exit_code;  // exit code, or sign-extended signal on crash
    uint64_t flags;      // DEATH_FLAG_SIGNAL = 1 on abnormal (crash) death
    uint64_t cause;      // DeathCause: None/Exit/Fault/Kill/Watchdog/Admin/Teardown
    uint64_t die_tick;   // Timer::ticks() at the latch
};
```

`DEATH_FLAG_SIGNAL` is set when `exit_code` has its high bit set — the kernel's
convention for signal-terminated tasks (e.g. `-SIGSEGV`).  The supervisor
distinguishes "clean server exit" from "crashed" without parsing process
semantics.

## Registry Semantics (`ipc/death_notify.{hpp,cpp}`)

- Static bounded table, `CONFIG_CAP_MAX_DEATH_WATCHES` (32) slots — no dynamic
  allocation on RT paths (CODING_STYLE §4).  Registration **fails closed** when
  full.
- Slot lifecycle: `ACTIVE` (watch installed) → `PENDING` (watched task died,
  record latched) → `FREE` (supervisor consumed via recv, or drain freed it).
- **Exactly-once:** records latch at the terminate funnel
  (`Scheduler::latch_task_death`, first writer wins via the ACTIVE→PENDING
  slot transition) with `complete_teardown` as the backstop for
  destroy-driven and reaper-driven deaths.  A task that dies through
  self-exit, signal-death, fault kill, watchdog, or daemon teardown
  produces exactly one record; repeated `drain_zombie_list()` cannot
  duplicate it.  The daemon PID cell is cleared at the same funnel
  (`daemon::notify_death`, idempotent), so the supervisor never rots on a
  stale PID (#516). The clear is a causality contract — it happens inside
  the kill call, on the same slice, with IRQs masked by the funnel's
  guard — not a tick-delta contract: no test may gate this funnel on a
  `Timer::ticks()` delta. TCG wall accuracy gates nothing (#384/#319);
  the serial death-notice cost inside the window differs by arch (rv64 =
  one SBI ecall per char), so a wall bound is structurally unhittable
- **Latch-before-removal (issue #665, INV-665-1):** the latch is globally
  visible BEFORE the dying TCB becomes unresolvable via `find_task` (i.e.
  before `id_table_remove`).  Latch runs under `scheduler_lock_`
  (leaf-only, no readiness change); delivery (supervisor pokes + waiter
  wake) runs after the id-table removal with no scheduler lock held.
  The fused `publish_task_death` survives only for paths with no removal
  between latch and deliver; all removal paths use the split form.
  off-x86 (see #650).
- **Asynchronous, non-blocking:** `on_task_death` never blocks the dying task's
  cleanup; `SYS_DEATH_RECV` never blocks the supervisor.  A crashed or stalled
  supervisor can never wedge the kernel.
- **Authority:** a watch is installed only by (a) the supervisor for the watched
  task, or (b) the watched task designating a supervisor.  A third party cannot
  register (worst case a spurious wakeup pulse — the mechanism is info-only,
  no privilege transfer).
- **Watch slots confer death notification only, never stop authority
  (F4, issue #557, cross-reference INV-ADM-12):** the watch slots are
  self-grantable (a foreign task can self-install as supervisor of a live
  target), so `DeathNotify::is_watching` is REMOVED from the TCB stop
  authority predicate entirely.  Stop authority is creator-parent (`Q9`
  client-stop branch) or a compose-minted SUPERVISOR-scope TcbCap bound
  to the caller — never a watch slot, never raw WdogCap possession.
- **Supervisor-alive safety:** every slot stores the supervisor's `(id,
  generation)`.  The poke goes through the supervisor's own `Notify::notify()`
  which already guards `TERMINATED`/`REAPED`/generation — a poke to a just-died
  supervisor is a safe no-op.  `drain_task` in the supervisor's `cleanup()`
  frees its ACTIVE + PENDING slots before its `Notify` is destroyed.

### Lock ordering

`DeathNotify::s_lock_` is a leaf SpinLock.  Supervisors are collected under the
lock and poked **outside** it (a poke can reach the scheduler).  `s_lock_` is
never held while acquiring `scheduler_lock_` or a `Notify` lock, so the single
direction `scheduler_lock_ → s_lock_` (funnels → latch_task_death, on_tick →
flush_zombies → cleanup → latch) forms no cycle.  The latch is an
in-`scheduler_lock_` consumer of the leaf (leaf-only work: no poke, no
readiness change, no lock beyond `s_lock_`).  As with the other per-object
locks taken in `cleanup()`, `s_lock_` is acquired in that ISR-reachable path;
a preempted holder could in theory make a zombie-watchdog ISR spin on it, but
no deadlock by ordering is possible.

## Supervisor Protocol

First implementation (M5, issue #191): the in-kernel supervisor task
(`daemon/supervisor.*`, prio 30, aperiodic). It reconciles watches every
pass (INV-S4: derived live state, no test-isolation hook), drains
`SYS_DEATH_RECV` to exhaustion on every wake, and restarts Critical-never
/ Restartable-via-`restart_index`. Watch failure is reported (DAEMON+17)
and covered by the tick-tail poke — liveness never depends on free
registry slots (INV-S10).

1. `SYS_DEATH_WATCH(server_pid, 0)` — the supervisor registers itself for the
   server it manages.
2. Block on the supervisor's `Notify` (e.g. `sys_notify_wait`), or poll
   `SYS_DEATH_RECV`.
3. On wakeup pulse (`DEATH_WAKE_PULSE`), drain `SYS_DEATH_RECV` in a loop until
   it returns 0 — the pulse is a wakeup only; the authoritative data (and any
   fan-in of multiple deaths) lives in the registry.
4. Reclaim: the dead task's capabilities are already released by the kernel
   (`release_all_objects` → CNode dispose → FrameCap/Endpoint/etc. dispose).
   Any shared-memory ring frames are reclaimed through the existing
   `FrameUserMap::drain_task` (#106 closure) before `free_user_pages`.
5. Restart the server; re-arm the watch.
6. `SYS_DEATH_UNWATCH` is available to tear a watch down cleanly.

### Register/death race

`watch()` re-validates both tasks alive under the registry lock at install
time, so a watch on a task that died moments earlier is rejected (`-1`).  There
is a microscopic window where a task dies *just after* the liveness check and
the watch is installed for a task that is already reaping; a supervisor SHOULD
treat a never-firing watch as "server pre-died" and poll once after a failed
restart before assuming the kernel lost the record.

## Pairing with the #106 Shared-Memory Ring

The death pulse is the recovery trigger when a ring producer/consumer dies: the
supervisor wakes, drains the death record, and reclaims the ring frames through
its own `FrameCap` after the kernel's `FrameUserMap::drain_task` has already
cleared the dead task's PTEs.  The ring itself is untouched by the death path.

## Edge Cases & Failure Policy

- **Supervisor death while notifications pending:** its slots (ACTIVE +
  PENDING) are freed by `drain_task` in its cleanup; pokes are safe no-ops.
- **Registry full:** new registrations fail closed (`-1`) when all 32
  slots hold **live pairs**; the supervisor must drain pending records
  before registering more. Install is idempotent (exact live 4-tuple
  returns success with no mutation). When no FREE slot exists, one
  bounded reclaim pass frees only provably dead pairs — never a PENDING
  slot with a live supervisor (deliverable record), never a
  TERMINATED/REAPED side with a matching generation (the latch may still
  be in flight — pre-latch exclusion, issue #662), never an unreadable
  side (conservative default keeps the slot).
- **Unwatch before death:** the watch is removed; the eventual death produces no
  record.
- **Exactly-once:** guaranteed by the terminate-funnel single latch
  (`latch_task_death`, funnel-first + teardown backstop) + the atomic
  ACTIVE→PENDING transition under the lock.
- **Pre-latch exclusion is second defence (issue #665):** the
  TERMINATED/REAPED-with-matching-generation keep and the unreadable-side
  conservative default remain, but the primary guarantee is ordering — the
  latch precedes the id-table removal, so a latch-pending pair can never
  present as a null resolve while ACTIVE.

## Kill-Site Coverage Matrix (issue #516)

Every production kill path reaches the record through exactly one door:
the terminate funnel (`Scheduler::publish_task_death`, INV-K1) or the
`complete_teardown` backstop (which funnels there too). Deferred
watchdog/deadline kills queue a `(task, generation, cause)` intent and
publish at the kill decision — AP-live retention first, publish only for
non-AP-live `TERMINATED` corpses; retained entries announce on the pass
after deschedule.

| Site | Funnel | Synchronous? |
|---|---|---|
| x86 fatal / signal-frame / default-action kills | `terminate_err` | ✅ |
| aa64/rv64 signal stubs, unattributable-trap, EL0/U-mode kills | `terminate_err[_from_trap]` | ✅ |
| `sys_kill` self-fatal, OOM, daemon admin | `terminate_err` | ✅ |
| `sys_exit`, thread exit, trampoline, IRQ-thread | direct publish / `terminate` | ✅ |
| watchdog / deadline KILL arms | `defer_kill` → decision publish (cause `Watchdog` / `Kill`) | ✅ (decision, tick-bounded) |
| shell background wrapper | self-exit funnel (cause `Exit`) | ✅ |
| teardown backstop (incl. factory-reset bulk path) | `publish(Teardown)` | ✅ late |

Cause assignment: `Exit` clean self-termination, `Fault` fault kills,
`Kill` signal/OOM/default-funnel + deadline-budget kills, `Watchdog`
watchdog-expiry arm (first producer, #516), `Admin` interim supervisor
terminate, `Teardown` deferred backstop. First writer wins (CAS-on-zero);
a recycled TCB starts at 0 (five memset-zero birth sites + init-list).

Non-records (deliberate): trap-owner PARK dispositions (no attributable
`dead_id`), canary fail-stops (panic policy), pinned-TCB skips and
test-only cleanup paths.

## Invariants

1. Every task death produces at most one record per watching supervisor.
2. `on_task_death` never blocks; `SYS_DEATH_RECV` never blocks.
3. A slot is freed exactly once (consume, unwatch, or drain — never both).
4. No poke dereferences a recycled supervisor TCB (id + generation revalidated
   at poke time).
5. ResourceTracker `death_watches` is zero-delta across every test.
6. The PID-cell clear is observable on return from the kill funnel (no
   scheduler yield, no park); it is not tick-bounded. Wall-clock bounds
   on this funnel are non-contractual (see §Registry Semantics note,
   #650).
7. Latch precedes removal (issue #665, INV-665-1): at any instant,
   `find_task(id) == nullptr` for a TCB that ever had an ACTIVE watch
   implies that watch's slot is already PENDING. Witnessed by
   `sched_verify::death_order_violations()` (asserted 0); `reap_orphans`
   removes without a same-path latch and relies on the mark-time latch
   plus this witness.

## Test Isolation / Registry Premise (issue #662 fix2)

The DeathNotify registry is *not* part of the harness snapshot and has
exactly one reset seam (`DeathNotify::snapshot_reset()`), whose arch
scope decides whether the "pristine registry at test entry" premise
holds: where the seam runs, every test starts from 0 live watches;
where it does not, supervisor-installed watches from boot persist for
the whole suite (K ≥ 1) and capacity tests observe a pre-filled
registry. Consequences:

(a) `live_count()` is an observability accessor whose value may **drop**
mid-test: when `watch()` finds zero FREE slots it reclaims stale ones,
so a `base = live_count()` captured before a reclaiming `watch()` is
violated by construction. Asserts must compare against post-reclaim
values or run on a pristine registry.
(b) Reclaim runs only at zero FREE slots and never fires while a FREE
slot exists — a free slot is always preferred over reclaim.
(c) **Pairing trap:** a registry wipe must NOT be paired with
`daemon::supervisor::snapshot_reset()` (which has zero callers): the
reset clears the supervisor's `watched` cache, so the supervisor
re-installs K watches at its next pass and the pristine premise breaks
on **all** arches. The wipe must stand alone.
(d) The premise is probabilistic even when the seam runs: a daemon
death+restart anywhere in the class re-installs watches. It is a
QE-visible test-fidelity property, not a production invariant —
production has no snapshot restore and no seam.

## Test Plan (landed — class `cap_death`, 9 TF_KERNEL)

| Test | Asserts |
|---|---|
| `death_watch_consume_roundtrip` | watch → terminate(42) → one record, dead_id, exit_code, no SIGNAL |
| `death_watch_crash_reason` | signal termination → high-bit exit_code + DEATH_FLAG_SIGNAL |
| `death_watch_multi_fan_in` | 3 deaths → 3 records, distinct ids, baseline restored |
| `death_watch_after_death_rejected` | watch on reaped task fails closed |
| `death_watch_supervisor_death_drains` | supervisor death frees ACTIVE + PENDING slots |
| `death_watch_registry_full_fails_closed` | exhaustion of live pairs fails closed; consume frees a slot (premise: pristine registry at test entry — a boundary reset on any arch must be paired with that arch's supervisor watch-cache reset, issue #662) |
| `death_watch_exactly_once` | one death → one record under repeated drains |
| `death_watch_unwatch_before_death` | unwatch suppresses the notification |
| `death_recv_nonblocking_none` | empty recv returns 0 immediately |