# Preemption, IRQ and Lock Contract (#546, implements §6.2 of the microkernel plan)

**Status:** normative for M2. Every claim cites `path:line`; line numbers are advisory.

## 1. Trap-entry interrupt state (per arch, verified)

| Arch | Entry contract | Evidence |
|---|---|---|
| x86_64 | SYSCALL is `int $0x80` through interrupt gate `0xEE` ⇒ **IF=0 on entry**. No handler may depend on entry-IF except as stated below. | `arch/x86_64/hal/idt.cpp:69-71` |
| aarch64 | Exception vectors mask interrupts on entry (`msr daifset` in the fault/park paths; IRQ entry runs masked). No handler may assume DAIF clear. | `arch/aarch64/vectors.S:112,241` |
| riscv64 | First trap instruction is `csrci sstatus, 2` ⇒ **SIE=0 on entry**, before any state change. | `arch/riscv64/syscall_entry.S:62,71` |

Rule: no path depends on entry-IF/DAIF/SIE except by declaring it. Interrupts are re-enabled only (a) by `arch::IrqGuard` scoping, or (b) by an explicit `arch::sti()` inside a declared wait loop that owns the IRQ state (syscall/trap entry with no locks held — #513), or (c) by a scoped IRQ-save/cli/restore helper that restores the exact sampled entry state, used by the DEBUG spinlock-order bookkeeping only (`sync/spinlock_order.cpp` #716; its scope contains no lock, no logging, no park, no allocation and no `sti`).

Execution contexts are classified by `irq_contract::classify()` into Boot / Task / SyscallTrap / Isr; only Task and SyscallTrap are wait-capable (INV-CTX-1/INV-CTX-2, §9).

## 2. Lock order and acquisition ranks

Outer → inner: `Sched(1)` → `Queue(2)` → `Leaf(3)`. Unranked locks are invisible to the order check (documented per site; M8 re-audits).

| Lock | Rank | Declared at |
|---|---|---|
| `scheduler_lock_` | Sched | `task/scheduler.cpp:189` |
| `MessageQueue::lock_` | Queue | `ipc/ipc.cpp:85` (`MessageQueue::init`) |
| `sync::Queue::lock_` | Queue | `sync/queue.cpp:35` (`Queue::init`) |
| `DeathNotify::s_lock_` | Leaf | `ipc/death_notify.cpp:36` |
| `g_iopb_lock` | Leaf | `arch/x86_64/hal/iopb.cpp:53` (order already documented there) |
| `wake_mailbox_lock_[]`, `zombie_lock_`, pager/registry locks | Unranked | Deliberately unchecked in M2; re-audited by M8 x86 IRQ hardening |

Enforcement: `sync::spinlock_order` records global owner-table acquire/release (owner-id matched, report-only, once per (outer,inner) pair). DEBUG-only stack; always-on owner-table census (`spinlock_held_by_current_count`). DEBUG stack access is local-CPU interrupt-atomic: a short save/cli/restore scope on the runtime paths (#716), and the test-only reset keeps its `arch::IrqGuard` - so a same-CPU ISR can never tear a record or fabricate a holder. Takes of `scheduler_lock_` itself are tracked by the separate per-CPU depth counter (`scheduler_lock_depth_own`), not the order stack, so Sched→* nesting is unchecked in M2 — the enforced invariant is the stronger one (no spinlock of any kind across `reschedule()` / BLOCKED), which INV-C1 asserts.

## 3. INV-C1: no spinlock across a blocking point

At every `Scheduler::reschedule()` entry (all builds when
`CONFIG_IRQ_CONTRACT_ASSERT != 0`, de-gated from CONFIG_DEBUG by #546-A):
no order-table spinlock may be held by the calling context
(`scheduler_tick.cpp`, INV-C1). Takes of `scheduler_lock_` itself are
tracked by the separate per-CPU depth counter with their own
no-reentrant-take ENSUREs (issue #369 T2b) — the on_tick adopted-guard
path legitimately calls `reschedule()` with it held. Level: warn +
dmesg by default (`SCHED+15`), `panic` only with
`CONFIG_IRQ_CONTRACT_ASSERT=2`. A preempted same-CPU holder is legal and
does not fire (owner-id, not per-CPU count). Land order: de-gate first
(log-only), default-flip separately only on a green 3-arch matrix + soak
(A.5 gate).

Consequence: every BLOCKED transition happens lock-free (dequeue first, then
state, then reschedule — see §4), and every queue acquire that can sleep
goes through `ParkLockGuard` (M2), which parks only when INV-L1 holds.

**Scheduler critical-section work bound (#722).** `scheduler_lock_` is not a
parking lock, but it is the lock the timer path needs: while any CPU owns a
take, that region must stay bounded and non-blocking (`scheduler.md`
`INV-SCHED-LOCK-BOUND`) - no other lock take or wait, no wire/port I/O, no IPI
or synchronous cross-CPU call, no context switch or arm publication, no
unbounded task/EDF walk. The per-CPU depth counter (`scheduler_lock_depth_own`)
is the holder oracle; the static scan and the remediation slices are described
in `docs/specs/scheduler-invariant-remediation-722-718.md`.

## 4. INV-L1/L2/L3: bounded spin, then timed park, then re-arm

`ParkLockGuard` (sync/park_lock.{hpp,cpp}): try → bounded pause-spin
(`CONFIG_LOCK_SPIN_ROUNDS=1024`, tick-watchdog checkpoint every 256) → timed
park (≤ `CONFIG_LOCK_PARK_MAX_ATTEMPTS=32` × `CONFIG_LOCK_PARK_TICKS=2`,
64 ticks ≈ 64 ms worst-case park latency per acquire at 1 kHz) →
park re-arm (≤ `CONFIG_LOCK_PARK_REARM_BUDGET=64` windows, one loud line
per site when the budget is spent, then re-arming continues). Counter
scope (post-#546-B): `lock_park_exhausted_count` has the single park-site
writer; `lock_spin_fallback_count` has three (deny, re-arm budget,
exhaustion) — a fallback count without exhaustion is hook/re-arm noise,
not a park failure. Park
precondition (all must hold): park enabled, no ISR context
(`arch::isr_context_park_denied()` — nesting denies only outside a syscall
trap and only while IF==0; the rv64 nesting count is stale by
construction, normalized at kernel handover (#589), and the IF==1
carve-out is retained as fail-safe defense-in-depth), no live `IrqGuard`, no held spinlock, current task live,
non-idle, RUNNING. Both park gates and the M3 direct-switch admission
(`Scheduler::direct_switch_isr_context_denied`, #645) consume this single
predicate; a divergence between consumers is a defect (#583). The
park wake is the existing level-triggered sleep-expiry scan (no waiter
registry, no unlock-side hooks — INV-L3). Resume restores RUNNING after
dequeue (INV-L2). The wake-latency instrument is `[PARK-DIAG]`
(`CONFIG_PARK_DIAG`, debug-only opt-in, one-shot at exhaustion): arm/fire/wake
ticks are reported in the tick domain and ns spans in the `ns_monotonic`
domain, and the line is diagnostic-only, read by no gate (#647).
`[PARK-TRACE]` is the sanctioned phase-resolution instrument
(`CONFIG_PARK_DIAG` + `CONFIG_DEBUG`, one-shot at exhaustion): A/B/C/D
are tick-domain phase deltas that must sum to `elapsed_ticks`, and the
line is read by no gate.

INV-NEST-2 (per-execution-context depth, #641/#678): `isr_nesting_depth`
counts ISR frames on the stack the CPU is currently running, so it is a
property of the running task and travels with it.  At every committed
trap-tail switch the seam (`scheduler_on_context_switch`, argument
`apply_epilogue = 1`) stores the outgoing stack's live depth in the
outgoing task's `isr_depth_save`, then rebases the live counter to the
INCOMING task's saved depth (floor 1) so the shared tail dec lands on the
frames still live on that stack, or 0 for a fresh task.  The rebase is
legal only there (committed apply, IRQs masked, exactly one tail dec
follows); never in task context or snapshot_restore (#514).  The seam's
travel is itself guarded by `!arch::interrupts_enabled()` (an epilogue that
reaches it with interrupts enabled keeps the live counter), so an
own-syscall parked frame stores depth 1 (syscall-tail apply) or 2
(nested timer/self-trigger apply) in the outgoing task's `isr_depth_save`
and is rebased like any other apply (#645). On riscv64 the C syscall/IPC
wait loops may enable SIE before returning (`arch::sti()`), so the seam
can run with SIE inherited from the handler even though the final return
clears it again before `sret` (Issue #219); the guard then skips the depth
travel (fail-closed) and the pre-existing saturating tail dec still owns
the accounting.
Per arch:
x86_64 `isr_stubs.asm` (seam + saturating tail dec), riscv64
`syscall_entry.S` (seam + pre-existing saturating dec), aarch64 (no entry
inc and no tail dec, counter identically 0, the epilogue writes
`apply_epilogue = 0` explicitly - INV-DEPTH-6: asm always delivers a
register value, there is no "absent argument").  The dec saturates at 0
and counts into `g_depth_sat`; the seam clamps implausible values (both
directions) and counts into `g_depth_clamp`.  An unrecoverable fault
leaves the depth raised and the EOI unwritten by design - a halted CPU is
not an accounting violation.

INV-NEST-3 (owner-keyed trap level, #644): `in_syscall_trap_level()` is
nesting-matched AND owner-verified (slot task pointer + generation must
name the calling task). A per-CPU flag outlives any task parked or reaped
inside the trap, so nesting equality alone is not identity (aarch64: the
nesting conjunct is vacuous as nesting is never maintained; x86_64: every
depth-1 hardware IRQ from task context matches a stale depth-1 entry;
rv64: post-#641 collapse leaves depth-0 equality). Single-tag limit: one
live scope per CPU, owner-checked exit (a superseded scope never clears),
reaped-in-trap scopes never clear. Consumers: park deny narrows to genuine
trap context only; the five-term admission discriminator widens correctly;
M3 direct-switch admission (`try_direct_switch`, #645) admits a genuine own
trap level and refuses everything else. A resumed-in-trap task whose single
tag was overwritten fails closed at IF==0 (tick path, never a stall); no
second tag is added (#644).

INV-L1' (wedge hunt, #545): the guard returns with the caller's
IRQ-enable state restored on **every** exit path (entry snapshot in the
ctor; `take_success` repairs after park windows). INV-W1' (strengthened):
no unbounded wait may run with interrupts disabled while a live holder
exists — parking (timer alive) is the only unbounded wait, so the
exhausted fallback re-arms instead of spinning with IF=0. An IF=0 spin
starves the tick that would dispatch the holder (observed:
`lock_spin_exhausted` + `if=0` + frozen ticks → self-completing wedge).
A dead timer degrades to an entry-IF-preserving bounded loud spin
(`ArmFailed` bridge), never to an unbounded IF=0 spin.

Issue #718 (INV-CLR-1) adds one more IF=0 window worth stating here: the
deferred-switch clear helper `sched_switch::clear_pending_switch_atoms(cpu)`
takes `arch::IrqGuard` internally. That is NOT a lock-rank take (no spinlock,
same precedent as `republish_entry_kstack`) - it only masks the calling CPU
for a handful of release stores (save-first, generation last). It is
nested-safe inside an ISR (already IF=0/DAIF-masked) and bounded, so it is
neither a WCET concern (§8) nor a park interaction: the park predicate's
`no live IrqGuard` term sees a guard only for the duration of the clear, and
the clear never calls into park or reschedule code.  Console wire I/O under
locks/IRQ-off/ISR is covered separately by §8.1.

### Deferred-switch epilogue depth-2 apply allowlist (#722, consolidated #735)

The deferred-switch epilogue applies an arm only at the arm's own depth
(INV-DS-11). Depth <= 1 applies at any vector/cause; depth >= 3 always
restores with the arm retained. At depth 2 only the listed vectors/causes
may apply. Consolidated in #735 (no behavior change): the single source
is `src/kernel/arch/apply_gate_vectors.def`, bound by
`src/kernel/arch/apply_gate_vectors.hpp` (compile-time validator),
consumed by `src/kernel/arch/x86_64/isr_stubs.asm` and
`src/kernel/arch/riscv64/syscall_entry.S` via generated
`apply_gate_vectors_{x86,rv64}.inc` custom targets
(`tools/meson/gen_apply_gate_vectors.py`).

| Arch | Depth-2 apply allowlist | Anchor |
|---|---|---|
| x86_64 | vector `32` (legacy PIT/IRQ0 parity), `0xE0` (APIC timer), `0xE1` (SCHED_APPLY self-trigger) | `src/kernel/arch/apply_gate_vectors.def`; asm consumer `src/kernel/arch/x86_64/isr_stubs.asm` |
| riscv64 | cause `5` (S-timer), cause `1` (SSIP self-trigger) | `src/kernel/arch/apply_gate_vectors.def`; asm consumer `src/kernel/arch/riscv64/syscall_entry.S` |
| aarch64 | none (nesting counter identically 0, INV-NEST-2/INV-DEPTH-6; unconditional apply at depth 0; proof anchor `src/kernel/arch/aarch64/vectors.S:360-370`) | `src/kernel/arch/aarch64/vectors.S:360-370` |

Cross-arch review (#735, no behavior change): x86_64 depth-2 allows
`32`/`0xE0`/`0xE1` from the single source (APIC timer/self-trigger
identifiers derive from it); riscv64 depth-2 allows causes `5`/`1`
(interrupt controller cause constants derive from it); aarch64 has no
depth-2 filter (`vectors.S:360-370` apply_epilogue=0, INV-DEPTH-6).
Observed dynamic traffic at depth 2 is only `0xE0`/`0xE1`; vector 32 is
retained for legacy parity and vector 0 redirects to restore. Any allowlist
change requires cross-arch review and a single-source update in
`src/kernel/arch/apply_gate_vectors.def` (consolidated in #735, no behavior
change).

## 4b. INV-LOCK-1..4: one spinlock story, enforced (issue #546-B)

- INV-LOCK-1 (bounded acquisition): every failed first exchange spins at
  most CONFIG_LOCK_CONTEND_ROUNDS pause rounds with a checkpoint every 256,
  then exactly one `spin_contended_hook()` decision; Retry re-enters the
  bounded loop, Acquired returns fully published. Never an unbounded silent
  spin.
- INV-LOCK-2 (park only when allowed): the hook parks only if
  `lock_park_allowed()` and rank != Sched; otherwise Retry with counters
  only. Deny + count; a park with a false predicate is a defect.
- INV-LOCK-3 (no park in non-wait-capable/lock-holding contexts): the 12
  ParkDenyReason arms consumed by both gates (divergence = defect, #583).
- INV-LOCK-4 (rank completeness): every production `sync::SpinLock` has
  exactly one ledger row in `docs/lock-rank-ledger.md` — ranked or
  Unranked-with-reason; nesting strictly increasing Sched(1)→Queue(2)→
  Leaf(3); no hook park targets Sched. Report-only inversions (M8 owns).

`IrqSpinLockGuard` (IRQ-combined sites: allocator, pager, virtio, DMA,
shootdown, urc, iopb): takes `lock_irq_atomic()` — the same bounded loop
without the hook, since a park inside a bare-cli atomic region would
`sti` mid-section. A hook-parked task never holds these locks.

Conviction diagnostics (DEBUG, serial): per-site one-shot `denied-spin
escape` (order-stack holder task/rank), one-shot `exhausted` dump
(holder take site/cpu/take-IF + `find_task` snapshot: state, in-rq,
prio, blocked-on-queue/recv, reply-wait, sleep-armed — decides A1 hold
across BLOCKED vs A2 READY-but-starved vs A3 READY-not-queued), and
`rearm=` on the TICKWD FIRE line plus `lock_park_rearm_count()`.

INV-4b (new, binding): a task with `state == BLOCKED` takes **no
spinlock**.  The dequeue + BLOCKED marking + (where needed) unlock happen
as one atomic IF=0 step; every loop that can observe BLOCKED gates its
lock-taking paths on `state != BLOCKED` and falls through to
`reschedule()` + `hlt`-wait otherwise.  A BLOCKED task that runs anyway
(gate-denied reschedule) must not take locks — a tick-tail preemption
mid-take strands the holder with no INV-C1 warning, since the check
lives only on the reschedule path.  Try-once Dekker rule for
publish-then-wait loops: the post-publish recheck is a single non-blocking
`try_lock` inside the publish `IrqGuard` (IF=0 atomic vs tick
preemption); on Contended the waiter proceeds to block (the holder's
wake-gate read observes the publish, so no retry is needed and no IF=0
spin ever happens).  Authoritative rank table: `docs/lock-rank-ledger.md`
(this file's §2 table is a summary and must match it row for row).

`IrqSpinLockGuard` (IRQ-combined sites: allocator, pager, virtio, DMA,
shootdown, urc, iopb): takes `lock_irq_atomic()` — the same
bounded/checkpointed loop without the contended hook — because a park
inside a bare-cli atomic region would `sti` mid-section.  A hook-parked
task never holds these locks (INV-LOCK-2 SchedLock/deny arms).

P1 residual follow-ups (same shape, other subsystems — tracked, not fixed
in this cycle): sync-queue/notify/eventgroup/semaphore take-while-BLOCKED
windows, `dequeue_ready` with IF=1 (RQ splice vs tick), `syscall_handlers_irq`
trap waits, `posix_time`/`devfs` sleep loops.  Same recipe applies: gate
takes on `state != BLOCKED`, or move them inside an IF=0 publish guard
with try-once semantics.

Converted sites (all task-context-verified, no ISR caller exists — see §6):
`MessageQueue::{push,pop,pop_clamped,pop_from_sender,pop_from_sender_clamped,
has_from,is_full_locked}`, `block_sender` list section, `wake_sender`
pop + PI-restore sections, endpoint `bound_receiver` read. Explicitly NOT
converted: `unblock_sender_rollback` (fail-fast path must stay instant;
parking there would turn a bounded rollback into a multi-tick sleep).

## 5. Tick watchdog (TSC domain) — #546-C closure

`task/tick_watchdog.{hpp,cpp}`: fires iff the raw counter advances past
grace while the timer tick count `Timer::ticks()` is frozen and the CPU is
out of idle. Domain honesty: x86_64 TSC is independent of the APIC/PIT
tick source; on aarch64/riscv64 the sampled counter is the same system
counter the tick comparator uses, so there it supervises tick *flow*,
not an independent clock. Disabled when either frequency is 0, before
the first tick, and while the test harness owns the clock. Fire = dmesg
ERROR (TIMING+8) + serial evidence + one-shot latch + `fire_count`;
action 2 (`panic`) exists for the Q12-A fail-safe hook but is not wired
by default. `note_tick()` at the end of the BSP `on_tick` body (UP-only;
AP ticks never move the BSP snapshot — fail closed, SMP tracked
separately); `checkpoint()` on park spins/resumes and syscall exits;
`idle_checkpoint()` resyncs only (idle-current implies no stranded work).

Grace derivation (auto, monotone): `grace = max(floor, 10 × measured)`,
where `measured` is Increment A's `tick_late_max_cycles` converted to
ticks and `floor = CONFIG_TICK_WATCHDOG_GRACE_TICKS` (500). The grace
never shrinks; its source (floor vs measured) is published in the
readout. The floor stands until a measurement exists.

Coverage ledger: every unbounded wait/spin loop carries a `checkpoint()`
at a cadence of at most one tick-equivalent of wall time (hlt loops:
per iteration; bounded pause spins: every 256 rounds; service loops:
per dispatch cycle). Sites: park windows (`lock:contend` checkpoints),
resched_park resume, syscall entries/exits, lock spin/exhaustion paths,
devfs kbd wait, timer_srv call wait, irq trap wait spin, irq_thread
dispatch. A loop with no row is a defect. Readout:
`TickWatchdogRecord` (grace, source, enabled, fired, fire_count,
overrun, where_tag, per_cpu_last_stale) + `read_tick_watchdog()`; the
older scalar accessors remain as thin wrappers.

Grace derivation for tuning: `grace = max(10 × largest measured IRQ-off
WCET tick-equivalent, 500 ticks)`. No measured WCET exists in-tree yet;
500 is the conservative default until `test_wcet_scheduler` produces one.

## 6. Guard-site ISR-reachability audit (M2 evidence)

All 12 converted sites live in `ipc.cpp` task-context paths (syscall
handlers `0x80`, `vfsd`/`iocd`/`ramdiskd`/`cap_broker`/`timer-srv`/`driver_pds`
task entries, reaper/test teardown). Verified absent: no `IPC::send`,
`MessageQueue`, `wake_sender` or `block_sender` use in `irq_delivery.cpp`
(own slot locks only), any `arch/*/hal/*isr*`, `interrupt_controller.cpp`
(all three arches), or driver ISR bodies. `Keyboard::try_forward_to_iocd`
(`arch/x86_64/keyboard.cpp:158-174`) is the fenced precedent: explicit
`isr_nesting_own()!=0` refusal + NONBLOCK send, so ISR keystrokes never
touch a queue lock. `virtio_net.cpp:464` uses the separate IRQ-disabling
`IrqSpinLockGuard` on a device lock (not converted, pure spin preserved).

## 7. Spin/wait-loop audit (all known task-context waits)

Convention per loop: `timer-driven/sti` (owns IF=0 entry, re-enables),
`bounded-poll` (trip cap, no deschedule), or `park` (reschedule-based).
The 13 syscall-adjacent sites plus sync-primitive, daemon, driver and
kernel-init loops are classified in the F8/M2 work notes on #545/#546;
any loop found with IF=0, no bound and no sti is a defect and gets its
own issue (not fixed inside M2 except the 12 converted sites).

## 8. WCET bounds for IRQ-off regions

No measured in-tree WCET exists yet (no unmeasured number is normative).
Recording method when `test_wcet_scheduler` lands: max cycles per region
→ ticks at `raw_counter_freq_hz` → ratchet `CONFIG_IRQ_STORM_LIMIT`,
`CONFIG_LOCK_SPIN_ROUNDS` and `CONFIG_TICK_WATCHDOG_GRACE_TICKS` against
it with ≥3× headroom. Until then the defaults above stand (conservative
by construction: park and watchdog both degrade to status-quo spinning,
never to new failure modes).

#546-A adds the always-on lateness sampler as the WCET-table source:
every `on_tick` entry records `raw_counter` and updates a saturating
high-water of (delta − expected period) in cycles (`tick_max` family);
the sampled `IrqGuard` dwell timestamps feed only evidence lines, never
the bound. A sampled maximum is explicitly non-normative and must never
be used as a WCET input.

### 8.1 No wire/port I/O under a lock, IRQ-off window or ISR (issue #718)

Normative: no console wire output (`arch::Serial`, `QemuDebugcon`, any port
I/O) may execute while `scheduler_lock_` is held (own per-CPU depth or the
lock word), while any `SpinLock` is held, inside an `IrqGuard`, with IRQs
disabled, or in ISR context.

Enforcement: `kernel::log::defer_required()` (`src/kernel/log/console_tx.hpp`)
is the single predicate, checked by `Logger::putchar/puts` before the wire
sink. While true, bytes go to the bounded lock-free `console_tx` ring
(capacity 4096, counted drop-newest on overflow) instead of the wire; the
Klog mirror stays lock-free and immediate. Draining happens only at safe
points: `SchedulerLockGuard` release at per-CPU depth 0 after `unlock()`, the
dmesg task loop, and a safe Logger call (drain ≤512 bytes, then enqueue new
bytes behind any remaining backlog - never direct ahead of it). The module
takes no lock and has no lock-rank ledger entry.  The ordinary drainer holds
a task-identified owner token (`(id<<32)|generation`, non-task sentinel
otherwise); a TERMINATED/REAPED current task (self-termination funnel) never
drains directly or takes wire output, and a token whose task is gone or
terminal and not current on any CPU is reclaimed by one CAS winner at the
next safe point so an abandoned drain cannot latch the console silent (#768);
snapshot restore clears the token at the quiescent boundary.

`panic()` latches emergency direct output **per CPU**
(`kernel::log::begin_emergency()`): only the panicking CPU bypasses the
predicate and reclaims its queued bytes (per-byte CAS on the read position,
never waiting for the ordinary drainer); APs are not halted by `panic()` and
keep their normal deferral. At most one byte already claimed by a
concurrently blocked ordinary drainer may be delayed/lost, and concurrent
wire output may interleave (cosmetic, #386/#573).

Rationale: the #718 station capture showed the harness holding
`scheduler_lock_` inside `arch_outb` (a host-chardev write) for 3+ ticks;
the INV-APPLY-2 gate then correctly failed closed
(`panic("sched: scheduler_lock_ unreleased")`). Deferral removes the
unbounded I/O from the critical section without weakening the gate.

## 9. Violation taxonomy and failure policy (issue #546-A)

New normative invariants (enforcement: `sync/irq_contract.{hpp,cpp}`):

- INV-CTX-1/INV-CTX-2 (wait-context legality/ownership), INV-BLK-1
  (post-store note per BLOCKED transition), INV-BLK-2 (SELF/FOREIGN
  actor attribution from the target pointer).
- `DeclaredWaitScope`: sti-owning waits in Boot/Isr or with live depth
  must name a closed-list row (W-1 park window, W-2 recv wait,
  W-3 join wait, W-4 resched park); nesting/unlisted rows/triple
  mismatch are defects.

Severity table (policy `CONFIG_IRQ_CONTRACT_ASSERT` 0/1/2, identical
semantics both builds):

| Class | Violation | `=1` shipped | `=2` certification |
|---|---|---|---|
| C1 | wait/block/park in Isr or Boot ctx | count + one dmesg WARN per class per boot, continue | deferred halt |
| C2 | sti-owning wait with live depth, no scope | count + WARN, continue | deferred halt |
| C3 | scope misuse (nest/row/triple) | count + WARN, continue | deferred halt |
| C4 | missed/duplicate block note | ledger audit + QE gate (no runtime assert) | same, no halt |
| C5 | INV-C1 order-table lock at reschedule (SCHED+15) | count + WARN, continue | deferred halt |
| C6 | SelfLock latch at reschedule (SCHED+16) | count + WARN, **never halt** | count + WARN, **never halt** |

`=0` compiles the checks out. Halts are deferred via an atomics-only
latch, flushed at the next safe point (syscall exit epilogue or
`reschedule()` with IF==1); exactly one, never re-entered. C6 is
explicitly exempt (SelfLock is a known self-healing class). New codes
use `kDmesgBase_SCHED + 25` (catalogued WARN).

Liveness escalation (issue #546-D) lives here as the single failure-policy
home: wait ceilings count + one dmesg WARN per task per boot
(`kDmesgBase_SCHED + 26`), relief dispatches are counted
(`kDmesgBase_SCHED + 27`); both follow the 0/1/2 policy above with the
same deferred-halt latch. Full semantics (closed wait list, thresholds,
two-family reset, readout) live in `docs/specs/liveness.md`.
