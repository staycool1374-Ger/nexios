# PLAN: F11 (#564) residuals — proc-mgr restart fidelity (priority) + fault-drill/crash-restart spec truth + QE leg contract

**Lane/scope:** dev lane (main @ `db45b15cb`). Test trees read-only. This plan touches
`src/kernel/daemon/**`, `src/kernel/task/taskdefs.cpp`, `src/kernel/nexios_config.h` (comment only) and
`docs/specs/microkernel-transition.md`. No userspace PD source change is required (evidence in §PROBLEM).

## PROBLEM (state found in tree, verified by read this session — not assumed)

Stages A–E of #564 have **landed**. Verified at this tip:

- **Stage E present:** `cmd_procprobe` (`src/services/shell.cpp:2692-2717`), `cmd_procfault`
  (`2719-2731`, calls `daemon::terminate("proc-mgr")` = **Admin** cause), registration
  (`shell.cpp:392`), decls (`shell.hpp:150`), knobs `CONFIG_PROC_MGR_FAULT_INJECT` default 0
  (`nexios_config.h:1702-1704`, validators `1821-1822`, cross-knob `1925-1926`).
- **#515 R3 present (do not re-litigate):** `CONFIG_DAEMON_CRASH_RESTART` default 0
  (`nexios_config.h:1778-1780` + value check `1800-1802`); per-entry latch `g_restart_wanted_mask`
  (`daemon_mgr.cpp:80-87`), armed in `notify_death` (`212-256`), cleared by Admin `terminate()`
  (`715-728`), consumed on restart-OK (`518-523`), rewound by snapshot/reset (`191-195`, `273-276`,
  `292-295`, `753-758`); supervisor disjuncts in **both** stale predicates (`supervisor.cpp:175-184`,
  `291-297`); per-role epoch bump on restart-OK (`supervisor.cpp:325-335`).
- **proc-mgr is a fully wired managed daemon:** row `taskdefs.cpp:501-504` (`"proc-mgr"`, prio **4**,
  period 10, SS(1,10,0), `on_restart_fn = pd_restart_proc_mgr`, `sdf_role = 13`), registered via
  `register_daemon_ex` (`taskdefs.cpp:943-946`), restart hook `pd_restart_proc_mgr`
  (`324-333`: `sdf_rebind(PROC_MGR)` then `proc_mgr_on_restart(pid)` = pid cell + epoch bump),
  restart class `Restartable` (`boot_sdf.cpp:1054-1056`).
  ⇒ **No proc-mgr-specific restart *wiring* gap exists.** `supervisor::owns_restart()` covers it.

Three real residuals, classified as the brief demands:

