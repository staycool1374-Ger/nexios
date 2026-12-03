# PLAN: #627 aarch64 fork_marker_smoke hunt — station baseline, suspect ranking, bisect ladder (hunt only, no code)

## AFFECTED FILES

- `audits/plan-627.md` — the sole write of this cycle (this document). No kernel, test,
  build, ROADMAP, BUGS, or worktree/main edits; no commits.

### Suspect ranking (read-only targets; mechanism proximity to fork/exit/waitpid on aa64)

Observable being hunted: `arch_aarch64` 37/1, FAIL at `src/kernel/arch/aarch64/test_aarch64.cpp:192`
(`clean = TERMINATED && exit_code == 0` false) with `[LEAK:] PMM +45 / Tasks +1`.
Read of the fixture: `wait_for_termination_safe` (`src/kernel/test/test_sched_helpers.hpp:220-229`)
returns on TERMINATED **or** on magic-poison (freed TCB). A freed TCB cannot leave Tasks +1, so
the child/parent reached TERMINATED with a **non-zero exit code** while one task stayed unreaped.
`userspace/fork-marker.c:34-35` prints `WAITPID-FAILED` and `_exit(1)` on any waitpid mismatch, so
a red parent exiting 1 reproduces both the assert and the leak. The whole hunt is therefore aimed
at *which* runner of `sys_waitpid` fails, not at the scheduler core.

