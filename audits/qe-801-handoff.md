# QE Handoff — #801 (strict tick floor + explicit handoff tokens)

**DEV lane status:** production fix implemented on `main`; SIL 3 plan APPROVED
(`audits/report-20261231T131902Z-plan-801-strict-floor-qe-handoff-r3.md`),
code audit pending/follows on `audits/pending_patch.diff`.
**DEV never edited `src/kernel/test/`** (test sanctity). All test-side token
adoption is QE work on `testbed`.

## Why QE adoption is required

INV-TICK-FLOOR-1 (#801) forbids a bare `need_resched` / `yield_hint` polling
latch from lifting the floor: otherwise `wait_for_termination_safe()` in
`harness_buffer_unmap_stale_safe` re-authorizes the stray FIXED prio-5
page-table-owner task over the RUNNING prio-10 harness
(`[FIRST-CHANCE] vec=0x96000004 addr=0xdddd5dddddddd000`). Conversely, tests
that intentionally wait for a lower-priority or budget-exhausted task via a
bare `need_resched` loop cannot dispatch that task under the strict floor.
The scheduler cannot distinguish the two intents from the latch alone, so
explicit handoff tokens are mandatory in test builds.

## Token contract (INV-801-TOKEN-1 / INV-801-FALLBACK-1)

- `Scheduler::SwSlots::request_yield_to(id)` — **preferred**: keeps the floor,
  bypasses the harness guard, exempts only bitmap task `id`, and resolves that
  exact target via `next_task()`'s fallback (valid, `!= current`, READY/RUNNING,
  affine, `in_ready_queue_`, `sched_policy != EDF`) even when a floored stray
  head sits above it. Safe in `wait_for_termination_safe()` because the FIXED
  prio-5 page-table owner is not the target.
- `Scheduler::SwSlots::request_yield_any()` — waives the floor for all bitmap
  candidates for one tick. Use only when the awaited task id is not known at
  the polling site, with a justification comment; never use blanketly in a
  loop that also holds a pinned FIXED page-table owner.
- EDF-only tasks are handled by EDF preempt/release before the floor; never
  token-await an EDF-only task.
- Do NOT token-ise the floor pin at `src/kernel/test/test_sched_dispatch_path.cpp:77`
  or any other test asserting that a lower-prio task is NOT dispatched.

## Mandatory conversion sites (D2-confirmed first priority)

Starting point: `audits/qe-801-test-adoption.diff` (5 sites in
`test_sched_helpers.hpp`, 2 in `test_testrunner.cpp`), **but note** it was
drafted against pre-token-split semantics; re-verify with the post-STEP-3
commit and prefer `request_yield_to(id)` over `request_yield_any()` in helper
wait loops:

1. `src/kernel/test/test_sched_helpers.hpp`: `:154` (yield_to), `:234`,
   `:433`, `:477` (wait_for_termination_safe / bounded — `request_yield_to(task->id)`),
   `:517` (round-robin / unknown target — `request_yield_any()` with comment).
2. `src/kernel/test/test_testrunner.cpp`: `:115`, `:199` (receiver drain —
   `request_yield_any()` with bounded-loop justification).
3. `src/kernel/test/test_ipc_extended.cpp`: `ipc_send_sync_reply_buffer`
   (`:981`, `:992` and its drain loop), `ipc_send_sync_user_trap_arms_direct_switch`
   (`:1043+` and drain) — `request_yield_to(t->id)` where `t` is the loaded probe.
4. `src/kernel/test/test_ipc_robustness.cpp`: `IpcPriorityOrderedWake`
   (`:574`, `:600`, `:616`, `:625`, `:646`) — `request_yield_to(hi->id)` /
   `request_yield_to(mid->id)` against budget-exhausted FIXED sporadic servers;
   plain `need_resched` at `:574` causes the deterministic
   `mid->state == TaskState::BLOCKED` failure.

Then audit-then-adopt (convert only loops awaiting a lower/exhausted task;
leave higher-priority-only polling and floor pins unchanged):

`test_ipc.cpp` (:925, :934), `test_ipc_lock_free.cpp` (:256, :263),
`test_scheduler.cpp` (:85), `test_scheduler_hrt.cpp` (:375, :450, :507, :568, :586),
`test_stress_hrt.cpp` (:323), `test_syscall_fastpath.cpp` (:230),
`test_mem_handover.cpp` (:1218), `test_waitpid.cpp` (11 sites),
`test_cap_{death,irq,irq_notify,msix,pager,shm}.cpp` (9 sites),
`test_fpu_context_user.cpp` (:683), `test_mk_death.cpp` (:469).

## Required QE test pins (stub-first)

- `yield_to_exempts_only_target` — RUNNING harness prio 10, READY stray FIXED
  prio 5 + READY target prio 2, `request_yield_to(target)` + tick → target runs,
  stray stays READY.
- `yield_to_fallback_when_head_floored` — target buried under higher floored
  heads → exact target returned, denied heads remain queued.
- `yield_any_zeroes_floor` — bitmap non-EDF lower candidate dispatched.
- `yield_token_survives_unconsumed_tick` — early-return tick preserves token;
  RMS tail consumes once.
- `ready_current_yields_despite_bare_latch` — READY/BLOCKED current prio 11
  (the `[DBG801] hint=1 any=0 cur=19 cp=11 st=0 hi=10` shape) dispatches READY
  harness prio 10 with no explicit token.
- `stray_fixed_ignored_during_wait_for_termination_safe` — aarch64 KVM pin:
  `harness_buffer_unmap_stale_safe` with a prio-5 FIXED page-table owner must
  never dispatch and never hit `0xdddd5dddddddd000`.
- Combined FIXED + bare-latch crash pin.

## Station re-validation gate (STEP 11 — mandatory before closing #801)

Branch QE testbed from the post-token-split DEV commit, run the full 2×3 matrix
plus `aarch64` KVM station probe ≥6 iterations (`[P801]DONE`, `t>=6`, 0
`[FIRST-CHANCE]` crash lines, `testrunner` PASS, and `ipc` / `ipc_timeout` /
`core_memory` 0 TIMEOUT / 0 FAIL). Verify `ResourceTracker` delta 0 and record
all class rows via `test_history.py`.
