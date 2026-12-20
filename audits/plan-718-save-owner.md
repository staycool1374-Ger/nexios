# PLAN #718 - Save-side owner validation at apply (r2)

Status: r4 (r3 + complete runner-writer coverage). Proposal for audit.
Issue: #718. Branch: `fix/722-scheduler-discipline`.

## r1 AUDIT FINDINGS - RESOLUTION (r2)

r1 audit: `audits/report-20261219T135937Z-718-save-owner-plan.md` (REJECTED,
2x S1 + 4x S2).

- **[S1] Decision too late: asm saves before the validator runs.**
  RESOLVED: the decision moves into a tiny pre-save seam called from every
  arch epilogue immediately before the save (x86 `isr_stubs.asm:316`,
  aarch64 `vectors.S:304-310`, riscv64 `syscall_entry.S:303+`). The seam
  returns the target pointer in rax and the asm stores through it.
- **[S1] Cross-arch omission.** RESOLVED: all three epilogues are in
  AFFECTED FILES and in the step list; arch-neutral C seam.
- **[S2] Undefined ring tags / wrong home.** RESOLVED: reuse `H2_EV_SKIP`
  with a new tag `H2_SKIP_SAVE_OWNER = 0x105` defined in
  `core/global_state.hpp` (added to AFFECTED FILES).
- **[S2] Clear sentinel, weak-order fence, snapshot pod.**
  RESOLVED: sentinel `UINT64_MAX` with a validator short-circuit; explicit
  `__atomic_thread_fence(RELEASE)` between the bound stores and
  `save_rsp_to`; `scheduler_snapshot.cpp` / `SchedPerCpuPod` added.
- **[S2] Unsound owner compare / unchecked deref / legitimate mismatches.**
  RESOLVED: the seam does NOT trust `current_on_cpu`. It checks the live RSP
  against the stack bounds published with the arm:
  `live_rsp ∈ [save_stack_base, save_stack_top)` (or the harness boot-stack
  range). No TCB dereference, no id comparison, no UAF.
- **[S2] Snapshot/restore omitted.** RESOLVED: the two new atoms are
  captured/restored with the arm in `SchedPerCpuPod`.
- **[S3] Prefer the existing discard shape / test must assert no
  corruption.** RESOLVED: the seam reuses the existing per-hart discard
  word and the tests assert the TCB context is byte-unchanged on all three
  arches, not just an H2 record.

## r2 AUDIT FINDINGS - RESOLUTION (r3)

r2 audit: `audits/report-20261219T140435Z-718-save-owner-plan-r2.md`
(REJECTED, 1x S1 + 3x S2 + 1x S3).

The asm seam is abandoned. Register liveness in three epilogues (x86 r11/rCX
live across the save, aarch64 x0/x1 scratch, riscv t0/t2) plus the
weak-arch ordering made it high-risk for its benefit. r3 keeps the same
detection (live RSP vs arm-published stack window) but moves the decision to
C++ at the point where the runner identity actually changes.

- **[S1] decision too late / [S2] arch register preservation.** RESOLVED by
  removal: no asm change at all. The decision point is `set_current()` and
  `restore_preempted_current()` (C++), which are exactly the paths that
  change the interrupted runner while an arm can stay pending.
- **[S2] zero-bounds passthrough unsound.** RESOLVED: an arm with
  `save_rsp_to != nullptr` but `base == 0 || top == 0` is treated as a
  mismatch (fail closed -> discard word), never passed through.
- **[S2] weak-arch acquire order.** RESOLVED: reader order is
  `save_rsp_to` (ACQUIRE) first, then `base`/`top` (relaxed); publisher order
  is `base`, `top` (relaxed) -> `__atomic_thread_fence(RELEASE)` ->
  `save_rsp_to` (release).
- **[S2] snapshot omission.** RESOLVED: both atoms are in `SchedPerCpuPod`
  capture/restore.
- **[S2] owner compare unsound / legitimate mismatches.** RESOLVED: the check
  is not an identity compare; it is `live RSP in [base, top)` evaluated with
  the *live* RSP, so a legitimate save (terminate another task, H2-RESTORE)
  passes whenever the RSP really belongs to the save target's window.
- **[S3] prefer the discard shape / tests assert no corruption.**
  RESOLVED: the discard word is the sink, and the QE stubs assert the TCB
  context is byte-unchanged on all three arches.

## r4 NOTE - complete runner-writer coverage (pre-audit self-check)

A read-only enumeration of every writer of the per-CPU current cache shows the
r3 hook point (`set_current`, `restore_preempted_current`) is not complete:

- `scheduler_on_context_switch` (`core/global_state.cpp:646`, asm call at
  `isr_stubs.asm:448`) - post-apply, arm already consumed (not a stale-arm risk).
- `set_current_ptr` - `scheduler_registry.cpp:635,854,879`,
  `scheduler_lifecycle.cpp:1050,1055,1116` (idle transitions, removal paths).
- `set_current_task` - AP idle init (`smp.cpp:405/487/566`) and the
  `scheduler_integrity.cpp:506` repair path.
- `restore_percpu` - `scheduler_snapshot.cpp:153` (snapshot restore).
- `publish_carry_live` - test-only.

