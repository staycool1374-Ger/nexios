# SIL 3 CODE AUDIT — Issue #819 (INV-PROC-11-KS)

- **Date:** 2026-12-31 16:46:18
- **Auditor:** nexios-audit (read-only)
- **Branch / HEAD:** `main` @ `d5fc37aef`
- **Patch audited:** `audits/pending_patch.diff` (53 lines; 2 files)
- **Approved plan:** `audits/plan-819-signal-kernel-bypass.md`
- **Plan audit:** `audits/report-20261231-163740-plan-819-signal-kernel-bypass.md` — APPROVED
- **DEV work-begun:** issue #819 comment `8258211182`

## DECISION: APPROVED

---

## 1. Patch integrity (check 4) — PASS

- `git diff HEAD -- src/kernel/proc/proc_svc.cpp docs/specs/microkernel-transition.md`
  is **byte-identical** to `audits/pending_patch.diff` (`diff -u` rc=0; both 53 lines).
- `git diff HEAD --numstat` on the two files: `proc_svc.cpp` +10/−4, `microkernel-transition.md` +5/−1 —
  matches the stated fix summary; no extra hunks.
- No debug residue: only the two pre-existing `#if defined(CONFIG_DEBUG)` blocks at
  `proc_svc.cpp:53` and `:399`; no added prints/TODOs/globals/asserts.
- Diff expectation from plan audit satisfied: exactly one added conjunct
  `syscall_is_user_task() &&` per site inside the existing `#if CONFIG_PROC_MGR` blocks
  (`proc_svc.cpp:717` KILL, `:783` SIGNAL), comment-only text additions, zero reordering of the
  bounds/fatal/SIG_NONE checks, no test edits, no manifest edit, doc sentence added after
  spec line 1065.

## 2. Source verification (check 1) — PASS

- `syscall_is_user_task()` (`src/kernel/syscall/syscall.cpp:99-102`):
  `auto *t = syscall_task(); return t && t->is_user_;` — fail-closed on null current task,
  discriminates on `is_user_` (not PML4). Declared in `src/kernel/syscall/syscall_helpers.hpp:38`.
  Kernel tasks are created with `is_user_ = false` (`src/kernel/task/task.cpp:509`), user tasks
  set `is_user_ = true` (`task.cpp:1846`).
- All `ask_proc_verdict` / `proc_verdict_denied` sites (whole `src/`):
  - FORK `proc_svc.cpp:129-130` — unconditional (out of scope; unchanged; `fork()` early-returns
    on `!regs` at :124-125, and the only kernel-task FORK test, `test_syscall.cpp:429-441`, passes
    `nullptr` regs; no kernel-task FORK caller reaches the verdict).
  - WAITPID `:258-260` — already guarded `syscall_is_user_task() &&` (precedent, unchanged).
  - EXEC `:586-587` — preceded by non-user early reject at `:567-568` (kernel tasks never reach it).
  - KILL `:717-721` — now `if (syscall_is_user_task() && proc_verdict_denied(ask_proc_verdict(
    ProcMgrOp::KILL, ...)))` inside `if (!self_fatal) { #if CONFIG_PROC_MGR ... }`.
    Bounds (`sig >= MAX_SIGNAL_HANDLERS` :689), SIG_NONE (:693), `validate_id` (:696),
    `find_task` (:698), `self_fatal` (:705-707) all unchanged and remain before the conjunct.
  - SIGNAL `:783-787` — now `if (syscall_is_user_task() && proc_verdict_denied(ask_proc_verdict(
    ProcMgrOp::SIGNAL, sig, arg1, 0)))`. Bounds (:769), `signal_is_fatal` reject (:771-772),
    SIG_NONE (:774-775) unchanged; `t->set_signal_handler(sig, handler)` (:789) unchanged after.
- No remaining kernel-task-reachable fail-closed verdict on SIGNAL/KILL/WAITPID.
  (`ProcSvc::signal/kill` reachable only through `Syscall::sys_signal/sys_kill` →
  `syscall_handlers_process.cpp:67-75`; `run_syscall_task` kernel-task callers now bypass the RPC.)
- **INV-PROC-11 user-task deny-only intact:** for `syscall_is_user_task() == true` both sites still
  consult `ask_proc_verdict` and fail closed with `SYS_ERR_GENERIC_FAIL` on a deny verdict; an OK
  verdict never bypasses any mechanism gate. `#if CONFIG_PROC_MGR` gating unchanged, so
  `CONFIG_PROC_MGR=1` and `0` behave identically for kernel-task callers (doc claim verified).

## 3. Safety properties (check 2) — PASS

- Diff adds only a boolean conjunct in two existing `#if CONFIG_PROC_MGR` guards plus comments;
  no locks, IrqGuard, atomics, allocations, scheduler state, or ResourceTracker calls added.
  Behavior under `CONFIG_PROC_MGR=0` is byte-equivalent (guard compiles out).
