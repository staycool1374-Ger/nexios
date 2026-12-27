# PLAN: #787 — picolibc-sysroot custom_target never creates its declared sysroot-stamp

Scope: build tooling only (DEV lane, branch main). Touches `packaging/meson.build`
and `tools/meson/run_checks.py`. No kernel source, no test files
(`tests/meson.build` stays untouched: run_target `picolibc` keeps working
unchanged). Cross-arch: the `picolibc-sysroot` custom_target is inside
`if arch == 'x86_64'`; aarch64/riscv64 builddirs have no such target, and the
`run_checks.py` CLI change is backward compatible on all arches (`picolibc`
without `--stamp` behaves exactly as before).

Retrieval artifacts:
- graphify query "picolibc sysroot custom_target sysroot-stamp run_checks.py
  picolibc build target": used — confirmed `run_checks.py picolibc() -> run()`
  call edge and the `ACTIONS` dispatch table; ignored unrelated scheduler nodes.
- build/meson-x86_64/build.ninja:383-385 (current generated edge): confirms the
  custom_target command runs with cwd = builddir root, so `@OUTPUT@` will
  expand to `packaging/sysroot-stamp`; run_checks.py is already an implicit dep.
- obsidian search_vault: 0 matches (vault has no picolibc/stamp-contract
  note), consistent with the issue #787 work-begun comment; source read
  authoritative. LEARNINGS #72 (specsdir confine, libm.a intentional) applies.

## AFFECTED FILES
- packaging/meson.build — `picolibc-sysroot` custom_target (lines 156-160):
  pass `'--stamp', '@OUTPUT@'` to the run_checks.py command and update the
  comment to document the fail-closed stamp contract (ninja skips the
  1119-step picolibc rebuild while the stamp exists; delete the stamp to force
  a rebuild). No other target changes; `depends : [sysroot_stamp]` consumers
  unchanged.
- tools/meson/run_checks.py — (a) `run()` flushes the RUN banner before
  spawning the child; (b) CLI parser accepts an optional `--stamp <path>`
  (picolibc only) with fail-closed validation; (c) `picolibc(arch, stamp_path)`
  removes any pre-existing stamp before building, writes the stamp ONLY after
  `tools/build-picolibc.sh` exits 0 (atomic tmp + os.replace), and returns 1
  on build failure with no stamp left behind; (d) docstring usage line updated.

## INVARIANTS & CONCURRENCY BOUNDARIES
- INV-787-1 (fail-closed stamp): the declared output
  `<builddir>/packaging/sysroot-stamp` is created ONLY after
  `sh tools/build-picolibc.sh` exits 0. Any failure (nonzero exit, missing
  `sh`, stamp-write error) returns nonzero from run_checks.py and leaves no
  stamp file in the builddir, so ninja retries the target next compile.
- INV-787-2 (no stale stamp on rebuild): when `--stamp` is given, any
  pre-existing stamp is unlinked BEFORE the build starts, so a failed rebuild
  cannot leave an old stamp that marks the target up-to-date.
- INV-787-3 (atomic stamp write): write to `<stamp>.tmp` in the stamp's
  directory then `os.replace()` to the declared output; a partially written
  stamp can never appear as the declared output.
- INV-787-4 (run_target parity): `run_checks.py picolibc` with NO `--stamp`
  behaves byte-for-byte as today (builds sysroot, writes no stamp, rc 0/1);
  `tests/meson.build:162` run_target unchanged. Same for all other actions
  (`check-config`, `test-policy-check`, `audit`, `user-rust-hello <arch>`):
  positional `[arch]` syntax preserved.
- INV-787-5 (banner ordering): `run()` emits `  RUN     <cmd>` with
  `flush=True` BEFORE `subprocess.run` inherits stdout, so the banner precedes
  child output even on a non-tty (piped) stdout.
- INV-787-6 (no source-tree writes): the stamp path comes from `@OUTPUT@`
  (cwd = builddir root); relative stamp paths resolve against the process cwd
  (builddir root for Meson custom targets). No VCS-tracked file is written; no
  artifact lands in the source tree.
- INV-787-7 (CLI validation, fail-closed): `--stamp` with missing/empty/dash-
  prefixed value, duplicate `--stamp`, unknown `-flag`, extra positional args,
  or `--stamp` on a non-`picolibc` action all exit rc 2 with usage text —
  never silently ignored.

