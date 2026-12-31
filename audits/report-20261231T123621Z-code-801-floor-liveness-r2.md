# SIL 3 CODE AUDIT — Issue #801 (floor liveness) — Round 2

- Timestamp: 2026-12-31T12:36:21Z
- Auditor: nexios-audit (read-only)
- Branch: `main`
- Patch under audit: `audits/pending_patch.diff` (120 lines; 4 files: `docs/specs/scheduler.md`, `src/kernel/task/scheduler.hpp`, `src/kernel/task/scheduler_dispatch.cpp`, `src/kernel/task/scheduler_tick.cpp`)
- Patch identity: `audits/pending_patch.diff` is **byte-identical** to `git diff HEAD -- <the 4 files>` (diffed locally — zero delta).
- Prior audit: `audits/report-20261231T123244Z-code-801-floor-liveness.md` (REJECTED on docs-only Finding 1, INV-YIELD-LATCH-1 clear-site wording at `docs/specs/scheduler.md:108`).
- Rejected patch application: `git apply --reverse --check audits/rejected_patch.diff` succeeds → the rejected patch was applied **verbatim** to `docs/specs/scheduler.md:108` and nothing else (rejected patch touches only that line).

## FINDINGS

None blocking.

### Finding 1 (prior REJECT) — RESOLVED

`docs/specs/scheduler.md:108` (INV-YIELD-LATCH-1) now reads, against exact current source:

- "`need_resched` latch is cleared by the timer tick (RMS tail, `consume_need_resched`), the `switch_to_task()` arm-publish clears, and snapshot restore"
  - timer tick RMS tail: `src/kernel/task/scheduler_tick.cpp:1562-1569` (latch `:1563`, tokens `:1565,:1567`, gated on `consume_need_resched`) ✓
  - `switch_to_task()` arm-publish clears: `src/kernel/task/scheduler_switch.cpp:1091` and `:1330` (latch only) ✓
  - snapshot restore: `src/kernel/task/scheduler_snapshot.cpp:179-181` (per-CPU loop) and `:270-272` (BSP slot) ✓
- "explicit `yield_any`/`yield_target` tokens are cleared only by the timer tick RMS tail (`consume_need_resched`) or snapshot restore — never by `switch_to_task()` arm publishes, `clear_pending_switch_atoms()`, or IPI `ap_tick(false,false)`"
  - exhaustive grep over `src/` (production and test) for token/latch clears shows only: `scheduler_tick.cpp:1563,1565,1567`, `scheduler_snapshot.cpp:179-181,270-272`, `scheduler_switch.cpp:1091,1330` (latch only), plus test-only `need_resched` clears in `test_sched_dispatch_path.cpp:77`, `test_resched_park.cpp:381` (latch only) ✓
  - `clear_pending_switch_atoms()` (`scheduler_switch.cpp:141-171`) clears save/load RSP/CR3/TLS, `next_task_id`, `force_apply`, episode reset, generation bump only — neither latch nor tokens ✓
  - IPI path `sched_ipi_handler()` → `ap_tick(false, false)` (`scheduler_smp.cpp:332-341`): `consume_need_resched=false`, so RMS tail `:1562` and transient scrub `:1324` both skip; entry snapshot is load-only ✓
- §3.2 (`docs/specs/scheduler.md` "Tick bitmap floor & yield-latch discipline" paragraph) remains consistent with the INV row (tokens consumed only by RMS tail or snapshot restore, BSP+AP slots) ✓
- The amended row no longer contradicts §3.2; request/test-helper writer qualifications unchanged.

### Code checks 1-3 — STILL GREEN (code unchanged since r1)

The r2 delta is docs-only: source mtimes (`scheduler_dispatch.cpp` 13:22:30, `scheduler.hpp` 13:24:48, `scheduler_tick.cpp` 13:24:52) predate the r1 audit and the docs edit (`docs/specs/scheduler.md` 13:33:56). Re-confirmed against current source:

1. Tick floor predicate `scheduler_tick.cpp:1528-1531`: `next_floor = effective_priority(current)` only when `!yield_hint && !explicit_yield && current->state == RUNNING`; harness bypass under `is_test_active()` (`:1533-1538`); `next_task(next_floor, explicit_yield ? yield_target : 0)` (`:1540-1542`). ✓
2. Harness guard `scheduler_tick.cpp:1405-1419`: `harness_nonpreempt && !yield_hint && !explicit_yield && edf_preempt_candidate() == nullptr && !edf_yield_release_armed()` with early return + `scrub_tick_body_hint()`; plain ticks remain protected, explicit token / yield_hint lift the guard. ✓
3. Transient scrub `scheduler_tick.cpp:1324-1326` (`consume_need_resched && !yield_hint`) + RMS tail `:1562-1569`; `clear_pending_switch_atoms()` and `ap_tick(false,false)` leave tokens pending. ✓
4. No debug/serial/printf/DBG801 residue in the patch (grep of all 120 patch lines: none). ✓

