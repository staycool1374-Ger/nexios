# PLAN: aarch64 NEON FP state loss — enforce kernel FP-freedom (issue #661) — REVISION 3 (scan substrate: linked image, post-LTO truth)

## AFFECTED FILES
- `meson.build` — aa64 `arch_flags` gains `-mgeneral-regs-only` (x86 already has it; rv64 unchanged).
- `tools/meson/flag-manifest-aarch64.txt` — same flag (test_flag_parity gate).
- `compile_flags.txt`, `.clangd` — x86-only LSP configs with no aa64 block: NO EDIT (documented deviation; gates are the parity test + build, not LSP).
- `tools/meson/check_no_kernel_fp.py` — **new** tripwire: disassemble the LINKED kernel ELF once (post-LTO truth), attribute FP/SIMD hits to functions, addr2line TU attribution dropping test/libc/userspace/tools hits; symbol-scoped allowlist (aa64/rv64: fpu_save/fpu_restore/fpu_switch_area; x86_64: functions hosting an fxsave/fxrstor insn — arch::fxsave is header-inline by design); `--mode fail|warn`, `--elf`, `--arch`; fail-closed on absent objdump/addr2line, missing/unreadable ELF, empty disassembly, absent required primitive (aa64/rv64: fpu_save+fpu_restore symbols; x86: >=1 fxsave/fxrstor insn).
- `tools/meson/build.sh` — invoke post-link per-arch with that mode.
- `src/kernel/arch/aarch64/hal/fpu.cpp` + `fpu.hpp` — `noinline` decl+defn, delete stale `:29-31`, clobber contract. No instruction/offset change.
- `src/kernel/arch/riscv64/hal/fpu.cpp` + `fpu.hpp` — `noinline` decl+defn, comment only. No riscv flag.
- `docs/specs/fpu-context.md` §7 — enforced-invariant rewrite + notes + riscv pointer. Vault mirror etag-guarded.
- `prompts/LEARNINGS.md` — one entry post-audit.
- **No test-file edits.**

Rationale for the substrate change vs r2 (proven this cycle, blocks literal implementation): per-object objdump is vacuous on lto-on builds — every debug object is LTO-slim bytecode (`aarch64-elf-objdump` on the pre-flag debug `fpu.o` prints only the file-format header; `nm` says "plugin needed to handle lto object"). A per-object gate would exit-4 (or vacuous-pass) on every debug build. The linked image always disassembles (post-LTO) and additionally closes the inline-clone hiding place the r2 plan feared: an inlined primitive body is still attributed to its enclosing function and still fails unless allowlisted. Every r2 invariant is preserved (red→green demo, fail-closed inputs, per-arch disposition, no widening).

## INVARIANTS & CONCURRENCY BOUNDARIES
- **INV-FP-FREE:** no kernel image instruction outside save/restore touches v0-v31/FPCR/FPSR on aa64.
- **INV-FP-ABI:** no aa64 TU holds d8-d15 across a call (flag guarantee).
- **INV-GATE-LIVE:** trusted only after observed FAIL pre-flag + PASS post-flag; skipping gate = failure. Substrate is the linked image (post-LTO): inline clones cannot hide (they attribute to their enclosing function).
- **INV-AREA:** `[0,520)`, 528, reserved tail; static_assert pins. Not the defect.
- Concurrency: compile-time only. Save-before-restore single-CPU atomic (DAIF masked).
- ResourceTracker: zero new.

