# PLAN RE-AUDIT (r2) — #718 save-owner implementation (INV-SAVE-OWNER-1)

Artifact: `audits/plan-718-save-owner-impl.md` (r2, 7da6d1ae1). Prior: `audits/report-20261219T171715Z-718-save-owner-impl-plan.md`.
Tree: branch `fix/722-scheduler-discipline`. Read-only audit.
Key observation: `git diff 80831ba80 7da6d1ae1` adds ONLY the "r1 AUDIT FINDINGS - RESOLUTION" header (plan lines 5-44). AFFECTED FILES / INVARIANTS / STEP-BY-STEP / TEST STRATEGY / RISKS are byte-identical to r1, so the header's "RESOLVED" claims contradict the normative implementation steps.

## FINDINGS

- [S2] **S2-1 unresolved in normative steps.** `audits/plan-718-save-owner-impl.md:79` (step 6) still defines `stack_window_of(TaskControlBlock &t, base, top)` with the `task_stack_ptr(&t)` predicate; step 8 (:81) still calls `stack_window_of(*current, save_base, save_top)` and step 9 (:82) `stack_window_of(exiting, ...)` — 3-arg, no `live_rsp`; AFFECTED FILES :48 still says one shared helper for `publish_x86_kstack_bounds` and the save publisher; INV-CTX-RSP :64 still says "its saved RSP ... same rule as x86 `publish_x86_kstack_bounds`". The header design (:10-18) IS sound against the tree: the apply-time save is the interrupted runner's live RSP (not `task_stack_ptr(t)`); `cur_rsp` at `scheduler_switch.cpp:511` is in scope at `save_target` final (:615, block ends :699); LOAD-side `publish_x86_kstack_bounds` (`scheduler_switch.cpp:81-95`) validating `task_stack_ptr(next)` is an independent predicate and may stay unchanged. But the termination path names no live-RSP capture site: `switch_away_from_terminating_impl` has no `current_sp()` today and its publish runs after `guard.unlock_defer_hooks()` (~:1190) — specify the under-lock sample variable and point.

- [S2] **S2-2 unresolved in normative step 10; residual race in the header prescription.** Step 10 (:85-91) still specifies load ACQUIRE -> base/top -> plain `__atomic_store_n(&scheduler_save_rsp_to[slot], discard, __ATOMIC_RELEASE)` with unconditional `H2_REC` and `fetch_add` — no CAS, no generation snapshot/recheck, contradicting header :19-26 and INV-CTX-RSP :64 ("stores ... (RELEASE)"). CAS itself is the right shape (count/record only on success is correct). Ordering must be written into step 10: `gen0=load gen` -> `save=load save_rsp_to ACQUIRE` -> null/discard return -> base/top -> `gen1=load gen` -> if `gen1!=gen0` return -> `CAS(save_rsp_to, &save, discard)` ACQ_REL -> on success record/count. Note the residual clear+republish window between the gen recheck and the CAS (same-address re-arm required): document as accepted bounded race or loop with post-CAS gen recheck.

- [S3] **H2 record shape not fixed in step text.** Header :27-29 says `H2_REC(H2_EV_SKIP, captured_gen, current_gen, H2_SKIP_SAVE_OWNER)`; step 10 :90 is still `H2_REC(H2_EV_SKIP, live_rsp, (uint64_t)save, H2_SKIP_SAVE_OWNER)`. Also extend the tag enumeration at `scheduler_debug.cpp:174-175` with `H2_SKIP_SAVE_OWNER`.

- [S3] **restore_state order not fixed in step text.** Header :30-31 says the BSP clear moves BEFORE `set_current_index()`; step 12 :97 unchanged (base/top zero stores added after `save_rsp_to[0]` at `scheduler_snapshot.cpp:235`), while `set_current_index` at `scheduler_snapshot.cpp:206` reaches `set_current_ptr` -> hook while the stale arm is still published.

- [S3] **Atomic consistency not fixed in step text.** Header :32-34 says `__atomic_load_n`/`__atomic_store_n`; step 12 :95-96 still uses plain `out.save_stack_base[c] = scheduler_save_stack_base[c]` / `... = src.save_stack_base[c]` (siblings at `scheduler_snapshot.cpp:139-147,171-182` are plain — state explicitly whether §11.6 atomic is adopted for the new arrays or plain matches siblings; header and step must agree).

- [S3] **QE stub wording not fixed in step text.** Header :35-39 claims `set_current_task`-only + generation-unchanged assertion; TEST STRATEGY :106 unchanged — still "call `set_current_ptr`/`set_current_task`" (private `set_current_ptr`, `scheduler.hpp:1759`) and lacks the generation-unchanged assertion. Boot-stack live-RSP case is only on the matching-window test (:108), not the rewrite-to-discard stub.

- [S3] **Affected-file list not updated.** Header :40-43 claims additions; AFFECTED FILES :45-55 unchanged: no `src/kernel/task/scheduler_switch_internal.hpp` entry (only a conditional include note :51/:99), no SwSlots writer-table doc update (`scheduler.hpp:1673-1686`), `publish_carry_live` (`test_isolate.cpp:1189`) appears only in the header :43 — absent from step 11's writer enumeration :93 and the affected list; arch legs (:112,:115) are unchanged r1 text, not "added".

## CHECKS SUMMARY

1. S2-1 design predicate (header) verified correct vs tree (arm-time live RSP matches apply-time save region; LOAD-side predicate independent); FAIL: normative steps 6/8/9 + affected list still encode the rejected `task_stack_ptr` predicate and omit the termination-path live-RSP capture.
2. S2-2: CAS + gen snapshot/recheck + count/record-on-success is the correct remediation and is stated in the header; FAIL: normative step 10 still has the rejected load+plain-store design; specify exact gen-recheck-before-CAS order and the residual window.
3. S3 x5: all five are stated as resolved ONLY in the header; the corresponding normative step/test lines are unchanged (still r1 text). No new independent S1/S2 beyond the header-vs-steps contradiction (the residual CAS window is an S3 clarification).

## REQUIRED PLAN CHANGES

- Rewrite the normative STEP-BY-STEP text (steps 6, 8, 9, 10, 11, 12), INV-CTX-RSP (:64), AFFECTED FILES (:48-51), TEST STRATEGY (:106) and RISKS to match the r2 header; a resolution header is not an edit to the steps.
- Step 6: `save_window_of(TaskControlBlock &t, uint64_t live_rsp, uint64_t &base, uint64_t &top)` (boot range iff harness && live_rsp in `[_stack_start,_stack_end)`); keep `publish_x86_kstack_bounds` load-side `task_stack_ptr(next)` predicate separate.
- Steps 8/9: pass `cur_rsp` (in scope at `scheduler_switch.cpp:615`) and a new under-lock `live_rsp = current_sp()` captured in `switch_away_from_terminating_impl` before `unlock_defer_hooks()`.
- Step 10: CAS ACQ_REL with explicit gen0/gen1 recheck ordering before CAS, record/count only on CAS success, `H2_REC(H2_EV_SKIP, captured_gen, current_gen, H2_SKIP_SAVE_OWNER)`, document residual clear+rearm window; add `H2_SKIP_SAVE_OWNER` to the `scheduler_debug.cpp:174-175` tag enumeration.
- Step 12: move BSP clear before `set_current_index()` (:206); make base/top capture/restore access kind match the header (atomic) or amend the header claim; add `scheduler_switch_internal.hpp` + `publish_carry_live` (writer enumeration) + SwSlots writer-table doc to AFFECTED FILES; fix QE stub to `set_current_task`-only + generation-unchanged assertion.

DECISION: REJECTED
