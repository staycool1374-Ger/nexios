# CODE AUDIT — #718 INV-SAVE-OWNER-1 (commit 18076b7d6)

Tree: branch `fix/722-scheduler-discipline` @18076b7d6 (working tree matches commit for `src/kernel`).
Patch: `audits/pending_patch.diff` (511 lines). Plan: `audits/plan-718-save-owner-impl.md` r3 (APPROVED).
Spec: `docs/specs/scheduler.md:121` INV-SAVE-OWNER-1 now `[IMPLEMENTED]`.

## FINDINGS

(no S1 or S2)
- [S3] `src/kernel/task/scheduler.hpp:1700-1711` — SwSlots writer-table doc still lists only the republish/arm writers; it never names `save_rsp_to`/`save_stack_base`/`save_stack_top` writers or the `set_current_ptr` save-owner hook. Plan step 11 required updating this doc. WHY: writer enumeration is the contract reviewers use to prove no writer was missed.
- [S3] `src/kernel/task/scheduler_switch_internal.hpp:50-58` — clear-helper contract still lists steps (1)-(4) without the new `save_stack_base/top = 0` stores (`scheduler_switch.cpp:149-151`). WHY: INV-CLR-1 extension (window zeroed with the arm) is not reflected in the contract doc.
- [S3] `src/kernel/task/scheduler_switch.cpp:173,216` — `s_save_owner_postcas_gen_mismatch` is incremented on the post-CAS generation recheck but has no accessor and no reader in any build. WHY: unobservable residual-window diagnostic; expose or drop.
- [S3] `src/kernel/task/scheduler_snapshot.cpp:27` — include `<kernel/task/scheduler_switch_internal.hpp> // #718 save-owner hook`; the hook/discard decls are in `scheduler.hpp:102-111` (already included); this include is unused for the hook. WHY: misleading comment.
- [S3] `src/kernel/core/global_state.hpp:78` (and `scheduler_debug.cpp:722`) — 88-col lines (>80 warning). Cosmetic; `validate_style.py --root src/kernel` reports 0 errors, 2624 warnings.

## CHECKS SUMMARY

1. Claims vs code: PASS. Both arm sites publish base/top relaxed → RELEASE fence → `save_rsp_to` RELEASE (`scheduler_switch.cpp:1123-1129`, `1330-1337`); `save_window_of` harness boot range keyed on live RSP (`:81-91`); clear zeroes base/top after save=null+fence before generation (`:149-166`); hook order gen0 ACQ → save ACQ → null/discard return → base/top → gen1 ACQ recheck → mismatch → CAS ACQ_REL → H2_REC(`H2_EV_SKIP`, gen, current gen, `H2_SKIP_SAVE_OWNER`) + count (`:180-226`); `set_current_ptr` wraps store+hook in one `IrqGuard` (`scheduler.hpp:1783-1791`); `restore_percpu` restores atoms then validates with restored current's `task_stack_ptr` (`scheduler_snapshot.cpp:179-198`); `restore_state` clears BSP save/base/top before `set_current_index` (`:230-237`); `clear_switch_globals` zeroes base/top (`:303-306`); pod fields (`scheduler.hpp:73-74`); tag `global_state.hpp:78`.
2. INV-CLR-1: PASS. save=null RELEASE → RELEASE fence → window zero → load fields/next=MAX/force=0 → generation fetch_add RELEASE last.
3. Hook safety: PASS. No lock/allocation/logging/loop (H2_REC is a debug-gated lock-free ring store; counter is one relaxed fetch-add); own IrqGuard masks same-CPU publishers/clearers; ABA (same pointer re-published between gen1 and CAS) requires a same-slot re-arm by the owning CPU, excluded by the IRQ mask; cross-CPU clears only null the slot so CAS fails; post-CAS generation recheck counter present.
4. `set_current_ptr` IrqGuard nesting: PASS. `IrqGuard` saves `irq_was_`, balances depth/owner on 0↔1; nested in a held guard or ISR (IF=0) never re-enables interrupts; no lock rank taken.
5. `restore_percpu` placement: PASS. Hook after current-cache + atom restore, before mailbox; `publish_carry_live` runs inside the quiesce window (`test_isolate.cpp:1954..3437`, call `:1248/2782`); remote clear+republish residual same as pre-existing slot writes; candidate RSP 0 = fail-closed.
6. Pod growth: PASS (no break). `offsets` derive from `sizeof(SchedPerCpuPod)` (`test_isolate.cpp:199-205`); selftest 165/165 history row 18:29. QE on testbed to verify `s_verify_pod`/total-size chain and snapshot-armed edge cases.
7. Cross-arch: PASS. No arch-specific code added (`save_window_of` and hook arch-neutral); `_stack_start/_stack_end` declared `global_state.hpp:87-90` and defined by all three linker scripts; `build/meson-aarch64` / `meson-riscv64` rebuilt 18:29; arch rows 18:30 (arch_aarch64 39/39, arch_riscv64 32/32) are in working tree only (uncommitted).

## REQUIRED CHANGES

None blocking (no S1/S2). Optional/non-blocking: apply the S3 doc/cleanup items; style at 0 errors. QE lane (not this commit): add `test_save_owner` stub contracts, update fixtures that store `save_rsp_to` directly, commit arch-testhistory rows.

DECISION: APPROVED
