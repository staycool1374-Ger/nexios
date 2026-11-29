# PLAN-636: Enforce admission on legacy void add_task callers

Source: planner subagent 2026-11-29 (ses_dd99e9f15ffee7l0On6WTFABK6).

## AFFECTED FILES
- `src/kernel/task/scheduler.hpp` — rewrite add_task doc block (L140-155): fixtures-only contract, #636 + deadline.md I-8 cross-ref.
- `src/kernel/task/scheduler_registry.cpp` — void add_task body (L658-722): logic byte-identical; L682-685 comment -> fixtures-only path (#636) + style-gate enforcement note.
- `src/kernel/task/scheduler_admission_internal.hpp` — L5-8 comment: fixtures-only void path (test tree only, #636).
- `src/kernel/elf/elf_loader.cpp` — ensure_task (L108-119, call at 117): add_task_err, destroy-on-deny, publish loader_tcb_ only after OK.
- `src/kernel/irq_thread.cpp` — IrqThread::create (L42-91, call at 86): admit before instances_[count_] commit (L70-80), rollback (destroy, return false) on deny.
- `src/services/shell.cpp` — cmd_run background branch (L2749-2782, call at 2770): add_task_err + user-visible denial UX + TCB destroy before the Task print.
- `src/kernel/kernel.cpp` — shell-task spawn (L704-733, call at 716): add_task_err; reuse creation-failure branch on deny (destroy if non-null); no set_shell_task / INIT+17 on deny.
- `src/kernel/task/taskdefs.cpp` — reboot_from_table (L845-851, call at 847): add_task_err, fail-closed row skip (continue) with destroy, mirroring L826-835; dmesg INIT+14 reuse; strictly before is_shell/set_pid_fn/compose.
- `src/kernel/task/scheduler_watchdog.cpp` — ensure_monitor (L172-197, call at 191): add_task_err; s_monitor_task_ assigned only after OK (retry preserved); destroy + return on deny.
- `src/kernel/daemon/daemon_mgr.cpp` — restart_stale_daemons (L279-316, call at 287) + ensure_running (L394-414, call at 399): add_task_err, destroy-on-deny, no pid/restart_count/hook/regrant side effects; keep set_edf_exempt before admission.
- `tools/validate_style.py` — new AdmissionPathChecker (error severity, registered L1202-1220): fails make check-style on void add_task( outside test tree; comment stripping + \badd_task\s*\( (never matches _err) + 2-file allowlist.
- `tools/style_config.json` — "admission_path": {"severity": "error"}.
- `docs/specs/deadline.md` — I-8 (L129-138): void add_task is fixtures-only (#636), enforced by admission_path gate; gate math unchanged.
- `docs/specs/elf-loader.md` — §10 (L174-181): add_task_err + deny => destroy_completed_tcb + abandon_retention (as shipped in cmd_runelf).
- No edit: microkernel-transition.md §7.4/§8.1, scheduler.md; no test files (QE owns testbed).

## INVARIANTS
- INV-ADM-1 (new): every production publication of a runnable task via add_task_err; void add_task fixtures-only (test tree + src/lib/test.cpp). Statically enforced.
- Fail-closed deny: non-OK leaves all_tasks_, deadline_list_, id_table_, queues, ResourceTracker untouched (existing add_task_err contract 851-895). Caller destroys the never-published TCB (TaskControlBlock::destroy; loader-owned via destroy_completed_tcb). Never cleanup()+delete, never leak, never panic (reachable exhaustion => error/deny).
- No pre-admission commitment: loader_tcb_, instances_[]/count_, s_monitor_task_, daemon pid/restart_count, set_shell_task, set_pid_fn, on_restart_fn, regrant, compose, note_launched — all strictly after verdict.
- Lock discipline: add_task_err takes scheduler_lock_ itself + ENSUREs depth 0; call sites stay outside SchedulerLockGuard/IrqGuard.
- IRQ-context (daemon_mgr tick tail): deny logging + destroy have exact precedents (flush_zombies/reap_orphans frees).
- No duplicated ring record: add_task_err already pushes TIMING+3 on denial; callers log one Logger::warn; no new dmesg slots (fixed ring buffers rot).
- ResourceTracker symmetry: create->add, deny destroy->remove; delta 0.
- Debug/release parity: no #ifdef around failure policy. Void path semantics unchanged.

## STEPS 1-13
Per planner: hpp doc, registry comment (no statements), admission_internal comment, elf_loader ensure_task, irq_thread create (admit before slot commit), shell cmd_run (denial UX before Task print; period=100 implicit-100% note), kernel shell spawn (verdict hoist), taskdefs row skip, watchdog reorder (no pre-verdict s_monitor_task_ write), daemon_mgr both sites (exempt kept before admission), AdmissionPathChecker + style_config entry, deadline.md I-8, elf-loader.md §10.

## TEST STRATEGY (QE owns testbed; dev runs existing)
New QE stubs: admission_deny_loader_no_publication, admission_deny_irq_thread_rollback, shell_run_background_denied, monitor_spawn_deny_then_retry, daemon_restart_deny_no_pid, void_add_task_style_gate (host-side bite proof).
Existing x86_64 debug + history rows: sched_admission, sched_admission_verify, scheduler_core, scheduler_sporadic, task_init, elf_loader, process_elf, servers_daemon_restart, watchdog_daemon, deadline_ss, shell_commands, shell_interaction, mk_death, irq_early_std, selftest, none; then aggregates core + all (debug), all (release). Cross-arch: 3-arch debug+release build green + aa64/rv64 debug all. Gate: make check-style Errors 0 with new rule active.

## SAFETY
- S1 two-phase publication (live-looking denied pointers): assignment strictly after OK; QE asserts per caller.
- S1 shell run & behavior change (period=100 implicit 100%: second concurrent background program denied, bound(2)=0.828): explicit shell_error, WARN dmesg; no silent drop/panic. Follow-up (separate): aperiodic modeling for shell programs.
- S2 wrong teardown shape: kernel TCB => destroy; loader-owned => destroy_completed_tcb + abandon_retention; cleanup()+delete forbidden.
- S2 tick-tail destroy: same context as existing flush_zombies frees; gated by daemon classes + all under load.
- S2 ring/log flood: single warn, no new slots.
- S2 style-gate false positives: comment stripping + never-matches-_err regex + allowlist; bite-proof + Errors 0 evidence.
- S2 boot row skip: warn + INIT+14 record, boot continues; unreachable with shipped table.
- S3 register_task ENSURE(id_table_insert): analogous reachable-exhaustion panic on sibling path — follow-up issue, out of scope.
- S3 corpses consume LUB (no TERMINATED skip in admission_exempted): documented defer-retry contract, surfaced in denial message.
- S3 cross-arch: arch-neutral; 3-arch build + debug all.

## OPEN
None blocking. Non-blocking: shell background programs as aperiodic (scheduling-class change, separate follow-up).

## RETRIEVAL
graphify "Scheduler add_task add_task_err admission Liu-Leyland WCET bound" USED (1067 nodes: scheduler.hpp add_task, registry definition, admission.cpp, taskdefs, test_sched_admission*); graphify "INV-MK-2 INV-MK-3 passive server admission" USED (§7.4/§8.1 + deadline.md I-8 ownership); vault "636 add_task admission" + "add_task admission WCET Liu-Leyland" + "INV-MK-2 passive server admission" 0-hit gaps (specs authoritative, no prior audit precaution).
