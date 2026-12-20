# AUDIT REPORT 20261219T114941Z — PLAN RE-AUDIT r2 #722/#718
ARTIFACT: docs/specs/scheduler-invariant-remediation-722-718.md (r2 @ dd63e2815; r1 @ 4af0b5fc1)
TREE: fix/722-scheduler-discipline @ dd63e2815. Read-only; no code run.

## FINDINGS
(no [S1]/[S2] found)

- [S3] plan:275-287 / tools/sched_lock_scan.py:131-154 — r2 states the four gate preconditions but omits a stable violation identity / baseline-diff rule ("new" is undefined across line shifts), review authority for adding/editing annotation entries (a suppression can hollow the gate), and fail-closed handling of a newly encountered unannotated ambiguous/generic wrapper. WHY: the residual-FN set is accepted once at flip time; a new forbidden call hidden behind a new ambiguous/generic wrapper still escapes silently.
- [S3] plan:199-211 / scheduler_lock_guard.hpp:93-129 — the deferred-hook path needs an explicit owns_/deferred-flag transition: `unlock_defer_hooks()` must not double-unlock and the dtor must run hooks when `!owns_`. WHY: "lock no longer owned" is stated but the bypass of the existing `if (owns_)` hook block is not, leaving one-shot semantics unspecified.
- [S3] plan:242-259 / elf.cpp:903-907 — the Slice D "tracked owner/follow-up" lacks a concrete issue number, decision criterion, and interim guard. WHY: a known cross-CPU rsp0 corruption hazard ships with documentation only, so closure evidence must include the ownership answer, not just the test.

## CHECKS SUMMARY
- Slice C reverse destruction: guard declared before `ig`; `IrqGuard` dtor (`if (irq_was_) sti()`, irq_guard.hpp:218-219) runs before guard dtor, so IF is restored before hooks: YES. At observed IF=0 callers `irq_was_=false` ⇒ IF stays 0 ⇒ console drain is a no-op exactly as claimed (`defer_required()` console_tx.cpp:161-168; `console_flush_safe_point()` :210-216).
- Park hook harmless: `lockpark_service_hook()` (global_state.cpp:1849-1869) requires `interrupts_enabled()` && `irq_guard_depth_own()==0` && cur==latched && BLOCKED; `resched_park_until_dispatched` re-checks state/current/magic (scheduler_tick.cpp:1717-1725). Park cannot `sti()` inside a masked region nor park a wrong task: argument SOUND.
- Slice D contradiction accurate: per-CPU GDT/TSS registration (per-cpu-smp.md:85) vs CPU0-gated "shared TSS" (scheduler_switch.cpp:874-877, global_state.cpp:1496-1500), elf.cpp:903-907 ungated: VERIFIED. Gating risks AP user tasks; "no change + documented hazard + follow-up" defensible: YES.
- Static gate: four r2 preconditions present in §4; current tool remains report-only (global `seen`, `len(bodies)!=1`/GENERIC skip, `--depth 7`). Adequate as a gate-flip checklist; residual gaps are S3 above.
- Slice A no-double-charge argument correct: `charge_exec` only at :174/:508, `stamp_exec` only at :197/:509; `set_current`/`restore_preempted_current` (:302-403) do not bill; post-resolution self-switch no-op :589-597 bills the runner: YES.
- Slice B nested-discard precondition correct: `s_discard_rsp`/`s_discard_armed` are `[CONFIG_MAX_CPUS]` (scheduler_switch.cpp:71-72); clobber stated as unchanged precondition: YES.
- No NEW S1/S2 introduced by r2 edits.

## REQUIRED PLAN CHANGES
1. Complete the gate-flip checklist: violation identity + baseline diff, annotation approval authority, fail-closed on unannotated ambiguous/generic wrappers, re-review of residual FN set on each change.
2. Specify `unlock_defer_hooks()` owns_/deferred-flag transitions so hooks run exactly once with no double unlock.
3. Name the Slice D follow-up issue/owner and the shared-vs-per-CPU decision criterion as a closure prerequisite.

DECISION: APPROVED