- Cross-arch parity: `src/kernel/proc/proc_svc.cpp` is the single shared implementation (no
  arch-conditional code; `find src -name 'proc_svc*'` → one pair). Build artifacts post-date source:
  source mtime 2026-12-31 16:38:17; `build/meson-aarch64/src/kernel-debug.elf` 16:39:24,
  `build/meson-riscv64/src/kernel-debug.elf` 16:39:41, `build/meson-x86_64/src/kernel-debug.elf`
  16:44:35 — all three arch debug builds verified newer than the change. No arch-visible behavior
  change, so no `arch_aarch64`/`arch_riscv64` test class required (matches plan audit §5).
- Doc/code alignment: `docs/specs/microkernel-transition.md` §8.8 item 2 records INV-PROC-11-KS
  (#819): verdict gates user-process policy only; SIGNAL and non-self-fatal KILL bare-kernel-task
  callers bypass the RPC and run the unchanged mechanism, matching WAITPID, identical under
  `CONFIG_PROC_MGR=1` and `0`. Matches the code at `:717` / `:783` and `:258`.
  INV-PROC-11/12/13 statements are preserved (no weakening of user-task policy).

## 4. Test sanctity & gates (check 3) — PASS

- **Test sanctity:** `git status --porcelain -- src/kernel/test` shows only `*-testhistory.txt`
  changes/untracked files; zero edits to `src/kernel/test/*.cpp` / `*.hpp` / test config /
  `test_expected_counts` (`grep -v testhistory` returns nothing). Auto-appended testhistory rows
  are evidence only, not patch scope.
- **Evidence rows** (from testhistory files, consistent with the DEV summary):
  - `core-testhistory.txt`: `2026-12-31 16:27:50 core_syscall PASSED: 90 FAILED: 1` (baseline),
    `16:30:22 core_syscall PASSED: 90 FAILED: 1`, `16:40:06 core_syscall PASSED: 91 FAILED: 0`
    (debug post-fix), `16:44:31 core_syscall PASSED: 1 FAILED: 0` (release post-fix).
  - `process-testhistory.txt`: `16:36:06 process_signals PASSED: 7 FAILED: 1` (baseline),
    `16:40:18 process_signals PASSED: 8 FAILED: 0` (post-fix).
  - `selftest-testhistory.txt`: `16:45:05 selftest PASSED: 151 FAILED: 0`.
  - Baseline red assertion `test_syscall.cpp:488` (`JARVIS_ASSERT_EQ(0ULL, g_ret)`) and
    `test_signals.cpp:232` (`g_registered == 1`) verified in current (unchanged) test source;
    plan audit's non-blocking note that `process_signals` fails at :232 rather than :247 is
    consistent with the 7/8 baseline row.
- **Style gate:** `python3 tools/validate_style.py --severity error --quiet` → Files scanned 572,
  Errors 0, Warnings 0 (rc=0).
- **Footprint gate:** `python3 tools/meson/check_footprint.py` → OK: files=506 lines=151095
  canonical_cpp=155 (rc=0).
- **Retrieval dispositions:** issue #819 comment `8258211182` (retrieved via GitHub MCP
  `issue_read`, method `get_comments`) records both mandatory retrievals before first source read:
  `graphify query "signal sigreturn syscall_signal_sigreturn SIGNAL kernel task"`
  (used proc_svc.cpp/syscall.cpp/task.cpp node set + community 49) and
  `obsidian_search_vault(vault=jarvis, query="sigreturn")` (used `audits/plan-564*` / `audits/done/*`
  note re mechanism-only sigreturn / deny-only handler table). Plan header carries the same
  dispositions; plan audit §4 confirmed verbatim match.
  - *(Fence limitation: one `gh api .../comments/8258211182` shell call was denied; the comment was
    read through the GitHub MCP instead — no information gap.)*

## 5. Non-blocking observations (optional, no action required)

1. Doc line 1072 is 81 columns ("giving identical behaviour under ... The fork hold is") — the
   markdown file is outside the C++ style checker (0 violations); cosmetic only.
2. Worktree contains untracked stray evidence rows `src/kernel/test/signals-testhistory.txt`
   (`signals ... STATUS: NO_SUMMARY`, 2026-12-31 16:29:08) and `src/kernel/test/sdf-testhistory.txt`
   (2026-12-30) — auto-appended run artifacts, not part of the patch and not source/test edits.
3. `graphify-out/*` is dirty as expected after `graphify update .` (AGENTS graphify rule); not
   patch scope.
4. FORK verdict (`proc_svc.cpp:129`) remains unconditional and is intentionally deferred by the
   approved plan; no kernel-task FORK caller with non-null regs exists today. If one is added
   later it will hit the same fail-closed issue on debug builds without a proc-mgr PD.

---

**Verdict: APPROVED.** No blocking findings against plan, INV-PROC-11/11-KS, test sanctity,
style/footprint gates, or cross-arch parity. No `audits/rejected_patch.diff` produced.
