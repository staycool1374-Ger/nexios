# PLAN #722 - deferred-switch consolidation (r2)

Status: r3 after audit. Proposal for audit.
Issues: #722 (consolidation direction), #718 (station gate).
Branch: `fix/722-scheduler-discipline`.

## r1 AUDIT FINDINGS - RESOLUTION (r2)

r1 audit: `audits/report-20261219T183747Z-722-consolidation-plan.md`
(REJECTED, 1x S1 + 5x S2 + 3x S3). The r1 model was too small; r2 corrects it.

- **[S1] target model omitted real apply inputs.** RESOLVED: the model now has
  four inputs: own-depth ownership (`INV-DS-11`, not `INV-3` which is
  depth<=2), generation unchanged (`INV-CLR-1`/`INV-APPLY-4`), target
  RUNNING/unqueued/owned, and the lock-held defer plus its budget and
  `force_apply` (`INV-APPLY-1/2/3`).
- **[S2] vector whitelist cannot be DERIVED.** RESOLVED: reclassified
  **NECESSARY** in this cycle. The arm carries no owning-depth/vector field,
  so `isr_stubs.asm:194-211` is the sole encoding of depth-2 ownership;
  removing it would reopen #25 C1. A discriminator would be a protocol
  extension, which this plan forbids.
- **[S2] discard is not COMPENSATING.** RESOLVED: reclassified
  **NECESSARY** (`INV-H2-DISCARD-1`, `INV-CTX-RSP`; foreign-frame save
  target, #513 2.9).
- **[S2] oracle method unsound.** RESOLVED: a decision-equality oracle -
  the old gate and its replacement both evaluate on every hit and any
  disagreement is counted and dumped - plus tests that exercise the removed
  branch. "Counter reads 0" alone is not proof.
- **[S2] force_apply before park is unsafe.** RESOLVED: the park/double-fault
  characterization comes FIRST; `force_apply` is only touched after it, with
  an exact predicate and equivalence proof, or stays NECESSARY.
- **[S3] inventory incomplete / phantom script / retrieval gaps.**
  RESOLVED: the inventory below lists every row with file:line where the
  gate is defined per arch; `scripts/wait_station.sh` is the in-repo entry point (the
  `run_718_station.sh` runner lives on the station checkout, not in the
  repo); the prior #722/#718 remediation plan and slice ownership are cited;
  affected files expanded.

## r2 AUDIT FINDINGS - RESOLUTION (r3)

r2 audit: `audits/report-20261219T184203Z-722-consolidation-plan-r2.md`
(REJECTED, 1x S2 + 5x S3).

- **[S2] riscv64 `force_apply` bypasses the depth/vector gate.** RESOLVED and
  verified in the tree: `syscall_entry.S:250-253` jumps to `apply` when
  `scheduler_force_apply != 0`, before the depth gate (:254-258) and the
  nested timer/SSIP whitelist (:259-273). x86_64 (`isr_stubs.asm`) and
  aarch64 (`vectors.S`) have no asm force test - the asymmetry is now stated
  in the model and in the inventory row (anchors both asm and C side).
- **[S3] wrong r1 report id.** Fixed: the r1 report is
  `audits/report-20261219T183747Z-722-consolidation-plan.md`.
- **[S3] "all three arches" overclaim.** Fixed: each row names its arch
  anchors where they exist; aarch64 has no depth gate in its epilogue
  (stated), riscv64 anchors are `syscall_entry.S:250-273`.
- **[S3] `INV-25` typo.** Fixed: "Issue #25 C1".
- **[S3] measured counts not reproducible.** Fixed: the command
  `grep -rhoE "INV-[A-Z0-9-]+" <the five files> | wc -l` yields 128
  occurrences / 58 distinct ids in the current tree (the #722 issue's
  original figures were 179 vocabulary hits / 54 distinct ids at its audit
  time).
- **[S3] target-1 coverage claim.** Fixed: coverage is stated as
  reachable-decision coverage (depth-1 syscall-tail apply, nested depth-2
  timer apply), since the removed deny arm is statically unreachable.

## RETRIEVAL ARTIFACTS

- graphify query "scheduler_lock_ deferred switch apply gate owner clear" -
  used: `switch_to_task`, `SwSlots`, `clear_pending_switch_atoms`,
  `scheduler_validate_pending_switch_gen`, `restore_preempted_current`;
  ignored generic container nodes.
- Obsidian (`jarvis`) `INV-CLR-1`, `INV-APPLY-1`, `scheduler_lock_`,
  `save_rsp_to` - used the prior #718 plans and design reviews; ignored
  superseded pre-#718 clears.
- Prior plan of record: `docs/specs/scheduler-invariant-remediation-722-718.md`
  (r2 audit `audits/report-20261219T114515Z-722-remediation-plan.md`); this
  consolidation plan owns the deferred-switch design portion, the save-owner
  slice is already implemented (`INV-SAVE-OWNER-1`).

## PROBLEM

#722: the deferred-switch implementation has accumulated gates, selectors,
whitelists and special cases. Each closed a concrete bug, but together they
hide the root cause. Measured in the current tree:
`grep -rhoE "INV-[A-Z0-9-]+"` over `scheduler_switch.cpp`,
`scheduler_tick.cpp`, `scheduler_queue.cpp`, `scheduler_lifecycle.cpp` and
`isr_stubs.asm` yields 128 occurrences / 58 distinct ids (the #722 issue
reported 179 exception-vocabulary hits / 54 distinct ids at its audit time).

Consolidation does not mean removing every gate. It means every gate is
either part of the model, or an oracle-proven redundancy, or a named
compensating gate with an owner.

## TARGET MODEL (normative)

One arm per CPU, `A = {save_target, save window, load_rsp, load_cr3,
load_tls, next_id, generation}`.

- `publish(A)`: single writer `switch_to_task` (`INV-2`).
- `clear(A)`: single helper `clear_pending_switch_atoms` (`INV-CLR-1`).
- `apply(A)`: only an epilogue at the arm's own depth (`INV-DS-11`).
- `apply_allowed(A, depth, lock_held, target)` is exactly:
  1. `depth` matches the arm's depth ownership (`INV-DS-11`; the current
     encoding is the vector whitelist, see inventory),
  2. `generation(A)` unchanged since the epilogue captured it,
  3. `target` RUNNING, unqueued, owned, RSP inside its published window,
  4. `lock_held` -> **defer** (never apply, never cancel), within the
     `INV-APPLY-2` budget, honoring `force_apply` as a selector.
  On riscv64 `force_apply` is additionally an asm-level depth/vector-gate
  selector: `syscall_entry.S:250-253` jumps to apply before the depth gate
  and the nested whitelist. x86_64 and aarch64 have no asm force test.

