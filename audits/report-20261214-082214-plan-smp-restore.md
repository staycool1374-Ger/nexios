# AUDIT REPORT 20261214-082214-plan-smp-restore
PATCH: (plan audit — no code diff; artifact reviewed: audits/plan-678-smp-restore.md)
FILES: src/kernel/test/test_isolate.cpp, docs/specs/test-harness.md

## FINDINGS
- [S1] audits/plan-678-smp-restore.md steps 2+8 (INV-SMP-RESTORE-1) — freeze/quiesce order unbound
  WHY: Step 8 moves quiesce_enter() to "the freeze point" without binding order vs freeze_remote_currents(), while INV-1 calls the freeze the "first scheduler-touching statement" even though quiesce_enter (flag + cancel-all) is itself scheduler-touching; sampling before the cancel lets the frozen set disagree with the enforced window and the republish then reinstalls a stale AP current (same #678 class the plan fixes).
- [S2] audits/plan-678-smp-restore.md step 1 repair_frozen_remote_fields (plan lines 183-188) — no id-table validation before mutation
  WHY: Republish validates find_task(id)==t (fail-closed to idle) but the repair writes context/isr_depth/state/queue flags on TCB-magic alone, so in the plan's own step-9 divergence shape (live AP current absent from the restored set, block recyclable by the MemPool rewind) the repair can corrupt a recycled block whose magic is valid under a different id.
- [S2] audits/plan-678-smp-restore.md INV-SMP-RESTORE-5 + step 7 (plan lines 136-148, 232-239) — nested-quiesce self-heal cancels potentially live arms
  WHY: Snapshot atoms are only cancelled-if-nothing-armed between create-time quiesce_enter (test_isolate.cpp:543) and capture_percpu (:583), and the republish reinstalls freshly-captured (live) atoms, so a nonzero arm at the ~1984 check cannot be classified stale-vs-live; quiesce gates only ap_tick dispatch (scheduler_smp.cpp:161-168), not AP task-context switch arming, so the auto-cancel can destroy a live AP switch the republish deliberately preserved — keep detection log-only, drop the auto-cancel.
- [S2] audits/plan-678-smp-restore.md step 9 (plan lines 258-270) — known UAF shape deferred to a "recommended" follow-up with log-only detection
  WHY: A live AP-current task absent from the restored set whose block the MemPool rewind recycles is a UAF the plan itself constructs; landing it with only a one-shot log and no tracked issue leaves a known fail-open path — file the follow-up issue before landing and reference it (or promote step 9 to DEBUG fail-closed).
- [S3] audits/plan-678-smp-restore.md step 7 — INV-5 check is CONFIG_DEBUG-only
  WHY: Release enforces "no stale arm" by construction only (cancel-at-capture + reinstall); accepted, but the spec note should say so explicitly.
- [S3] audits/plan-678-smp-restore.md Phase 2 (step 8) — pool-byte safety rests partly on suite discipline, not the window
  WHY: The widened quiesce stops AP dispatch, never in-flight AP syscalls holding allocator state, so MemPool/PMM/PML4-user byte safety additionally assumes the AP is non-allocating at the boundary (poll_ap_idle join discipline); accepted for a test harness, but the §2.3/§7 spec note should state the assumption so a future AP-allocating test cannot silently void it.
- [S3] audits/plan-678-smp-restore.md step 3 — redundant is_current_on_any_cpu() OR-clause retained
  WHY: Dead after INV-1 by design and kept deliberately as a re-ordering belt (one compare per task); accepted, no action.

## PATCH
No machine patch applies: this is a plan-artifact audit (no code diff under review). The four S1/S2 findings above are the required corrections for the planner revision; no src/ or plan file was modified by this audit.

## EVIDENCE / TRACEABILITY (auditor's verification reads)
- snapshot_restore structure verified: IrqGuard IF=0 @ test_isolate.cpp:894; clear_switch_globals ~975; quiesce_enter 1534 / exit 1898; restore_task_fields 1570; rebuild_all_tasks 1578; restore_rqpod+rebuild_ready_queue 1580-1589; restore_percpu 1598; RSP-match re-id 1617-1647; stack loop 1664-1752; live-RSP fixup 1754-1778; rsp validation 1787-1825; frame scan 1827-1864; current-state fix 1866-1880; recapture 1984-2048; sti 2080.
- restore_percpu validates AP currents via id_table_find else idle fallback and reinstalls switch atoms + clears mailboxes (scheduler_snapshot.cpp:150-181); capture_percpu takes per-CPU mailbox locks (127-148) — bounded, no AP-progress wait.
- rebuild_ready_queue routes purely on state == READY (scheduler_queue.cpp:676-704) — INV-3 repair-before-rebuild ordering is sound.
- quiesce_enter/exit: flag + cancel-all, depth-nested, lock-free (scheduler_smp.cpp:64-88); ap_tick returns early under quiesce but task-context switch arming is ungated — basis of the INV-5 S2.
- snapshot_create captures percpu at :583 inside the :543-:863 quiesce window — basis of the stale-vs-live indistinguishability note.
- Retrieval artifacts present in the plan (§ table: 3 graphify queries used + 1 ignored-with-reason, vault search dispositioned with in-tree spec read instead) — PROMPT-audit check 7 satisfied; LEARNINGS quiesce-nesting (#197) and remote-current spare precedents are consistent with the plan's approach.
- Scope is test-harness-only (src/kernel/test/test_isolate.cpp + spec docs); cross-arch posture is sound (whole-TaskContext copy, no new arch-gated code, CONFIG_MAX_CPUS==8 all arches, aarch64 apply_epilogue=0 / rv64 guarded-dec semantics untouched).

DECISION: REJECTED
