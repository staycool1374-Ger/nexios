# AUDIT REPORT 20270101T185044Z
PATCH: audits/pending_patch.diff
FILES: src/kernel/syscall/syscall_handlers_misc.cpp

## FINDINGS
- [S3] src/libc/crt0.S:70,173,273 — comment cites `syscall.h:304` for the ABI macros, which now live at `src/libc/syscall.h:431-432`.
  WHY: pre-existing comment-only line-reference drift untouched by this patch; the three crt0 major-only comparators (`shr $16` / `lsr x0,#16` / `srli a0,t0,16` compared to 1) are unaffected by the 1.0→1.1 minor bump.

## VERIFICATION
- Patch integrity: `sha256(audits/pending_patch.diff)` == `sha256(git diff HEAD -- src/kernel/syscall/syscall_handlers_misc.cpp)` (9d018714…fade32f3a), 24 lines, `git apply --check --reverse` clean, single production file touched, line-neutral (two hunks 8→8 and 7→7, net 0), `git diff --check` whitespace-clean.
- Single-producer contract: only production producer is `Syscall::sys_abi_version` (syscall_handlers_misc.cpp:595, table slot 84, syscall.hpp:613); return value `0x10001` matches `NEXIOS_ABI_MAJOR 1` / `NEXIOS_ABI_MINOR 1` at src/libc/syscall.h:431-432. Binding anti-drift test present at src/kernel/test/test_syscall.cpp:1212-1242 asserting 0x10001 and zero-arg/`0xDEADBEEF` invariance.
- crt0 cross-arch parity: major-half-only checks on x86_64 (line 70), aarch64 (line 173), riscv64 (line 273); minor bump is semantically inert; no arch-specific assumption on the minor bits; handler is arch-neutral C++ with no conditional compilation.
- No test-tree drift: `git diff HEAD -- src/kernel/test ':!*testhistory*'` empty; no test/manifest edits in patch. Testhistory rows appended (mandated): capability 215/0, core_syscall 91/0, elf_loader 29/0, mm_usermgr 17/0 (debug+release), selftest 151/0, servers 93/0 — matching the submission evidence; earlier same-day rows show the pre-bump mismatch failures.
- No footprint drift: tools/meson/footprint-manifest.txt unchanged; change line-neutral so ceiling row (605) untouched; local check_footprint.py reported OK (509 files / 151620 lines).
- No debug residue: diff contains only DOC comment lines and the return literal; no printf/dmesg/klog/TODO/asserts.
- No new invariant violation: handler remains lock-free, read-only, constant-return, arg-ignoring, uint64-returning; slot-84 dispatch and fail-closed table untouched. Scope matches approved plan (no non-goal files touched). Retrieval artifacts satisfied via the green plan audit (report-20270101T184547Z-plan-820-abi-version.md).

DECISION: APPROVED
