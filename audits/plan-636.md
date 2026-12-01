# PLAN: #636 residual — verify landed migration, close out, harden the `admission_path` gate

**Verified baseline:** local `main` = `64d1accfd`; migration commit `383770c59` ("feat(sched): enforce admission on legacy void add_task callers (#636)") is in the tree with both audit artifacts present (`audits/report-20261129T082301Z-636-plan.md`, `audits/report-20261129T082937Z-636-code.md`) and `audits/plan-636-add-task-admission.md` as the consumed plan. **No production void `add_task` caller exists.** Residual dev-lane work = the two gate-hardening defects below; everything else is closure evidence.

## AFFECTED FILES

- `tools/validate_style.py` — `AdmissionPathChecker` (L1157-1189): add cross-line block-comment state + `&Scheduler::add_task` (address-of alias) detection. Only file edited in this plan.
- `src/kernel/task/scheduler.hpp` :140-160, `src/kernel/task/scheduler_registry.cpp` :672-722, :866-910 — **read-only precedents**, verified consistent (fixtures-only contract documented, void body retains advisory LUB warn, `add_task_err` denies before any mutation). No edit.
- `docs/specs/deadline.md` :129-138 (I-8) — verified already states "void `add_task()` is fixtures-only … enforced by the `admission_path` style gate". No edit.
- Explicitly **not** affected: `src/services/shell.cpp`, `src/kernel/{elf,irq_thread.cpp,kernel.cpp,task/taskdefs.cpp,task/scheduler_watchdog.cpp,daemon/daemon_mgr.cpp}` — all already on `add_task_err`; and the whole test tree (QE-owned, read-only).
- Artifacts (not source): `audits/plan-636.md` (this plan), closure comment on issue #636.

## INVARIANTS & CONCURRENCY BOUNDARIES

