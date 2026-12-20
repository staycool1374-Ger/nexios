# PLAN #718 - arm ownership redesign + AP-wedge investigation (r2)

Status: r3 after audit. Proposal for audit. SCOPE NARROWED: r3 is the PROBE ONLY; the ownership design follows the probe evidence in a separate plan.
Issues: #718 (wedge), #722 (consolidation direction).
Branch: `fix/722-scheduler-discipline`.

## r2 AUDIT FINDINGS - RESOLUTION (r3, scope narrowed)

r2 audit: `audits/report-20261219T191610Z-718-arm-owner-redesign-plan-r2.md`
(REJECTED, 4x S2 + 3x S3). All remaining S2s are in the DESIGN half, so r3
splits the plan: only the probe (judged sound) is in scope now; the design
is deferred to a follow-up plan written against the probe evidence.

- **[S2] apply-class field hand-waved.** RESOLVED by removal: the field is
  deleted (no claim that any field subsumes the whitelist).
- **[S2] discard arms fail the window check.** Deferred with the design; the
  probe records the save target and window, so the discard exemption can be
  designed from data.
- **[S2] pre-save reject path / rv64 symmetry.** Deferred: the probe does
  not reject; it only records.
- **[S2] predicate contradiction / base==0.** RESOLVED for the record: the
  probe records `in_window` using the fail-closed definition (`base==0 ||
  top==0 || live<base || live>=top` = mismatch), matching the implemented C
  hook.
- **[S2] operative gate undecided.** The probe is detect-only by
  construction (no decision changes).
- **[S3s]** Gate macro is named `CONFIG_DEBUG_ARM_PROBE` (own switch, default
  off, not `CONFIG_DEBUG_IPC_SCHED`). The record schema is fixed (see
  Step 1). TEST STRATEGY gains the nested-IPI deny, #678 seam and discard
  cases. The "in-flight force path publishes the window" sentence is
  corrected: that path sets `force_apply` and returns; it publishes no
  window.

## r1 AUDIT FINDINGS - RESOLUTION (r2)

r1 audit: `audits/report-20261219T191139Z-718-arm-owner-redesign-plan.md`
(REJECTED, 1x S1 + 6x S2).

- **[S1] `depth == owner_depth` does not subsume the whitelist.** ACCEPTED:
  a voluntary-block syscall publishes at depth 1 and the only reachable
  epilogue is the nested timer at depth 2 (x86 0xE0/0xE1) or any depth >=2 on
  rv64 (live depth 4 observed). The plan no longer claims equality subsumes
  the whitelist. Instead it keeps the whitelist as the operative depth gate
  and adds an **apply-class field** (see Step 2) with exact per-arch
  semantics; depth 0 publishes (task-context direct switch) are admitted by
  class.
- **[S2] aarch64 parity.** RESOLVED: aarch64 has no depth counter (plain
  global, always 0). Step 2 states `INV-ARM-OWNER-1` is a 0==0 no-op there
  and is listed in AFFECTED FILES as probe-only.
- **[S2] no asm-readable per-CPU current cache.** RESOLVED: the plan drops
  the TCB-id comparison. The asm-cheap signal is the **already-published
  save window** `[scheduler_save_stack_base, _top)` vs live rsp - both are
  `extern "C"` global arrays addressed `[rel] + r11*8`, exactly like
  `scheduler_load_kstack_*` today. A TCB id per CPU is explicitly NOT added.
- **[S2] mismatch disposition.** RESOLVED: the check sits BEFORE
  `mov [rax], rsp` and its disposition is fail-closed **reject** through the
  existing `.abort_switch` state-symmetry path (`INV-APPLY-4`), not a silent
  discard-load. The discard array stays file-static - no asm access.
- **[S2] single writer / force fold.** RESOLVED: BOTH publishers
  (`switch_to_task`, `switch_away_from_terminating_impl`) and the in-flight
  force path are named, each publishing the window; `force_apply` is kept
  unchanged until the park/double-fault characterization (Step 3.2), per the
  APPROVED consolidation r3.
- **[S2] probe unsound.** RESOLVED: the probe gets its own `CONFIG_DEBUG`
  gate (not `CONFIG_DEBUG_IPC_SCHED`), a per-CPU record with cpu, a
  self-check counter, a first-mismatch latch, and derives the runner from
  the live RSP's stack-range owner (harness boot-stack exempt), not from CS.
