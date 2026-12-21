# CODE AUDIT — #722 build-precision addendum

PATCH: `audits/pending_patch.diff` (343 lines; byte-identical to
`git diff 81c08d290 -- audits/sched-lock-classification-722.md
src/kernel/task/scheduler.hpp src/kernel/task/scheduler_lock_guard.hpp
src/kernel/task/scheduler_switch.cpp src/meson.build
tools/gen_test_registry.py tools/meson/check_no_kernel_fp.py
tools/meson/tests/test_gen_registry.py tools/sched_lock_scan.py`)
TREE: `main` HEAD `fbc348eaf`; patch matches the working-tree files.
PLAN: `audits/plan-722-build-precision.md` r1 (plan audit
`audits/report-20261221T001930Z-722-build-precision-plan.md`, APPROVED).
READ-ONLY AUDIT: no source edits, no QEMU run; generator/gate/parity
commands run read-only with temp outputs.

## FINDINGS

- [S3] `scheduler_lock_guard.hpp:115-126`, `scheduler.hpp:1070-1075`,
  `scheduler_switch.cpp:1160-1182`: "deferred hooks run after publish" /
  "caller IRQ state is restored" is true at the guard level, but for an IF=1
  caller an interrupt between `ig` destruction (IF restore) and the guard
  dtor can apply the just-published arm and switch away before the deferred
  park/console hooks execute. The consequence is fail-safe (park latch is
  retained and re-serviced; console bytes drain at the next safe point), but
  the comment wording still reads as guaranteed delivery; the earlier #722
  plan-audit S3 asked for the abandonment caveat. Non-blocking wording note.
  The depth-0 check itself matches the Step 4 snippet (flag cleared first,
  park then console, guard `if (owns_)`/`unlock()` paths untouched); it uses
  un-modded `arch::cpu_index()` consistently with every other access in this
  guard (`:62,83,93,101,106,112,140,142,150,153,156`), not `% CONFIG_MAX_CPUS`
  as the plan Step 4 pseudo-snippet did - accepted as consistent with the
  existing guard.
- [S3] `scheduler_lock_guard.hpp:118` cites "the approved remediation plan's
  depth-0 recheck", but the approved spec
  `docs/specs/scheduler-invariant-remediation-722-718.md` Slice C does not
  contain that predicate; the text is in `audits/plan-722.md` Step 4. Either
  cite that plan step or add the depth-0 clause to the spec's Slice C /
  `scheduler.md` INV-TERM-REL-1 row so the approved record matches.
- [S3] `tools/gen_test_registry.py:130-181,193-217`: `_eval_debug_condition`
  is evaluated for `#if` only, not `#elif`; a future
  `#elif defined(CONFIG_DEBUG)` falls back to conservative keep in release
  (`_eval_arch_condition` returns not-arch -> `("arch", True)`), which could
  reintroduce the release undefined-symbol link failure. Bare
  `#if CONFIG_DEBUG` (no `defined`) also remains legacy-dropped in both
  builds (`_is_config_disabled`). Neither pattern exists in the current tree
  (`grep '#elif.*CONFIG_DEBUG' src/kernel/test/*.cpp` empty; bare
  `#if CONFIG_DEBUG` blocks in `test_debug_dump.cpp:256`,
  `test_exc_table.cpp:272` contribute no registry entries in either build),
  so debug parity holds. Also the second alternative of
  `_DEBUG_DEFINED_RE` (`defined\s+CONFIG_DEBUG`) has no word boundary; a
  `defined CONFIG_DEBUG_*` condition falls through to the
  `(False, False)` legacy fallback, so it is currently harmless.
- [S3] `tools/meson/check_no_kernel_fp.py:185-189`: the plan/comment says
  "objdump trailing `#` comments", but on aarch64 `#` starts immediate
  operands. Stripping at the first `#` drops operands after the first
  immediate on aarch64, not only comments. Verified safe for FP detection:
  all FP/SIMD register names and mnemonics (`ldr d0, [x0, #8]`,
  `movi v0.16b, #0`, `fmov d0, #1.0`) occur before the first `#`, and the
  gate passes on the aarch64 release ELF. Note also that the second pass
  (`state_hosts`, lines ~229-238) does not apply the same comment stripping;
  a comment containing `fxsave`/`fxrstor`/`fmv.` could mark a misleading
  state host. Low risk, no change needed for this patch, but keep the two
  passes consistent if the gate is later widened.