### (a) GENUINE DEV CODE GAP — G1: restart loses the row priority (proc-mgr only)
`restart_index()` hardcodes the respawn priority: `daemon_mgr.cpp:435-437`
(`task->priority = 20; task->base_priority = 20; task->period_ticks = 10;`), duplicated in
`ensure_running()` (`599-601`). The boot path applies the row (`taskdefs.cpp:833, 878-879`).
**Every SPORADIC_SERVER row is priority 20 except proc-mgr (4)** — verified row by row
(`taskdefs.cpp:354-519`; `user-app` is prio 2 but `TaskType::USER_ELF`, never a daemon entry).
⇒ After **any** proc-mgr restart (supervisor crash path *or* `ensure_running`) the PD runs at
priority 20, not 4, contradicting the normative test premise in
`microkernel-transition.md:929` ("the PD (prio 4, SS bg 0) lies below the harness (prio 10,
BUGS#021 non-preempt band)"). Post-restart the PD sits **above** the harness, so the
`need_resched`-before-`hlt` discipline that rule (b) mandates becomes wrong — tests can pass for
the wrong reason or hang. Same defect class the codebase already refuses for EDF exemption
(`daemon_mgr.cpp:460-466`, "a restarted daemon must rejoin under the same exemption the boot path
grants").

### (a) GENUINE DEV DOC-TRUTH GAP — G2: the spec asserts a restart that cannot happen
`microkernel-transition.md:914-916` states `procfault` ⇒ "death record, supervisor restart
(`pd_restart_proc_mgr`: `sdf_rebind` then pid cell + epoch bump)". **False on this tree, in every
configuration:**
- `procfault` → `daemon::terminate()` → `terminate_err(..., DeathCause::Admin)` (`daemon_mgr.cpp:697-698`);
  the funnel's `notify_death` arms the latch (`246-252`) and `terminate()` **clears it** (`720-728`) —
  admin stop wins by design (I5);
- `terminate()` also zeroes `restart_count` (`716`), so the *legacy* supervisor predicate
  (`restart_count > 0`) is false too — this was already true before R3;
- with the shipped default `CONFIG_DAEMON_CRASH_RESTART=0` and `CONFIG_SUPERVISOR=1` (debug), the
  supervisor is the sole restart driver (INV-S1) and its predicate is false ⇒ **no restart at all**.

The false claim also appears in the knob's own comment (`nexios_config.h:1698-1701`: "so the
supervisor restart … can be demonstrated"). QE's observed "no auto-restart past explicit terminate"
is **correct behaviour**; the spec is the defect. Note `§13.3:1141` already carries the *correct*
#515 wording ("crash-restart (knob leg), fault-drill (admin-stop fail-closed)") — §8.8.5 contradicts
its own document.

### (b) GUIDANCE-ONLY — the two QE legs
The leg bodies already exist as the #515 R3 handoff (`audits/plan-515-residuals.md:288-301`):
`crash_restart` kills through the **crash funnel** (`Scheduler::terminate_err(*Scheduler::find_task(pid0), 0,
ipc::DeathCause::Fault)` — public API, `scheduler.hpp:826-828`; enumerator `DeathCause::Fault = 2`,
`death_notify.hpp:53`), `fault_drill` kills through **Admin**. Nothing in the kernel must change for
the legs to be expressible. Dev deliverable = the proc-mgr-flavoured spec (§QE HANDOFF), not code.
*Optional* dev code (Option B) would add an operator-visible `procfault crash` mode; **not required**
by any gate (§12(d) parity is satisfied: `procfault` is shape-identical to the six sibling
`*fault` commands, all Admin kills).

### (c) BLOCKED legs — verified again today, both with dev-side fixes landed
- **C1 aa64 leg ← #627** (open, status Todo, 9 comments, checked 2026-12-03). Dev-lane block is
  **closed**: root cause convicted (INV-PROC-12 pre-publication hold resolved via `id_table_find`
  before `add_task` publishes ⇒ deterministic `STALE_PID`), fix `28c5d9f79` (hold_unpublished +
  TcbCap::create_unpublished), station evidence `arch_aarch64` **38/0 ×2** on identical ISOs.
  The residual block is **QE verification only** — not a dev action, and not a reason to defer anything here.
- **off-x86 release (2×3)** ← **#657**, fixed `db45b15cb` = this plan's base (verified as *reported*
  in comment 7382595295: 3-arch release **link** green with zero source edits; QE independent
  verification — station `--dump-counts supervisor = 8` — still pending). Treat as "link unblocked",
  never as "release suites green".

### (d) OWNER DECISIONS (not this plan)
C4 coverage ledger ownership (Stage E S9), the `CONFIG_PROC_MGR`/`CARVE_FORK` **release flip**, and
the `CONFIG_DAEMON_CRASH_RESTART` flip (rides the #515 ENFORCE milestone). Consequence to record
honestly: on the shipped **debug** default the crash path still does **not** restart, so proc-mgr
availability after a crash stays fail-closed (verdicts are deny-only, INV-PROC-11 ⇒ availability
loss, never authority widening).

## RETRIEVAL (audit check-7 — queries + one-line dispositions)

- graphify `query_graph` "proc_mgr supervisor restart crash restart latch owned_restart
  death-to-restart" (BFS d=3, **206 nodes**) — **USED**: `supervisor.cpp` (384-community),
  `proc_mgr_proxy.cpp` (300), `daemon_mgr::restart_index/notify_death/clear_restart_failure`
  (338), `ServerRecord`/`server_epoch` (518), `death-notify.md`. **IGNORED**: scheduler/ipc/VFS
  breadth (noise for a lifecycle question).
- graphify `query_graph` "capability broker proxy BIND LOOPBACK proc-mgr supervision restart policy"
  (290 nodes) — **USED**: `CapBrokerRpc`/probe shape (the sibling precedent the doc truth must
  mirror), `daemon_mgr.cpp`, `restart_index`; confirms the broker↔proc-mgr symmetry the C4 ledger needs.
  **IGNORED**: PCI/virtio rows.
- graphify `query_graph` "daemon crash restart fault drill respawn epoch pid" (137 nodes) —
  **USED**: `audits/plan-564-stageE.md` (in-graph prior), `crash_dump.cpp` (FirstChance — *not* the
  restart path), `_exit()`/picolibc. **IGNORED**: crash_dump community: it is the panic/first-chance
  reporter, not a death funnel producer (rejected as a false lead for the crash leg).
- graphify `shortest_path cap_broker → supervisor` → 2 hops via scheduler.md (ambiguous endpoints
  flagged by the tool); disposition: **no direct dependency** — the only shared seam is
  `DaemonEntry`/`restart_index`, which is exactly where G1 lives.
- vault `obsidian_search_vault` (vault `jarvis`) "proc-mgr supervisor restart crash_restart
  fault_drill" and "microkernel transition restart policy M12 M14 restart supervisor" →
  **0 matches**; broader "proc-mgr" → only **audit mirrors**. **USED**: `audits/design-review-564-r2.md`
  (INV-PROC-6 / Q9 subtree authority — constrains what a restart may be relied on for),
  `audits/design-review-564-stageB-code-r1.md` (stage file list). **IGNORED**: `driver-pds.md`,
  `shm.md`, `design-193-memmgr.md` (adjacent subsystems). Disposition: **the vault holds audit
  mirrors, not normative text**; the normative source is in-repo `docs/specs/microkernel-transition.md`
  §8.7/§8.8/§12/§13.3/§15, read in full for the affected rows.
- In-tree priors read as current truth: `audits/plan-564-stageE.md`, `audits/plan-515-residuals.md`
  (R3 + its QE handoff), `audits/report-20261203-153000-515-code.md` (R3 code verdict),
  `prompts/LEARNINGS.md` "Active cautions" + scheduler/IPC rows (23: test waits need
  `need_resched` + `hlt`; 29: retrieval before implementing; 36: `%d` reads 8 bytes).

## AFFECTED FILES

- `src/kernel/daemon/daemon_mgr.hpp` — new `DaemonEntry::priority` field (0 = legacy 20) with doc;
  `register_daemon_ex` gains a trailing defaulted `priority` parameter.
- `src/kernel/daemon/daemon_mgr.cpp` — `register_daemon`/`register_daemon_ex` store the priority;
  `restart_index()` and `ensure_running()` resolve it instead of the hardcoded 20.
- `src/kernel/task/taskdefs.cpp` — pass `def.priority` at the single `register_daemon_ex` call site.
- `src/kernel/nexios_config.h` — comment-only truth fix on `CONFIG_PROC_MGR_FAULT_INJECT` (G2).
- `docs/specs/microkernel-transition.md` — §8.8.2, §8.8.5 (split the drill into two legs), §15 F11
  row, Appendix A Stage E row.
- `audits/plan-564-residuals.md` — this plan (self-contained; `audits/plan-564-stageE.md` stays
  immutable, stage-specific naming is the precedent).

## INVARIANTS & CONCURRENCY BOUNDARIES

- **INV-PROC-1..15 unchanged.** No change to `proc_svc.cpp`, `proc_mgr_proxy.cpp`,
  `proc_tcb_caps.cpp`, `proc_fork_carve.cpp`, dispatch tables, SDF compose/rebind, or the death funnel.
- **INV-S1 unchanged** (single restart authority): the tick tail is not touched; `restart_index` stays
  the only mutator; the claim mask (`g_restart_busy_mask`) and the R3 latch discipline are untouched.
- **No new lock, no new IRQ-off window, no new allocation, no new reschedule.** `restart_index` /
  `ensure_running` already run on the tick tail / explicit-caller paths; reading one extra `uint64_t`
  field from `entries_[i]` adds no synchronisation (the entry word is written only on quiesced
  registration paths, exactly like `ss_budget`, `on_restart_fn`, `sdf_role`).
- **DaemonEntry stays a plain POD** copied wholesale by `capture_state`/`restore_state`
  (`daemon_mgr.cpp:261-296`) ⇒ the new field is snapshot/rewind-symmetric for free; no
  `sizeof(DaemonEntry)` assertion exists in-tree (verified: zero hits).
- **Restart fidelity rule (new, stated for the audit):** a respawned daemon SHALL rejoin with the
  priority its boot row grants — the same rule already enforced for `set_edf_exempt`
  (`daemon_mgr.cpp:460-466`). Sentinel: `priority == 0` means "legacy 20" (no SPORADIC_SERVER row
  uses 0 — proc-mgr 4, every other row 20).
- **OFF/release behaviour identity:** every non-proc-mgr entry resolves to 20 = today's constant, and
  the proc-mgr row is compiled out at `CONFIG_PROC_MGR=0` (release). Claim is **behaviour-identical**,
  *not* byte-identical (this is a defect fix, not a knob slice); proof = the row sweep above +
  `servers` on release.
- **Cross-arch parity:** all three arches, both builds, build+link; the change is arch-neutral
  (scheduler priority + daemon table).
- **Test sanctity:** no `src/kernel/test/**`, `test_expected_counts.hpp`, initrd test config or
  `tools/test-policy.tsv` edit from this lane.
- **Logging:** no new Logger/dmesg calls anywhere in this diff (so no new format-string exposure).

## STEP-BY-STEP CHANGES

**P1 — `daemon_mgr.hpp`, field + doc.** Add to `struct DaemonEntry` immediately after `ss_budget`
(current line 43), with the same shape as its neighbours:
```
/// @brief Boot-row priority to rejoin with on (re)spawn (#564 F11:
/// proc-mgr is the only row below 20). 0 = legacy constant 20.
uint64_t priority = 0;
```
Extend `register_daemon_ex`'s declaration (`90-93`) with a trailing defaulted parameter
`uint64_t priority = 0` **after** `sdf_role` (the default keeps the single call site and any
test-fixture caller source-compatible), and document: "boot-row priority carried for restart
fidelity; 0 = legacy 20".

**P2 — `daemon_mgr.cpp`, registration.** In `register_daemon()` (`147-166`) set
`entries_[num_daemons_].priority = 0;` beside `ss_budget = 0;` (kills stale values across
`reset_clear_daemons`, which clears only name/pid/restart_count). In `register_daemon_ex()`
(`168-179`) add the parameter and `entries_[num_daemons_ - 1].priority = priority;` beside
`sdf_role`. No logging changes.

**P3 — `daemon_mgr.cpp`, `restart_index()`.** Replace the constant block at `435-437` with a
resolution + three assignments:
```
const uint64_t restart_priority =
    (entries_[i].priority != 0) ? entries_[i].priority : 20ULL;
task->priority = restart_priority;
task->base_priority = restart_priority;
task->period_ticks = 10;
```
Comment: "#564 F11/G1: a restarted daemon rejoins with the row priority (proc-mgr 4); 0 = legacy 20
for every pre-existing row. period_ticks stays 10 — every row is 10 (residual noted in §8.8.5)."
Do not reorder anything around `add_task_err`/`set_edf_exempt`/`on_restart_fn`.

**P4 — `daemon_mgr.cpp`, `ensure_running()`.** Identical resolution at `599-601` (same sentinel,
same comment referencing P3 so the twin cannot drift).

**P5 — `taskdefs.cpp`, call site.** In the `register_daemon_ex(` call at `943-946` append
`def.priority` as the final argument after `def.sdf_role`. No other `daemon::` call site changes
(`register_daemon` at `948` stays 4-arg).

**P6 — `nexios_config.h`, comment truth.** Rewrite the `CONFIG_PROC_MGR_FAULT_INJECT` doc block
(`1698-1704`) to the truth: "1 = compile the diagnostic `procfault` shell command (Admin-stop
drill: the death record, the hold-funnel release and the **admin-stop-never-restarts** contract).
The crash-path restart leg is a QE test leg (`Scheduler::terminate_err(..., DeathCause::Fault)` on a
`CONFIG_DAEMON_CRASH_RESTART=1` builddir), not a shell command. Diagnostic only; never shipped.
Default: 0." No code/knob value change.

**P7 — `microkernel-transition.md` §8.8.2 (lines 892-897).** Amend the diagnostic-surface sentence:
`procfault` is an **Admin** stop (`daemon::terminate`) and therefore pins `admin-stop-never-restarts`
(#515 R3, I5); it is **not** a crash injector. The crash path is reached from the test lane via
`Scheduler::terminate_err(*find_task(pid), 0, DeathCause::Fault)` and restarts only under
`CONFIG_DAEMON_CRASH_RESTART=1` (default 0; flip rides the #515 ENFORCE milestone).

**P8 — §8.8.5 (lines 909-925).** Replace the single "Fault-drill leg (Stage E)" sentence with two
named legs (mirroring §13.3:1141's already-correct cap_broker wording):
1. `proc_mgr_fault_drill` (default debug builddir, non-vacuous): `daemon::terminate("proc-mgr")` ⇒
   death record latched, pid cell 0, `proc_mgr_probe_bind() == -38`, **no** restart, **no** epoch bump
   (proxy epoch and `supervisor::server_epoch(PROC_MGR)` unchanged), single `[DAEMON] … died` line;
   then `daemon::ensure_running("proc-mgr")` ⇒ live PD, new pid, `priority == base_priority == 4`
   (G1 conviction), `pd_restart_proc_mgr` ran (`sdf_rebind` + proxy epoch +1), probes rc 0 with echo,
   ResourceTracker delta 0.
2. `proc_mgr_crash_restart` (`CONFIG_DAEMON_CRASH_RESTART=1` leg only): Fault-cause kill ⇒ exactly one
   restart, one proxy epoch bump **and** one `supervisor::server_epoch(PROC_MGR)` bump, `restart_count`
   0 → 1, new pid, `priority == 4`, holds released for dead children only, typed `PROC_ERR_NO_SERVER`
   to in-flight callers (never a hang), tripwire = no second pid/epoch change, delta 0.
Add one sentence recording that on the shipped debug default the crash path does **not** restart
(R3 knob 0) ⇒ post-crash proc-mgr is fail-closed (deny-only verdicts), and that the flip is an owner
decision (#515), not a #564 close item.

**P9 — §15 F11 row (line 1196).** Append to the cell: "restart fidelity: respawn rejoins with the row
priority (proc-mgr prio 4; `daemon_mgr` previously forced 20 on every restart — fixed #564
residuals)" and replace "fault-drill + loopback surface" with "Admin fault-drill + loopback surface;
crash-restart on the `CONFIG_DAEMON_CRASH_RESTART=1` leg". Keep the existing close pendency text
(#627 aa64, QE C1/C2/C4, release default).

**P10 — Appendix A, one new row after the Stage D row (line 1241).** Content: restart priority
fidelity (G1), `procfault`/`procprobe` surface, §8.8.5 two-leg split, and the two blocked legs
(#627 aa64, #657 off-x86 release link). **Source commit hashes at implementation time** from
`git log --format='%h %s' -- src/kernel/daemon/ src/kernel/task/taskdefs.cpp docs/specs/microkernel-transition.md`;
never copy a hash from plan text.

**P11 — post-edit gates.** `python3 tools/validate_style.py --quiet` ⇒ **Errors 0**;
`graphify update .`; then the matrix below. Post the run rows via
`python3 tools/meson/test_history.py "auto:<class>" "<row>"` (one row per invocation, never a
TIMEOUT/STALL as PASS).

## VERIFICATION MATRIX

| Leg / build | x86_64 | aarch64 | riscv64 |
|---|---|---|---|
| build + link, debug | required | required | required |
| build + link, release | required | required (#657 link fix, `db45b15cb`) | required |
| **debug default** (shared builddir; `PROC_MGR=1`, `SUPERVISOR=1`, `CRASH_RESTART=0`) | `servers`, `supervisor`, `process_lifecycle`, `capability`, `proc_elf`, `selftest` | `servers`, `supervisor` (local TCG or station-cited) | `servers`, `supervisor` (idem) |
| **release** (all PD knobs 0) | `servers`, `selftest` | `selftest` | `selftest` |
| **crash-restart knob** (`-DCONFIG_DAEMON_CRASH_RESTART=1`, twin builddir) | `servers`, `supervisor`, `cap_broker` | dash (station-gated, cite) | dash (station-gated, cite) |
| **QE-owned (testbed)** | `proc_mgr` class: `proc_mgr_loopback` (already 1/1 ×3), `proc_mgr_fault_drill`, `proc_mgr_crash_restart` | idem | idem |

Knob recipe (never the shared gate builddir):
`meson setup build/meson-x86_64-crreet -Dconfig_defs=-DCONFIG_DAEMON_CRASH_RESTART=1 ...` →
`python3 tools/meson/qemu_test.py --arch x86_64 --build debug --class <class> --builddir build/meson-x86_64-crreet`.

Timeout rule: read `src/kernel/test/<prefix>-testhistory.txt` (prefix = class name to the first
`_` or `-`), last elapsed × 1.5; no row ⇒ 60 s (`capability` has an explicit 400/900 row,
`tools/test-policy.tsv:52-53`).

**2×3 release note (verified, not assumed).** The plan claims **no** 2×3 row: the 2×3 gate is the
release-version matrix (`bash scripts/run_all_classes.sh {x86_64,aarch64,riscv64} {debug,release}`).
What changed in the environment this cycle: **#657** (`db45b15cb`) removed the off-x86 **release
link** blocker (dev-reported: zero source edits, `nm T register_supervisor_tests` on both off-x86
ELFs; QE independent verification — station `--dump-counts supervisor = 8` — still pending).
Therefore off-x86 release legs are *runnable* again, but this plan does not execute a full 2×3 and
must not be read as release evidence. Release rows above are affected-class regression checks only.

## QE HANDOFF (testbed lane — dev writes no tests)

Files QE owns: the new `proc_mgr` class (`src/kernel/test/**`), `test_registry.cpp`,
`test_expected_counts.hpp`, `tools/test-policy.tsv` rows if a budget moves. Dev-lane contract:

**1. `proc_mgr_fault_drill` — runs on the SHARED debug builddir (non-vacuous, no knob needed).**
- capture `pid0 = get_proc_mgr_pid()`, `epoch0 = proc_mgr_epoch()`,
  `sepoch0 = supervisor::server_epoch(sdf::PdRole::PROC_MGR)`, and the entry index by
  `strcmp(get_entry(i).name,"proc-mgr")` scan.
- `daemon::terminate("proc-mgr")`; `wait_until_yielding` (≤ 2000 ticks, per #515-10) for
  `!proc_mgr_alive()`.
- assert: `get_proc_mgr_pid()==0`, `proc_mgr_probe_bind()==-38`, `entry.pid==0`,
  `entry.restart_count==0`, `proc_mgr_epoch()==epoch0`, `server_epoch==sepoch0`, and a second
  2000-tick window shows no new pid and **exactly one** `[DAEMON] 'proc-mgr' died` line and **zero**
  `restarted` lines (admin-stop-never-restarts, #515 R3 I5).
- **restore inline — mandatory, this is the proc-mgr-flavoured deviation from the cap-broker
  handoff.** `daemon::ensure_running("proc-mgr")`, then assert `proc_mgr_alive()`,
  `pid1 = get_proc_mgr_pid() != 0 && pid1 != pid0`,
  `Scheduler::find_task(pid1)->priority == 4 && ->base_priority == 4` (**this is the G1 conviction:
  RED on the pre-fix tree, green after P3/P4**), `proc_mgr_epoch()==epoch0+1`, `probe_bind()==0`,
  `probe_loopback(PROC_PROBE_PAYLOAD,&echo)==0 && echo==payload`.
  *Do not* assert a `supervisor::server_epoch` bump and *do not* assert `restart_count` growth on the
  `ensure_running` path: it bypasses the supervisor and sets `restart_count = 0` by design
  (`daemon_mgr.cpp:636-640`).
- Leaving proc-mgr dead is **not** an option here (unlike cap-broker): with `CONFIG_PROC_MGR=1` every
  later fork/exec in the class denies `SYS_ERR_GENERIC_FAIL` via `PROC_ERR_NO_SERVER`.

**2. `proc_mgr_crash_restart` — knob-ON twin builddir only, body guarded
`#if CONFIG_PROC_MGR && CONFIG_DAEMON_CRASH_RESTART`, and the guard must wrap the KILL, not just the
asserts** (otherwise the shared-builddir run kills the PD and leaves it dead).
- capture `pid0/epoch0/sepoch0`; then
  `Scheduler::terminate_err(*Scheduler::find_task(pid0), 0, ipc::DeathCause::Fault) == errors::SCHED_ERR_OK`.
- `wait_until_yielding` (≤ 2000 ticks) for `proc_mgr_alive()`.
- assert: new pid ≠ pid0, `priority == base_priority == 4`, `proc_mgr_epoch()==epoch0+1`,
  `supervisor::server_epoch(PROC_MGR)==sepoch0+1`, `entry.restart_count==1`, probes rc 0 + echo.
- tripwire (single restart, no storm): a second 2000-tick window shows no further pid change, no
  second epoch bump, exactly one `died` and one `restarted (PID=…)` line for proc-mgr.
- tracker note: class-level delta 0; the corpse must be reaped inside the window. If a residual PMM/
  MemPool delta survives (the #627 fix disclosed a lazy-reclaim parking residual), record a STATUS
  note and file it — **never weaken the assert**.

**3. C1 unblock condition (aa64 leg) — cite, do not absorb.** #627 is open (Todo) with its dev-side
block closed (`28c5d9f79`, `arch_aarch64` 38/0 ×2 on identical ISO shas). The C1 aa64 leg becomes
runnable once QE reproduces **38/0 on two consecutive runs of the same ISO** on the station and posts
it; then run the aa64 half of the C1 matrix. `tools/test-policy.tsv` must stay the only scoping source.

**4. C4 ledger + release flip — owner prompts, not QE/dev actions.** Ledger must name
`proc_mgr_fault_drill` as default-builddir and `proc_mgr_crash_restart` as **knob-leg only**, and
`proc_mgr_loopback` as green (×3). Release flip (`CONFIG_PROC_MGR`/`CARVE_FORK` 1/1) and the
`CONFIG_DAEMON_CRASH_RESTART` flip are owner decisions with their own plans + 2×3 matrix.

**5. Must not:** `#if 0`, weakened asserts to quiet a red, knob toggling inside a test body, edits to
`src/kernel/daemon/**`, `proc-mgr.c` or the SDF row.

## SIL 3 / SAFETY RISKS

- **[S1] G1 — restart priority infidelity makes the documented ON-world scheduling premise false.**
  A respawned proc-mgr runs at 20 (> harness 10) while §8.8.5 rule (b) and every test wait are designed
  around 4 (< 10); verdict-RPC waits then no longer exercise the `need_resched` discipline, the PD
  preempts the harness, and a 1-tick sporadic budget is served in a different band. Tests can pass for
  the wrong reason; a real preemption bug becomes invisible. *Mitigation:* P1–P5 (row priority carried),
  QE assertion `priority == 4` in **both** legs, and the rule stated in §8.8.5/§15.
- **[S1] G2 — normative spec asserts a supervisor restart that cannot happen.** `§8.8.5:914-916`
  contradicts `§13.3:1141` and the tree; #564's close criteria and the C4 ledger would certify a
  false safety claim ("the supervisor replaces a killed PD"), and an operator would read a healthy
  no-restart as a fault. *Mitigation:* P6/P7/P8/P9 rewrite the two legs and the knob comment; the
  risk of over-correcting is bounded by listing exactly which sentences change.
- **[S2] Crash-restart leg vacuous on the shipped debug default.** With `CONFIG_DAEMON_CRASH_RESTART=0`
  and `CONFIG_SUPERVISOR=1`, a crashed proc-mgr is never replaced ⇒ a guarded-but-unexecuted leg would
  be a false green. *Mitigation:* the guard wraps the kill, the leg is declared knob-leg-only in the
  handoff and the ledger, and `proc_mgr_fault_drill` carries a non-vacuous assertion on the default builddir.
- **[S2] A dead proc-mgr wedges process creation for the rest of the boot** (deny-only verdicts ⇒
  `PROC_ERR_NO_SERVER` ⇒ every fork/exec denies). Any drill that leaves it dead poisons every later
  test in the class. *Mitigation:* mandatory inline `ensure_running` restore + `proc_mgr_alive()`
  assertion at teardown; class must end live.
- **[S2] Snapshot/rewind vs a mid-drill daemon entry.** `capture_state`/`restore_state` copy entries
  and zero the latch mask; restoring a *dead* pid makes `daemon_alive()` false, so the next supervisor
  pass performs an extra restart (extra `died`/`restarted` lines) against a class that asserts line
  counts. *Mitigation:* end the body live (above) and scope line-count tripwires to the captured window.
- **[S2] Sentinel ambiguity.** `priority == 0` meaning "legacy 20" is safe only while no
  SPORADIC_SERVER row uses 0. *Mitigation:* P1/P3 comments state the sentinel; the row sweep above
  (proc-mgr 4, all others 20) is the proof; a future row must set the field explicitly.
- **[S3] Restart still does not carry `wcet_ticks`/`ss_period`/`ss_bg_prio`** (period 10 and bg 0 are
  hardcoded but agree with every row today). Out of scope; named in §8.8.5 so the next reader does not
  rediscover it as a surprise.
- **[S3] Appendix A had no Stage E row** (Stage E's plan only required Stage D) — closed by P10.
- **[S3] Doc-only edits can drift from the tree.** P6–P10 change comments/prose only, each anchored to
  a tree fact verified above; no matrix claim is made.

## OPEN QUESTIONS

- **Q1 (blocks P1–P5):** approve the **unconditional** priority-fidelity fix (recommended — it is a
  defect fix; every non-proc-mgr row resolves to today's constant 20, so release/OFF behaviour is
  identical and no knob is introduced), or require it knob-gated behind `CONFIG_PROC_MGR` (smaller
  blast radius, but hides a scheduler-visible defect behind a policy switch — the pattern the codebase
  rejected for `set_edf_exempt`)? The coder must not choose.
- **Q2 (blocks P10 only):** include the new Appendix A Stage E row, or hold Appendix A to the Stage D
  history row until the QE legs land? Plan default: include (the row records the blocked legs and the
  G1 fix, which is already true in-tree).
