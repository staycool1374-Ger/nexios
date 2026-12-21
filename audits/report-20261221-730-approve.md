# SIL 3 Audit — Issue #730 early-boot stall / TRAP-OWNER

Date: 2026-12-21
Auditor: sil3_auditor subagent (read-only)
Verdict: **APPROVED**

## Scope

Uncommitted diff for issue #730 (5 production files + docs):
- `src/kernel/core/global_state.cpp` — restore `TSS.RSP0` to `current_task()`
  on every `scheduler_validate_pending_switch_gen` exit; rebind target
  `kernel_stack_top` at commit in `scheduler_on_context_switch()`.
- `src/kernel/arch/x86_64/isr_stubs.asm` — pre-validator early-skip paths
  route through `.restore_tss_fix` (`scheduler_abort_switch_fixup`,
  CPU0-gated).
- `src/kernel/task/scheduler_smp.cpp` — `quiesce_enter()` captures own
  in-flight arm, cancels, restores preempted-current symmetry and TSS.
- `src/kernel/task/scheduler_queue.cpp` — own-CPU
  `invalidate_pending_switch_to()` restores preempted current (target not
  re-enqueued) and TSS.
- `src/kernel/task/scheduler_registry.cpp` — removal paths use target-aware
  `invalidate_pending_switch_to(task.id)` instead of blind this-CPU clear.
- `src/kernel/task/scheduler_switch.cpp` — publish-time TSS bind retained for
  #722 `sched_tss_rsp0_contract`; comments updated.
- `docs/specs/per-cpu-smp.md` §3.4.8 and
  `docs/specs/scheduler-invariant-remediation-722-718.md` Slice D updated.

## Evidence

- Root cause captured on station KVM (ring/GDB): deferred-switch arm
  deferred by `scheduler_lock_` contention while publish-time `TSS.RSP0`
  pointed at the prospective target; outgoing user task trapped on the
  foreign kernel stack (TRAP-OWNER); `balancer_tick` quiesce and task-removal
  paths cleared in-flight arms without state/TSS symmetry, leaving
  init/reaper RUNNING orphaned.
- Station KVM x86_64: 20/20 `smp_sched` PASS (17/17), no stall/rescue/
  TRAP-OWNER/S582 lines, exact final ISO.
- Local x86_64 debug: `scheduler_core` 52/52 (incl.
  `sched_tss_rsp0_contract`), `smp_sched` 17/17, `core_sched` 164/164,
  `ipc_blocking` 5/5.
- aarch64 + riscv64 builds green; style Errors 0.

## Non-blocking notes

- `.abort_switch` falling into `.restore_tss_fix` calls the idempotent
  `scheduler_abort_switch_fixup` twice on a cold path (harmless).
- No-arm ISR exits pass through `.restore_tss_fix`; fail-safe, small
  hot-path cost.