## VERIFICATION GATES

- Style gate: `python3 tools/validate_style.py --severity error --quiet` → Files scanned 572, Total violations 0, Errors 0, Warnings 0, rc=0. ✓
- Footprint gate: `python3 tools/meson/check_footprint.py --root . --manifest tools/meson/footprint-manifest.txt` → `footprint gate OK: files=506 lines=151092 canonical_cpp=155`, rc=0. ✓ (`scheduler.hpp` 2304 lines, `scheduler_tick.cpp` 2009 lines, within the manifest ceiling.)
- Test-source hygiene: `git status --porcelain src/kernel/test/` shows only `*-testhistory.txt` modifications (evidence files) plus untracked `sdf-testhistory.txt` (old 2026-12-30 row). Zero non-testhistory files under `src/kernel/test/` were edited. No test source files in the patch. ✓
- 3-arch builds: fresh post-final-source artifacts — `build/meson-aarch64/{kernel.map,.ninja_log,src/kernel-debug.elf}` 13:25:44, `build/meson-riscv64/...` 13:26:00, `build/meson-x86_64/...` 13:27:53, all after final source mtime 13:24:52; `.ninja_log` tail shows kernel-unpatched/debug ELF + ISO link rows with no errors; ninja object rows for `scheduler_tick.cpp`/`scheduler_dispatch.cpp` reflect the changed sources. ✓
- Test evidence (today's rows, all PASSED with FAILED: 0; prefix mapping per AGENTS: `ipc_timeout`/`ipc_core` → `ipc-testhistory.txt`, `core_memory` → `core-testhistory.txt`, `scheduler_*` → `scheduler-testhistory.txt`):
  - `ipc` 2026-12-31 13:23:30 PASSED 114 FAILED 0
  - `ipc_timeout` 13:23:44 PASSED 7 FAILED 0
  - `core_memory` 13:24:21 PASSED 163 FAILED 0
  - `selftest` 13:26:39 PASSED 151 FAILED 0
  - `scheduler_core` 13:27:01 PASSED 56 FAILED 0
  - `scheduler_preemption` 13:27:15 PASSED 18 FAILED 0
  - `scheduler_dispatch_path` 13:27:29 PASSED 4 FAILED 0
  - `ipc_core` 13:27:45 PASSED 41 FAILED 0
  - `testrunner` 13:27:59 PASSED 0 FAILED 0 STATUS: EXPECTED_PANIC_PASS (matching its established status row)
  ✓
- No test sources edited; auto-appended testhistory rows treated as evidence, not patch scope. ✓

## OBSERVATIONS / ADVISORIES (non-blocking)

- Timestamp hygiene: `ipc`/`ipc_timeout`/`core_memory` rows (13:23:30–13:24:21) precede the last source mtimes (`scheduler.hpp` 13:24:48, `scheduler_tick.cpp` 13:24:52) by 27–82 s, while `selftest`/`scheduler_*`/`ipc_core`/`testrunner` (13:26:39–13:27:59) follow them. This is unchanged from the r1-evidenced tree and the r2 delta is docs-only, so it does not affect this verdict; recommend a hygiene re-run of those three classes so every listed row postdates the final source mtime.
- Carried from r1 (S3, non-blocking): `scheduler_switch.cpp:1046-1056` theoretical READY PASSIVE SC with `held_phys == 0` state pair is unreachable today; `scheduler_dispatch.cpp:92-95` `yield_target_id` exemption branch is defensive/unreachable from RMS today; `restore_preempted_current` (`scheduler_switch.cpp:498-522`) READY→RUNNING flip is pre-existing H2 behavior, verified non-stranding with the floor predicate; `sdf-testhistory.txt` untracked old row and dirty retained pre-fix TIMEOUT rows in testhistory files are evidence-only.

## LIMITATIONS

- Read-only auditor: builds and QEMU test classes were not re-executed locally; build freshness was verified from artifact/ninja-log timestamps and test evidence from the testhistory rows (consistent with the r1 audit protocol).
- One shell command that enumerated per-arch `.elf` timestamps in a loop was denied by the permission cage (`permission.rejected`); not retried. Equivalent evidence was obtained via allowed `stat` on `.ninja_log`/`kernel.map` and directory reads of `build/meson-{aarch64,riscv64,x86_64}/`.

## DECISION

DECISION: APPROVED

Prior Finding 1 (INV-YIELD-LATCH-1 clear-site wording) is resolved verbatim in `docs/specs/scheduler.md:108` and matches the exact current source clear sites; code is byte-identical to the r1-audited tree; style (0 errors / 0 warnings), footprint gate, 3-arch build artifacts, test-source hygiene, and fresh green testhistory evidence all hold.
