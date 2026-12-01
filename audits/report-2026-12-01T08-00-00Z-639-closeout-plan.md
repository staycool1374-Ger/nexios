# SIL 3 Plan Audit — Issue #639 close-out (audits/plan-639-closeout.md)

Scope: close-out plan for INV-PMM-1 window-scoped accounting. Production fix
130b4fea3 already landed (APPROVED plan audits/report-2026-11-29T00-11-23Z-639-plan.md,
APPROVED code audits/report-2026-11-29T07:49:35Z-639-code.md); QE proofs merged via
8a0893174. This plan authorizes only read-only re-confirmation, 4 station QEMU runs,
2 tracking issues (paperwork), 1 QE hand-off + 1 closure-evidence comment. Zero
production/test file edits. No code changes, no station commands executed in this audit.

## Checks performed
1. No-edit scope: plan §AFFECTED FILES declares no production/test edits; steps 2–3 are
   reads, step 5 is station runs, steps 8–10 are comments/issue filings. Step 1 and step 2
   explicitly HALT on divergence instead of amending #639. Holds.
2. S1 unexplained-red gate: step 7 dispositions memory-testhistory.txt:80 (19/8 on
   pre-merge 27-test composition); red step-5 leg ⇒ no close, bugfix cycle. Owned.
3. S1 unpushed-evidence gate: step 4 blocks on push of 8a0893174/db86620ce (remote tip
   edbb384503) with explicit operator push approval; open question confirms nothing is
   pushed unilaterally. Plan does NOT authorize unilateral push. Owned.
4. S2s owned: spec-vs-test-mode (§9a, SIL3 S2), waterline semantics (step 5 legs, SIL3 S2),
   rejected-band stranding (SIL3 S2, no code change), span-based budget residual (step 9b,
   SIL3 S2), stale-count-row masking (step 8a, SIL3 S2). All have mitigations.
5. Step 5 expectations grounded: 31 = 11 pmm + 20 handover cited to
   test_registry.cpp:520-524 and test_expected_counts.hpp:177-178 (verified: row reads
   {"memory_pmm", 11, ...}); 158 cited to test_expected_counts.hpp:312 (verified: row
   reads {"core_memory", 158, ...}). TCOUNT WARN-not-failure sound — verified in-tree:
   validate_class_count mismatch logs WARN (test_expected_counts.hpp:371-374) and caller
   pushes dmesg WARN but returns true (test_registry.cpp:1482-1489); no class failure.
6. History-row + arch-tag discipline: one row per invocation via sanctioned harness,
   off-x86 rows get STATUS arch suffix, no row without summary. Present (step 5, TEST STRATEGY).
7. Check-7 retrieval artifacts: line 8 lists graphify query + vault reads USED with
   dispositions, microkernel-transition IGNORED with reason, GRAPH_REPORT non-use explained.
   Present.
8. Open questions (close-vs-reglate, overlay form, budget ownership, push approval)
   are legitimate process decisions, each with a recommendation; none smuggles code work.

## FINDINGS
None. No [S1]/[S2]/[S3] findings — scope, gates, expectations, and disciplines all hold.

DECISION: APPROVED
