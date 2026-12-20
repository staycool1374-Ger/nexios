# PLAN RE-AUDIT r2 - #722 consolidation (audits/plan-722-consolidation.md)
Read-only audit on fix/722-scheduler-discipline. Verdict: REJECTED (1x S2, 5x S3).
Prior r1 report: audits/report-20261219T183747Z-722-consolidation-plan.md.

## FINDINGS
- **[S2]** plan:71-78 TARGET MODEL is still inexact on riscv64: `apply(A): only an
  epilogue at the arm's own depth (INV-DS-11)` and input 1 (`depth` matches arm
  depth ownership) are false when `scheduler_force_apply != 0` - rv64
  `syscall_entry.S:250-253` jumps straight to `apply`, bypassing BOTH the
  depth gate (:254-258) and the nested timer/SSIP whitelist (:259-273). x86
  `isr_stubs.asm` and aarch64 `vectors.S` have no asm force test (peek only in
  validator). `force_apply` is therefore a depth/vector-gate input on rv64, not
  only a lock-held selector; inventory row plan:95 anchors only the C-side
  retain/clear (`global_state.cpp:1372-1376,1454`) and omits
  `syscall_entry.S:250-253`.
- **[S3]** plan:9 cites `audits/report-20261219T140435Z-722-consolidation-plan.md`
  - does not exist (that id is 718-save-owner-plan-r2); actual r1 report is
  `audits/report-20261219T183747Z-722-consolidation-plan.md`.
- **[S3]** plan:33-34 claims every inventory row is anchored "across all three
  arches"; only row 1 names analogues. Whitelist (rv64 `syscall_entry.S:259-273`,
  aarch64 has no depth gate), generation recheck, post-validation recheck lack
  aa64/rv64 anchors.
- **[S3]** plan:96 INV column `INV-25 C1` - no `INV-25` exists in scheduler.md;
  tree anchor `global_state.cpp:1196-1197` is "Issue #25 C1".
- **[S3]** plan:57-58 measured counts not reproducible: the five scheduler
  sources hold 137 `INV-` occurrences / 56 distinct INV ids (not 125 / 111);
  define the vocabulary regex or give the command.
- **[S3]** plan:121-123 (method step 4) "branch-exercising test" cannot cover the
  removed deny arm of target 1 (statically unreachable); state coverage of the
  reachable decision instead (depth-1 syscall-tail apply and nested depth-2
  timer apply).

## CHECKS SUMMARY (r1 resolutions)
1 S1 model: RESOLVED - four inputs present, INV-APPLY-1/2/3 included, INV-3
  (depth<=2, scheduler.md:105) vs INV-DS-11 (own depth, :116) correct; residual
  rv64 force_apply gap per [S2].
2 Whitelist NECESSARY: VERIFIED - scheduler.md:116, isr_stubs.asm:194-211,
  remediation plan §6 (:349-352) forbids removing it this cycle; reason accurate.
  Discard NECESSARY: VERIFIED - scheduler_switch.cpp:71,1156-1158,1328-1329,
  INV-H2-DISCARD-1/INV-CTX-RSP (scheduler.md:120).
3 Oracle: SOUND in principle (gate-vs-replacement decision equality + tests;
  "reads 0" alone rejected); branch-coverage wording per [S3].
4 force_apply/park order: RESOLVED - migration step 4 puts park/double-fault
  characterization first; inventory :95 marks NECESSARY until then.
5 Inventory anchors: VERIFIED - isr_stubs.asm:190-191,192-193,194-211,223-224,
  282-283,372-378,311-394; global_state.cpp:1196-1197,1367-1418,1389-1442,
  1372-1376/1454,1465-1469; scheduler_switch.cpp:71,1156-1158,1328-1329; second
  depth check dead (depth>=3 exits :192-193). AFFECTED FILES exist.
6 S3: scripts/wait_station.sh exists (takes issue no. + container, default
  dev718); station runner correctly placed outside repo; remediation plan and
  r2 audit cited (:48-51); sole legacy caller test_kernel_top.cpp:853 verified.

## REQUIRED PLAN CHANGES
1 State force_apply as a riscv64 depth/vector-gate selector in the model
  (apply_allowed input) and add syscall_entry.S:250-253 + x86/a64 asymmetry to
  the inventory. 2 Add aa64/rv64 anchors for remaining rows (or drop the
  "all three arches" claim). 3 Fix r1 report id, INV-25 -> Issue #25, and the
  measured counts (or the measuring command). 4 Restate target-1 branch-coverage
  as reachable-decision coverage.

DECISION: REJECTED
