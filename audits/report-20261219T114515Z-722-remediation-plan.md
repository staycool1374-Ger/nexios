# AUDIT REPORT 20261219T114515Z — PLAN AUDIT #722/#718
ARTIFACT: docs/specs/scheduler-invariant-remediation-722-718.md (plan only)
TREE: fix/722-scheduler-discipline @ 4af0b5fc1 (main @ 20bd6f1cd). Read-only; no code run.

## FINDINGS

- [S2] Slice C / scheduler_lock_guard.hpp:93-113, console_tx.cpp:161-168, irq_guard.hpp:176-220 — Hook-factoring mechanism is unspecified and the proposed "invoke once after the IRQ guard is dropped" is a no-op under the exact caller condition the plan cites. `IrqGuard` restores `irq_was_`; observed entries are IF=0, so after the guard IF stays 0 and `console_flush_safe_point()` still returns at `defer_required()` (`!interrupts_enabled()`). Suppressing the guard's own hooks to avoid double-invocation would be a global change hitting all 39 scopes. WHY: "Preserve SchedulerLockGuard hooks" cannot be satisfied as written; either console bytes stay unflushed here or the guard is changed globally without proof.

- [S2] Slice C / scheduler_tick.cpp:1753-1760, 1688-1745 — The park hook can `sti()` (`resched_park_until_dispatched`:1727) from the guard dtor. If the guard releases while the new outer IrqGuard is active and the latch is ParkCurrent, interrupts are re-enabled inside the masked region, re-opening the exact competing-arm window Slice C must close. WHY: the "no timer/ISR can publish between release and arm" proof is unmet unless park service is also deferred past the IRQ guard, with a non-global mechanism.

- [S2] Slice D / elf.cpp:903-907 — `set_tss_rsp0(tcb->kernel_stack_top)` is called with no CPU0 gate after `is_user_=true`, unlike scheduler_switch.cpp:877/1179 and global_state.cpp:1494-1500 which are explicitly CPU0-gated ("an AP-side rebind would corrupt the BSP's ring-3→0 stack"). WHY: the plan's documentation premise "CPU0-gated shared TSS" is contradicted by this site; an AP exec of a user task rebinds the shared rsp0 to an AP stack. The plan under-rates TSS scope; either fix or document this site as a known hazard with a tracked follow-up.

- [S2] Static enforcement / tools/sched_lock_scan.py:131-154, 84-119 — As a build gate the scanner has false negatives: `reach()` uses one global `seen` set across all roots (a wrapper reached from a second entry is dropped), `len(bodies)!=1` and GENERIC names are never followed, and transitive depth is capped (--depth 7). WHY: "fail only when a new unannotated/forbidden call is introduced" is not reliably enforceable; deep or ambiguous new violations can escape the gate.

- [S3] Slice A / scheduler_switch.cpp:508-513, 574-577, 589-597 — Placement is safe: `set_current` and `restore_preempted_current` contain no charge_exec/stamp_exec (no double-charge), owner binding handles boot-stack/foreign-RSP, and there is no return between the old (508) and new (after 577) sites except the post-resolution self-switch at 589, which now correctly bills the physical runner. But `dispatch_step(ChargeStamp)`:513 and `idle_note_progress`:512 remain before actual charge/stamp; move/annotate or a #347 contract test may mismatch.

- [S3] Slice B / scheduler_switch.cpp:71-72, 1056, 1205-1207 — Replacement is complete over all 5 references; invocation-local mode removes the stale flag. `s_discard_rsp[cpu]` remains a per-hart word; nested discard-on-same-hart clobber is unchanged and should be stated as an explicit precondition.

- [S3] Slice C / console_tx.cpp:210-216 — If the post-release flush is made to work (IF=1), it now runs after force_apply=1 with a live arm; bounded, but document the ordering change.

## CHECKS SUMMARY
- Retrieval artifacts (graphify + vault queries with dispositions) present in plan §2: PASS (check 7).
- Slice A "charge only resolved physical runner" consistent with stamp_exec(next): YES — charging uses resolved `current`, stamping uses incoming `next`; no skip/double on any return path.
- Slice B early return :1076-1080 drops the local mode correctly; publish selects discard word only for the requesting invocation: YES.
- Slice C dtor/console predicates checked: console rejects IF=0; park self-manages IF (no deadlock) but can sti inside the new masked region: GAP (S2).
- Slice D justification (page_table==0 ⇒ ring-0-only target; only BSP loads TR) correct in-principle on x86_64; no-op on aa64/rv64: YES, but ungated elf.cpp site (S2).
- Cross-arch: charge/stamp, mode enum, IrqGuard are arch-neutral; x86-only TSS docs must not imply aa64/rv64 behavior. Odds: acceptable.
- Rollback is slice-granular; no new allocation/lock rank proposed: PASS.

## REQUIRED PLAN CHANGES
1. Slice C: specify the exact local mechanism (a hook-suppressing guard variant or explicit flag) that defers BOTH park and console hooks past the IrqGuard without editing SchedulerLockGuard globally; prove IF=1-at-entry callers cannot double-invoke; add the "no ISR between release and arm" proof over all callers, including the in-flight early return.
2. Slice C: resolve whether the console safe-point is actually serviced at IF=0 callers; if not, drop the "preserve console hook" claim and state deferral to the next safe point explicitly.
3. Slice D: either gate elf.cpp:906 on CPU0 or document it as a known cross-CPU rsp0 hazard with a tracked owner/follow-up; otherwise the "CPU0 shared-TSS" statement is inaccurate.
4. Static enforcement: require per-root `seen` (or per-path), resolution of ambiguous/multi-definition wrappers via the annotation table, and a stated depth bound with the residual false-negative set enumerated before this is called a gate.
5. Slice A: move or annotate the ChargeStamp dispatch_step marker; state the no-double-charge argument (set_current/restore do not bill) in the plan.

DECISION: REJECTED