- **[S2] oracle & tests.** RESOLVED: the whitelist stays operative; the new
  check runs as an oracle that asserts agreement, with disagreement
  counter, reachable-decision coverage (hlt-loop nested timer, nested IPI
  deny, rv64 deep nesting, depth-0 publish, force at depth>=2, #678 seam),
  fixture/QE list, `restore_percpu`/`restore_state` re-validation and the
  clear-helper field order.
- **[S3] Step 3 premises.** RESOLVED: 3.1 re-baselines on the current
  mailbox fields; 3.2 references the APPROVED bsp-tick plan (I2) instead of a
  weaker duplicate and adds stall-PC/phase classification; 3.3 has an
  explicit decision criterion and defers to r3's NECESSARY classification.

## RETRIEVAL ARTIFACTS

- graphify query "scheduler_lock_ deferred switch apply gate owner clear" -
  used `switch_to_task`, `SwSlots`, `clear_pending_switch_atoms`,
  `scheduler_validate_pending_switch_gen`, `restore_preempted_current`;
  ignored generic container nodes.
- Obsidian (`jarvis`) `INV-CLR-1`, `INV-APPLY-1`, `save_rsp_to` - used prior
  #718 plans; `audits/plan-722-consolidation.md` r3 (APPROVED) is the gate
  inventory.

## EVIDENCE

- Save pairing correct at arm time; an arm can outlive its publisher; a
  foreign live RSP is written into the armed TCB's `context.rsp`; the
  generation is unchanged; the bad-frame abort then panics holding
  `scheduler_lock_` (I3).
- Separate shapes: lost wake (`wp>wd`, boundary clear) and BSP freeze with
  the lock held.
- Pre-existing (baseline A/B).

## STEP 1 - PROBE (TEMP, own CONFIG_DEBUG gate)

At the asm save, record per CPU into a dedicated ring:
`{live_rsp, save_to, base, top, in_window, owning_tcb_id, interrupted_current_id,
tick}`.
- `owning_tcb_id`/`interrupted_current_id` are resolved by the C helper the
  probe calls only when a mismatch candidate is seen (bounded, first-capture
  latch), so the hot path stays a few stores.
- Self-check counter + first-mismatch latch + cpu field.
- Decision rule: a capture with `in_window == 0` proves the save target did
  not own the live RSP; zero mismatches over a failing batch redirects to the
  lost-wake shape.
- Reverted after capture.

## STEP 2 - DESIGN (DEFERRED)

Not in this plan. Written as a follow-up from the probe evidence, under the
r2 audit's constraints: no depth-equality claim, whitelist operative, no
TCB-id per-CPU field, discard sink exemption designed explicitly, per-arch
abort path named (x86 `.abort_arm` with rbx set, rv64 clear-arm path,
aarch64 stated), and `force_apply` untouched until the park/double-fault
characterization.

## STEP 3 - INVESTIGATION SEQUENCE (after the probe)

1. If the probe shows out-of-window saves: design the ownership fix.
2. If not: pursue the lost-wake shape (re-baselined on
   `wake_mailbox_count_`/slots/boundary clear with the predicate
   `count>0 and no drain for N ticks`; N is a named constant, e.g. 100).
3. The BSP-freeze shape extends the APPROVED bsp-tick plan (I2 phase
   markers) rather than a new instrument.

## AFFECTED FILES

- Step 1 (probe, reverted): `isr_stubs.asm`, `aarch64/vectors.S`,
  `riscv64/syscall_entry.S`, `scheduler_debug.cpp` (dedicated ring +
  `CONFIG_DEBUG` gate), `scheduler_debug_internal.hpp`.
- Step 2: `isr_stubs.asm`, `riscv64/syscall_entry.S` (aarch64: stated no-op),
  `scheduler_switch_internal.hpp` (clear contract), `core/global_state.cpp`
  (oracle counter, record), `task/scheduler_switch.cpp` (both publishers),
  `task/scheduler_snapshot.cpp` (restore + re-validate), docs.
- QE: fixtures writing `save_rsp_to` directly
  (`test_atomic_context_switch.cpp`, `test_preemption.cpp`, `test_isolate.cpp`)
  and `SchedPerCpuPod` layout offsets.

## INVARIANTS

- `INV-CLR-1` unchanged (single clear, save-first, generation last; new
  window fields cleared with the arm before the bump).
- `INV-APPLY-1/2/3/4` unchanged; the oracle never changes the apply decision
  until proven.
- `INV-SAVE-OWNER-1` extended with the asm-side oracle.
- New `INV-ARM-OWNER-1`: a save may only land in a context whose published
  window owns the live RSP; disagreement is counted and dumps.

## TEST STRATEGY

- Probe: capture only.
- Design: `smp_sched`, `core_sched`, `ipc`, `selftest`; 3-arch build/link;
  `arch_aarch64`/`arch_riscv64`; QE stubs (out-of-window reject, agreement
  oracle, hlt-loop nested-timer apply, rv64 deep nesting, depth-0 publish,
  force at depth>=2); station 45+45.

## SIL 3 RISKS

Removing the whitelist would reopen #25 C1 - it is not removed. The oracle
branch adds one range compare and a branch on the asm path; a wrong window
would reject a valid save, so the oracle starts as detect-only (record,
apply unchanged) and only becomes a reject after the disagreement count is
zero across a station acceptance. Rollback: one revert per step.