- [S3] `src/meson.build:105-108`: `--release` is gated on exact
  `get_option('buildtype') == 'release'`, which matches the `CONFIG_DEBUG`
  selection in root `meson.build:98-163` (all non-release buildtypes define
  `-DCONFIG_DEBUG`). Verified all three `build/meson-*-release` builddirs
  report buildtype `release`; no mismatch path found.

No [S1]/[S2] findings. `audits/rejected_patch.diff` not written (APPROVED).

## CHECKS SUMMARY

- **Depth-0 recheck (plan Step 4)**: `~SchedulerLockGuard()` deferred branch
  clears `hooks_deferred_`, then runs `scheduler_park_service_latch()` and
  `kernel::log::console_flush_safe_point()` only when
  `scheduler_lock_depth[arch::cpu_index()] == 0`; matches the Step 4 shape.
  `if (owns_)` and `unlock()` paths are unchanged; `unlock_defer_hooks()`
  still sets `hooks_deferred_` once at depth 0 and has the
  `ENSURE(irq_guard_depth_own() != 0)` precondition. No new global/lock/
  allocation/log; no behavior change outside the defensive depth predicate
  (normal termination path has depth 0 after release).
- **Comments**: `scheduler.hpp`/`scheduler_switch.cpp` now describe
  IRQ-masked lock-release + arm publish, caller IRQ restore, and hooks after
  publish; the old "trap-IRQ-masked is sufficient" claim is gone. Wording is
  accurate for the release/publish window; see IF=1 abandonment S3 note.
  `docs/specs/scheduler.md` INV-TERM-REL-1 row already matches the
  release+publish contract.
- **Generator release handling / debug parity**:
  `git show 81c08d290:tools/gen_test_registry.py` vs patched generator on
  the configured file lists: debug output byte-identical on x86_64 (2148),
  aarch64 (1901), riscv64 (1878). Patched `--release`: 2143 / 1898 / 1875,
  0 added; drops only tests whose definitions are compiled out under
  `CONFIG_DEBUG` (x86_64: 5 listed in plan + `daemon_restore_clears_restart_claim`;
  aarch64/riscv64: 3 each). Existing release builddir headers match the
  release reference; debug builddir headers match the debug reference
  (`tools/meson/tests/test_gen_registry.py` rc 0 for all 6 builddirs).
  Debug registry cannot change from the meson wiring: `--release` is passed
  only on release buildtype.
- **Scanner test exclusion**: `tools/sched_lock_scan.py` skips
  `src/kernel/test/**` in both `build_index` (`os.sep+'test'+os.sep in path`)
  and `scan` (`rel.startswith('src/kernel/test/')`). No other `/test/`
  directory exists below `src/kernel`; production identities unchanged:
  `--gate --baseline audits/sched-lock-baseline-722.txt` reports
  `0 new, 0 resolved, 112 baseline, 112 current`, 39 scopes. No production
  wrapper resolution was suppressed. `audits/sched-lock-classification-722.md`
  records the policy and keeps 112/39.
- **FP comment stripping**: old gate fails riscv64 release on
  `_Z43test_fast_pop_clamped_matches_pop_selectionv @ffffffc080268af2`
  (inlined test body attributed to `task.hpp`); patched gate passes on
  riscv64, x86_64 and aarch64 release ELFs. Stripping only removes text after
  the first `#`; no instruction mnemonic or FP register precedes that point
  on any of the three syntaxes (AArch64 immediate caveat above). Branch and
  state regexes unaffected (state pass note above).
- **Style/gates**: `python3 tools/validate_style.py --quiet` → Errors 0
  (rc 0). `CONFIG_DEBUG_IPC_SCHED` remains commented out
  (`src/kernel/debug/ipc_sched_trace.hpp:34`). Release builddir ELFs
  (`kernel-debug.elf` mtime after the source edits) exist for all three
  arches and pass the FP gate. Working tree shows test-history updates
  outside `pending_patch.diff` (test-only scope; not audited here).

## LIMITATIONS

- Read-only audit: no QEMU classes re-run; test-result claims were checked
  statically via builddir artifacts and test-history files only.
- One direct objdump grep command was denied by the shell fence and not
  retried; the riscv64 disassembly-line evidence was obtained from the old
  vs new gate outputs on the built ELF instead.

DECISION: APPROVED
