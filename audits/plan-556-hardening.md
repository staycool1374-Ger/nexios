# PLAN: #556 [F3] M3 hardening leftovers — direct-switch counters + TF_DIRECT_DEPTH0 waiver + bench slope gate + arch legs + docs

Source: planner subagent (session ses_dd8b12b7cffeKxuW5BfUhX0aIi), 2026-11-29. Issue #556, branch main, dev lane. M3 core LANDED (reply_ticket, REPLY_RECV, try_direct_switch scheduler_switch.cpp:1157); QE S1 done.

Owner decisions (recorded on #556 before audit): OQ-1 dev lane writes bench_mk_ipc_baseline.cpp in this cycle; OQ-2 slope gate may go green on TCG-debug alone (R-HW separate); OQ-3 remove JARVIS_ASSERT(p50>=1) as systemically wrong post-M3.

## AFFECTED FILES
- scheduler.hpp [PROD]: DirectSwitchOracles family struct (11 u64) + read/reset, DEBUG-gated storage.
- scheduler_switch.cpp [PROD]: DEBUG-only increments at each refusal/armed site; single waiver consult on IRQ-guard-depth conjunct; read/reset defs. Release inert.
- core/global_state.{hpp,cpp} [PROD]: get/set_direct_test_ctx (TestState block), g_direct_test_ctx[CONFIG_MAX_CPUS], DEBUG/release split, setter rejects unless is_test_active().
- task.cpp [PROD]: 4 creation sites use seam_mark_on_create() (park OR direct). Release byte-identical.
- test/park_seam.hpp + test_park_seam.cpp [HARNESS]: seam_mark_on_create, direct_switch_ctx_waivable (INV-DS-2 conjunction), direct_seam_active/supported, DirectSeamScope; release stubs.
- lib/test.hpp + lib/test.cpp [HARNESS]: TF_DIRECT_DEPTH0 = 1<<4; run_one direct branch mirroring park (arm/disarm/dtor/depth post-conditions; both-flags nesting legal).
- test_isolate.cpp [HARNESS]: detection-only clamp log when restoring with seam armed.
- test/bench_mk_ipc_baseline.cpp [BENCH, dev-owned per OQ-1]: M3 REPLY_RECV relay; mk_baseline_hop_latency TF_BENCH|TF_DIRECT_DEPTH0; delete p50>=1 (OQ-3); engagement + slope<100 FAIL asserts with self-diagnosing logs.
- Docs: ipc.md §2 bullet; microkernel-transition §5.6/§6.2/§13.4/§15/Appendix A; ipc-baseline.md §4 block + §5 FAIL gate; test-harness.md §5.2; irqguard-ledger excluded-line.
- NOT touched: test_ipc_reply.cpp, test_park_lock.cpp, test_resched_park.cpp, arch test files, test_expected_counts.hpp.

## INVARIANTS
INV-DS-1 single publisher unchanged (waiver touches one boolean conjunct). INV-DS-2 waiver conjunctive + DEBUG-only (CONFIG_DEBUG ∧ suite ∧ own-CPU scope ∧ valid ∧ ¬idle ∧ marked ∧ depth==1 ∧ foreign owner-token ∧ no held locks ∧ ¬trap; no IF==1, no RUNNING requirement — auditor must explicitly accept). INV-DS-3 waiver covers irq-guard-depth conjunct ONLY (in-flight/ISR/sched-lock/lock-contract stay hard, evaluated first). INV-DS-4 counters post-decision, relaxed, DEBUG-only, never read by gates. INV-DS-5 release inert (no storage/increments/consult; stubs link tests). INV-DS-6 seam rewind (dtor + run_one post-conditions + restore detection). INV-DS-7 lock order unchanged. INV-DS-8 single rewind (bench uses deltas). INV-DS-9 gate in shared bench code, no arch if (transports exercised identically all arches).

## STEPS 1-16
Per planner text (filed in session record): counters → waiver consult → global_state → park_seam decl/def → task.cpp 4 sites → TF flag + run_one → isolate clamp → bench M3 shape + gate → ipc.md → microkernel-transition → ipc-baseline.md → test-harness §5.2 → ledger line → verification sweep (check-style 0, 3-arch debug+release, gate matrix, history rows, graphify update).

## TEST STRATEGY (QE owns new tests on testbed; dev lands none)
Stubs: ipc_direct_depth0_waived_switch, ipc_direct_depth0_absent_denies, ipc_direct_oracles_reset_single_rewind, ipc_direct_seam_unmarked_tripwire (arch rows not required). Classes per arch: bench, ipc, ipc_core, ipc_blocking, scheduler_core, core_sched, core_sync, core_task, testrunner, selftest; then run_all 3-arch debug + release legs. Counts unchanged (bench 39, ipc 110, core_sched 135). Falsification runs mandatory (drop flag → red at armed assert; revert relay → red at slope; 3 consecutive host-quiet greens per arch). Gaps stated: no arm-applied counter (inferred); unmarked must-read-0 bar QE-confirmed; no SGI-11/SSIP internals test.

## RISKS
S1: waiver broadening (INV-DS-2 + INV-DS-3 + IRQ-off publish + APPLY-1 defer + DEBUG-only); IF==1 removal (documented rationale, unmarked tripwire, auditor must accept — single most reviewable decision); bench baseline invalidation (M0 rows immutable, M3 appended, workload constants unchanged). S2: TCG slope flakiness (median-difference gate, 3 greens, engagement asserts); p50>=1 removal (systemically-wrong justification + doc-block update, test-sanctity 3); counter perturbation (INV-DS-4); task.cpp marking (helper, release-identical, core_task/core_sync/core_sched green); seam leak (dtor + post-conditions + detection). S3: seam in park_seam files (deliberate, doc widened); ledger no-row (class-A, #590 precedent); style (check-style 0 pre-audit).

## OPEN QUESTIONS
None — OQ-1/OQ-2/OQ-3 decided by owner (see top; recorded on #556).