## STEP-BY-STEP CHANGES
1. **Conviction A (done, recorded):** aa64 debug pre-flag kernel+lib scan = 0 SIMD (fixed-method scan); aa64 release pre-flag = 116 non-test objects / ~2845 genuine SIMD insns (stp/str/movi q/v memset-memcpy expansion); linked release image = 856 functions with SIMD, FPCR/FPSR touched ONLY in fpu_save/fpu_restore (no inline clones, LTO-on debug ELF census identical); rv64 debug = 0 genuine FP (one header-line artifact). Pre-flag release ELF + hit lists + method manifest archived at /tmp/jarvis-661/ (red control for step 6). Conviction B: aa64 release task_fpu executes the empty TF_RELEASE subset (0/0, recorded verbatim — the positive control is the saturated release scan, not the run); rv64 debug task_fpu 8/8 GREEN pre-change (riscv premise: integer codegen emits no FP).
2. **`meson.build`:** aa64 append `-mgeneral-regs-only` + #661 comment. Leave cc_arch_flags.
3. **Manifest:** flag after `-fno-pie`. **compile_flags.txt / .clangd:** no edit (x86-only LSP configs, no aa64 block — gates unaffected).
4. **Checker (linked-ELF design):** disassemble linked kernel ELF once per arch; function attribution via `addr <sym>:` lines; addr2line batch TU attribution, dropping test/libc/userspace/tools TU hits; FP-form patterns per arch (aa64 v/q/d/s + f/insns + fpcr/fpsr with branch-line drop; x86 xmm/ymm/zmm + mxcsr + fxsave/fxrstor/xsave; rv64 f/d regs + f-insns); allow hits only in primitive symbols (aa64/rv64 fpu_save/fpu_restore/fpu_switch_area; x86 functions hosting fxsave/fxrstor, discovered dynamically); `--allow-object` extra TU substring (default empty). Fail-closed: absent objdump/addr2line (exit 2); missing ELF (3); empty disassembly (4); absent required primitive — aa64/rv64 fpu_save+fpu_restore symbols, x86 ≥1 fxsave/fxrstor insn (5). Red→green BEFORE wiring: standalone on archived pre-flag ELF (must FAIL matching Conviction A) + fresh post-flag ELF (must PASS); pre-flag PASS ⇒ stop, fix checker. Record both on #661. riscv disposition from step-1 (scan clean ⇒ `--mode fail` like aa64/x86 from landing; hits ⇒ warn + same-cycle follow-up + recorded). Wire into build.sh post-link per-arch.
5. **fpu comments + noinline (aa64+rv64):** delete fpu.hpp:29-31 → enforced statement; clobber contract; noinline decl+defn both pairs. No instruction/offset change.
6. **fpu-context.md §7 + vault mirror + LEARNINGS entry** (post-audit): enforced rewrite + integer-SIMD note + riscv pointer.
7. **Fallback (red after 1-6):** gdb_run.py probes; 3-attempt halt + escalate.
8. **Post-fix:** 3-arch link with gate in-line; standalone re-runs per post-flag image; pre-flag red still reproduces from archive. Then test matrix + history rows + evidence with both runs per arch + riscv disposition.

## TEST STRATEGY
- New tests: none in src/kernel/test/. Gate self-check = step-4 standalone runs.
- Existing: aa64 debug task_fpu (4/4→8/8, no LEAK); aa64 release task_fpu (record verbatim — empty TF_RELEASE subset); rv64 debug task_fpu 8/8 (already green pre-change); x86 debug task_fpu empty; aa64 arch_aarch64; aa64 scheduler_core; x86 fpu_invariants; test_flag_parity.py aa64; recommended aa64 selftest. One row per run.

## SIL 3 / SAFETY RISKS
- [S1] Silent EL0 FP corruption. Mitigation: flag + gate + oracle.
- [S1] AAPCS64 v8-v15 violation. Mitigation: flag + gate + contract.
- [S1] Vacuous gate (wrong forms; silent objdump; LTO-slim per-object blindness — PROVEN this cycle on the pre-flag debug fpu.o). Mitigation: linked-image substrate (always disassembles post-LTO); fail-closed inputs incl. addr2line; mandatory red/green demo; pre-flag PASS blocks wiring.
- [S2] riscv premise + no remediation. Mitigation: pre-wiring scan (clean ⇒ fail from landing); warn + same-cycle follow-up on fire.
- [S2] LTO-inline evasion. Mitigation: noinline both pairs; linked-image attribution (clones attribute to enclosing fn); census (none found); residual hit ⇒ halt, never widen.
- [S2] Whole-image codegen change. Mitigation: 3-arch link first; arch + sched + selftest; release re-run if cut-bound.
- [S2] Flag creep. Mitigation: no FP types; per-target fallback, never drop.
- [S2] Parity-gate breakage. Mitigation: same commit; matrix check.
- [S3] Move/inline evasion. Mitigation: fail-closed allowlist; hazard noted.
- [S3] Stale :29-31. Mitigation: deleted, enforced statement.
- [S3] Reserved tail. Mitigation: documented, unread.
- [S3] Spec drift. Mitigation: rewrite + LEARNINGS.

**Cross-arch parity:** x86_64 unaffected (gate only; dynamic fxsave-host allowlist, inline-by-design). riscv64 flag-unchanged; premise EVIDENCED (clean scan ⇒ fail from landing). Flag aa64-only; gate all three arches same cycle.

## RETRIEVAL
- (r1/r2 queries retained.) New evidence this cycle: pre-flag debug fpu.o LTO-slim proof (objdump header-only + nm plugin message) — forces the substrate change; Conviction A censuses (aa64 debug 0 / release 116-objs + 856-fns + FPCR/FPSR-only-in-primitives + no inline clones LTO-on and -off; rv64 debug 0 + 8/8 green); x86 inline hosts (clone/carve_fork/handle_interrupt_c — no standalone fxsave symbols); Conviction B release-0/0 verbatim (TF_RELEASE subset empty). Disposition: x86 inline-by-design documented; r2 verifier-clean items preserved.

## OPEN QUESTIONS
- none