Everything else must be one of these four or a documented compensating gate.

## GATE INVENTORY (current tree, every row with a source anchor)

| Gate | Anchor | INV | Disposition |
|---|---|---|---|
| depth <= 1 applies | `isr_stubs.asm:190-191` (aa64 `vectors.S`, rv64 `syscall_entry.S` analogue) | INV-3 | DERIVED |
| depth >= 3 restores | `isr_stubs.asm:192-193` | INV-3 | DERIVED |
| vector whitelist 32/0xE0/0xE1 | `isr_stubs.asm:194-211`; rv64 `syscall_entry.S:259-273` (aarch64: none) | INV-DS-11 | **NECESSARY** this cycle |
| second depth check (<=2) | `isr_stubs.asm:223-224` | defense-in-depth | REDUNDANT (depth>=3 already restored) |
| generation recheck | `isr_stubs.asm:282-283`; aa64 `vectors.S:317-343`; rv64 `syscall_entry.S:274+` | INV-CLR-1/APPLY-4 | NECESSARY |
| post-validation recheck | `isr_stubs.asm:372-378`; aa64 `vectors.S:317-343`; rv64 `syscall_entry.S:274+` | INV-APPLY-4 | NECESSARY |
| save null / RSP range / abort | `isr_stubs.asm:311-394` | INV-APPLY-4 | NECESSARY |
| lock-held deny -> defer | `global_state.cpp:1367-1418` | INV-APPLY-1 | NECESSARY |
| deferral budget / re-arm | `global_state.cpp:1389-1442` | INV-APPLY-2 | NECESSARY |
| `force_apply` retain/clear + rv64 asm bypass | `global_state.cpp:1372-1376,1454`; `syscall_entry.S:250-253` (rv64 only) | INV-APPLY-3 | NECESSARY until park/double-fault characterized |
| AP abort skip | `global_state.cpp:1196-1197` | Issue #25 C1 | NECESSARY (documented) |
| legacy no-arg wrapper | `global_state.cpp:1465-1469` | test-compat | NECESSARY (deprecated) |
| discard save word | `scheduler_switch.cpp:71,1156-1158,1328-1329` | INV-H2-DISCARD-1 / INV-CTX-RSP | NECESSARY |
| park gates | `INV-PARK-2`, `scheduler_tick.cpp` park path | | separate plan |