## STEP-BY-STEP CHANGES
1. tools/meson/run_checks.py `run()`: change the banner print to
   `print("  %-7s %s" % ("RUN", " ".join(str(c) for c in cmd)), flush=True)`.
   Leave `subprocess.run(cmd, check=True, **kwargs)` unchanged.
2. tools/meson/run_checks.py module docstring: update usage to
   `python3 tools/meson/run_checks.py <name> [arch] [--stamp <path>]` and note
   `--stamp` is picolibc-only, resolved relative to the process cwd (Meson
   custom_target cwd = builddir root), and written only after a successful
   build.
3. tools/meson/run_checks.py `picolibc()`: change signature to
   `def picolibc(_arch, stamp_path=None):`. Keep the version-scrape and env
   construction unchanged. Insert, BEFORE the build:
   - if `stamp_path is not None`: resolve `stamp = Path(stamp_path)`; if not
     absolute, `stamp = Path.cwd() / stamp`; if `stamp.is_dir()`: print error
     to stderr and `return 1`. Inside try/except OSError, remove any
     pre-existing stamp (`stamp.unlink(missing_ok=True)`) and any leftover
     `<stamp>.tmp`; on OSError print stderr error and `return 1`.
   - Wrap the `run(["sh", str(REPO / "tools" / "build-picolibc.sh")], env=env,
     cwd=str(REPO))` call in `try/except (subprocess.CalledProcessError,
     OSError) as exc`: on exception print a one-line error to stderr naming
     the failure (append "sysroot-stamp NOT written" only when `stamp_path`
     is set) and `return 1`. Never touch the stamp on this path.
   - After `run()` succeeds, if `stamp_path is not None`: `stamp.parent.mkdir(
     parents=True, exist_ok=True)`; write `<stamp>.tmp` with a short text
     line (e.g. `"picolibc %s sysroot built\n" % version`); `os.replace(tmp,
     stamp)`. Catch `OSError` around mkdir/write/replace: best-effort
     `tmp.unlink(missing_ok=True)`, print stderr error, `return 1` (no stamp
     left). On success `return 0`.
4. tools/meson/run_checks.py `main()`: replace the `len(sys.argv) in (2, 3)`
   check with explicit parsing over `sys.argv[1:]`:
   - empty or `args[0] not in ACTIONS` -> usage rc 2 (usage text now includes
     `[--stamp <path>]`, still listing `sorted(ACTIONS)`).
   - scan `args[1:]`: `--stamp` requires a following token that is non-empty
     and does not start with `-`; duplicate `--stamp` -> usage rc 2; any
     other token starting with `-` -> usage rc 2; remaining bare tokens are
     positional arch (at most one; more -> usage rc 2); default arch
     `"x86_64"`.
   - if `stamp is not None` and name != `"picolibc"` -> usage rc 2 (fail
     closed, never silently ignore).
   - dispatch: `picolibc(arch, stamp)` when stamp given, else
     `ACTIONS[name](arch)`; return the handler's int.
5. packaging/meson.build `sysroot_stamp` custom_target (lines 156-160): change
   the command to
   `[py3, files('../tools/meson/run_checks.py'), 'picolibc', '--stamp', '@OUTPUT@']`
   (output `'sysroot-stamp'`, `build_by_default : false` unchanged; no input
   list added). Extend the surrounding comment: the stamp is written by
   run_checks.py only after a successful build (fail-closed), so ninja skips
   the picolibc rebuild once it exists; delete the stamp to force a rebuild.
6. Do NOT edit tests/meson.build (`run_target('picolibc', ...)` stays as is).
7. Run `graphify update .` after the edits (AST-only refresh).

## TEST STRATEGY
- New tests: none (test files not edited in this lane; QE owns test trees).
  Verification is by commands below plus the existing host suite.
- Existing suites to run: `meson test -C build/meson-x86_64 --suite host`
  (16 host tests incl. test_stage_paths, plus style) and
  `python3 tools/validate_style.py --quiet` -> Errors: 0 (style scanner only
  covers .c/.cpp/.h/.hpp/.S/.asm; no C/C++ files change).
