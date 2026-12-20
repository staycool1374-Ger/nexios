# AUDIT REPORT 20261219T191610Z
PLAN RE-AUDIT r2: audits/plan-718-arm-owner-redesign.md (r2) — issue #718, branch fix/722-scheduler-discipline
PRIOR: audits/report-20261219T191139Z-718-arm-owner-redesign-plan.md (REJECTED)
VERDICT BASIS: static review of r2 + tree anchors (no tests run)

## FINDINGS
- [S2] apply-class field still hand-waved — plan:16-19 cite "see Step 2" but plan:86-100 never defines it:
  no value domain, no per-arch semantics, no publisher site, no clear/restore handling, no invariant/test; AFFECTED FILES
  omit it. Claim "depth 0 publishes … admitted by class" also rests on nothing (rv64 whitelist denies depth<2:
  src/kernel/arch/riscv64/syscall_entry.S:254-260). WHY: implementer cannot implement the advertised gate input.
- [S2] discard arms fail the window check — plan:90-93 ("live_rsp in [base,top)" else abort; discard array stays
  file-static, plan:31) vs src/kernel/task/scheduler_switch.cpp:191-192,1324-1341. A discard arm deliberately saves
  a foreign live RSP into s_discard_rsp while publishing save_window_of(exiting, live_rsp) = exiting's kstack; the
  existing C hook exempts `save == discard` (file-static). Out-of-window reject would trip on every legitimate
  INV-H2-DISCARD-1 arm; no exemption or published class is specified. WHY: false rejects of the terminating path.
- [S2] pre-save reject names the wrong asm path, missing rv64 state symmetry — plan:28-31,88-93 vs
  x86_64/isr_stubs.asm:502-565 (`.abort_arm` = clear_arm+restore_preempted_current; `.abort_switch` = TSS fixup
  only, relies on validator drop_arm), riscv64/syscall_entry.S:318,333,450-463 (fixup only; no clear-arm label/call),
  core/global_state.cpp:1479-1513. At the pre-save point the validator has NOT run; jumping `.abort_switch` leaves
  the arm uncleared and preempted-current/target asymmetric until an RMS tick. x86 `rbx=old rsp` is set only after
  the save (:319). WHY: plan must name `.abort_arm`+clear path per arch (rv64 call to clear_arm) and rbx setup.
- [S2] predicate and oracle/reject stage contradiction — plan:90 ("or base==0") vs scheduler_switch.cpp:201-202
  (base==0/top==0 treated as MISMATCH, fail-closed); admitting base==0 in asm is fail-open and disagrees with
  INV-SAVE-OWNER-1 already implemented (docs/specs/scheduler.md:121). Step 2 (:91-93) says active reject+abort while
  INVARIANTS/SIL RISKS (:132-133,148-152) say oracle is detect-only until zero disagreements; "asserts the whitelist
  decision agrees" compares two different predicates unspecified. WHY: which gate is operative is undecided.
- [S3] INV-ARM-OWNER-1 text (plan:135-136) has no arch scope; aarch64 no-op only appears in Step 2 parenthetical
  (:97) / affected files (:120) — state scope in the invariant. r1 requirement to reconcile spec INV-3 (depth<=2)
  and INV-DS-11 (docs/specs/scheduler.md:105,116) with rv64 depth>=2 is dropped from r2.
- [S3] Step 1 gate macro unnamed and asm-visible switch unspecified; C helper constraints (IF=0, lock-free, no
  logging/allocation, bounded) unstated; TEST STRATEGY omits nested-IPI deny, #678 seam, discard-arm case.
- [S3] plan:32-36 "in-flight force path … each publishing the window" is inaccurate: the force path
  (scheduler_switch.cpp:1189-1192) only sets force_apply and returns; the standing arm keeps its own window.

## CHECKS SUMMARY
1. S1: equality claim dropped, whitelist explicitly operative — OK; apply-class field undefined (S2).
2. Window readable in asm before the save on x86/rv64 (extern "C" globals global_state.cpp:88-89) — OK; reject
   disposition misnamed / rv64 symmetry gap (S2); discard false-reject (S2); base==0 ambiguity (S2).
3. Probe: own CONFIG_DEBUG gate, cpu field, latch, counter, runner from live-RSP stack-range owner (save_window_of
   precedent scheduler_switch.cpp:81-91) — sound now; S3 nits only.
4. Publishers named (switch_to_task, switch_away_from_terminating_impl), force kept per consolidation r3
   (audits/plan-722-consolidation.md:127), aarch64 no-op stated, restore/restore_state re-validation + clear order
   stated — resolved (S3 invariant-scope nit).
5. Step 3: 3.1 names wake_mailbox_count_/slots + boundary clear (scheduler_snapshot.cpp:150-154,201-205) with
   predicate; 3.2 references APPROVED bsp-tick r2 I2 (audits/plan-718-bsp-tick.md:60-87, report …101508Z);
   3.3 criterion stated — resolved ("N ticks" undefined, S3).
6. New S2: discard-arm window exemption; pre-save abort path/state symmetry; timing/Gate contradiction.

## REQUIRED PLAN CHANGES
1. Either specify the apply-class field fully (domain, per-arch value, publisher, clear/restore order, invariant,
   tests, aarch64) or delete it and the "admitted by class" claim. 2. State the discard-arm exemption for the window
   check (how asm identifies the discard sink without violating the file-static rule, or publish the sink).
3. Name the real state-symmetry path per arch before the save: x86 `.abort_arm` (rbx=rsp set first), rv64
   clear_arm+restore_preempted_current call, aarch64 no-op. 4. Fix `(or base==0)` to match the fail-closed C hook;
   pick staged detect-only vs reject and state the operative gate + agreement predicate. 5. Add invariant arch
   scope and the INV-3/INV-DS-11 spec reconciliation.

LIMITATION: read-only audit; no test/build execution performed.
DECISION: REJECTED
