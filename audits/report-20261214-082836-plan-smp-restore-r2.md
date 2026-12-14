# AUDIT REPORT 20261214-082836-plan-smp-restore-r2
PATCH: (plan audit — no code diff; artifact reviewed: audits/plan-678-smp-restore.md REVISION r2)
FILES: src/kernel/test/test_isolate.cpp, docs/specs/test-harness.md

## FINDINGS
- [S2] audits/plan-678-smp-restore.md step 8 (R4) — post-rewind pin cannot deliver the claimed leak-not-UAF containment
  WHY: `MemPool::restore_pool_data()` unconditionally rewrites every pool block (mempool.cpp:330-340), so a live-unregistered TCB's bytes are already clobbered before the step-8 `pin_block()` runs; worse, when the block was free at snapshot the post-restore pin hits `ENSURE(!is_block_freed)` (mempool.cpp:367-368, ENSURE always panics) — a kernel panic inside `snapshot_restore()`, contradicting the specified WARN-plus-ERROR behavior.
- [S3] audits/plan-678-smp-restore.md step 8 (R4) — "leaks for the cycle" is inaccurate and the rollback-design interaction is unstated
  WHY: The post-reload recapture (`capture_pool_meta`, test_isolate.cpp:2017-2023) re-snapshots the live pinned bit, so the R4 pin becomes permanent baseline state, defeating the deliberate test-pin rollback (`restore_pool_meta` reinstalls snapshot pins, mempool.cpp:284-288; test_isolate.cpp:475-477) — intended, but must be stated, not described as one-cycle.
- [S3] audits/plan-678-smp-restore.md TEST STRATEGY — release-absence check is not executable as specified
  WHY: "Verify with a symbol/preprocessor check for the two helper names" names no command and no expected output, and file-static helpers under `#else`-empty bodies are a weak symbol target — state the exact command (e.g. image `strings`/`nm` pattern plus expected zero-count) the developer must paste as evidence.
- [S3] audits/plan-678-smp-restore.md INV-5 (i/ii/iii) — construction rests on an unstated baseline assumption
  WHY: A capture-time AP task-context arm (admitted in theory between create-time `quiesce_enter` at test_isolate.cpp:543 and `capture_percpu` at :583) would be reinstalled by `restore_percpu()` naming a target that later switched away — self-consistent only if the baseline holds no in-flight arms; state the assumption explicitly (the log-only probe is then honestly its detector).
- [S3] audits/plan-678-smp-restore.md step 1 — `g_frozen_remote_unregistered` has no specified consumer
  WHY: Step 8 iterates entries with `registered == false`; the counter is incremented but never read, gated, or asserted on — drop it or specify its use.

## PATCH
No machine patch applies: this is a plan-artifact audit (no code diff under review). The S2 above is the required planner correction; S3 items are documentation/exactness notes. No src/ or plan file was modified by this audit.

## VERIFICATION (r1 findings disposition)
- R1 [S1] freeze/quiesce order — RESOLVED. Step 2 binds `quiesce_enter()` as the first scheduler-touching statement with `freeze_remote_currents()` as the literal next statement, forbids anything between, and keeps one exit on a straight-line tail (verified: no `return` between test_isolate.cpp:975 and :2080; only the pre-freeze `!g_snapshot` guard at :893). The `cancel_pending_switch_cpu()` no-touch rationale verified (scheduler_smp.cpp:39-54 touches switch atoms only, never `cpu_ctx(c).current`). INV-1 rewrite is consistent.
- R2 [S2] repair validation — RESOLVED as specified. INV-7 gates repair AND republish on `magic == TCB_MAGIC && Scheduler::find_task(id) == t` (public API, scheduler.hpp:121) with mutate-nothing + fail-to-idle + one-shot log on failure; implementation to be confirmed at code audit.
- R3 [S2] INV-5 auto-cancel — RESOLVED as specified. Auto-cancel is gone; the probe is CONFIG_DEBUG log-only with no mutation and a triage recipe; release reliance is pushed into the step-10 spec text (R5 present).
- R4 [S2] UAF deferral — PARTIALLY RESOLVED, new S2 raised instead. Follow-up issue template (title/labels/body/ask) plus landing-contingent gating and commit-message carriage satisfy the tracking half; the DEBUG mechanism half is unsound as specified (see S2 above: clobber precedes pin; free-subcase panics via ENSURE; permanence unstated).
- R5/R6/R7 [S3] notes — RESOLVED. R5 release note in step 7 comment + step 10 §7 text; R6 dispatch-vs-execution sentence verbatim in steps 9/10 with `poll_ap_idle` discipline; R7 belt-clause label in step 3 with do-not-cleanup intent.
- Revision log honesty — confirmed: R1-R7 entries match the normative sections; rollback section correctly reflects the Phase-1 entry move (no ordering half-state survives a single-file revert).
- Retrieval artifacts — present and extended (r1 report consumed as input with its evidence re-verified); PROMPT-audit check 7 satisfied. Scope remains test-harness-only (`MemPool::pin_block` already exists, mempool.hpp:244 — no new production API required).

DECISION: REJECTED
