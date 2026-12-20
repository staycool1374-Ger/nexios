# AUDIT REPORT 20261219T191835Z
PLAN RE-AUDIT r3: audits/plan-718-arm-owner-redesign.md (r3) — issue #718, branch fix/722-scheduler-discipline
PRIOR: report-20261219T191610Z (r2, REJECTED 4xS2+3xS3, all S2 in design half)
VERDICT BASIS: static review of r3 + tree anchors (no tests/build run)

## FINDINGS
- [S3] plan:29-30 claims "TEST STRATEGY gains the nested-IPI deny, #678 seam and discard
  cases" — false: TEST STRATEGY (:154-160) has none of them; they appear only in the r1
  resolution bullet (:69-72), and "discard" appears nowhere as a test. Since Test Strategy
  "Design:" block is deferred with Step 2 this is a stale claim, not a gap in the probe;
  reword or move the list to Step 2/test-deferred.
- [S3] plan:99-111 Step 1 still leaves the probe gate's definition site and asm visibility
  unstated (macro named only in the r2-resolution block :27). Precedent is
  src/kernel/debug/ipc_sched_trace.hpp (#define, commented out in release) — name the header
  and that asm sees the same define. C-helper constraints are still partial: "bounded,
  first-capture latch" stated, but IF=0 / lock-free / no-log / no-alloc / caller-saved ABI
  preservation at the asm call site (x86 isr_stubs.asm:316, rv64 syscall_entry.S:319,
  aarch64 vectors.S:307) remain unstated (r2 S3 carry-over).
- [S3] plan:133-135 lists aarch64/vectors.S for Step 1 but Step 1 never states the aarch64
  behaviour; r1-resolution :47-49 ("aarch64 no-op") refers to the deferred design invariant,
  while the window arrays are arch-generic (core/global_state.cpp:88-89) and aarch64 has the
  same save site (vectors.S:304-309) — state explicitly that the probe records identically
  on all 3 arches (or is a documented no-op) to satisfy cross-arch parity.
- [S3] plan:1 title still reads "(r2)"; :113-139 retain dead Step 2 files and :146-147 keeps
  the "new window fields cleared with the arm" INV-CLR-1 clause that belongs to the deferred
  design half. Trim to probe-only so the implementer scope is unambiguous.
- [S3] plan:22-24 in_window predicate is stated as base==0||top==0||live<base||live>=top;
  hook also has base>=top (scheduler_switch.cpp:201) — subsumed by the other clauses, so
  behaviour matches, but cite the full C expression for exactness.

## CHECKS SUMMARY
1. Probe-only: Step 1 is detect-only (record + latch + counter, apply decision untouched,
   :165-168); own gate CONFIG_DEBUG_ARM_PROBE, default off, not CONFIG_DEBUG_IPC_SCHED
   (:27-28); no gate/decision change; revert stated (:111, :168-169). OK.
2. Probe specifics: schema {live_rsp, save_to, base, top, in_window, owning_tcb_id,
   interrupted_current_id, tick} + per-CPU ring + cpu + self-check counter + first-mismatch
   latch (:101-107); runner from live-RSP stack-range owner with harness boot-stack exempt
   matches save_window_of (scheduler_switch.cpp:81-91) and resolve_stack_owner
   (scheduler_integrity.cpp:284); fail-closed in_window matches C hook (:201-204); publisher
   window-first-then-arm (scheduler_switch.cpp:1126-1134) makes the probe's base/top read
   coherent; bounded helper use stated. OK (S3 nits above).
3. r2 S3s: gate macro named, schema fixed, force-path wording corrected and verified against
   scheduler_switch.cpp:1189-1192 (sets force_apply, returns, publishes no window). Test-case
   claim inaccurate (S3).
4. Asm feasibility: save sites exist and are arch-symmetric — x86 isr_stubs.asm:316
   (`mov [rax], rsp`, r11=slot), rv64 syscall_entry.S:319 (`sd sp, 0(t0)`), aarch64
   vectors.S:307 (`str x1, [x0]`); window arrays are extern "C" globals (global_state.cpp:88-89).
   Nothing in the probe is unimplementable; aarch64 behaviour wording needed (S3).
5. Prior S2s (apply-class field, discard exemption, pre-save abort path/rv64 symmetry,
   predicate/oracle contradiction, operative gate): all in the removed design half; Step 2
   explicitly defers them with the r2 constraints listed (:115-120). No S1/S2 remains.

## REQUIRED PLAN CHANGES
Optional (S3 only): fix the TEST STRATEGY claim; name the probe-gate header + asm visibility
and C-helper IF=0/lock-free/no-log/no-alloc/ABI constraints; state aarch64 probe parity (or
no-op); drop dead Step 2/INV-CLR-1 field text; cite the full mismatch expression.

LIMITATION: read-only audit; no test/build execution performed.
DECISION: APPROVED
