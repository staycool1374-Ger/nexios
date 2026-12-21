# PLAN AUDIT — #722 build-precision addendum (r1)

ARTIFACT: `audits/plan-722-build-precision.md` (r1, untracked)
AUDITED AGAINST: repo tree @ `main` HEAD `fbc348eaf` (base
`81c08d290` is an ancestor), `docs/specs/scheduler-invariant-remediation-722-718.md`
(r2 APPROVED), `audits/plan-722-consolidation.md` (r3 APPROVED),
`audits/plan-722.md` Step 4/Step 5 (source of the "depth-0 recheck" text).
READ-ONLY AUDIT: static tree/tool inspection; generator/reference outputs
compared in temp files; no repo edits, no QEMU run, no source edits.

## FINDINGS

- [S3] `audits/plan-722-build-precision.md:43-45` attributes the Step 4
  depth-0 recheck to the approved remediation plan
  (`docs/specs/scheduler-invariant-remediation-722-718.md`). That spec's
  Slice C (lines 200-216) says the dtor runs deferred hooks when
  `hooks_deferred_` is set and does **not** contain a depth-0 recheck or a
  "Step 4". The Step 4 text with
  `if (scheduler_lock_depth[...] == 0)` lives in `audits/plan-722.md:77`
  (whose audit report `report-20261219T120657Z-722-plan.md` was REJECTED
  and whose required change 5 offered "specify the depth recheck ... as a
  required code change"). The change is the right resolution, but the plan
  should cite the correct artifact/step (and, if the spec is meant to be the
  approved record, add one line to its Slice C text / `scheduler.md`
  INV-TERM-REL-1 row noting the depth-0 predicate).
- [S3] `plan:58` row 1 and `plan:100-102` risk: the normalized condition
  parser is not applied in `#elif` position (`strip_disabled_blocks` only
  calls `_eval_debug_condition` in the `#if` branch) and bare
  `#if CONFIG_DEBUG` is not matched by `_eval_debug_condition` (it remains
  legacy-dropped in both builds via `_is_config_disabled`). In the current
  tree this is safe: `grep '#elif.*CONFIG_DEBUG' src/kernel/test/*.cpp` is
  empty and bare `#if CONFIG_DEBUG` blocks (`test_debug_dump.cpp:256`,
  `test_exc_table.cpp:272`) already contain no registry entries in either
  build. Record these as residual parser limits so a future `#elif
  defined(CONFIG_DEBUG)` or bare `#if CONFIG_DEBUG` does not silently
  reintroduce the release undefined-symbol link failure.
- [S3] `plan:60,103-104` FP risk statement ("objdump emits comments after
  operands only"): on aarch64 GNU objdump `#` also introduces immediates
  (`mov x0, #1`, `ldr d0, [x0, #8]`). Splitting at the first `#` therefore
  strips the immediate operands, not only comments. Verified safe for the
  FP gate: FP/SIMD register names and mnemonics appear before the first `#`
  in AArch64 syntax, and the gate passes on the aarch64 release ELF. The
  plan's risk wording should still say "first `#` (comment on riscv64/x86_64,
  immediate prefix on aarch64)" instead of claiming comments only.
- [S3] `plan:62` row 5 lists four `src/kernel/test/*` files as a plan
  change. Those QE guards are already committed on main (`9e9b10e66`,
  `a6cf90cd3`, `fbc348eaf`) and are not part of `pending_patch.diff`.
  Mark row 5 explicitly as already-landed context and state the audited
  diff contains no `src/kernel/test/**` source edits (it does; test-history
  rows are modified in the worktree outside the submitted patch).
- [S3] `plan:6` says "Base: main @ 81c08d290 (plus landed #722 slices and
  QE tests)"; HEAD is `fbc348eaf`, five commits after `81c08d290`. State
  the review base as "diff vs `81c08d290`" and list the landed commits, so
  the base of the submitted patch is unambiguous.

No [S1]/[S2] findings. The plan accurately describes all four production
problems, the changes are local and bounded (no arm protocol, lock ordering,
snapshot/TCB layout, ResourceTracker, asm or config change), and the
verification plan covers debug parity, release link, scanner gate, style,
3-arch debug+release build/link, and FP gate.

## VERIFIED CLAIMS (no finding)

- Problem 1 / decision 1: re-ran the pre-change generator
  (`git show 81c08d290:tools/gen_test_registry.py`) vs the patched generator
  over the configured x86_64/aarch64/riscv64 test file lists. Debug output
  is byte-identical on all three arches (2148 / 1901 / 1878 tests).
  `--release` drops exactly the debug-only entries: x86_64 drops 5
  (`daemon_restore_clears_restart_claim`, `iopb_isr_serial_lock_free`,
  `iopb_lock_isr_owner_violation_detected`,
  `snapshot_restore_rejects_positional_context_cross_copy`,
  `snapshot_restore_requires_id_and_generation`), aarch64/riscv64 drop 3
  each; 0 added. Existing builddir headers match (`test_gen_registry.py`
  host parity passes on debug and release builddirs, all 3 arches).
  `src/meson.build` passes `--release` iff `get_option('buildtype') ==
  'release'`, matching the `CONFIG_DEBUG` add_project_arguments switch in
  root `meson.build:98-115`; release builddirs all report buildtype
  `release`.
- Problem 2 / decision 2: `tools/sched_lock_scan.py --gate --baseline
  audits/sched-lock-baseline-722.txt` = `0 new, 0 resolved, 112 baseline,
  112 current`; 39 scopes. Test-dir skip in both `build_index` and `scan`;
  `src/kernel/test` is the only directory named `test` under `src/kernel`.
- Problem 3 / decision 3: old gate fails riscv64 release on
  `_Z43test_fast_pop_clamped_matches_pop_selectionv @ffffffc080268af2`
  (inlined into header TU `task.hpp`, so the test-name fallback does not
  catch it); new gate passes on the riscv64, x86_64 and aarch64 release
  ELFs.
- Problem 4 / decision 4: depth-0 predicate is exactly the Step 4 shape
  (`hooks_deferred_ = false; if (depth == 0) { park; console; }`); comment
  updates in `scheduler.hpp`, `scheduler_switch.cpp` and the guard dtor are
  accurate for the release+publish contract (see code report for the IF=1
  abandonment wording note).
- Problem 5: QE test-only guards are landed commits on main, no production
  change; pending patch excludes them.
- Verification 4: `python3 tools/validate_style.py --quiet` → Errors: 0
  (rc 0).

## LIMITATIONS

- No QEMU test classes re-run (read-only audit); plan verification 6 test
  evidence not independently reproduced by the auditor.
- One direct objdump grep command was denied by the shell fence; FP evidence
  was obtained instead by running the old and new gates on the built ELFs.

DECISION: APPROVED
