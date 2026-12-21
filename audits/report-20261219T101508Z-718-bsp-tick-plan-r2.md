# PLAN AUDIT r2 — #718 BSP-tick-stopped (audits/plan-718-bsp-tick.md)
20261219T101508Z · read-only · tight scope: verify S2-1 / S2-2 resolutions against tree

## CHECKS SUMMARY
- C-S2-1 coverage: CONSISTENT. ap_tick() calls rate_monotonic_schedule() at scheduler_smp.cpp:206 (after own arm-lost repair :202-205), so a CPU1 nuke is rescued on the owning AP path with no BSP on_tick. Anchors clear/restore block scheduler_tick.cpp:1436-1444 and next_task :1536 verified; placing rescue after restore (restore_preempted_current at :1443 can itself enqueue/nuke) is correct.
- C-S2-1 bounded/no-strand/no-double-insert: CONSISTENT. Rescue scan bounded CONFIG_MAX_TASKS; enqueue_ready_inner (:542-548) routes EDF tasks through F1-bounded edf_insert_irq_off. Double-link blocked by edf_insert_irq_off:83 (in_edf_queue_ guard) plus detach at :544-547. A post-nuke TCB is READY + in_edf_queue_=false + in_ready_queue_=false + queue_target==cpu, so it matches the rescue predicate and is re-enqueued; the triggering task t (insert abandoned) is likewise READY+unqueued and rescued. Early returns (size<=1 / bad current at :1324/:1331) cannot coincide with a real cycle (>=2 EDF nodes); try_lock loss (:1327) only delays. Restore clears flags via edf_rescue_reset_all() after the clean rebuild loop at scheduler_snapshot_fields.cpp:320-327.
- C-S2-2 non-x86: CONSISTENT. aarch64 timer.cpp:106 and riscv64 timer.cpp:120 increment the SHARED ticks_ in handle_irq on every CPU; APs arm local timers (aa64 smp.cpp:473/496, rv64 smp.cpp:552/581/589), both timer.cpp untouched, s582_streak_now returns arch::Timer::ticks() — byte-identical aggregate clock/threshold, no N× loosening.
- C-S2-2 x86: CONSISTENT. ticks_ BSP-only (handle_irq only in BSP branch timer.cpp:141; AP :135-139 never calls it). Per-CPU note at every handler entry, s582_streak_now(cpu) reads the observer's own counter (cpu_index set/read consistent), monotonic, not rewound by snapshot; gate can only fire earlier/equal when BSP ticks freeze.
- C-doc: INV-GATE-CLOCK-1 (:132) and S1 mitigations (:179/:182/:187) match the proposed code. Thresholds 508-509, ABI 0/1/2/3, force bit, clear/panic paths untouched.

## FINDINGS
(no S1 or S2)
[S3] audits/plan-718-bsp-tick.md:111/130 — “after the clear/restore block (:1436-1444) and before next_task (:1536)” is ambiguous relative to the starvation-breaker block (:1446-1535), which calls edf_release_candidate()/edf_preempt_candidate() over the EDF chain. WHY: if the rescue is placed just before :1536, breaker_next is computed from the still-empty chain and the rescued task is deferred one tick (not stranded); place the rescue immediately after :1444 so breaker/next_task see re-enqueued EDF tasks the same tick.
[S3] audits/plan-718-bsp-tick.md:9 — riscv64 smp.cpp anchor cited as :546; actual set_frequency is :552/:581 (STIE :589). WHY: line-number drift only; correct before code time to avoid a wrong-site edit.

## REQUIRED PLAN CHANGES
None blocking. Optional hardening: the two S3 notes above. Prior S2-1 and S2-2 findings are resolved by owner-side RMS rescue (AP-reachable) and x86-only s582_streak_now guard respectively.

DECISION: APPROVED
