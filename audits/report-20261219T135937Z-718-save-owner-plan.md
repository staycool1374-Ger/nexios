# PLAN AUDIT #718 — save-side owner validation at apply
Artifact: `audits/plan-718-save-owner.md` | Branch: `fix/722-scheduler-discipline` | UTC: 20261219T135937Z

## FINDINGS
- [S1] plan:44-50,99-103 — Core mechanism is too late. `isr_stubs.asm:316` does `mov [rax], rsp` BEFORE `call scheduler_validate_pending_switch_gen` at :345; the post-validator re-read at :375-378 is only a null test, never a write. The claim "epilogue reads the atom after the validator" is FALSE, so re-pointing `save_rsp_to` in the validator cannot undo the foreign RSP already written into the old TCB's `context.rsp` — the exact I3 corruption. Plan does not fix its stated bug.
- [S1] plan:76-88 — Cross-arch omission: `vectors.S:304-310` (aarch64) and `syscall_entry.S:303+` (riscv64) also save SP into the arm's target before their validator calls. Plan lists no asm file and says "asm unchanged"; the new save-side check is inert on two of three arches (Cross-Arch Parity violation).
- [S2] plan:102 — `H2_EV_ABORT` and `H2_SKIP_SAVE_OWNER` are undefined anywhere in the tree. Single home is `core/global_state.hpp:67-77` (H2_EV_SKIP=3, tags 0x101-104); under `CONFIG_DEBUG_IPC_SCHED` `H2_REC` expands to `h2_record(...)` → compile error. `global_state.hpp` is absent from AFFECTED FILES.
- [S2] plan:92-98 — Cleared value for `save_task_id` unspecified. Task id 0 is valid (`scheduler_registry.cpp:643-644`: "task ID 0, the idle, is valid"), so clearing to 0 would fake an idle-owned arm; must use `UINT64_MAX` + validator short-circuit. Publisher "id before save_rsp_to, release" on separate atomics needs an explicit release fence: release stores do not order *later* stores on aa64/rv64.
- [S2] plan:99-103,127-130 — `current_on_cpu(cpu)->id` dereferences an unvalidated TCB pointer; validator precedent uses `find_task()`+magic (`global_state.cpp:1238-1239`). H2-RESTORE (`scheduler_switch.cpp:442-445`) and terminate-another-task callers (`pager_registry.cpp:599`, `debug_stop.cpp:413`, `test_preemption.cpp:323`) legitimately have save-target != current_on_cpu → false mismatch → valid save discarded ("current_on_cpu authoritative" is exactly what I3 disputes). Risk of UAF on a reaped publisher.
- [S2] plan:76-88 — Snapshot/restore omitted: `scheduler_snapshot.cpp:129-176` captures/restores `save_rsp_to`, `next_task_id`, `generation` in `SchedPerCpuPod`; the new atom must be added there or restore leaves a stale owner tag vs restored arm.
- [S3] plan:52-53,104-117 — Existing `switch_away_from_terminating_discard` (`scheduler_switch.cpp:1054-1056,1224-1225`) already lands a save in the per-hart discard word at arm time; prefer that shape. Test strategy asserts only an H2 ring record, not a no-corruption functional assertion across all three arches; H2 record when trace OFF (`((void)0)`) proves nothing.

## CHECKS SUMMARY
1. Clear ordering (before gen bump) OK in principle; publisher order incomplete (no clear sentinel, no weak-arch fence). NOT SATISFIED.
2. Owner compare unsound: ISR-time `current_on_cpu` can be stale/change under H2-RESTORE and non-current terminations; unchecked deref. NOT SATISFIED.
3. Re-point to discard is safe only if performed BEFORE the asm save; as written it is after it and also after the final recheck, so INV-APPLY-3/4 survive but the fix is inert. FAILS.
4. New tag invalid: no `H2_EV_ABORT`, no `H2_SKIP_SAVE_OWNER`; wrong home file. FAILS.
5. Missing files: `global_state.hpp`, `scheduler_snapshot.cpp`/pod, and all three arch epilogues; rollback OK (state-only), but no deterministic pre/post test. INCOMPLETE.

## REQUIRED PLAN CHANGES
- Move the ownership decision to BEFORE the save in x86 `isr_stubs.asm`, aarch64 `vectors.S`, riscv64 `syscall_entry.S` (new lightweight seam callable at IF=0, no full validator), or publish a pre-validated save target at arm time; then invalidate the arm/discard on mismatch.
- Define `H2_SKIP_SAVE_OWNER=0x105` in `global_state.hpp` (use `H2_EV_SKIP`, never `H2_EV_ABORT`); add the header + snapshot/pod to AFFECTED FILES.
- Specify `save_task_id=UINT64_MAX` clear sentinel, validator short-circuit, magic-checked runner lookup, and a release fence between the two publisher stores.
- Add per-arch functional tests: arm retained across publisher change → old TCB `context.rsp` byte-unchanged, discard word writes, no lock panic.

DECISION: REJECTED
