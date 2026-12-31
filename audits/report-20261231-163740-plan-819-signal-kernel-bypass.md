# SIL 3 PLAN AUDIT REPORT — Issue #819 (kernel-task caller scope for proc-mgr SIGNAL/KILL verdict)

- Report: `audits/report-20261231-163740-plan-819-signal-kernel-bypass.md`
- Plan audited: `audits/plan-819-signal-kernel-bypass.md` (63 lines)
- Branch/worktree: `main` @ `d5fc37aef` (read-only audit; no source/test edits)
- Issue: #819 (`core_syscall: syscall_signal_sigreturn fails — SIGNAL on a bare kernel task returns GENERIC_FAIL`); DEV work-begun comment 8258211182 verified via GitHub MCP

## DECISION: APPROVED

Plan is evidence-backed, minimal (2 files: `ProcSvc::signal()`, `ProcSvc::kill()` guards in
`src/kernel/proc/proc_svc.cpp` + one spec sentence), preserves INV-PROC-11 deny-only for
user-task callers, mirrors the verified WAITPID kernel-task-bypass precedent, and has no
single-arch-only scope. Minor citation nit below is informational only and does not change
the implementation instructions.

## Findings (verified against current source on `main`)

### 1. INV-PROC-11-KS soundness and source verification — PASS
- `syscall_is_user_task()` at `src/kernel/syscall/syscall.cpp:99-102` (predicate `t->is_user_`;
  MP-1 doc comment at :96-98) — verified verbatim.
- `is_user_ = false` set in `TaskControlBlock::create` at `src/kernel/task/task.cpp:509` — verified.
- Waitpid precedent: `src/kernel/proc/proc_svc.cpp:245,251-263` — comment :255-257 states
  "Kernel-task callers bypass the verdict (proc-mgr owns only user processes)"; guard
  `syscall_is_user_task() && proc_verdict_denied(ask_proc_verdict(WAITPID,...))` at :258-262 — verified.
- KILL site: `ProcSvc::kill()` starts :685; bounds :689, SIG_NONE :693, `validate_id` :696-697,
  `find_task` :698-700, kernel-owned `self_fatal` :705-707, `if (!self_fatal)` :708, `#if CONFIG_PROC_MGR`
  :709, verdict :715-718, `#endif` :719, block close :720; delivery block :721+ — matches plan
  "lines 708-720" and "self_fatal :705-707".
- SIGNAL site: `ProcSvc::signal()` starts :760; `t = syscall_task()` :762; bound :766; fatal :768;
  SIG_NONE :771; handler cast :774; `#if CONFIG_PROC_MGR` :775; comment :776-777; verdict :778-781;
  `#endif` :782; `set_signal_handler` :783 — matches plan "lines 775-782" / "762-774 unchanged".
- `ProcSvc::sigreturn()` :787-815 unchanged (no RPC) — confirmed.
- `proc_mgr_proxy.cpp:181-224`: `proc_mgr_call()` returns `PROC_ERR_SELF_REFUSED` / `PROC_ERR_NO_SERVER`
  when PID==0 or not alive (:187-190) in caller context; bounded RPC (`send_sync_bounded_err`,
  :203-209); reply identity check :211-222 — matches plan I4 and baseline failure path.
- `nexios_config.h:2249-2255`: `CONFIG_PROC_MGR` = 1 under `CONFIG_DEBUG`, else 0; "no runtime `if`"
  comment :2246-2248 — matches plan I6.
