# PLAN AUDIT — #718 nested-lock (Phase 1b)

Artifact: audits/plan-718-nested-lock.md | base main | UTC 20261219T041250Z

## FINDINGS

No [S1] or [S2] findings.

[S3] plan step 5 / AFFECTED FILES (plan:80, 95): instructs `arch::IrqSpinLockGuard zguard(zombie_lock_)`. No such symbol exists — `IrqSpinLockGuard` is declared only in `kernel::sync` (`src/kernel/sync/irq_spinlock_guard.hpp:7,17`); all in-tree uses are `sync::IrqSpinLockGuard` (e.g. `console/urc.cpp:78`, `driver/ahci.cpp:570`). Followed literally this fails to compile. WHY: plan-level typo; caught by the build gate but must be corrected before implementation.

[S3] INV-NEST-LOCK-1 / Q2 (plan:44, 59): states holder-side IRQ-off makes nested takes "bounded"; `SpinLock::lock_irq_atomic()` (`spinlock.hpp:94-117`) is an unbounded contended spin (no contended hook, no park; comment line 93). WHY: the bound is the holder's critical section, not the loop. Sound only because conversion covers every holder site; document WCET as holder-bounded, not loop-bounded.

[S3] INV-NEST-LOCK-1 (plan:59-60, 66): `IrqSpinLockGuard` cli/sti directly and does not touch `irq_guard_depth[]` (`irq_spinlock_guard.hpp:19-57`); `defer_required()` still sees IF=0 (`console_tx.cpp:162`) so console defers correctly, but a park predicate keyed only on `irq_guard_depth_own()` would not see these windows. WHY: benign given INV-NEST-LOCK-2 bans park inside them; document that depth-based predicates are not evidence of these guards.

[S3] step 4 / OPEN QUESTIONS (plan:94, 133): converting `Notify::remove_waiter` from `ParkLockGuard` (park/contended hook on contention) to `IrqSpinLockGuard` (no park, no PI). WHY: acceptable under all-holders-IRQ-safe + bounded CS, but it changes sync semantics; prefer the plan's own alternative (outer `arch::IrqGuard` around the existing `ParkLockGuard`, mirroring `wait()`) or explicitly justify bounded spin. Non-blocking.

[S3] Q1 chain quote (plan:38): LOCKDUMP excerpt says `cur=2` while the supplied evidence says `cur=16` ("left task 16 READY"). WHY: evidence consistency; reconcile the quoted capture.

## CHECKS SUMMARY

1. Q1 catalog: PASS. `iopb.cpp` has exactly 11 plain `SpinLockGuard` takes (72,92,106,124,148,162,167,177,192,223,237), zero `IrqGuard` — anchor confirmed. `g_stop_lock` 4, DeathNotify 9, Notify 9 (`notify.cpp:35,72,101,189,195,249,256,269,280`), zombie 6 — counts match. "Already safe" verified: PosixTime all `IrqSpinLockGuard` (`posix_time.cpp:116..770`, 18 sites); TimerWheel `IrqGuard`+`try_lock`+skip (`timer_wheel.cpp:141-142,241-242`), rest `IrqSpinLockGuard`; wake mailbox publisher in `IrqGuard` (`scheduler_smp.cpp:128`), drain in IPI ISR. Classification sound.
2. Shape (b): PASS. Holder-side IRQ-off removes the preempted-leaf-holder state; no cataloged preemptible holder path remains under `scheduler_lock_` (all 5 converted; `PagerRegistry::watchdog_scan` try-and-skip wrapped). Alternatives (a)/(c)/(d) correctly rejected.
3. IrqSpinLockGuard: PASS. Exists; ctor saves IF→cli→`lock_irq_atomic`, dtor `unlock`→sti-if-entry-IF (`irq_spinlock_guard.hpp:19-57`) — correct ordering. Nested in outer `IrqGuard`: entry IF=0 → no sti, no depth mutation → balanced. Reuses `lock_irq_atomic`→`spinlock_note_acquire(this, rank_)` (`spinlock.hpp:95-99`) → no new rank, no ledger row.
4. WCET: PASS. `GDT::iopb_load` is a bounded 8192-byte TSS bitmap copy (`gdt.cpp:163-166`), no alloc/log/wire. `set_task_ready` (nested under converted Notify lock) takes its own `IrqGuard` (`scheduler_registry.cpp:548-550`); `defer_required()` sends console bytes to ring at IF=0 (`console_tx.cpp:161-169`). No I/O or unbounded loop inside converted leaf regions.
5. #718 interaction: PASS. Both landed commits present (`e8dcebd77` clear/pub+apply gate, `1faab3642` console deferral). Clear helper `clear_pending_switch_atoms` has its own `arch::IrqGuard` (`scheduler_switch.cpp:122,126`) and is explicitly out of diff scope; fail-closed/INV-APPLY/CLR untouched; `SchedulerLockGuard` drain order untouched.
Anchors: iopb.cpp 11 takes ✓; `switch_to_task` → `arch::iopb_switch_to(next)` at `scheduler_switch.cpp:899` ✓.

## REQUIRED PLAN CHANGES (all non-blocking)
- Fix step 5/AFFECTED FILES qualifier: `arch::IrqSpinLockGuard` → `sync::IrqSpinLockGuard`.
- State WCET as holder-bounded (`lock_irq_atomic` is an unbounded spin), not loop-bounded.
- Document that `IrqSpinLockGuard` is invisible to `irq_guard_depth`-based predicates.
- Resolve `Notify::remove_waiter` guard choice (document or use outer-IrqGuard+ParkLockGuard).
- Reconcile LOCKDUMP `cur` value (2 vs 16) in Q1.

DECISION: APPROVED
