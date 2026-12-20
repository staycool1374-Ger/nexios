# AUDIT REPORT 20261219T120635Z — #722 Slices B+C code (commit 17972c873)
PATCH: audits/pending_patch.diff
FILES: src/kernel/task/scheduler.hpp, src/kernel/task/scheduler_lock_guard.hpp, src/kernel/task/scheduler_switch.cpp
TREE: fix/722-scheduler-discipline. Read-only static audit; no build/test/QEMU run.

## FINDINGS
(no [S1]/[S2] found)

- [S3] scheduler_lock_guard.hpp:128-134 — `unlock_defer_hooks()` is a public opt-in API whose "IRQs masked until dtor" precondition is documented but not asserted; the only caller today declares `ig{}` correctly. WHY: a future caller could defer the park hook into an unmasked window; add an `irq_guard_depth_own()>0` ENSURE or narrow access.
- [S3] scheduler_switch.cpp:1079 — stale comment "Scope for scheduler_lock_ — released before the IRQ-guarded publish step" after the scope merge. WHY: release now occurs inside that scope under `ig` at :1202; the comment contradicts the new protocol.
- [S3] scheduler_switch.cpp:579 — `idle_note_progress()` moved with the accounting block although approved plan §Slice A states it "stays where it is". WHY: benign (same args, same paths, no return in between) but a plan-fidelity deviation worth recording.
- [S3] scheduler_switch.cpp:1223-1225 — `s_discard_rsp[cpu]` remains one word per hart; nested discard-on-same-hart still clobbers it. WHY: explicit accepted precondition in plan §Slice B, not introduced here; keep tracked as residual.

## CHECKS SUMMARY
- Discard mode: `s_discard_armed` has zero references tree-wide; both public entries delegate to `_impl(exiting,true|false)`; all three early returns (:1089/:1099/:1150) exit pre-publish and drop the local mode; publish selects `s_discard_rsp[cpu]` only under `discard_save && cpu<MAX` (:1223): YES.
- Lock guard: `unlock_defer_hooks()` no-ops on `!owns_`, clears `owns_` before decrement/unlock, never double-unlocks; depth decremented once; `hooks_deferred_` set iff depth hits 0 and cleared first in dtor; `if(owns_)` block + `unlock()` byte-equivalent to main, so the other 38 scopes are unchanged: YES.
- Destruction order: `guard`@:1081 declared before `ig`@:1201 in one scope ⇒ `ig` dtor restores IF, then guard dtor runs deferred hooks. Hooks fire after arm + `force_apply` published; `lockpark_service_hook` requires `interrupts_enabled && irq_guard_depth_own()==0 && cur==latched && BLOCKED`, and `resched_park_until_dispatched` rechecks state/current/magic; no competing arm can be published by the hook: SAFE.
- IRQ discipline: IrqGuard now spans lock release + TLS/next_id/gen/save_target/force_apply publish; bounded region (no lock take, allocation, logging or I/O); S582-TERM-HOLD branch and generation/save order unchanged; no new IRQ-off-unbounded window: YES.
- Accounting move (Slice A, present in this diff): no return between old :505-513 and new :568-580; `set_current`/`restore_preempted_current` never bill; self-switch no-op now bills the physical runner: YES.
- Cross-arch: `arch::IrqGuard` and `s_discard_rsp[]` are arch-generic; x86 CR0 block unchanged inside publish; no arch-gated asymmetry: YES.
- Process: approved plan §2 carries graphify + vault queries with dispositions (issue #722); fresh graphify query and vault 'jarvis' search run this audit (vault 0 hits, ignored) — check #7 closed. No test pass-claim submitted with this diff, so evidence check #11 is not a code-audit finding. No test files in patch (assertion-masking N/A).

## REQUIRED CHANGES
None blocking. Optional: fix the :1079 comment, assert `irq_guard_depth_own()>0` in `unlock_defer_hooks()`, and record the two plan deviations/residual above.

DECISION: APPROVED
