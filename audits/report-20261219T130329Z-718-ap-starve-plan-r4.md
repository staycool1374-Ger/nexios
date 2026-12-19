# PLAN RE-AUDIT r4 — #718 AP-progress instrument I3 (audits/plan-718-ap-starve.md r4, b4cf7c1ec)
20261219T130329Z · read-only · verified against tree on fix/722-scheduler-discipline (b4cf7c1ec)

## CHECKS SUMMARY
- 1 / S2-1 — PASS. Operative sections now consistent: header r4 (plan:3), 16-field
  struct (plan:130-134), no `selected`/`dispatched` arg — the only "selected" hits are
  historical (plan:41,72) and HYPOTHESIS prose (plan:121). STEP-BY-STEP (plan:181-199)
  wires counters at real sites: `ap_tick` (scheduler_smp.cpp:192), `on_tick`
  (scheduler_tick.cpp:91), `switch_to_task`/`is_idle_task` (scheduler_switch.cpp:463,825;
  scheduler.hpp:1582-1590), timer-vector entry + mailbox drain (scheduler_smp.cpp:~130-160).
  Unconditional 500-tick trigger acceptable: CONFIG_TICK_HZ=1000 (nexios_config.h:71)
  gives ~2000 ticks per 2 s poll => 4 windows, so it fires; awaited task can be BLOCKED
  so no ready/dispatch predicate can see it — r4 rationale is correct. Not reading test
  globals is right (avoids kernel->test coupling); attribution retained because the dump
  reads mailbox slots (task/id/generation, scheduler_smp.cpp:130-136) plus current/rq/EDF/
  counters, correlatable offline with test-side `g_ap_ipi`. r2's awaited-task predicate
  was not literally adopted, but its intent (no silent starved-BLOCKED shape) is met.
- 2 / S3-1 — PASS. Arithmetic holds for CONFIG_MAX_CPUS=8: 320 (8x40 summary) + 256
  (4x64 records) + 64 header = 640 B <= 2 KB x86_64; serial summary-only 320+64=384 B
  <= 1 KB (plan:87-93). Truncation mechanism explicit: "stops emitting once cap reached"
  (plan:93,157). Sufficient for a plan.
- 3 / S3-2 — PASS (debug-only). Mailbox slots/ACQUIRE loads marked `~` with stated
  debug-only tolerance (plan:85,153); consistent with r3's accepted debug-only scope.
- 4 / earlier PASS items — all preserved: own-depth-only dump gate (plan:150-151),
  arch-gated QemuDebugcon/Serial output (plan:154-155), single-winner latch via
  __atomic_exchange_n (plan:142), ACQUIRE foreign rings with tear-drop equality check
  (plan:152-153), history row per station run (plan:196), rollback = same 5 files
  (plan:197-199,203-204).

## FINDINGS
No [S1] or [S2] introduced by the r4 edits.

[S3] plan-718-ap-starve.md:145-147 — Serial arches cap at 1 dump/window total; with a
2 s poll the single dump lands at the first 500-tick window and a later wedge would be
missed there. Non-blocking: the diagnostic station runs x86_64 (3 dumps), and the cap
is the baud-pacing tradeoff; noted only for awareness.

## REQUIRED PLAN CHANGES
None blocking. Optional: state that the single-winner latch is re-armed per window so
the 3-dump cap is reachable (plan:142 vs :146); clarify Serial's single dump timing.

DECISION: APPROVED