## CONSOLIDATION TARGETS (this plan)

Only rows that can be proven redundant:

1. **Second depth check** (`isr_stubs.asm:223-224`): statically dead after
   the depth>=3 exit at :192-193 (depth is 1 or 2 at :223, no intervening
   write). Disposition: **no edit this cycle** - the removal has zero
   functional benefit and touches the exact apply path under investigation in
   #718; the dead branch and its equally-dead depth-skip audit block are
   removed together with the next audited asm change.
2. **Double bookkeeping of the save window** (if any remains after
   `INV-SAVE-OWNER-1`): one accessor.
3. **Legacy wrapper**: keep, but assert it has exactly one test caller and
   mark removal when the test is ported (QE).

No other gate is removed without a separate model extension.

## METHOD

1. For a candidate gate, write its replacement predicate as an explicit
   function of the model inputs.
2. Decision-equality oracle: on every hit, evaluate BOTH the current gate and
   the replacement; count and dump any disagreement (`gate=X repl=Y`).
3. Run the affected classes, then the station gate.
4. Remove the gate only when the disagreement count is 0 AND
   reachable-decision coverage exists (the reachable apply paths - depth-1
   syscall tail, nested depth-2 timer - are exercised; the removed deny arm
   itself may be statically unreachable, which is stated, not claimed as
   covered).
5. One gate per commit; the oracle stays one release cycle.

## MIGRATION ORDER

1. (done) save-side validation (`INV-SAVE-OWNER-1`).
2. Second depth check: oracle -> remove.
3. Legacy wrapper: caller inventory -> keep with note.
4. Park/double-fault characterization (separate plan): only after it may
   `force_apply` be reconsidered.

## AFFECTED FILES

- `src/kernel/arch/x86_64/isr_stubs.asm` (only if target 1 is proven).
- `src/kernel/core/global_state.cpp` (oracle, wrapper note).
- `src/kernel/task/scheduler_switch.cpp`, `scheduler_terminate.cpp`,
  `scheduler_snapshot.cpp` (oracle hooks / save-window bookkeeping).
- `src/kernel/proc/proc_svc.cpp` (arm path), `src/kernel/test/test_kernel_top.cpp`
  (legacy wrapper caller), `src/kernel/test/test_atomic_context_switch.cpp`
  (fixtures the oracle runs through - QE-owned on testbed).
- `docs/specs/scheduler.md`, `docs/specs/ipc.md`,
  `docs/specs/irq-preemption-contract.md`.

## TEST STRATEGY

- Per step: `smp_sched`, `core_sched`, `ipc`, `selftest` (history rows),
  3-arch debug+release build/link, `arch_aarch64`/`arch_riscv64`.
- Station: `scripts/wait_station.sh 718` after the station runner
  (`run_718_station.sh` on the dev718 checkout).
- QE stubs: reachable-decision coverage for each removed gate.

## SIL 3 RISKS

Removing a load-bearing gate reopens its bug. Mitigations: model input proof,
decision-equality oracle, reachable-decision coverage, station acceptance,
single-gate commits, immediate revert on any disagreement.

## NON-GOALS

- No new gates, selectors or flags.
- No arm-protocol extension (no owning-depth field) in this cycle.
- No lock-discipline, TSS or vector-allocation changes.