- **INV-ADM-1 (holds today):** every production publication of a *runnable* task goes through `Scheduler::add_task_err`; `void add_task` is confined to the test tree + `src/lib/test.cpp` fixture helper, statically enforced at `error` severity.
- **INV-MK-2 / INV-MK-3 / §7.4 WCET gate:** admission (WCET validity + partitioned Liu-Leyland) is no longer bypassable by any production path. `admission_check_cpu_locked` is reached from every publication; `enqueue_ready` production callers (`sync/*`, `ipc.cpp:1896`, `posix_time.cpp:573`, driver resume paths, `syscall_handlers_irq.cpp:291`) are **wake/resume of already-admitted tasks**, not create-time — **no admission is added to BLOCKED→READY paths** (issue #20 semantics preserved: admission is create-time only).
- **Deny = zero side effects** (`scheduler_registry.cpp:871-895`): `TABLE_FULL`, `DUPLICATE_ID`, `WCET_INVALID`, `ADMISSION_DENIED` all return *before* `all_tasks_.append` / `deadline_list_.insert` / `id_table_insert` / `rq_for().detach` / `enqueue_ready`. Caller keeps ownership of the never-published TCB.
- **Teardown pairing:** kernel TCB → `TaskControlBlock::destroy`; loader-owned TCB → `ElfLoader::destroy_completed_tcb` (+ `abandon_retention` where a take occurred). `cleanup()`+`delete` on a never-added TCB is forbidden.
- **No pre-admission commitment** at every migrated site: `loader_tcb_` (`elf_loader.cpp:126`), `instances_[count_]`/`count_++` (`irq_thread.cpp:82-92`), `s_monitor_task_` + `s_scan_requested_` clear (`scheduler_watchdog.cpp:201-202`), `entries_[i].pid`/`restart_count`/hooks/regrant (`daemon_mgr.cpp:341-356`, :480-493), `set_shell_task` + INIT+17 (`kernel.cpp:715-730`), `set_pid_fn`/`is_shell`/`sdf` (`taskdefs.cpp:936-949`), `note_launched` (`shell.cpp:3216`).
- **Lock ordering unchanged:** `add_task_err` `ENSURE(scheduler_lock_depth_own() == 0)` then takes `SchedulerLockGuard` itself (:868-870); every call site stays outside `SchedulerLockGuard`/`IrqGuard`. `scheduler_watchdog.cpp:203` takes the guard *after* the verdict — matches the pre-existing `flush_zombies`/`reap_orphans` tick-tail precedent. **This plan adds no lock, no IRQ-off window, no allocation.**
- **Gate-tool invariants (the actual change):** `_void_call` must keep matching *real* calls only; comment masking must never mask live code (false negative = silent INV-ADM-1 regression); allowlist stays `{scheduler.hpp, scheduler_registry.cpp, src/lib/test.cpp}` + `test_*` basenames.
- Cross-arch: tooling + zero kernel-source change ⇒ arch-neutral by construction; asserted with the 3-arch build matrix, not per-arch code.
- **Retrieval disposition:** graphify `query_graph("add_task admission enforcement void callers scheduler")` USED — 313-node subgraph (Scheduler/add_task/add_task_err/enqueue_ready/ReadyQueueManager/DeadlineList; publication graph confirms enqueue_ready production callers are wake paths); node `add_task [scheduler.hpp L130]` USED for declaration location. Vault search `"add_task admission fixtures-only"` — no vault note beyond in-repo docs/specs (deadline.md I-8 authoritative in-tree), ignored; files read as current text over graph lag (scheduler.hpp, scheduler_registry.cpp, elf_loader.cpp, irq_thread.cpp, kernel.cpp, taskdefs.cpp, scheduler_watchdog.cpp, daemon_mgr.cpp, shell.cpp, validate_style.py, docs/specs/deadline.md + microkernel-transition.md, audits/plan-636-add-task-admission.md).

## STEP-BY-STEP CHANGES

**Verified disposition table (evidence: current tree, 2026-12-01). No site needs migration or exemption.**

| # | Site (current line) | Shape now | Disposition |
|---|---|---|---|
| 1 | `kernel/elf/elf_loader.cpp:119` `ensure_task` | `add_task_err`; deny → `TaskControlBlock::destroy`, `loader_tcb_` untouched, retry on next call (126) | MIGRATED — no exemption |
| 2 | `kernel/irq_thread.cpp:74` `create` | `add_task_err` **before** `instances_[count_]` commit; deny → log + destroy + `return false` (82-92) | MIGRATED — no exemption (period 0 ⇒ only table-full/dup-id) |
| 3 | `services/shell.cpp:2775` `cmd_run` background | `add_task_err`; deny → destroy + `shell_error("run","admission denied (retry after reap)")` | MIGRATED — no exemption (period 100 ⇒ LUB denial reachable, user-visible) |
| 4 | `services/shell.cpp:3028` `ensure_debugd` | `add_task_err` after `set_edf_exempt`; deny → `destroy_completed_tcb` + `LOAD_FAILED` | MIGRATED — no exemption |
| 5 | `kernel/kernel.cpp:438-451` init rc-ELF loop | `add_task_err` before activation; deny → `destroy_completed_tcb` + warn + INIT+9 dmesg + `continue` | MIGRATED — no exemption |
| 6 | `kernel/kernel.cpp:712-741` shell spawn | verdict hoisted; deny → destroy + warn + INIT+12 dmesg (reuses creation-failure branch) | MIGRATED — no exemption |
| 7 | `kernel/task/taskdefs.cpp:923` `reboot_from_table` | `add_task_err`; deny → warn + INIT+14 + destroy + `continue` **before** `is_shell`/`set_pid_fn`/`register_daemon*` | MIGRATED — fail-closed row skip, unreachable with shipped table |
| 8 | `kernel/task/scheduler_watchdog.cpp:194` `ensure_monitor` | `add_task_err`; deny → destroy + `return` (retry preserved) | MIGRATED — no exemption |
| 9 | `kernel/daemon/daemon_mgr.cpp:332` `restart_stale_daemons` | `add_task_err` after `set_edf_exempt`; deny → `RestartOutcome::ADMISSION_DENIED`, no pid/count bump | MIGRATED — no exemption |
| 10 | `kernel/daemon/daemon_mgr.cpp:472` `ensure_running` | same shape; deny → destroy + `return` | MIGRATED — no exemption |
| 11 | `kernel/syscall/syscall_handlers_thread.cpp:145` | `add_task_err` in `if` | MIGRATED (pre-existing) |
| 12 | `src/lib/test.cpp:173` fixture helper | `void add_task` | EXEMPT — allowlisted test helper (documented at `scheduler.hpp:140-145`) |
| 13 | `scheduler.hpp:147` decl, `scheduler_registry.cpp:672` def | `void add_task` | EXEMPT — declaration/definition; body advisory warn retained for fixtures |

1. **`tools/validate_style.py` — `AdmissionPathChecker`: cross-line block-comment masking.** Replace the per-line `GlobalStateApiChecker._strip_comment` use in `check_file` with a local stateful scanner: add `@staticmethod _mask_state(line: str, in_block: bool) -> tuple[str, bool]` that (a) when `in_block`, discards everything up to and including `*/` and continues, (b) otherwise mirrors the existing scanner's char loop (`in_str`, `//` break, `/*` → depth), and (c) reports `in_block = depth > 0` at end of line. Iterate all lines carrying the flag; match `_void_call` only against the returned masked text. Rationale (verified defect): today a `/* … */` continuation line such as ` * Scheduler::add_task(*t);` is **not** stripped (the scanner is per-line and never sees the opener), so a doc block turns into a hard `error`; conversely behaviour for real calls is unchanged.
2. **Same checker — address-of/alias false negative.** Add `_alias_ref = re.compile(r"&\s*(?:[A-Za-z_]\w*\s*::\s*)*add_task\b")` (the `\b` after `task` excludes `add_task_err`, `add_task_named` because `_` is a word char) and test it in the same loop; emit a distinct message ("address-of `&Scheduler::add_task` bypasses the admission_path gate (#636) — use `add_task_err`"). Do not broaden `_void_call`.
3. **Keep `ALLOW` and the `test_` basename skip byte-identical** (do not narrow to line scope in this cycle — see S3-3 in the consumed plan).
4. **Style gate must report `Errors: 0`** after the edit and exit 0.
5. **Bite proofs** (each: create `src/services/_admission_bite.cpp`, run `python3 tools/validate_style.py --severity error`, delete the file — session-created scratch, removal pre-authorized by standing temp-file rule):
   - (a) `Scheduler::add_task(*t);` in function body → exactly 1 violation, exit 1.
   - (b) `/*` + continuation line ` * Scheduler::add_task(*t);` + `*/` → **0** violations (proves step 1; red today).
   - (c) `void (*p)(kernel::TaskControlBlock &) = &Scheduler::add_task;` → exactly 1 violation (proves step 2).
   - (d) negative control `Scheduler::add_task_err(*t);` → 0 violations.
6. **Closure evidence on #636** (comment, no code): baseline `64d1accfd`, landed commit `383770c59`, both audit report paths, the disposition table above, the statement *"no per-call-site exemption was required — the issue's exemption branch is moot"*, and the gate result. **Do not close the issue** (QE matrix/testbed merge outstanding).
7. **`graphify update .`** after the edit (tooling-only change).

## TEST STRATEGY

- **New tests:** none in the kernel test tree (QE-owned). The gate is verified by the four host-side bite proofs in step 5 — (a) and (c) positive, (b)/(d) negative controls; (b) is the regression that motivates the change and must go from *fires* (today) to *silent*.
- **Existing classes to run** (`python3 tools/meson/qemu_test.py --arch x86_64 --build debug --class <c>`, one at a time, one `test_history` row each):
  - `sched_admission` (11) — admission deny paths + gate.
  - `sched_admission_verify` (7) — Liu-Leyland/partitioned gate math (INV-MK-2).
  - `scheduler_core` (43), `scheduler_sporadic` (25), `task_init` (5).
  - `elf_loader` (29), `process_elf` (9) — sites 1/4/5 refuse-shape.
  - `watchdog_daemon` (5) — site 8 post-verdict assignment.
  - `irq_early_std` (7) — site 2.
  - `shell_commands` (34), `shell_interaction` (29) — sites 3/6 denial UX.
  - `servers_daemon_restart` (11) — sites 9/10.
  - `selftest` → then `all` debug aggregate; `all` release.
- **Cross-arch:** x86_64/aarch64/riscv64 × debug/release builds green (tooling-only, churn guard); `git diff --stat` must show only `tools/validate_style.py`.
- **Gate:** style Errors 0; build green.

## SIL 3 / SAFETY RISKS

- [S1] **Advisory publication pathway** (over-budget task admitted with only a warn) would breach INV-MK-2/INV-MK-3 and §7.4 WCET gate. — **Already closed** by `383770c59`; residual risk is regression, mitigated by the `error`-severity static gate proven by bite proof (a).
- [S1] **Over-broad gate = release denial.** A false positive makes the style gate exit 1, blocking the build gate. — Mitigation: `_void_call` semantics untouched; alias pattern anchored on `&` + `\b`; four bite proofs incl. the `add_task_err` negative control; ship only with Errors 0 evidence.
- [S2] **Comment-masking state machine masks live code** (false negative ⇒ silent INV-ADM-1 regression). — Mitigation: mask only comment spans, preserve line numbering and all non-comment offsets; bite proof (a) must still fire with masking active.
- [S2] **Deny-path TCB leak at migrated sites.** Verified correct at all 10 sites today; no code change here, but restated in the closure comment so future callers copy the right teardown.
- [S2] **`main` lacks deny-path tests** — `sched_admission` on `main` is 11; deny tests live only on `testbed`. Deny branches untested on `main` until the QE merge.
- [S3] **Path-scoped allowlist** — all of `scheduler_registry.cpp` exempt; a future void call there passes silently.
- [S3] **Gate scope is `--root src`**; a caller outside `src/` (none today) escapes.
- [S3] `register_task` (`scheduler_registry.cpp:654`) still `ENSURE(id_table_insert …)` — sibling panic-on-exhaustion; out of scope.

## OPEN QUESTIONS

1. **Branch A vs B:** migration landed + audited; this plan's code change is *optional hardening*. (A) close with verification evidence only + separate S3 issue for gate hardening; (B) steps 1-5 this cycle. Recommendation: **B** — ~20 lines in one tooling file, keeps the gate trustworthy before QE deny tests land.
2. **Exemption sign-off: not needed.** All 13 sites verified; the issue's exemption branch is moot; record in closure comment. No owner input required.
3. **Scratch bite file:** session-created temp, removal pre-authorized by standing rule (repo files never deleted without asking; self-created temps exempt).
