# PLAN: #736 — AP witness dispatch: remote-enqueue reschedule IPI + immediate AP IPI dispatch

## CONTEXT / EVIDENCE
- QE station-KVM soak (30 pairs, x86_64 debug, clone 6ba625f36): 2/30 `smp_multicpu` runs failed `test_tlb_shootdown.cpp:421` ("AP witness never dispatched on CPU1"), live dump shows witness `id=14 state=READY in_rq=0 name=task_14` (EDF-eligible deadline task) while AP idle `id=2 state=RUNNING`; standalone `tlb_shootdown` 30/30 PASS.
- Retrieval artifacts: `graphify query "AP dispatch scheduler timer tick add_task reschedule IPI EDF witness starvation"` (BFS-2, 1573 nodes) — confirmed scheduler_registry/add_task, scheduler_smp/sched_ipi_handler/ap_tick, scheduler_tick/rate_monotonic_schedule graph; vault search for #736 notes: 0 hits (no note).
- Code inspection:
  - `Scheduler::add_task` / `add_task_err` enqueue onto `queue_target(task)` (possibly remote CPU) under `scheduler_lock_` but never send a reschedule IPI.
  - `Scheduler::sched_ipi_handler` drains the wake mailbox and only latches `need_resched`; on an AP it never dispatches, so even existing remote wakes (`set_task_ready`) depend on the next AP timer tick.
  - AP timer dispatch (`ap_tick -> rate_monotonic_schedule`) gates on non-blocking `scheduler_lock_.try_lock()`; under BSP contention remote READY tasks can remain undispatched. Diagnostic pass run measured AP lock-try failures (e.g. `cpu=1 n=200 ... c1=5420 f1=200`).
- Fix shape: explicitly kick a remote target CPU on successful remote enqueue in `add_task`/`add_task_err` (arch reschedule IPI after `scheduler_lock_` release) and make `sched_ipi_handler` dispatch immediately on non-BSP CPUs via the existing `ap_tick()` entry. BSP handler path remains latch-only (BSP full tick path unchanged).

## AFFECTED FILES
- `src/kernel/task/scheduler_registry.cpp` — add file-local RAII `RemoteReschedOnExit` (records target, destructor runs after `SchedulerLockGuard` release in reverse declaration order; unarmed no-op on admission/early-return refusal; sends `arch::send_resched_ipi(target)` only when target != current CPU and target < `sched_up_cpus()`). Declare unarmed guard before `SchedulerLockGuard` and `record_target(queue_target(task))` only after successful enqueue in `add_task` and `add_task_err`.
- `src/kernel/task/scheduler_smp.cpp` — `sched_ipi_handler`: after mailbox drain/need_resched latch, if `sched_cpu() != 0` call `ap_tick()` (existing dispatch-only entry, quiesce-parked, try_lock discipline).
- `src/kernel/task/scheduler.hpp` — update `add_task`/`add_task_err`/`sched_ipi_handler` contract comments for #736.

## INVARIANTS & CONCURRENCY BOUNDARIES
- No `scheduler_lock_` held across `arch::send_resched_ipi`: RAII `RemoteReschedOnExit` declared before `SchedulerLockGuard` so guard unlocks first; early admission/validation returns leave guard unarmed and send no IPI.
- `sched_ipi_handler` already runs in ISR context (IF=0 on x86); `ap_tick()` uses existing try-lock paths, never blocks, no allocation, no scheduler lock across EOI.
- BSP path unchanged (`sched_cpu()==0` only latches need_resched as before).
- Cross-arch: shared scheduler code, arch-neutral IPI helper and `ap_tick`; builds verified on x86_64/aarch64/riscv64.
- No test files edited directly; only harness history rows from mandatory test runs.

## STEP-BY-STEP CHANGES
1. scheduler_registry.cpp: add `RemoteReschedOnExit` helper after `affinity_allowed_mask`; uses `Scheduler::sched_cpu()`, `sched_up_cpus()`, `arch::send_resched_ipi`. Add unarmed declaration before lock guard in both add functions, arm after successful `enqueue_ready` with `queue_target(task)`.
2. scheduler_smp.cpp: in `sched_ipi_handler`, after latching `need_resched`, call `ap_tick()` when `sched_cpu() != 0`.
3. scheduler.hpp: update API comments for #736.
4. Validate style (`Errors: 0`), sched-lock gate (no new identities vs baseline), build all three arches, run x86_64 debug `smp_multicpu` 26/26, `smp_sched` 17/17, `scheduler_core` 52/52, `tlb_shootdown` 3/3.

## TEST STRATEGY
- New tests: QE-owned; no main test edits. Existing regression coverage: `smp_multicpu` (includes `shootdown_apply_lands` AP witness), `smp_sched` (AP pinned dispatch / IPI wake), `scheduler_core`, `tlb_shootdown`; QE station KVM soak.
- Existing classes to run: above x86_64 debug; three-arch build links green.

## SIL 3 / SAFETY RISKS
- [S1] IPI sent while scheduler_lock_ held / lock-order violation — mitigated by RAII declaration order ensuring IPI after unlock; sched-lock scan no new identities.
- [S1] AP IPI handler dispatch reentrancy / blocking in ISR — mitigated by calling existing non-blocking `ap_tick()` (try_lock, quiesce-parked, no allocation); ISR epilogue applies deferred switch per existing path.
- [S2] Remote target offline / out of range — guard target != current CPU and target < `sched_up_cpus()`; unchanged behavior on single CPU.
- [S2] Early admission/validation return sends spurious IPI — RAII armed only after successful enqueue.
- [S3] Cross-arch parity — shared generic code, no arch-specific branch beyond existing `sched_cpu()` check; build green on all three arches.

## OPEN QUESTIONS
- None blocking.
