# PLAN AUDIT — #718 save-owner implementation (INV-SAVE-OWNER-1)

Artifact: `audits/plan-718-save-owner-impl.md` (basis `audits/plan-718-save-owner.md` r4).
Tree: branch `fix/722-scheduler-discipline`. Read-only audit.

## FINDINGS

- [S2] **Harness boot-stack window keyed on saved context, not the live RSP.**
  `audits/plan-718-save-owner-impl.md:24,39` / `src/kernel/task/scheduler_switch.cpp:81-97`:
  `stack_window_of(t)` chooses the boot-stack range only when
  `task_stack_ptr(&t)` lies in `[_stack_start,_stack_end)`. That predicate is
  correct for the x86 LOAD side (`load_rsp_from = task_stack_ptr(next)`), but the
  SAVE value is the live RSP at apply, not `task_stack_ptr(t)`. While the
  harness runs on the boot stack with a stale/initial saved context.rsp (outside
  the boot range; initial frame is on its TCB kstack), the arm publishes the TCB
  kstack bounds. A runner write while that arm is pending (set_current_task /
  registry / lifecycle / integrity-repair hook or restore_percpu) then sees the
  live boot-stack RSP outside the window and re-points a *legitimate* harness
  save to discard — harness context.rsp goes stale (the H2 freeze hazard the
  plan claims to preserve, line 81). Fix: pass the arm-time live RSP
  (`cur_rsp` already captured under lock at `scheduler_switch.cpp:497-500`;
  `current_sp()` under lock in `switch_away_from_terminating_impl`) into the
  save-bounds helper and select boot-stack bounds iff owner == harness AND that
  live RSP is in `[_stack_start,_stack_end)` (or admit either harness range).

- [S2] **Hook store can resurrect a concurrently cleared arm (INV-CLR-1).**
  Plan step 10 (`plan-718-save-owner-impl.md:45-49`) does load save (ACQUIRE) ->
  load base/top -> plain RELEASE store of discard. `clear_pending_switch_atoms`
  runs cross-CPU via `Scheduler::cancel_pending_switch_cpu`
  (`scheduler_smp.cpp:50-75`: `quiesce_enter()` loop, `invalidate_pending_switch_to`
  on task removal). Interleaving: hook on owning CPU c loads old non-null save
  (IRQ mask is same-CPU only); CPU A clears save=null, base=top=0, gen++;
  hook reads base/top=0 -> mismatch -> stores `&s_discard_rsp[c]` *after* the
  clear, leaving save_rsp_to non-null post-clear and violating the plan's own
  INV-CLR-1 claim (line 22). Plan concurrency section (lines 26-27) only rules
  out a remote epilogue, not a cross-CPU clear. Fix: replace load+store with a
  single `__atomic_compare_exchange_n(&save_rsp_to[slot], &observed, discard,
  false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)` (count/record only on success),
  and snapshot/recheck the slot generation so a re-published arm (even with the
  same pointer) is not clobbered.

- [S3] H2 record shape mismatch: `H2_EV_SKIP` is documented as a=captured gen,
  b=current gen, c=reason tag (`scheduler_debug.cpp:174-175`); plan line 50
  records (live_rsp, save, tag). Update the call or the doc + tag list.

- [S3] `restore_state` order: `set_current_index()` (`scheduler_snapshot.cpp:213`)
  reaches the new `set_current_ptr` hook before the BSP clear (lines 226-244),
  so a pre-restore stale arm can be re-pointed/counted during restore. Clear
  BSP save/base/top first or suppress/accept + document.

- [S3] Mixed atomic/plain accesses: plan line 25 states all new array accesses
  are `__atomic_*` (§11.6), but step 12 (lines 55-56) uses plain assignment in
  `capture_percpu`/`restore_percpu` for the new arrays. Use atomic loads/stores
  consistently.

- [S3] QE stub `test_save_owner_rewrite_to_discard` (line 66) says call
  `set_current_ptr` — private (`scheduler.hpp:1759`); `set_current` clears the
  arm before `set_current_ptr` (`scheduler_switch.cpp:338-376`) so it cannot
  drive the hook. Drive via `set_current_task` only; add a generation-unchanged
  assertion and a live-RSP boot-stack window case.

- [S3] AFFECTED FILES omits `scheduler_switch_internal.hpp` (hook/discard decls
  per step 10) and the `scheduler_integrity.hpp` include in snapshot.cpp; also
  update the SwSlots writer-table doc and add `arch_aarch64`/`arch_riscv64`
  class legs (or justify smp_sched-only) per Cross-Arch Parity; list test-only
  `publish_carry_live` (test_isolate.cpp:1189) in the writer enumeration.

## CHECKS SUMMARY

1. Publisher order (base/top -> RELEASE fence -> save) at both arm sites, clear
   order before gen bump, pod fields: specified correctly (steps 7-9, 12).
2. Hook in `set_current_ptr` covers all production runner-cache writers
   (set_current clears first; save cleared before `scheduler_on_context_switch`
   on x86/aarch64/riscv64); IrqGuard spans store+hook; restore_percpu candidate
   (restored valid current's `task_stack_ptr`, else 0 fail-closed) is sound.
3. Legitimate-save redirect: harness boot stack FAIL (S2 above); set_current /
   H2-RESTORE safe (arm cleared first); discard idempotence sound; terminate and
   foreign-stack paths fail-closed.
4. Discard re-point: per-hart sink safe, generation untouched, but cross-CPU
   clear race FAIL (S2 above).
5. Zero-bounds fail-closed, H2 tag home (`global_state.hpp:78`), counter,
   debug/release parity, no-asm cross-arch: OK; ring record shape S3.
6. QE stubs/coverage, affected-file list, rollback single-revert and test order:
   S3 gaps only.

## REQUIRED PLAN CHANGES

- Fix the save-side window helper to key the harness boot-stack range on the
  arm-time live RSP (not `task_stack_ptr`), both arm sites.
- Make the hook re-point conditional: atomic CAS `observed -> discard` (+ gen
  recheck), count/record only on CAS success; document the cross-CPU clear race.
- Address the S3 items (H2_REC shape/doc, restore_state clear order, atomic
  consistency in capture/restore, QE stub wording/assertions, affected-file and
  arch-class/test-order list).

DECISION: REJECTED