- **R1 — `CONFIG_PROC_MGR=1` WAITPID verdict denies the fork-marker parent.**
  `src/kernel/proc/proc_svc.cpp:216-220` (verdict gate: `syscall_is_user_task() &&
  proc_verdict_denied(ask_proc_verdict(WAITPID, …)) → SYS_ERR_GENERIC_FAIL`), `:223-227` (the
  in-tree comment names this exact failure: "returning -1 immediately … the fork-marker parent
  prints WAITPID-FAILED"), `src/kernel/proc/proc_mgr_proxy.cpp:200-204` (bounded RPC).
  Knob commit `70ee29440` (11-25 16:34) flipped `CONFIG_PROC_MGR`+CARVE_FORK to 1 on DEBUG.
  Mechanism: with the knob ON, the parent's waitpid asks the proc-mgr PD for a verdict before the
  kernel wait loop; the child was produced by the kernel ElfLoader/fork path, so the PD's
  ownership table can legitimately deny → `SYS_ERR_GENERIC_FAIL` → parent `_exit(1)`, child zombie
  never reaped → exactly PMM +45 / Tasks +1.
  **Why rank 1:** it is the only knob-flip in the window whose bleed applies to *this* test
  wholesale, and the 11-26 knob bisect flipped **CARVE_FORK only** — `PROC_MGR` was never an axis.

- **R2 — aa64 PAN makes the waitpid status store fail *silently*.**
  `src/kernel/proc/proc_svc.cpp:239-250` and `:271-281` (MP-4 status write via
  `safe_copy_to_user` for user callers; `SYS_ERR_GENERIC_FAIL` on false),
  `src/kernel/arch/aarch64/interrupt_controller.cpp:369-374` (recover-first: **any** fault while a
  guarded copy is live redirects ELR and returns, so a PAN fault becomes a plain `false`, not a
  crash), `src/kernel/arch/aarch64/hal/io_impl.hpp:126-170` (stac/clac ≡ PSTATE.PAN),
  `src/kernel/arch/aarch64/early_init.cpp:53-73` (pan_init + default-deny clac),
  `src/kernel/arch/aarch64/ap_entry.S:69-88` (#613, PAN armed on APs at 11-25 08:27).
  Mechanism: default-deny PAN + a recover hook that turns the permission fault into "copy failed"
  gives byte-identical symptoms to R1 (GENERIC_FAIL → WAITPID-FAILED → exit 1 → zombie leak) with
  **no ESR, no log**. Rank 2 because it is aa64-only, in-window, and invisible in the current logs.

- **R3 — F11 D2/D3/D6 predicate split (`syscall_is_user_task()`).**
  `e019cc467` (11-25 11:52, self-call guard + terminate-self bypass),
  `3982bf537` (11-25 17:37, bypass waitpid verdict for kernel tasks),
  `dad528ae9` (11-25 12:29, D4 parity oracle). Sites: `src/kernel/proc/proc_svc.cpp:203-205,
  216-221, 242-249, 275-280`, `src/kernel/syscall/syscall_handlers_process.cpp:55-57`,
  `src/kernel/syscall/syscall_handlers_misc.cpp:159-186`,
  `src/kernel/syscall/syscall_handlers_thread.cpp:208-225`.
  Mechanism: the same predicate selects (a) verdict-vs-bypass and (b) direct store vs
  `safe_copy_to_user`. One wrong classification sends the user parent down the kernel-task leg
  (direct store into a user VA under PAN → silent fault/deny) or forces a verdict on a caller that
  must bypass it. Both yield the red signature.

- **R4 — `#614` waitpid PID / zombie release on the EL0-fault death path**
  (`f0e0ae6ee`, **11-24 07:58**): `src/kernel/task/scheduler_integrity.cpp` (+~100 lines:
  `validate_trap_frame`/`trap_owner_trip` region, cf. `aarch64_el0_fault_handler`
  `interrupt_controller.cpp:380-403`), `src/kernel/task/scheduler_lifecycle.cpp:874+`
  (`note_termination_and_free`), `scheduler.hpp`, `syscall_handlers_{misc,thread}.cpp`.
  Mechanism: wrong/zero PID or a lost status on the death path → parent waitpid mismatch.
  **Time-critical:** it lands on 11-24 itself. If the 11-24 green ×3 was measured before 07:58Z,
  R4 becomes rank 1 and R1-R3 are re-ordered behind it. Step S1 fixes the baseline commit before
  any ranking is acted on.

- **R5 — `#623`/`#622` (`a35809bbf`, 11-26 07:44): stricter switch validator + keep-first EDF
  staging.** `src/kernel/task/scheduler_integrity.cpp:116-131` (non-idle RSP under-base arm) and
  `src/kernel/task/scheduler_queue.cpp:150, 577, 652` (`edf_resort` single-guard).
  Mechanism: parent and child are both `priority = 11` (`test_aarch64.cpp:155-156`), so keep-first
  staging decides which equal-prio task is picked; a rejected switch returns from
  `switch_to_task` (`scheduler_switch.cpp:386-390`) leaving the task un-dispatched.
  **Self-limiting:** that shape yields a TIMEOUT or `[SCHED] switch`/`report_corruption` lines, not
  a prompt clean FAIL — treat the run shape as the falsifier.

### Excluded by timestamp (recorded, not bisected)

The red was filed `2026-11-26T11:52:24Z` (issue #627 creation). Every commit at/after that cannot
be the *origin*: `7232148ea` (#516 death funnel, 12:04), `44bba28d6` (546-A IRQ contract, 15:11),
`eb1ece352` (546-B bounded spin/park/outermost, 16:37), `2bdc19672` (546-C TSC watchdog, 17:12),
`518af5b44` (546-D liveness, 18:26), `50d3940b3` (564 T1 doc, 18:53). They may be *aggravators* on
today's tip and are re-tested only after the origin is convicted (step S9); they are not ladder
rungs. Same for `7f28a9864` (harness OVMF preflight, 10:53 — harness-only, no kernel binary).

## INVARIANTS & CONCURRENCY BOUNDARIES

- **Hunt objective (binding):** identify the commit/mechanism that turned `arch_aarch64`
  `aarch64_fork_marker_smoke` from green (11-24, 38/38 ×3) to red (37/1), on a station verdict that
  is reproducible and binary-identified. **The fix is out of scope** — it gets its own
  plan→audit→implement cycle once convicted.
- **Scope in:** station baseline run, knob matrix, revert probes, git bisect, log forensics,
  issue evidence comments.
- **Scope out / non-goals:** no kernel, test, or build-file hunk; no `#644/#645/#655/#656` work; no
  `prompts/*` or ROADMAP/BUGS edits; no commits to `main`; no CONFIG_DEBUG_IPC_SCHED enable; no new
  test authoring (QE owns tests).
- **Tree purity:** `main` worktree stays byte-identical to `origin/main` except this artifact.
  Every build/run happens in a detached worktree on the station (and, only if the station is
  unavailable, locally). `git status --porcelain` on main must be empty (one line:
  `?? audits/plan-627.md` → committed by the parent lane, not the hunt) at hunt end.
- **Single-runner:** one QEMU per host at a time. Fixed-path harness state
  (`/tmp/jarvis-*`, serial/verdict files) and the GDB `:1234` stub are not namespaced; station and
  Mac runs never overlap. Worktree dirnames must be host-unique (prefix-trap: `jarvis` ⊂ `jarvis_*`).
- **Run hygiene:** never pipe a build/test through `head` (SIGPIPE kills the run); always `tee` to a
  hunt log; record `uptime`/`load average` inline before and after each rung; reap every QEMU
  (`pkill -f <unique-tag>` with trailing-delimiter guard) after each rung; never SIGKILL a live proof
  run; GDB may stop the guest only on a dedicated non-scored boot, never during a timed rung.
- **Identical-binary rule:** a rung is only evidence if the ISO/sha256 is recorded. Any green that
  contradicts an earlier red at the same sha256 is a flake (3× rerun) and is recorded as flake, not
  as exoneration.
- **Concurrency boundaries touched (read-only reasoning, no instrumentation in these scopes):**
  `proc_svc.cpp:330-346` is one IRQ-atomic publication unit (`arch::IrqGuard`) with
  `__atomic_thread_fence` pairing — never widen it, never nest a second guard inside it, never add
  a lock/alloc/log/IPC in it. The verdict RPC at `:216-218` runs **outside** that guard and returns
  with interrupts enabled (that is the documented #607 hazard) — an instrumented probe must sit
  *after* the RPC, not inside it. `safe_copy_to_user` runs inside the PAN/AC window
  (`io_impl.hpp:137-170`); a probe placed inside the guarded copy must not fault or take a lock.
  `switch_to_task` (`scheduler_switch.cpp:374-410`) runs IRQ-off under the scheduler lock; a
  validate failure returns with the lock released and the task un-dispatched — never treat a switch
  rejection as a termination.
- **Test-history discipline:** `qemu_test.py` appends a `<prefix>-testhistory.txt` row per run. Rows
  are written and then **discarded** in the hunt worktree between rungs (never committed; they are
  bisect artifacts), and the measured row text is transcribed into the hunt log + issue comment.
  Hand-editing rows is forbidden.
- **TEMP instrumentation budget:** at most one binary instrument per rung, only in the hunt worktree,
  each tagged `[TEMP-627]`, each reverted before the next rung; grep for `TEMP-627` must return 0
  across the whole tree at hunt end.

### Retrieval artifacts (audit check-7)

- graphify `query_graph` "fork marker test task dispatch termination aarch64" (depth 2) and
  "validate_switch deferred switch death funnel terminate" (depth 2) — **used**: located
  `Scheduler::note_termination_and_free` (`scheduler_lifecycle.cpp:874`), `validate_switch`
  (`scheduler_integrity.cpp:62`), `switch_to_task` (`scheduler_switch.cpp:374`),
  `carve_fork` (`proc_fork_carve.cpp:278`) and the `#516` death-funnel audit node.
- graphify `shortest_path` fork_marker_smoke → terminate: no path (graph does not carry the test
  fixture as a node) — **ignored**, replaced by direct reads of the test file.
- obsidian `obsidian_search_vault` (vault `jarvis`): "hunt" → 14 matches (**used**:
  `audits/plan-564-stall-hunt.md` run-shape/hard-stop precedents, `audits/plan-564-stageE.md`
  confirming `arch_aarch64` is knowingly red and #627 owns it); "627" → 10 matches (**used**:
  `plan-564-tails.md:61-63` records the prior CARVE_FORK-only knob bisect — the gap this plan
  closes); "pager delegation termination leak PMM Tasks" → 0 matches (no prior vault coverage of
  this signature family).
- Prior art read before ranking: issue #627 both comments (stash control, CARVE_FORK exoneration,
  ownership hand-off to the #614/#607 set).

## STEP-BY-STEP CHANGES

1. **S0 — Station header (no build).** On `ssh nexios-qe`: `bash scripts/healthcheck.sh` (halt on
   non-zero), then record into the hunt log `/tmp/jarvis-hunt-627-<YYYYMMDD-HHMMSS>.log`:
   `git rev-parse HEAD`, `git status --porcelain`, `git log -1 --format=%cI`, QEMU `--version`,
   `ls -l /dev/kvm`, `nproc`, `uname -a`, `uptime`, plus the same fields for the Mac. Also record
   `grep -n CONFIG_DEBUG_IPC_SCHED src/kernel/debug/ipc_sched_trace.hpp` (must be commented out).
2. **S1 — Pin the 11-24 green baseline commit (local, blocking).** `git log --follow -p --
   src/kernel/test/arch-testhistory.txt` (and the root `test-history.txt`) to recover the
   2026-11-24 `arch_aarch64 PASSED: 38 FAILED: 0` rows and the commit they landed in; that commit is
   **B**, the ladder base. Record B, its sha, and the row timestamps in the log. If no 11-24 green
   row exists in history, use the newest pre-11-26 row that is green, and record the substitution.
3. **S2 — Tip baseline rung (R0).** In a station worktree `git worktree add
   /tmp/jarvis627-R0 origin/main` → `python3 tools/meson/qemu_test.py --arch aarch64 --build debug
   --class arch_aarch64` tee'd + load-average bracketed. Record `sha256sum` of the built ISO.
   Decision: **red → continue to S3. green (1 run) → rerun the identical binary twice (3/3 green
   required) → go to S6 (station-green branch).**
4. **S3 — Knob matrix (no source change, rebuild-only), same worktree, one axis per rung.**
   (a) `-Dconfig_defs=-DCONFIG_PROC_MGR=0 -Dconfig_defs=-DCONFIG_PROC_MGR_CARVE_FORK=0`;
   (b) `PROC_MGR=1 / CARVE_FORK=0` (re-verifies the 11-26 evidence on station);
   (c) `PROC_MGR=0 / CARVE_FORK=1` (only if the config validator accepts it; skip otherwise, record
   why). Each rung: rebuild, `--class configuration_build` **once to prove the knob took effect**
   (grep the boot banner / `-dM` dump for the macro value), then `--class arch_aarch64` (1 run).
   Knob-liveness failure ⇒ discard that rung, never conclude from it.
   Decision: (a) green ⇒ **R1 convicted**, stop, S8. (b) red + (a) green ⇒ R1 convicted on the
   `PROC_MGR` axis alone. (a) red ⇒ R1's knob axis exonerated, continue.
5. **S4 — Revert probes on tip (mechanism-first, cheapest first).** Fresh worktree per probe at
   `origin/main`; `git revert --no-commit <sha>` for exactly one commit, rebuild, one
   `arch_aarch64` run, then `git revert --abort`/`git checkout -- .` before the next probe.
   Order: `70ee29440` (whole flip) → `3982bf537` → `e019cc467` → `f0e0ae6ee` → `a35809bbf` → (if
   probe 1 shows the PAN family) `c47f6383b`. One rung at a time; a green probe convicts and stops.
6. **S5 — Oldest-first `git bisect`**, only if S3 and S4 are inconclusive: worktree at tip,
   `git bisect start origin/main B`, `git bisect run /tmp/bisect-627.sh` where the script builds
   `--arch aarch64 --build debug`, runs `--class arch_aarch64` up to 3×, and exits 0 (green) /
   1 (≥2 of 3 red) / **125 (build failure or 0 runs — skip, never "bad")**. Discard testhistory
   edits between steps (`git checkout -- src/kernel/test/*-testhistory.txt test-history.txt`).
   Hard cap: 8 bisect steps, then stop and report the bracket.
7. **S6 — Station-green branch (divergence, not bisection).** If S2 is green 3/3: freeze bisection
   permanently for this cycle. Diff the environments (QEMU version+flags, `-cpu` model, SMP count,
   KVM vs TCG, clang/lld version, ISO sha256, boot config banner) between station and the Mac
   invocation that produced 37/1; then reproduce the Mac command verbatim on the station once (if
   that command is runnable there) and record both outcomes. Deliverable is a divergence table, not
   a suspect.
8. **S7 — Decisive capture discriminator (only if a red rung needs mechanism split).** One
   `[TEMP-627]` instrument in the hunt worktree only: dump `capbuf` (the fork-marker stdout capture)
   and the parent/child `state`/`exit_code`/`waiting_child_pid` right before
   `test_aarch64.cpp:192`. Read the marker: `CHILD-MARKER` present + `WAITPID-FAILED` ⇒ waitpid
   verdict/store (R1/R2/R3); `FORK-FAILED` ⇒ fork verdict; no `CHILD-MARKER` ⇒ child died at EL0
   (R4/PAN); `[SCHED] switch`/`report_corruption` in the same log ⇒ R5. Revert the instrument
   immediately after the run (`git checkout -- .`; `grep -rn TEMP-627` must be empty).
9. **S8 — Evidence + close-out of the hunt.** One consolidated issue comment (plus one immediate
   comment if a hard stop fires): station header, per-rung table (sha, knob, ISO sha256, runs,
   result, load, wall), the conviction or the bracket, the log path(s), and the explicit statement
   that no code was changed. If convicted, name the follow-up: a fix plan+audit cycle on the
   convicted mechanism (and re-test the post-11:52 commits listed as "excluded/aggravators").
10. **S9 — Rollback (always, even on success).** In main: `git status --porcelain` shows only
    `audits/plan-627.md`. On station: `git worktree remove --force` every `/tmp/jarvis627-*`
    worktree, `git bisect reset`, `pkill -f jarvis627` (tag-guarded), delete hunt ISO/build dirs,
    confirm `grep -rn TEMP-627 src/ tools/ | wc -l` = 0 in the hunt worktree before removal. Never
    `git stash` the hunt: `stash` is reserved for the parent lane's stash-control evidence and a
    forgotten stash entry is the classic "why did my tree change" trap.

## TEST STRATEGY

- **Class under test (only):** `arch_aarch64`, `python3 tools/meson/qemu_test.py --arch aarch64
  --build debug --class arch_aarch64`. No aggregate, no `all`, no `run_all_classes.sh` in this
  cycle (non-goal: no cross-class gate work).
- **New tests:** none — QE owns tests, and the hunt must not alter the failing fixture. The hunt's
  "test" is the rung matrix below; the only in-tree evidence produced is a log + issue comment.
- **Existing classes to run, by purpose:**
  - `arch_aarch64` — the verdict, every rung.
  - `configuration_build` — knob-liveness proof after every `-Dconfig_defs` change (a silently
    unapplied knob has already produced one false exoneration in this issue's history).
  - Nothing else this cycle; `process_lifecycle`/`ipc`/`selftest` belong to the fix cycle's gates.
- **Rung matrix (station, aa64 debug, one QEMU at a time):**

  | Rung | Tree | Config | Runs | Red/green rule | Cost |
  |---|---|---|---|---|---|
  | R0 | `origin/main` | shipped | 1, then 3 if green | red = 1 run; green needs 3/3 | 1 build |
  | R1a | tip | PROC_MGR=0, CARVE=0 | 1 (+3 if green) | green 3/3 = convicted | 1 build |
  | R1b | tip | PROC_MGR=1, CARVE=0 | 1 | red confirms 11-26 evidence | 1 build |
  | R1c | tip | PROC_MGR=0, CARVE=1 | 1 | optional, validator permitting | 1 build |
  | R2..R6 | tip + 1 revert | shipped | 1 per probe (+3 if green) | green 3/3 = convicted | 1 build/probe |
  | R7 | bisect midpoint | shipped | ≤3/step, ≤8 steps | 2/3 red = bad | ≤8 builds |

- **Falsifiers (each one redirects, it does not "explain away"):**
  - **F1 station-green-today** (S2 green 3/3): the regression is not in the tree — go to S6
    divergence; **stop bisecting**.
  - **F2 base-B red** (the pinned 11-24 green commit is red on station): the regression predates
    the window or is environmental. Record and **re-scope** (walk B backwards to the last green row,
    or declare environmental); do not keep bisecting inside the window.
  - **F3 knob does not take effect** (configuration_build contradicts the requested value): rung
    invalid, discard, do not conclude.
  - **F4 red run shows `[SCHED] switch` / `report_corruption` / TIMEOUT**: R1-R3 are the wrong
    family; R5's shape is confirmed — go straight to `a35809bbf`.
  - **F5 1-of-3 red**: flake (TCG wall dilation / host load). Record as flake with load; never
    convict on a single red, never exonerate on a single green.
  - **F6 every rung red including the pristine `origin/main` and the base**: environmental on the
    station (toolchain/QEMU/KVM) — hard stop, escalate with the header.
  - **F7 build failure at a bisect step**: `125` skip, never "bad".
- **Hard stops:** F1, F2, F6; 8 bisect steps; 3 consecutive inconclusive probes; any rung that
  would require editing production source (out of scope — stop and hand back to the fix cycle).

## SIL 3 / SAFETY RISKS

- [S1] **TEMP instrumentation leaking into `main` or the station checkout** — contaminates the next
  production diff and the next audit. Mitigation: instrumentation only in throwaway worktrees,
  `[TEMP-627]` tag, `grep -rn TEMP-627` = 0 gate, worktrees force-removed, `git status --porcelain`
  proof on main.
- [S1] **Conviction on a knob-flipped build that differs from the shipped configuration** — the fix
  cycle would chase a phantom. Mitigation: `configuration_build` knob-liveness run per knob rung,
  and every conviction re-confirmed once on the **shipped** configuration before it is posted.
- [S2] **Single-shot conviction from a flaky red** (TCG dilation, host load). Mitigation: ISO
  sha256 per rung, load bracketing, 3× identical-binary rule, 2/3 threshold in the bisect script.
- [S2] **Dirty-tree bisect** (testhistory rows auto-appended by every run) → wrong rung attribution
  or a bogus `skip`. Mitigation: discard rows between rungs, verify `git status --porcelain` empty
  before each `git bisect` step.
- [S2] **Station is the sole executor** — the verdict may be station-specific, and the plan must not
  silently convert it into a kernel-defect claim. Mitigation: S6 divergence branch is mandatory
  whenever the station is green; the issue comment states executor + environment for every rung.
- [S2] **Cross-lane interference on the shared station** — a second checkout's QEMU/debugcon/GDB
  `:1234` collides and produces false reds. Mitigation: single-runner invariant, host-unique
  worktree tags, trailing-delimiter-guarded reaping, `healthcheck.sh` first.
- [S3] **Reading freed TCBs in the discriminator probe** — `wait_for_termination_safe` can return on
  magic-poison; any probe must gate on `TaskControlBlock::is_valid(t)` before dereferencing.
  Mitigation: probe prints only after the `is_valid` check, mirroring `test_aarch64.cpp:185`.
- [S3] **Stray QEMUs after an aborted rung** burn ~25% CPU and masquerade as load on later rungs.
  Mitigation: reap after every rung, record `pgrep` count in the log.
- [S3] #627 is labelled *not* SIL 3; this hunt therefore produces **no** audit artifact. If the
  convicted mechanism turns out to sit in a SIL 3 path (e.g. `proc_svc` verdict, PAN uaccess), the
  fix cycle must be planned as SIL 3 and audited accordingly — flag that in the issue comment.

## OPEN QUESTIONS

- Does the station grant an exclusive single-runner window of ~3–4 hours, and may the hunt create
  detached worktrees under `/tmp/jarvis627-*` there? (Blocking for S2; everything else is
  self-service.)
- Is the 11-26 `CARVE_FORK=0` red (issue comment, 18:54Z) to be re-run as rung R1b, or accepted as
  station-equivalent evidence and skipped for cost? (Plan default: re-run once, it is one build.)
- If S1 cannot recover an 11-24 green row from test-history git history, should the ladder base be
  the newest green row whatever its date, or should the hunt stop and ask for the original 11-24
  run log? (Plan default: newest green row, substitution recorded.)