r4 therefore places the single hook inside the cache-writer primitives
(`set_current_ptr`, `set_current_task`, `restore_percpu`) rather than in
`set_current` only, so every runner change is covered by construction. The
hook is idempotent (it only re-points a pending arm whose window excludes the
new live RSP) and bounded.

## Problem (evidence)

I3 capture on the KVM station (`smp_sched`): task 5's `context.rsp`
receives a foreign RSP below its stack base (`0xFFFF900000043F50` vs base
`0xFFFF900000067000`), then a scheduler-lock `ENSURE` panic. The arm-time
check never fires: the pairing is correct when the arm is published. The
apply path validates only the load side; the asm saves the live RSP into
whatever TCB the arm names. Because `INV-APPLY-3` is deny-and-rearm, the arm
can outlive its publisher, so a later ISR saves the new runner's RSP into
the old task's context.

## Design

At arm time the publisher already knows the valid stack window for the save
target. Publish it with the arm:

- `scheduler_save_stack_base[CONFIG_MAX_CPUS]`
- `scheduler_save_stack_top[CONFIG_MAX_CPUS]`
- values: `save_target`'s TCB `kernel_stack` / `kernel_stack_top`; for the
  harness boot-stack case the linker boot-stack range `[_stack_start,
  _stack_end)`.

Order at the publisher (weak-arch safe):
`base`, `top` (relaxed stores) -> `__atomic_thread_fence(RELEASE)` ->
`save_rsp_to` (release store).

Clear helper: clear `save_rsp_to` first (unchanged), then `base=0`,
`top=0`, then the existing load-side fields and the generation bump last.

Runner-change hook (C++, bounded, no lock, no logging), in `set_current()`
both branches and in `restore_preempted_current()` after the runner is
established:

- load `save_rsp_to` (ACQUIRE); null -> nothing to do;
- load `base`/`top` (relaxed); if `base == 0 || top == 0` -> mismatch;
- else `live = current_sp()`; mismatch iff `live < base || live >= top`;
- on mismatch: `save_rsp_to = &discard_save_target(cpu)` (release),
  `H2_REC(H2_EV_SKIP, ... H2_SKIP_SAVE_OWNER)` and a debug counter.

The generation protocol is untouched: no bump, no clear, the arm still applies
(load-side validated) but its save lands in the per-hart discard word.

## Invariants

- `INV-CLR-1` unchanged: the new atoms clear with the arm, generation last.
- `INV-APPLY-1/2/3/4` unchanged: the seam does not gate the apply, only the
  save destination.
- `INV-CTX-RSP`: a live RSP never lands in a TCB context it does not own.
- `INV-SCHED-LOCK-BOUND`: bounded, lock-free, no I/O in the seam.
- New `INV-SAVE-OWNER-1`: the save destination published with an arm is the
  TCB that owns the live RSP; a mismatch redirects to the discard word.

## AFFECTED FILES

- `src/kernel/task/scheduler.hpp` - `SwSlots` accessors + writer-table doc.
- `src/kernel/core/global_state.hpp` - `H2_SKIP_SAVE_OWNER` tag.
- `src/kernel/core/global_state.cpp` - emitter storage, clear-helper extension.
- `src/kernel/task/scheduler_switch.cpp` - runner-change hook in
  `set_current` / `restore_preempted_current` (already listed).
- `src/kernel/task/scheduler_switch.cpp` - publish base/top at both arm
  sites; discard accessor.
- `src/kernel/task/scheduler_snapshot.cpp` - pod capture/restore.
- `docs/specs/scheduler.md`, `docs/specs/ipc.md` - `INV-SAVE-OWNER-1`.

## STEP-BY-STEP CHANGES

1. Declare the two atoms + accessors (`SwSlots`), zero-initialised.
2. `H2_SKIP_SAVE_OWNER = 0x105` in `global_state.hpp`.
3. Publisher sites: store base/top, release fence, `save_rsp_to`.
4. Clear helper: clear the two atoms with the arm.
5. Runner-change hook in `set_current`/`restore_preempted_current`.
6. Discard accessor `sched_switch::discard_save_target(cpu)`.
7. Snapshot pod: capture/restore the two atoms.
8. QE stubs (testbed): retained arm across a runner change -> old TCB
   `context.rsp` byte-unchanged, discard word written, no lock panic, on
   x86_64/aarch64/riscv64.

## ROLLBACK

One `git revert` of the commit; no config, no persistent state.

## TEST STRATEGY

- Local: `core_sched`, `smp_sched`, `ipc`, `selftest` in order (history
  rows recorded); `smp_sched` on aarch64/riscv64 for the seam parity.
- Station: `smp_sched` repeats, then the 45+45 acceptance
  (`run_718_station.sh` + `wait_station.sh 718`).
- QE stubs per step 9.

## SIL 3 RISKS

- An extra bounded call in the ISR epilogue (WCET: fixed reads + one store;
  no lock, no I/O). The FP-freedom tripwire and the arch tests cover the
  epilogue change.
- A wrong bound would redirect a valid save to the discard word: the
  exiting/non-resuming context is the only loser, the runner keeps its live
  RSP, and the event is counted.
- The discard word is per hart (documented precondition); nested use is not
  introduced.