- `docs/specs/microkernel-transition.md`: §8.8 begins :1043; deny-only INV-PROC-11 sentence :1066-1068;
  Q9 line :1462 ("never kernel tasks"); Stage D log row :1483 (includes `3982bf537` waitpid
  kernel-task bypass) — all verified. Commit `3982bf537` exists ("fix(proc): bypass waitpid verdict
  for kernel tasks (F11 D6)").
- KILL scope evidence: `test_signals.cpp:186-256 signal_kill_delivers` runs both SIGNAL (:201) and
  KILL (:238-240) from bare `TaskControlBlock::create` tasks (`is_user_==false`), receiver blocked on
  gate, `self_fatal` false (target != sender), so under ON + no PD the unconditional verdict fires
  `PROC_ERR_NO_SERVER` → `SYS_ERR_GENERIC_FAIL`. KILL scope change is justified: kernel tasks are
  ring-0, Q9 excludes kernel tasks from proc-mgr stop authority, PD is deny-only. No user-task path
  is skipped (I2 holds: user callers still consult the verdict unconditionally; OK verdict runs every
  kernel gate). No other `ask_proc_verdict(ProcMgrOp::KILL, ...)` site exists (only `proc_svc.cpp:716`;
  all verdict call sites: :130 FORK, :260 WAITPID, :587 EXEC, :716 KILL, :779 SIGNAL).

### 2. Non-changes, concurrency/resource claims — PASS
- FORK unconditional verdict confirmed (:122-133); early `!regs` return :124-125; tests
  `test_syscall.cpp:429-441` and `test_syscall_fuzz.cpp:244-247` pass `regs=nullptr` so unreached —
  follow-up flag is correct and explicit (no silent fork edit).
- EXEC already short-circuits non-user callers at :567-568 before verdict :586-589 — verified.
- `userspace/proc-mgr.c` allow-all with typed refusals for STOP/RESUME (:86-108) — matches plan;
  no change needed (deny-only).
- `syscall_is_user_task()` is already in scope in `proc_svc.cpp` — exact call sites at
  :245, :258, :287, :320, :352, :456, :474, :567 (grep-verified; plan's list matches exactly).
- `ProcSvc::handle_decision()` at :838-848 still serves SIGNAL/SIGRETURN/KILL; validator untouched — verified.
- No include changes, no new locks/atomics, one boolean field read; ResourceTracker delta 0 (field
  writes only: `set_signal_handler`, `pending_signals |=`) — sound.
- Test sanctity: plan forbids DEV edits under `src/kernel/test/`; test count drift is routed to QE — PASS.
- Footprint: `src/kernel/proc/proc_svc.cpp` = 1645 lines on HEAD; manifest line 337: 767 + 1150 = 1917
  ceiling — headroom 272; ~6-8 lines added stays under ceiling; no manifest edit expected — PASS.
- KILL/SIGNAL probe ordering preserved (bounds/fatal/SIG_NONE before guard): `test_syscall.cpp:1313-1328`
  (KILL(999999,1)→-1 at validate_id; KILL(999999,0)→0), `test_riscv64.cpp:728-742`, `test_syscall_fuzz.cpp:147-152`
  (invalid sig 99 fails at bound :689 → UINT64_MAX) — verified.

### 3. Test strategy — PASS (with minor baseline detail)
- `core_syscall` in `heavy` (`tools/test-policy.tsv:37-38`, `expect_timeout 250`); default arch_scope
  `any` (:22). `core_syscall` class defined `test_registry.cpp:1223`. `syscall_signal_sigreturn` defined
  `test_syscall.cpp:476-493`, fail line 488 (`g_ret != 0ULL`) matches DEV evidence; expected-count row
  `core_syscall = 89` (`test_expected_counts.hpp:315`) vs observed planned 91 is pre-existing test-only
  drift; `validate_class_count` only WARNs (`test_registry.cpp:1476-1483`), does not fail a class.
- `process_signals`: class row `test_registry.cpp:829` → `run_process_signals_group()` :451 →
  `register_signals_tests()` (`test_signals.cpp:287`), registers 8 tests including
  `signal_kill_delivers` (`test_signals.cpp:296`); expected count 8 (`test_expected_counts.hpp:90`).
  Also included only via `proc_elf` aggregate (`test_registry.cpp:1287`); not in `safe`
  (`test_registry.cpp:1133-1143`, includes `register_waitpid_tests` at :1139) — so selftest/safe do not
  cover the KILL leg: correct.
- `selftest` expected 151 (`test_expected_counts.hpp:25`) — verified.
- Release `core_syscall` leg exercises `CONFIG_PROC_MGR=0` (knob-OFF statement-identical) — correct.
- `proc_elf` debug run-for-record only, citing test-policy `:60-63` (F11 D6 proc_elf debug-only gate)
  and `src/kernel/test/proc-testhistory.txt` rows 2026-12-30 ×5 `STATUS: TIMEOUT` — verified. Not a #819 gate.
- Test-history row discipline, style (`validate_style.py --severity error --quiet` → Errors: 0),
  footprint (`check_footprint.py`) all specified.
- Minor (non-blocking) baseline imprecision: plan predicts `process_signals` baseline red at
  `test_signals.cpp:247` (KILL leg). Statically, under ON with no PD alive, the receiver's own
  SIGNAL at :201 also hits the unguarded verdict and would fail earlier at the `g_registered` assert
  (`test_signals.cpp:232`), before KILL runs. The plan already hedges ("record it and still keep step 2");
  the post-fix gate (8/8) is unaffected. No correction needed.

### 4. Retrieval dispositions — PASS
Plan header's dispositions (graphify query `"signal sigreturn syscall_signal_sigreturn SIGNAL kernel task"`,
obsidian_search_vault vault=jarvis query `"sigreturn"`, issue_read #819) match DEV's work-begun comment
8258211182 on GitHub verbatim (queries + used/ignored notes). No missing-retrieval defect.

### 5. Cross-arch parity and audit gates — PASS
- Shared `proc_svc.cpp`, no arch-conditional code; plan requires debug compile+link on x86_64, aarch64,
  riscv64 and documents the absence of arch-visible behavior (no stub/register/table change) — no
  `arch_aarch64`/`arch_riscv64` class required is consistent with the Cross-Arch Parity rule.
- Plan → plan audit → DEV on `main` → SIL 3 code audit (`audits/pending_patch.diff` → APPROVED) →
  report + DECISION comment on issue #819, board status via `tools/qe/project-board.sh set 819 Done`,
  owner closes issue — matches AGENTS.md pipeline.
- Single-arch-only scope: none.

## Non-blocking notes (for DEV/QE, optional)
1. Citation typo: plan says `signal_kill_delivers (test_registry.cpp:296)`; the actual
   `JARVIS_REGISTER_TEST(signal_kill_delivers)` is `test_signals.cpp:296`, reached via
   `register_signals_tests()` (`test_registry.cpp:51, :451`). `test_registry.cpp:296` is an
   `#if defined(CONFIG_ARCH_RISCV64)` line.
2. Baseline `process_signals` prediction: expect failure at `test_signals.cpp:232` (SIGNAL leg) rather
   than :247 if no proc-mgr PD is alive; treat either as the pre-fix red baseline.
3. `docs/specs/microkernel-transition.md` Stage D row is on line 1483 (verified); Q9 on 1462 (verified).

## Diff expectation reminder for CODE audit
Exact minimal change: one added conjunct `syscall_is_user_task() &&` per site inside the existing
`#if CONFIG_PROC_MGR` blocks at `proc_svc.cpp:778` and `:715`, comment text additions only; zero
reordering of lines 762-774 / 689-707; no test edits; no manifest edit; doc sentence added after
spec line 1065.