- Verification commands (run from repo root):
  1. Reconfigure happens automatically on compile; if needed:
     `meson setup --reconfigure build/meson-x86_64`.
  2. Stamp creation + flush proof (redirected stdout forces non-tty buffering):
     `rm -f build/meson-x86_64/packaging/sysroot-stamp && meson compile -C
     build/meson-x86_64 picolibc-sysroot > /tmp/787-picolibc.log 2>&1;
     echo rc=$?; head -n 3 /tmp/787-picolibc.log` -> rc=0 and the `  RUN
     sh .../tools/build-picolibc.sh` banner precedes any picolibc output;
     `test -f build/meson-x86_64/packaging/sysroot-stamp` succeeds. (Never
     pipe meson directly to `head`: SIGPIPE aborts the child build.)
  3. No-rerun proof: `meson compile -C build/meson-x86_64` twice; on the
     second invocation the picolibc-sysroot command (1119 steps) is NOT run
     and output shows no `Generating packaging/picolibc-sysroot`.
  4. Fail-closed proof (no pre-existing stamp left, no repo edits): create a
     stale stamp (`touch build/meson-x86_64/packaging/sysroot-stamp`) then run
     `env PATH=/nonexistent /opt/homebrew/bin/python3
     tools/meson/run_checks.py picolibc --stamp
     /Users/arnold/jarvis/build/meson-x86_64/packaging/sysroot-stamp; echo $?`
     -> rc 1, stderr names the failure, and `test ! -e .../sysroot-stamp`
     passes (stale stamp unlinked before the failed build).
  5. CLI validation: `python3 tools/meson/run_checks.py picolibc --stamp`
     -> rc 2; `... picolibc --stamp ''` -> rc 2; `... picolibc --stamp -x`
     -> rc 2 (single-dash value rejected, no `-x` file created); `...
     picolibc --stamp a --stamp b` -> rc 2; `... check-config --stamp
     /tmp/x787` -> rc 2 and `test ! -e /tmp/x787`; `... picolibc p1 p2` ->
     rc 2; `... picolibc --bogus` -> rc 2.
  6. run_target parity: record `stat -f %m build/meson-x86_64/packaging/sysroot-stamp`
     (after step 2) then `meson compile -C build/meson-x86_64 picolibc` ->
     exit 0 and the stamp mtime is unchanged (run_target writes no stamp).
     Also `python3 tools/meson/run_checks.py check-config` -> rc 0 and
     `... test-policy-check` -> rc 0; `... audit` (no env) -> rc 2 unchanged.
  7. Cross-arch: `meson compile -C build/meson-aarch64` and `meson compile
     -C build/meson-riscv64` compile clean (no picolibc-sysroot target on
     those arches; run_checks.py parse unchanged for their targets); confirm
     `meson introspect build/meson-aarch64 --targets` still lists the
     `picolibc` run_target.
  8. Hygiene: `git status --porcelain` lists only packaging/meson.build,
     tools/meson/run_checks.py (and the untracked plan/audit artifacts); no
     stamp file is tracked; `bash scripts/healthcheck.sh` remains green.
  9. No QEMU class runs required (zero kernel/ELF changes); if a builddir is
     rebuilt, host suite + validate_style are the gates.

## SIL 3 / SAFETY RISKS
- [S2] Fail-closed stamp: a stamp must never certify a failed/incomplete
  picolibc build — mitigated by unlinking any stale stamp before the build,
  writing stamp only after build-picolibc.sh exits 0, atomic tmp+os.replace,
  and returning 1 on CalledProcessError/OSError. Verified by step 4.
- [S2] Stale-stamp false up-to-date: once created, the stamp is not
  invalidated when build-picolibc.sh, third_party tarball, or the version pin
  changes, and run_target `meson compile ... picolibc` does not refresh the
  stamp — documented in the packaging comment; force rebuild by deleting
  `<builddir>/packaging/sysroot-stamp`. (Adding input deps is a future
  hardening, out of scope here.)
- [S2] CLI regression breaking other run_checks consumers — mitigated by
  preserving the positional `[arch]` syntax and explicit dispatch; verified
  by step 5/6 across all five ACTIONS.
- [S2] Cross-arch drift: packaging block is x86_64-only; run_checks.py is
  shared — verified by aarch64/riscv64 builds and run_target introspect
  (step 7). No arch-equivalent custom target is required on aarch64/riscv64
  (picolibc sysroot is x86_64-only by existing design).
- [S3] Banner ordering change (`flush=True`) affects all actions' output
  ordering — benign; no tooling parses the RUN banner (grep confirmed only
  run_checks.py and unrelated verify-276.py emit "RUN").
- [S3] Relative `--stamp` path resolves against process cwd — Meson
  custom_target cwd is the builddir root (build.ninja:383), so the target
  resolves to `<builddir>/packaging/sysroot-stamp`; documented in the usage
  docstring to prevent future direct-invocation misuse.

## OPEN QUESTIONS
- none
