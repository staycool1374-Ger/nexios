# PLAN RE-AUDIT r3 - #722 consolidation (audits/plan-722-consolidation.md)
Read-only audit on fix/722-scheduler-discipline. Verdict: APPROVED (0x S1, 0x S2, 4x S3).
Prior r2 report: audits/report-20261219T184203Z-722-consolidation-plan-r2.md.

## FINDINGS
- **[S3]** plan:9 still cites the nonexistent r1 report
  `audits/report-20261219T140435Z-722-consolidation-plan.md` (ls: no such
  file); the r2 resolution at plan:50-51 names the correct id
  (`report-20261219T183747Z-722-consolidation-plan.md`, exists) but the body
  citation was not updated.
- **[S3]** plan:128 INV column still reads `INV-25 C1`; no `INV-25` exists in
  docs/specs (grep hits zero), tree comment is "Issue #25 C1"
  (global_state.cpp:1188,1196-1197). Resolution plan:55 says fixed; table not.
- **[S3]** plan:33-34 (r1-resolution block) still claims "the inventory below
  lists every row with file:line across all three arches", contradicting
  plan:52-54 and the table: rows at plan:122-124 carry only x86_64 anchors,
  although aarch64 `vectors.S:317-343` (gen + post-validator recheck) and
  riscv64 `syscall_entry.S:274+` exist. Add those anchors or drop the claim.
- **[S3]** plan:186 and :191 still say "branch-exercising tests for each
  removed gate" / "branch-exercising test"; only METHOD step 4 (:153-157) was
  restated. Make them consistent with reachable-decision coverage.

## CHECKS SUMMARY
1 S2 force_apply (RESOLVED): rv64 `syscall_entry.S:250-253` loads
  `scheduler_force_apply` and `j apply` before check_depth (:254-258; blt/li
  at 259-260) and the nested timer/SSIP whitelist (:261-273); plan:108-110
  states it as an asm-level depth/vector-gate selector and inventory plan:127
  anchors both C (`global_state.cpp:1372-1376,1454` + bypass row) and asm.
  Asymmetry verified: `grep -rn force_apply src/kernel/arch` hits only
  riscv64; x86_64 `isr_stubs.asm` and aarch64 `vectors.S`/`syscall_entry.S`
  have no force test. aarch64 no-depth-gate claim accurate (INV-DEPTH-6,
  `vectors.S:360-366`; isr_nesting_depth identically 0) and "aarch64: none"
  whitelist (plan:120) accurate - `irq_context_switch_common` has no vector
  filter. Row 1's "aa64 vectors.S analogue" is an unconditional apply, which
  is the depth-0 degenerate case; acceptable.
2 S3 r1 id: report-20261219T183747Z-722-consolidation-plan.md exists, but
  plan:9 still wrong -> residual [S3].
3 S3 per-row anchors: whitelist/force rows corrected; gen/post-validation
  rows lack aa64/rv64 anchors and plan:33 overclaim persists -> [S3].
4 S3 Issue #25 C1: resolution text correct; table row plan:128 still INV-25 C1
  -> [S3].
5 S3 counts: command `grep -rhoE "INV-[A-Z0-9-]+" <scheduler_switch.cpp
  scheduler_tick.cpp scheduler_queue.cpp scheduler_lifecycle.cpp
  isr_stubs.asm> | wc -l` = 128; `| sort -u | wc -l` = 58. REPRODUCED.
6 S3 coverage wording: METHOD step 4 fixed; TEST STRATEGY/SIL3 RISKS stale
  -> [S3].
NEW S1/S2: none. The 4 residuals are citation/wording only; the normative
model and inventory rows that drive the consolidation are tree-accurate.

## REQUIRED PLAN CHANGES (non-blocking, fix before implementation commit)
1 plan:9 -> report-20261219T183747Z-722-consolidation-plan.md.
2 plan:128 INV column -> "Issue #25 C1".
3 plan:33-34 claim -> "where defined"; add vectors.S:317-343 /
   syscall_entry.S:274+ to rows 122-123.
4 plan:186,191 -> "reachable-decision coverage" wording.

DECISION: APPROVED
