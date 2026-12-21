# PLAN #722 addendum — release build/link fixes + guard precision

Status: r1 for plan audit.
Issue: #722 (acceptance requires 3-arch debug+release build/link and the
approved Slice C guard contract).
Base: `main` @ `81c08d290` (plus landed #722 slices and QE tests).
Related approved plans: `docs/specs/scheduler-invariant-remediation-722-718.md`
(r2 APPROVED), `audits/plan-722-consolidation.md` (r3 APPROVED).

## RETRIEVAL ARTIFACTS

- graphify query `"test registry generator CONFIG_DEBUG release build marker
  adrp scheduler_lock_guard hooks_deferred"` — used: `scheduler_lock_guard.hpp`,
  `test_isolate.cpp`, `markers.cpp`, `scheduler.hpp`, `nexios_config.h`;
  ignored unrelated VFS/timer nodes.
- Obsidian (`jarvis`) search `"scheduler_lock_guard INV-TERM-REL-1
  CONFIG_DEBUG test registry release"` — 0 hits; authoritative sources are
  in-repo specs and code.
- Source reads: `tools/gen_test_registry.py`, `src/meson.build`,
  `tools/meson/tests/test_gen_registry.py`, `tools/meson/check_no_kernel_fp.py`,
  `tools/sched_lock_scan.py`, `src/kernel/task/scheduler_lock_guard.hpp`,
  `src/kernel/task/scheduler_switch.cpp`, `src/kernel/task/scheduler.hpp`,
  `linker/linker_aarch64.ld`, `src/kernel/memory/integrity.cpp`,
  `tools/test-policy.tsv`, `tools/meson/qemu_test.py`.

## PROBLEM

1. **Release test-registry link failures (pre-existing, surfaced by #722
   release acceptance).** `tools/gen_test_registry.py` treats
   `#if defined(CONFIG_DEBUG)` as an unknown condition (conservative keep), so
   release builds emit registry entries for tests whose definitions are
   compiled out (`snapshot_restore_*`, `iopb_*`), causing undefined symbols at
   link. The generator also ignored build type; Meson invokes it with only
   `--arch`.
2. **Scheduler lock scanner scans QE tests.** New #722 QE tests contain local
   `SchedulerLockGuard` fixtures and `try_lock`/`unlock` calls; the production
   lock-discipline gate reported 2 NEW identities in `src/kernel/test/`.
   Test-local guards are not production `scheduler_lock_` critical sections
   and test definitions should not enter the production call-graph index.
3. **FP tripwire false positive on riscv64 release.** `check_no_kernel_fp.py`
   matched `f28` in an objdump trailing comment (`# f28 <symbol+...>`) as an
   FP register, failing the riscv64 release build on a test function.
4. **Slice C guard depth-0 recheck missing.** The approved remediation plan
   (Step 4) specifies the deferred-hook dtor path runs hooks only when
   `scheduler_lock_depth[cpu] == 0`; implementation omitted the recheck.
   Also function comments for `switch_away_from_terminating[_discard]` still
   said "trap-IRQ-masked is sufficient" instead of the INV-TERM-REL-1
   release/publish contract.
5. **QE test-only release guards** (already landed on main via QE lane):
   `test_hal.cpp` debug-only registrations, `test_daemon_restart_crash.cpp`
   DEBUG-only `dr5` helpers, and aarch64-unreachable stack-marker value
   asserts in `test_idle_task.cpp`/`test_memory_integrity.cpp` (issue #327).

## DECISIONS / CHANGES

| # | Change | File(s) |
|---|---|---|
| 1 | Add `--release` to the registry generator; evaluate simple `defined(CONFIG_DEBUG)` / `#ifdef CONFIG_DEBUG` conditions against build type (release drops debug-only tests; debug behavior byte-identical). Pass `--release` from Meson on release buildtype; parity host test detects buildtype from `intro-buildoptions.json`. | `tools/gen_test_registry.py`, `src/meson.build`, `tools/meson/tests/test_gen_registry.py` |
| 2 | Scanner scans production `src/kernel/**` only: skip `src/kernel/test/**` in both source index and scan; classification doc records policy. Baseline remains 112 identities / 39 scopes. | `tools/sched_lock_scan.py`, `audits/sched-lock-classification-722.md` |
| 3 | Strip objdump trailing `#` comments before FP/SIMD regex matching; no other gate behavior change. | `tools/meson/check_no_kernel_fp.py` |
| 4 | Restore approved-plan depth-0 recheck in `SchedulerLockGuard` dtor deferred-hook branch; update INV-TERM-REL-1 function comments/docblocks to match implementation (IRQ-masked release+publish, caller IF preserved, hooks after publish). No behavior change beyond the planned depth check. | `src/kernel/task/scheduler_lock_guard.hpp`, `src/kernel/task/scheduler_switch.cpp`, `src/kernel/task/scheduler.hpp` |
| 5 | QE test-only guards (no production change). | `src/kernel/test/test_hal.cpp`, `test_daemon_restart_crash.cpp`, `test_idle_task.cpp`, `test_memory_integrity.cpp` |

## INVARIANTS / BOUNDARIES

- No scheduler arm protocol, lock ordering, snapshot layout, TCB layout,
  ResourceTracker, asm, or config macro change.
- `INV-TERM-REL-1`: unchanged contract; the dtor now enforces the planned
  depth-0 predicate before running deferred hooks.
- `INV-SCHED-LOCK-BOUND`: gate scope narrowed to production kernel sources;
  baseline unchanged; no production violation added or suppressed.
- Registry change is build-type-exact: debug registry output must be
  byte-identical to pre-change (`2148` tests on x86_64 debug); release drops
  only tests compiled out by `CONFIG_DEBUG`.
- FP gate remains fail-closed on real FP/SIMD instructions; comment text is
  not instruction text.

## VERIFICATION

1. Debug registry byte-identical (`gen_test_registry.py` vs existing
   `build/meson-x86_64/src/test_registry.gen.hpp`); release registry excludes
   debug-only entries.
2. `tools/meson/tests/test_gen_registry.py` host parity on debug and release
   builddirs.
3. `tools/sched_lock_scan.py --gate --baseline audits/sched-lock-baseline-722.txt`
   → 0 new / 0 resolved / 112 baseline.
4. `validate_style.py --quiet` → Errors 0.
5. 3-arch debug+release build/link: `tools/meson/build.sh` for
   `build/meson-{x86_64,aarch64,riscv64}` and
   `build/meson-{x86_64,aarch64,riscv64}-release`.
6. Targeted tests: x86_64 debug `scheduler_core`, `scheduler_preemption`,
   `core_sched`, `core_task`, `smp_sched`, `smp_multicpu`, `ipc`, `ipc_core`,
   `ipc_blocking`, `core_sync`, `selftest`; aarch64/riscv64 debug
   `scheduler_core`, `scheduler_preemption`, `arch_aarch64`/`arch_riscv64`;
   release gate subset.
7. `check_no_kernel_fp.py` passes on all six linked images.

## RISKS

- Generator condition parser is deliberately narrow: only simple
  `defined(CONFIG_DEBUG)`/arch chains; unknown conditions retain legacy
  conservative behavior. Debug registry parity is the regression guard.
- FP comment stripping could hide a real instruction only if objdump put an
  instruction after `#`; objdump emits comments after operands only.
- Depth-0 recheck changes dtor only in the deferred-hook path; existing
  `owns_` and `unlock()` paths unchanged.
