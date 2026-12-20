# PLAN RE-AUDIT r3 (TIGHT SCOPE) — #718 save-owner impl (INV-SAVE-OWNER-1)

Artifact: `audits/plan-718-save-owner-impl.md` (r3, 419a70874). Prior: r2 report `audits/report-20261219T172016Z-718-save-owner-impl-plan-r2.md` (REJECTED).
Tree: branch `fix/722-scheduler-discipline` @419a70874. Read-only; `git diff 7da6d1ae1 419a70874` reviewed line-by-line.

## CHECKS SUMMARY

1. Step 6 (plan :81): PASS. `save_window_of(TaskControlBlock &t, uint64_t live_rsp, uint64_t &base, uint64_t &top)`, boot range iff harness && live_rsp in `[_stack_start,_stack_end)`; `publish_x86_kstack_bounds` (`scheduler_switch.cpp:81-95`, predicate `task_stack_ptr(&next)`) kept separate/unchanged. INV-CTX-RSP (:66) agrees.
2. Steps 8/9 (plan :83-84): PASS. Step 8 passes `cur_rsp` (in scope at `scheduler_switch.cpp:615`, captured :512); step 9 captures `const uint64_t live_rsp = sched_switch::current_sp()` under the lock inside `SchedulerLockGuard` (:1079) before `guard.unlock_defer_hooks()` (:1203); gen-bump-before-arm order (:1213/:1227) preserved.
3. Step 10 (plan :85-97): PASS. Order is gen0 ACQ -> save ACQ -> null/discard return -> base/top relaxed -> gen1 ACQ recheck -> mismatch -> CAS ACQ_REL -> count/record on CAS success only; residual clear+republish window documented; `H2_REC(H2_EV_SKIP, gen0, current_gen, H2_SKIP_SAVE_OWNER)` matches `scheduler_debug.cpp:174-175` SKIP a/b/c shape; tag-enum extension in AFFECTED FILES (:48). Residual race is narrower than stated (cross-CPU clear changes the value so CAS fails; same-address republish needs the same-CPU publisher, masked by IrqGuard) — conservative, sound.
4. Step 12 (plan :99-104): PASS. `set_current_index` at `scheduler_snapshot.cpp:206`, `save_rsp_to[0]` clear :235, generation store last :244; BSP clear (save/base/top) moved before :206; capture (:129-151)/restore (:153-186) use `__atomic_load_n`/`__atomic_store_n`; `scheduler_switch_internal.hpp` (:47), `scheduler_debug.cpp` (:48), `publish_carry_live` (`test_isolate.cpp:1189`, step 11 :98), SwSlots writer-table doc (`scheduler.hpp:1673-1686`, :98), `scheduler_integrity.hpp` include note all present.
5. QE stub (plan :111): PASS. `set_current_task` ONLY (never `set_current_ptr`), generation-unchanged assertion, context byte-unchanged, discard-word + count delta 1 assertions present.

## FINDINGS

(no S1 or S2)
[S3] `audits/plan-718-save-owner-impl.md:50` — AFFECTED FILES scheduler_switch.cpp bullet still describes "arch-neutral `stack_window_of()` helper shared by x86 `publish_x86_kstack_bounds` (81-95) and the new save-bounds publisher (64-97)", contradicting step 6 (:81) and INV-CTX-RSP (:66). WHY: stale r2 text; fix before code time so no implementer re-introduces the shared/load-side predicate.
[S3] `audits/plan-718-save-owner-impl.md:94` — "A post-CAS generation recheck increments a debug counter when it differs" names no counter, declaration site, or affected-file entry. WHY: unspecified symbol; name it (e.g. file-static relaxed atomic in scheduler_switch.cpp + accessor if asserted) or drop the sentence.
[S3] `audits/plan-718-save-owner-impl.md:49` — AFFECTED FILES scheduler.hpp bullet omits the SwSlots writer-table doc update (`scheduler.hpp:1673-1686`) required by step 11 (:98). WHY: doc edit is in the step, not the file bullet; harmless but list it.
[S3] `audits/plan-718-save-owner-impl.md:83` — `cur_rsp` cited at `scheduler_switch.cpp:511`; actual capture is `:512`. WHY: line drift only.

## REQUIRED PLAN CHANGES

None blocking. Prior r2 S2-1/S2-2 and 5x S3 are resolved in the normative text. Optional: apply the four S3 text corrections above (stale line :50 is the one worth fixing before implementation).

DECISION: APPROVED
