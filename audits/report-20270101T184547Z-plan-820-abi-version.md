# AUDIT REPORT 20270101T184547Z

PLAN: `audits/plan-820-abi-version.md` (r1) — issue #820 "sys_abi_version returns
0x10000 while NEXIOS_ABI is 1.1 (0x10001) — #811 B1 ABI golden broken".
Lane: production (developer), branch `main` @ `ff1bd549b` (HEAD verified; issue
#820 OPEN with labels `bug`, `severity:S2` — matches the plan header).

FILES REVIEWED (static, read-only; no test/QEMU execution, per audit rules):
`audits/plan-820-abi-version.md`,
`src/kernel/syscall/syscall_handlers_misc.cpp`,
`src/kernel/syscall/syscall.hpp`, `src/libc/syscall.h`, `src/libc/crt0.S`,
`src/libc/gen/nexios_syscalls.{c,h}`, `userspace/stub-roundtrip.c`,
`src/kernel/test/{test_syscall.cpp,test_cap_tcb.cpp,test_mm_usermgr.cpp,test_elf_loader.cpp,test_expected_counts.hpp,test_registry.cpp}`,
`src/kernel/test/{core,capability,elf,mm,selftest,servers}-testhistory.txt`,
`tools/meson/{footprint-manifest.txt,check_footprint.py,qemu_test.py,build.sh,release-profile.tsv}`,
`tools/meson/tests/{test_footprint_gate.py,test_mem_mgr_wire_parity.py}`,
`tools/{check-config.py,test-policy.tsv,validate_style.py}`, `scripts/{wait_station.sh,healthcheck.sh,run_all_classes.sh}`,
`meson.options`, `.clang-format`, `docs/specs/syscall-abi-picolibc.md`,
`audits/plan-811-wp2-stage-bc.md`, `audits/qe-811-b1-handoff.md`,
`prompts/{PROMPT-audit.md,CODING_STYLE.md,STATE.md}`, `docs/build-system.md`.
Issue #820 body consulted via `gh issue view` (station counts/failure set).

## CLAIM-VERIFICATION (every plan citation re-checked against current source)

1. **Root-cause site — CONFIRMED.** `syscall_handlers_misc.cpp:595` is exactly
   `    return (static_cast<uint64_t>(1) << 16) | static_cast<uint64_t>(0);`;
   `:586` `/// @brief ABI version query (issue #70, ABI v1.0): returns`, `:587`
   `/// (NEXIOS_ABI_MAJOR << 16) | NEXIOS_ABI_MINOR, currently 0x10000.`;
   `:589-592` is the "duplicated because kernel TUs lack -I src/libc" note
   (corroborated by `test_syscall.cpp:1134-1136`). File is 598 lines.
2. **Libc specification side — CONFIRMED unchanged and correct.**
   `src/libc/syscall.h:431 NEXIOS_ABI_MAJOR 1`, `:432 NEXIOS_ABI_MINOR 1`,
   `:433 SYS_MAX 112`, `:434 SYS_UNTYPED_RETURN 111`, `:281 SYS_ABI_VERSION 84`.
3. **Kernel numbering/dispatch — CONFIRMED.** `syscall.hpp:127 ABI_VERSION = 84`,
   `:420` declaration, `:613` table slot `&Syscall::sys_abi_version`,
   `:154 UNTYPED_RETURN = 111`, `:155 MAX_SYSCALL = 112`, `:192 class Syscall`,
   `:242` FAST membership inside `k_syscall_fast[]` (`:232`) ->
   `SYSCALL_FAST_MASK` (`:254`). INV-820-4 holds: the handler constant cannot
   move `k_recorded_abi_surface_checksum` (`test_syscall.cpp:1195`
   `0xabf76eebd7bc90f5ULL`) because `abi_surface_checksum` folds only
   `static_cast<uint64_t>(SyscallNumber::…)` enum numbers (`:1144`ff).
4. **QE pins — CONFIRMED (all already at 0x10001).**
   `test_syscall.cpp:1109-1110` (`want 0x10001`), `:1240`
   (`g_abi_zero == k_abi_version_mirror`), `:1242` (`0x10001ULL`), `:1204-1207`
   mirror constants (`major 1 / minor 1`), `:1267-1278`
   `syscall_abi_version_macro_override_rejected` is a pseudocode harness ending
   in `JARVIS_TEST_PASS()` (plan's S3 note about the missing compile-time drift
   gate is accurate); `test_cap_tcb.cpp:2153-2155` call + `:2162` `0x10001ULL`
   (test `sys_tcb_surface_and_numbering`, registered `:2194` in
   `run_tcb_control_group`, `test_registry.cpp:461,1200,1252` = class
   `capability`); `test_mm_usermgr.cpp:723-725` call, `:733-734` `0x10001ULL`,
   `:779-780` registered `TF_RELEASE`; `userspace/stub-roundtrip.c:21`
   `PROBE_ABI_EXPECTED 0x10001`, `:25` comparison;
   `test_elf_loader.cpp:255-256` exit-code assertions of the ring-3 probe.
5. **crt0 contract, all three arches — CONFIRMED major-only.**
   Single file `src/libc/crt0.S`: x86_64 `:72-73` (`shr $16, %rax` /
   `cmp $1, %rax`), aarch64 `:174-175` (`lsr x0, x0, #16` / `cmp x0, #1`),
   riscv64 `:274-276` (`srli a0, a0, 16` / `li t0, 1` / `bne a0, t0, .Lfail`).
   §14 note quoted verbatim at `:69-71` ("0.x requires exact major match;
   additive minors keep running"). A MINOR 0->1 bump keeps every image launching.
6. **Producer/consumer surface — CONFIRMED single producer, no kernel consumer.**
   Repo-wide grep `NEXIOS_ABI` (excluding docs/audits/prompts): only the libc
   header defines it; the only non-test userspace reader is
   `userspace/stub-roundtrip.c:25` via generated stub
   `src/libc/gen/nexios_syscalls.c:522`. `0x10001 | NEXIOS_ABI | abi_version`
   over `tools/` and `scripts/` returns **0 matches** — no host gate pins the
   literal; `tools/meson/tests/test_footprint_gate.py` /
   `test_mem_mgr_wire_parity.py` carry no ABI-value pin.
7. **Footprint / manifest — CONFIRMED no drift owed.**
   `tools/meson/footprint-manifest.txt:392`
   `src/kernel/syscall/syscall_handlers_misc.cpp 605 0 605`; file 598 lines
   <= 605 (7 lines headroom). `check_footprint.py:44-45 ALLOWANCE_LINES = 9875`,
   `TOTAL_CEILING = 155606`; `:128-129 count_lines` counts `b"\n"` bytes (so
   comment lines count — the plan's line-neutral requirement is right);
   `:244 check_manifest_pins`; `:399-400 --root/--manifest`;
   legacy-identity regexes `ramfb_`/`fw_cfg_`/`local_resolve` exist
   (`:120,121,124`) and the edited line contains none. Host gates
   `tools/meson/tests/test_footprint_gate.py:205-207` pin 9225 / 9875 / 155606
   and `:210-213` re-run `load_manifest` + `check_manifest_pins`. A 3-line ->
   3-line rewrite keeps 598 and touches no manifest row.
8. **Expected counts and class/alias names — CONFIRMED against history rows.**
   `core_syscall` 89 PASSED / 2 FAILED -> 91/0 (`core-testhistory.txt`);
   `capability` 214/1 -> 215/0 (`capability-testhistory.txt`);
   `elf_loader` 28/1 -> 29/0 (`elf-testhistory.txt`); `mm_usermgr` 16/1
   (`mm-testhistory.txt`), expected row `{"mm_usermgr", 17, 17, 17}`
   (`test_expected_counts.hpp:342`); `selftest` 151/0 grid (`:25` row 151);
   `servers` 93/0 observed. `elf_loader` and `proc_elf` both map to
   `run_elf_loader_group` (`test_registry.cpp:819,1281`). Issue #820 body
   independently records the same set (12 legs, 687 passed / 11 failed, 4 red
   classes, `selftest` 151/151, `servers` 93/93 green), so "11 station
   failures / 4 red classes" is corroborated.
9. **Tooling invocations — CONFIRMED except one stale command (see [S3-1]).**
   `qemu_test.py:950-959` accepts exactly `--arch --build --class --builddir
   --dump-counts --history --no-history` (the plan's caveat 8 is right);
   `tools/meson/build.sh [builddir]` defaults to `build/meson-x86_64` and runs
   `tools/validate_style.py` first (Errors>0 fails); `python3
   tools/check-config.py` runs with defaults (`--nexios-config
   src/kernel/nexios_config.h`); `cross/x86_64-elf.txt`, `scripts/healthcheck.sh`,
   `scripts/run_all_classes.sh` exist; `config_defs` is a meson *array* option
   (`meson.options`), and `tools/check-config.py:340-345` requires
   `CONFIG_MEM_MGR_BOOTSTRAP=1` when `CONFIG_MEM_MGR_SRV=1` — plan leg 10 sets
   both. `scripts/wait_station.sh` defaults `MAX_WAIT=1800`,
   `POLL_INTERVAL=15`, greps `[P820](DONE|FAIL|END|COMPLETE)` in
   `/tmp/jarvis-meson-nexios/serial.log`, container arg 2 = `qe-station`
   (explicitly passed), exit 3 on TIMEOUT — matches plan:120-123.
10. **Predecessor cross-references — CONFIRMED.**
    `audits/plan-811-wp2-stage-bc.md:18,44,94,136,143,166,185,243,276` all
    exist; `:276` (Q-3) bumps only the libc macros; `:94` footprint row for
    `syscall_handlers_misc.cpp` (598/605, delta 30 -> 635) is composed-client
    dispatch, not the tracker immediate — the plan's omission story holds.
    `docs/specs/syscall-abi-picolibc.md:192` (`| Syscall ABI | 1.0 |`) and
    `:256` ("Kernel ABI v1.0") are stale and correctly declared out of scope.
    `audits/qe-811-b1-handoff.md:22` confirms QE already moved the test-side
    expectation to 0x10001 while the kernel handler stayed 0x10000.
11. **Safety classification — CONFIRMED S1-free.** One immediate constant behind
    a pure arg-independent query syscall: no allocation, no lock/IrqGuard, no
    IRQ-off window, no scheduler/ResourceTracker/TCB state, no user-pointer
    dereference; FAST classification unchanged (`syscall.hpp:242`). Critical
    checks 1-6, 9, 10 are unaffected (nothing dynamic, no critical section, no
    assertion masking, no PMM/BufferPool, no preprocessor branches, no failure
    path, no capability domain change).
12. **Retrieval artifacts (check 7) — PRESENT.** The plan carries graphify query
    + `shortest_path` negative result and two obsidian searches with one-line
    dispositions (plan:138-143); the cited #811-plan lines were re-verified
    above and match.
13. **Test sanctity & scope — CONFIRMED.** The only edit target is
    `src/kernel/syscall/syscall_handlers_misc.cpp`; no `src/kernel/test/**`,
    `userspace/stub-roundtrip.c`, `src/libc/syscall.h`, `crt0.S`, manifest or
    docs hunk is planned; no new test and no expected-count row change (the
    patch does not change any class's registered test count).
14. **Cross-arch parity — CONFIRMED adequate.** Arch-neutral C++ TU compiled
    into all three images, no arch file/asm/config knob touched -> no
    arch-equivalent stub and no follow-up issue owed. The 2x3 matrix is covered
    by the 6 `mm_usermgr` station legs (x86_64/aarch64/riscv64 x
    debug/release) — the only class with a `TF_RELEASE`-registered ABI pin —
    plus the ON-builddir leg and the three ABI golden classes; `selftest` /
    `servers` are regression legs. `tools/test-policy.tsv` imposes no
    `arch_scope`/`build_scope` restriction on these classes, so the leg set is
    policy-consistent. The full 2x3 `run_all_classes.sh` gate is correctly
    deferred to a release-version tag.

## FINDINGS

- [S3] `audits/plan-820-abi-version.md:90` — `make check-style  # Errors: 0`
  cannot execute: the frozen Make build was deleted in commit `94ecb5ef2`
  (`Makefile`, `mk/rules.mk`, parity scripts; no `Makefile`/`mk/` at the repo
  root) and `docs/build-system.md:3` records "Cutover complete: Meson is the
  only build system". The style gate itself is not lost — it is `python3
  tools/validate_style.py`, run automatically by the very next planned command
  `tools/meson/build.sh build/meson-x86_64` (plan:91), which fails on
  `Errors > 0`. Substitute the command (or drop the line) before executing.
- [S3] `audits/plan-820-abi-version.md:54-60` — the block is labelled
  "ROOT CAUSE (EXACT)" but is not verbatim: the real signature wraps across
  `syscall_handlers_misc.cpp:593-594` (80-col limit) and line 595 has no
  trailing `// 0x10000` comment. The edit targets stated at plan:25-27
  (`:586`, `:587`, `:595`) are all correct, so the implementation is unmoved.
- [S3] `audits/plan-820-abi-version.md:25` — "72 columns" is off by one; the
  replacement line
  `    return (static_cast<uint64_t>(1) << 16) | static_cast<uint64_t>(1);`
  is 71 columns (still <= `ColumnLimit: 80`, `.clang-format:5`, so the
  clang-format-stable claim holds). plan:27's 77-column claim is exact; the
  proposed comments end with a period and contain no forbidden legacy token.
- [S3] `audits/plan-820-abi-version.md:130` — the parenthetical understates
  `elf_loader`: it is expected `(29, 29, 29)` on all three arches
  (`test_expected_counts.hpp:88`), unlike `core_syscall` `(89, 0, 0)` (`:315`)
  and `capability` (`:318`). Adding debug `elf_loader` legs for aarch64 and
  riscv64 would harden the ring-3 probe parity evidence cheaply; not required
  by the issue's ask and not blocking.
- [S3] `audits/plan-820-abi-version.md:84-96` — the verification list omits
  `graphify update .`, which the AGENTS.md graphify rule requires after
  modifying code (the plan's own staleness note at :143 implies it). Add it as
  the final local step.
- [S3] Pre-existing count drift, informational only (NOT introduced by #820,
  not to be fixed here): `test_expected_counts.hpp` rows `core_syscall 89`
  (`:315`) vs 91 tests observable in history, `capability 217` (`:318`) vs 215
  observed, `servers 92` (`:328`) vs 93 observed. `validate_class_count`
  (`test_expected_counts.hpp:369-381`) only emits a `[TCOUNT] MISMATCH` WARN +
  dmesg entry, so runs still pass; those warnings must not be read as #820
  regressions. The plan's "no expected-count row change" is correct (the patch
  changes no registered-test count).

## LIMITATIONS

- Station container logs on `nexios-qe` were not inspected (out of the auditor's
  read-only local scope and the audit rules forbid running QEMU); the failure
  set and count deltas were cross-checked against the in-repo
  `*-testhistory.txt` rows and the issue #820 body, which agree.
- No command was denied; no permission gap blocked verification.

## ASSESSMENT

The plan is minimal, complete and safe: one arch-neutral TU, three line-neutral
edits (one immediate constant `0 -> 1` plus the paired DOC lines that made #820
a code+comment drift pair), correct libc side left untouched, correct pins
identified, no test/manifest/doc side effects, verified cross-arch parity path,
2x3 + ON + ABI golden + regression leg coverage matching the issue's ask, and
retrieval artifacts with dispositions. All findings are S3 (notes), none touch
the correctness, safety or verification adequacy of the change. Approved for
implementation; the developer should substitute the dead `make check-style`
command with `python3 tools/validate_style.py` (already implied by
`tools/meson/build.sh`) and add `graphify update .` after the edit.

DECISION: APPROVED
