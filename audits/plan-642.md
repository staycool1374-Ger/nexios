# Plan — #642: IPC wake sweep busy-defer + persistence backstop, zero new
# fields (planner v4b, 2026-11-30)

Revision trace: v4 APPROVED but DEAD on size (head_sender_id +8B => TCB
8256>8192; TCB body sits exactly on a 64B boundary via alignas(64) fpu_state,
so ANY growth jumps +64; build-verified). Oracle reverted. v4b keeps v3's
stamp field + TaskFields wiring + kIpcWakeBackstopTicks(3) and replaces the
sender oracle with a busyness signal the sweep already computes.

## Fix
Confirm a parked-with-mail waiter only when (a) observed on 2 consecutive
ticks (v3 persistence leg, unchanged) AND (b) no dispatchable work is
outstanding OR the defer backstop is reached. A slow waker is itself
READY+queued (convicted live: soak client in_ready_queue_=1 at every
confirming tick — normal preemption re-queues as READY,
scheduler_switch.cpp:825-828, 836-845), so busyness implies the waker may
still be pending; idleness with a stuck waiter implies genuine loss.
- busy = exists task with magic OK, non-idle, !=current, own-CPU,
  state==READY (evaluated in the same pass; RUNNING-non-current ignored —
  only the switch window, task still physically current).
- elapsed (high byte of [elapsed:8|tick8] stamp) = consecutive busy-defers
  since arm (0 at arm). Arm: stamp=now8. Consecutive: busy&&elapsed+1<N =>
  stamp=((elapsed+1)<<8)|now8, defer; else confirm (stamp=0, count+wake).
  Gap (not observed) => stamp=0 reset.
- Single candidate per tick (first only; busy is system-global so nothing
  is lost in the common case; fairness bound k*(N+1) for k stuck waiters).
- Bounds: idle confirm at T+2 (<=2 ticks); busy backstop confirm at T+4
  (<=N+1 general). Refusal re-arms (no starvation). Counter still
  confirmed-losses-only, must-read-0.

## Changes (vs in-tree v3+v4-oracle)
1. scheduler_tick.cpp: add sweep_busy/sweep_cand/sweep_cand_elapsed locals;
   busy leg in filter chain (READY => busy=true, continue, before BLOCKED
   gate); replace oracle leg with first-candidate capture + continue;
   post-loop single decision block (backstop/defer/confirm); rewrite block
   comment (v3 falsification, oracle size death 8256>8192, busy rule,
   predicate, bounds, fairness, residuals). Remove TEMP-642 + all
   head_sender_id/validate_id/find_task sweep code.
2. task.hpp: ipc_wake_obs_tick16 DOC only (elapsed = consecutive
   busy-defers). No field added/moved (size-neutral).
3. docs/specs/ipc.md §2.1 rewrite (level-vs-transient; persistence failure
   + evidence; oracle rejection + size; busy rule + preemption citation;
   predicate; bounds; fairness; stamp aliasing; counter contract; no
   snapshot impact; residuals: invisible-RUNNING, permanent-busyness
   spurious (tunable N), SMP pre-gate ParkLock).
4. No change: scheduler.hpp (const + TaskFields stay), snapshot_fields
   (stay), ipc.cpp/task.cpp/tests/build/global_state/ResourceTracker.

## Validation
ipc 111/111 (x86_64+aarch64+riscv64 debug + x86_64 release), ipc_core 41/41
x4 wresc=0, ipc_blocking 5/5, smp_sched green. TEMP run (reverted):
[IPC-DEFER]>0, confirmed==0, wresc==0; record max el; if el reaches N in a
healthy run raise N=max_el+1 (cap 8) + document + rerun. grep log-string
impact. Rows auto-appended. QE stubs proposed (idle-path + backstop-path
positive firing); dev writes no tests.

DEVIATION 2026-11-30 (pre-authorized tuning knob, code-audit to confirm):
kIpcWakeBackstopTicks 3 -> 5 -> 8 (cap). At N=5 a healthy rv64 soak
confirmed once (backstop=1 el=4: 6 consecutive busy ticks): rv64 TCG
stretches the same wall-clock waker delay over more ticks than x86
(healthy depth <=3 observed on x86, 6 on rv64). Residual at N=5 ~1/13000
rounds — still too high for the must-be-0 gate. N=8 covers 8-tick
healthy starvation (margin 2 over observed); genuine-loss bound <=9 ticks.
The v4b artifact's N-tuning rule is corrected here: elapsed saturates at
N-1, so the trigger is backstop confirms in healthy runs, not an el
value. Bounds: idle <=2 ticks, busy backstop <=9 ticks (general N+1).

## Risks
S1: busyness suppresses genuine loss forever (mit: backstop => <=(N+1)t
heal (N=8: <=9t);
re-arm => repeat; gate + QE backstop stub). Size regression (mit: no fields;
static_assert gate). Sweep locking (mit: none added; v4b REMOVES ISR
lookups). Snapshot (mit: none — stamp already wired).
S2: invisible-RUNNING transient confirm (mit: preemption re-queues READY —
cited + evidenced; documented residual). Permanent-busyness spurious
(mit: bounded <=1/N+1t per waiter (N=8, cap), tunable, strictly better than v3). Single-candidate
unfairness (mit: k*(N+1) bound, pathological state). Pre-gate ParkLock park
(moot for v4b — no sender inspection; noted).
S3: TEMP/head_sender leftovers (mit: grep verify); log-string grep
(checked); comment accuracy (code audit).
