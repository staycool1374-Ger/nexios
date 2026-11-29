# PLAN: #191 + #515 — M5 supervisor skeleton (watch all PDs, interim restart, epoch publish) + cap-broker policy serving

> Base: `main`, HEAD `383770c59`. Plan only — no production code in this artifact.
> Normative home: `docs/specs/microkernel-transition.md` §8.7 items 1–5, §9.1 (DEATH-1 / WARN-1 / Q4),
> §9.3 (restart classes), §7.1 (SDF row requirements), §7.3 (bounds), §10 (D1–D8), §14 M5/M12,
> §16 Q4/Q7/Q9/Q12. #515 = PD policy store + kernel consult + live tests.
> Gate classes (§14 M5): `servers`, `cap_broker`. `srv_supervisor` (§13.3) is M12, when the
> supervisor becomes a PD — the M5 supervisor stubs live inside the `servers` aggregate.

## RETRIEVAL ARTIFACTS (audit check 7 — pasted before implementation per #305/#324)

| # | Query | Disposition |
|---|---|---|
| 1 | `graphify query_graph "supervisor skeleton daemon_mgr restart epoch sdf_rebind cap-broker"` | **used** — BFS d3, 134 nodes: `sdf_row/sdf_compose/sdf_rebind/sdf_check_bounds/sdf_role_bounds` (boot_sdf.cpp:713–891), `restart_stale_daemons/notify_death/ensure_running` (daemon_mgr.cpp:123–449), `cap_broker_*` (cap_broker.cpp:40–182), `PdRole`, `Supervisor Protocol` (death-notify.md:97). Confirms: **no** supervisor module, **no** SUPERVISOR role, and `restart_stale_daemons()` is the only restart driver (tick tail, scheduler_tick.cpp:1113). |
| 2 | `graphify query_graph "DeathNotify on_task_death wake_reply_waiters_of fault kill funnel"` | **used** — the M1 funnel is `Scheduler::publish_task_death` (scheduler_terminate.cpp:58–97): it clears the daemon PID cell via `daemon::notify_death`, latches `DeathNotify::on_task_death` and wakes reply waiters. **The supervisor needs no new funnel work** — the pulse path already exists (death_notify.cpp:166–171). |
| 3 | `graphify path "daemon_mgr.cpp" "boot_sdf.cpp"` | **used** — 2 hops, through the log/dmesg seam only: the two modules share no state today. The plan's only new coupling is `DaemonEntry.sdf_role` (daemon_mgr.hpp:34) plus the extracted `restart_index()`; both directions are declared below. |
| 4 | `obsidian_search_vault "191 supervisor skeleton 515 cap-broker"`, `..."death notify supervisor restart"`, `..."cap broker policy"`, `..."supervisor skeleton cap-broker restart class"` (vault `jarvis`) | **ignored (negative)** — 0 hits on all four; the vault carries no µk-supervisor and no cap-broker note. Authoritative text is in-tree: `docs/specs/microkernel-transition.md` §7.1/§8.7/§9.1/§9.3 and `docs/specs/death-notify.md` §Supervisor Protocol (both read). |
| 5 | GitHub #191 (body + 2 comments), #515 (body, 0 comments) | **used** — #191 acceptance = spec + supervisor + `srv_supervisor` green; both its comments are the 2026-09 retrieval/audit record (spec iter-3 APPROVED, no code). #515 acceptance names `SET/GET/CLEAR_POLICY` round-trip, cache-miss consult + cached-word enforcement, "revoke / **epoch-bump / owner-death** invalidates", `cap_broker_live` on three arches. |
| 6 | `audits/design-193-memmgr.md` §7.1, Q-3, §9 (APPROVED) | **used** — the supervisor-observation seam already exists (#575 `mem_pressure_notify`: single-supervisor slot, tick-tail poke, WARN-1 ≤2 ticks); the design explicitly defers "fail-safe drive" and "no supervisor-side mem-mgr restart" past M5. This plan **consumes** the seam and builds **no** mem-mgr. |
| 7 | Landed prerequisites read in full | `ipc/death_notify.{hpp,cpp}` (watch/unwatch/recv/on_task_death/drain_task, 32 slots, ResourceTracker-balanced), `memory/mem_pressure_notify.cpp` (registry + poke discipline to mirror), `daemon/daemon_mgr.{hpp,cpp}` (#516 self-heal, #636 enforced admission), `cap/cap_broker.{hpp,cpp}` (#240 step-a), `task/tcb_control.cpp:33–51` (INV-ADM-15(c) tripwire), `task/taskdefs.{hpp,cpp}` (table, spawn loop, M4 freeze/handover), `task/scheduler_terminate.cpp` (funnel). |
| 8 | LEARNINGS Active cautions + newest entries | **used** — #296 (`send_sync` pops the *oldest* queued message; no reply matching) is why the consult is **supervisor-filled, client-read-only** (INV-S6) instead of an in-syscall RPC; §11.1–11.3 shape the block/dequeue discipline; the TCB/global sentinel rule forces explicit initialisation of every new counter. |

## AFFECTED FILES

- `src/kernel/task/boot_sdf.hpp` — `PdRole::SUPERVISOR` appended, `kPdRoleCount` 16 + tripwire; new `RestartClass`, `ChannelKind`/`ChannelSpec`, per-role accessors (`sdf_role_restart_class`, `sdf_role_failsafe`, `sdf_role_channels`), `sdf_check_composition`, expanded `RowBounds` (bound ceilings + per-row declared demand).
- `src/kernel/task/boot_sdf.cpp` — new row case + policy-only / zero-cap / owns-device membership; per-role bound and demand table; `sdf_check_bounds` un-conflated with preserved error precedence; `sdf_check_composition` (INV-MK-2 close); **stale-slot clear at (re)compose start** (S1 defect, step 6).
- `src/kernel/task/sdf_errors.hpp` — three new `SDF_ERR_*` codes.
- `src/kernel/task/tcb_control.cpp` — INV-ADM-15(c) anchors 15→16 + recorded revisit.
- `src/kernel/task/taskdefs.cpp` — `#if CONFIG_SUPERVISOR` KERNEL table row (prio 30, aperiodic), `sdf_role` passthrough to `register_daemon_ex`, per-row object budget, declarative composition gate in the pre-scan phase.
- `src/kernel/daemon/daemon_mgr.hpp` — `DaemonEntry.sdf_role`; `register_daemon_ex` trailing `sdf_role` parameter; `RestartOutcome`, `restart_index()`, `entry_count()`, `daemon_alive()`.
- `src/kernel/daemon/daemon_mgr.cpp` — restart body extracted into `restart_index(i)`; `restart_stale_daemons()` becomes the legacy loop over it (no behaviour change at OFF).
- `src/kernel/daemon/supervisor.hpp` **(new)** — contract: `main()`, `owns_restart()`, `service_pending()`, `epoch()`, `server_epoch(role)`, `record()`, `watched_count()`, `alive()`, `snapshot_reset()`.
- `src/kernel/daemon/supervisor.cpp` **(new)** — watch reconcile, DEATH_RECV drain, restart decision by SDF class, epoch publish, tick-tail poke service, R-MEM observation sink, fail-closed degradation.
- `src/kernel/task/scheduler_tick.cpp` — tick tail: `restart_stale_daemons()` gated on `!supervisor::owns_restart()`; add `supervisor::service_pending()` beside `mem_pressure::service_pending()`.
- `src/kernel/cap/cap_broker.hpp` — policy wire completion (`target_gen`), store/consult API, epoch + owner-death invalidation, `enforce_available()`.
- `src/kernel/cap/cap_broker.cpp` — bounded policy cache (supervisor-filled), cache-only consult, invalidation, real `SET/GET/CLEAR_POLICY` proxies, DAEMON dmesg rows.
- `src/kernel/syscall/syscall_handlers_cap.cpp` — one enforcement hook in `sys_cap_grant` behind `CONFIG_CAP_BROKER_ENFORCE` (0 default).
- `src/kernel/log/dmesg_catalog.hpp` — DAEMON +14…+22 catalog rows.
- `src/kernel/nexios_config.h` — `CONFIG_SUPERVISOR` (debug 1 / release 0), `CONFIG_CAP_BROKER_ENFORCE` (0/0), `CONFIG_SUPERVISOR_MAX_RESTARTS` (= `daemon::MAX_RESTART_COUNT` 10, the landed value).
- `userspace/cap-broker.c` — real policy store, `target_gen` echo, epoch purge, owner-death hygiene.
- `docs/specs/microkernel-transition.md` — §7.1, §8.7, §9.1, Appendix A record.
- `docs/specs/death-notify.md` — §Supervisor Protocol: the in-kernel M5 supervisor as first implementation + its reconcile/poll rule.

## INVARIANTS & CONCURRENCY BOUNDARIES

**INV-S1 — one supervision decision authority.** `supervisor::owns_restart()` is true iff
`CONFIG_SUPERVISOR` and the supervisor task is live (magic / id / generation re-resolved) and its
first watch-reconcile pass published readiness. While true the tick tail SHALL NOT call
`daemon::restart_stale_daemons()`; while false the tick tail keeps the pre-M5 poll. Exactly one
restart driver at any instant; the handover is a single lock-free atomic read, never a lock.

**INV-S2 — single mutation point per restart.** `daemon::restart_index(i)` is the only restart
mutator (ELF load, `set_edf_exempt`, `add_task_err` destroy-on-deny, `restart_count`, pid cell,
`on_restart_fn` → `sdf_rebind` + the role service-epoch hook). Both callers use it; there is no
second copy of the body. Re-entrancy is benign by construction: a second caller sees
`pid != 0 && daemon_alive(pid)` and skips.

**INV-S3 — watcher identity and slot accounting.** Only the supervisor task (self-designating) holds
watches; `DeathNotify::watch` authority (`actor.id == sup`) is used unchanged. Watch count ≤
`CONFIG_MAX_DAEMONS` (16) ≤ `CONFIG_CAP_MAX_DEATH_WATCHES` (32) — §7.3, §10 D8. Every slot
acquired is released exactly once (`recv` / `unwatch` / registry reset), so
`ResourceTracker::track_death_watch_add/remove` stays balanced across a kill/restart cycle.

**INV-S4 — reconcile is idempotent and self-healing.** Each pass: (1) drain `recv()` to exhaustion,
(2) for every managed entry whose live `(pid, generation)` differs from the recorded pair,
`unwatch(recorded_pid)` then `watch(live_pid)`, (3) record. State is derived from live task state
every pass, so a test-isolation snapshot reset (which calls `DeathNotify::snapshot_reset()`) needs no
supervisor hook — the `mem_pressure` precedent (test_isolate.cpp:1939–1944).

**INV-S5 — Q4 observability ≤ 2 ticks.** The death latch is synchronous at the funnel
(`publish_task_death`); the pulse READY-marks the supervisor (prio 30 = highest SDF priority) and the
next tick applies the switch (≤ 1 tick; ≤ 2 on the retained / #516 path). The supervisor stamps
`last_observed_tick = arch::Timer::ticks()` at `recv()` for the bound assertion. **No new latch
path and no new funnel call site** — §9.1 / INV-MK-6 stay as they are.

**INV-S6 — cap-broker consult never runs on a client's queue.** The policy *cache* is read-only for
every caller (lock-free word + epoch pair); it is *filled* only by the supervisor (a kernel task whose
queue is drained) through `cap_broker_rpc`. Rationale: `IPC::send_sync` pops the oldest queued
message and has no reply matching (LEARNINGS #296) — an in-syscall consult would eat a client's
pending non-reply. Enforcement therefore fails **closed on a cache miss**, latches a miss counter, and
the supervisor refreshes before the retry.

**INV-S7 — invalidation is identity-based, not timer-based.** A cached word is valid only while
`entry.epoch == cap_broker_epoch()` **and** `entry.sup_epoch == supervisor::epoch()` **and**
`entry.target_gen == live generation`. The supervisor's restart action (a) calls the role
`on_restart_fn` (which bumps `cap_broker_epoch()` for the broker row), (b) bumps
`supervisor::epoch()`, (c) calls `cap_broker_note_dead_owner(dead_id, dead_gen)` — the first
production caller of a function that is dead code today.

**INV-S8 — lock / IRQ discipline.** The supervisor task never takes `scheduler_lock_`, never runs in
ISR context, and holds no spinlock across IPC, `elf::load` or `reschedule` (§11.1). The tick-tail
`supervisor::service_pending()` takes **no** lock (atomic reads + `Notify::notify`), exactly like
`mem_pressure::service_pending()`, and runs in the documented lock-free tail.

**INV-S9 — SCOPE FENCE: what M5 deliberately does NOT do (normative, mirrors §8.7 item 3).**

| Not in M5 | Lands | Why it is recorded rather than silently missing |
|---|---|---|
| Revoke-then-retype restart (revoke the dead PD's derivations, retype from its Untyped, re-`sdf_compose`) | M12 | needs M11 object model + Untyped quota; M5 keeps the §8.7 interim (dispose = the corpse's own CNode teardown, re-mint = `sdf_rebind` into the respawned TCB) |
| Revoke of *other* holders' caps on death (§10 D4) | M12 | M5 mints into a fresh CSpace; other holders keep their (now dead-target) caps and fail closed on use |
| N2/N3-driven stop in the restart path (TCB_SUSPEND/RESUME 100/101, landed #557) | M12 | the mechanism exists; the supervisor holds no `TcbCap` and Q9's supervised-set membership check is a composition-time table M12 builds |
| Q12 two-phase recovery for critical death (fail-safe drive + reboot + reboot-loop guard) | watchdog work / M12 | supervisor death is critical (§9.3); M5 **degrades and reports** (INV-S10) and invents no reboot policy |
| Backoff policy and restart-policy numbers (§8.7 item 3: "maximum restarts, backoff — values TBD at API freeze") | API freeze | M5 reuses the landed `MAX_RESTART_COUNT = 10`, backoff = none, both marked TBD in the dmesg text and the spec note |
| Composed Notification cap / `CapKind::NOTIFY`, per-row channel grants | M12 | M5's channel is the TCB's embedded `notify` (in-kernel); the row *declares* the channel, it does not mint it |
| mem-mgr, fail-safe rows, pressure-driven policy | #193 M4/M12 | only the observation sink is consumed (INV-S11) |

**INV-S10 — fail-closed everywhere, no wedge.** Watch install failure ⇒ the PD is recorded
`unwatched`, reported (DAEMON+17 ERROR) and covered by the supervisor poll scan plus the tick-tail
poke; it is never silently assumed supervised. Restart failure (outcome ≠ OK) ⇒ reported (DAEMON+16),
counted, entry left dead, loop continues. Supervisor death ⇒ `owns_restart()` false ⇒ the legacy
tick poll resumes (DAEMON+21 ERROR, one-shot); no restart loop, no panic, no hang. Registry exhaustion
(§10 D8) ⇒ closed and reported, never a crash.

**INV-S11 — R-MEM observation sink, not policy.** The supervisor self-registers via
`mem_pressure::register_supervisor(*self)` and, on a pressure pulse, copies `mem_pressure::record()`
into its counters plus one DAEMON WARN. It drives **no** fail-safe and retypes nothing (#193 §9
explicit non-goal at this step).

**INV-S12 — arch-neutral by construction (INV-MK-10).** No arch conditional in any new or changed
line; the supervisor is tick / notify / scheduler general. Three-arch link plus `arch_aarch64` and
`arch_riscv64` registry legs are the parity evidence.

## STEP-BY-STEP CHANGES

1. `sdf_errors.hpp`: add `X(RESTART_CLASS_MISSING, 5, ...)`, `X(FAILSAFE_MISSING, 6, ...)`,
   `X(COMPOSITION_EXCEEDED, 7, ...)` to `SDF_ERROR_CODES` (the X-macro regenerates `error_string`).
   No existing enumerator is renumbered.

2. `boot_sdf.hpp`: append `SUPERVISOR = 15` to `PdRole` (last, truncation-safe),
   `kPdRoleCount = static_cast<uint64_t>(PdRole::SUPERVISOR) + 1`, `static_assert(kPdRoleCount == 16)`.
   Add `enum class RestartClass : uint8_t { Critical = 0, Restartable = 1, Client = 2 }`,
   `enum class ChannelKind : uint8_t { DEATH_NOTIFY = 0 }` and
   `struct ChannelSpec { ChannelKind kind; uint32_t reserved = 0; }`.

3. `boot_sdf.hpp`: extend `RowBounds` with **demand** fields beside the existing bounds —
   `declared_caps`, `declared_channels`, `declared_watches`, `declared_untyped` (all
   value-initialised, §10.3) — and document that the bound members are ceilings while the declared
   members are what §7.1 requires the row to state. Declare `RowBounds sdf_role_bounds(PdRole)`
   (unchanged signature), `RestartClass sdf_role_restart_class(PdRole)`,
   `bool sdf_role_failsafe(PdRole, uint32_t &bit_out)`,
   `uint64_t sdf_role_channels(PdRole, ChannelSpec *out)`,
   `bool sdf_check_composition(errors::SdfError &err_out)`.

4. `boot_sdf.cpp` — `sdf_row()`: add `case PdRole::SUPERVISOR: return 0;` (policy-only, zero-cap by
   structural rule, like CAP_BROKER / PROC_MGR / TIMER_SRV). `sdf_zero_caps_allowed()` and
   `sdf_policy_only()`: add `role == PdRole::SUPERVISOR`. `pd_owns_device()`: add SUPERVISOR to the
   policy-only arm (returns false).

5. `boot_sdf.cpp` — `sdf_role_bounds()`: keep `max_caps = kMaxCapsPerRole` (8) and
   `object_budget = CONFIG_MAX_PER_TASK_OBJECTS` for every existing row (the `test_sdf_bounds`
   boundary sweep asserts "every row admits exactly max_caps"); set the SUPERVISOR row to
   `object_budget = CONFIG_MAX_PER_TASK_OBJECTS_INFRA` (256, Q7), `untyped_quota = 0` (no retype
   path before M12), `death_watches = CONFIG_MAX_DAEMONS` (16 — the watched set is the daemon table,
   not the role count; 16 ≤ 32 leaves the §10 D8 spares), `declared_caps = 0`,
   `declared_channels = 1`, `declared_untyped = 0`. Every other row: `declared_channels = 0`,
   `declared_watches = 0`, `declared_untyped = 0` (values-only; no new numbers).

6. `boot_sdf.cpp` — **(S1 defect fix) clear the persisted slot cells at (re)compose start.** Today
   `g_role_slots` / `g_role_gens` / `g_role_slot_count` are written only on success
   (boot_sdf.cpp:860–868) and are **not** cleared at entry, so a failed `sdf_rebind` leaves the dead
   PD's `(slot, gen)` pairs published and `sdf_role_cap()` keeps conveying them to the new PD.
   Insert, *before* the `count == 0` early return and before the SHM / frame clears:
   `g_role_slot_count[role_idx0] = 0;` plus a `kMaxCapsPerRole` sweep setting `g_role_slots[i] = -1`
   and `g_role_gens[i] = 0`, guarded by `role_idx0 < kPdRoleCount`. Result: after any failed compose
   the role publishes nothing and the BIND path keeps its raw fallback.

7. `boot_sdf.cpp` — `sdf_check_bounds()`: keep the exact error **precedence** the QE class asserts
   (test_sdf_bounds.cpp:64–97): (a) `count > 0 && specs == nullptr` ⇒ BOUND_EXCEEDED;
   (b) `count > bounds.max_caps` ⇒ ROW_TOO_WIDE; (c) `count + kRowReservedSlots > CONFIG_CSLOT_COUNT`
   ⇒ CSPACE_EXCEEDED; then the new, non-conflated checks: (d) `bounds.object_budget >
   CONFIG_MAX_PER_TASK_OBJECTS_INFRA` ⇒ OBJECTS_EXCEEDED (the row ceiling must fit the
   `set_object_budget` clamp); (e) `bounds.declared_watches > CONFIG_CAP_MAX_DEATH_WATCHES` ⇒
   BOUND_EXCEEDED; (f) `bounds.declared_untyped > CONFIG_CAP_MAX_UNTYPED` ⇒ BOUND_EXCEEDED;
   (g) `bounds.declared_channels > kMaxChannelsPerRole` ⇒ BOUND_EXCEEDED. **Remove** the old
   `count > row.object_budget` line (cap count compared against an object budget) — that conflation is
   why INV-MK-2 reads PARTIAL.

8. `boot_sdf.cpp` — **`sdf_check_composition()` (the exact INV-MK-2 close).** Pure, no locks, no
   state. Iterate `r = 0 … kPdRoleCount-1` and compare against §7.3:
   `sum declared_untyped ≤ CONFIG_CAP_MAX_UNTYPED` (64; the #193 Q-1 pre-check, so a future mem-mgr
   row cannot over-demand the system-wide Untyped bound);
   `sum declared_watches ≤ CONFIG_CAP_MAX_DEATH_WATCHES` (32; §10 D8's "split the supervisor or raise
   the bound" becomes a compose-time refusal); per row `declared_caps + kRowReservedSlots ≤
   CONFIG_CSLOT_COUNT` and `object_budget ≤ CONFIG_MAX_PER_TASK_OBJECTS_INFRA` (re-validated, no row
   skipped). Refusal ⇒ `SDF_ERR_COMPOSITION_EXCEEDED` (or the specific per-row code). Additionally
   require a restart class for **every** role (else `SDF_ERR_RESTART_CLASS_MISSING`) and, for every
   `Critical` / `Restartable` row, a declared fail-safe contribution (else
   `SDF_ERR_FAILSAFE_MISSING`) — §9.3 R-MEM: "sdf_compose rejects a description without one for
   restartable/critical members".

9. `boot_sdf.cpp` — `sdf_role_restart_class()`: one `switch` over all 16 roles, values straight from
   §9.3 — SUPERVISOR ⇒ `Critical`; SERIAL, KBD, RTC, FB, BLOCK, NET, VFS_SRV, BLOCK_SRV, TERM_SRV,
   LOG_SRV, CAP_BROKER, WDOG_MON, PROCFS_SRV, PROC_MGR, TIMER_SRV ⇒ `Restartable`. The `Client`
   enumerator is declared for §9.3 completeness but is unreachable from this function (applications are
   not composed); a role value outside the enum returns `Critical` (fail closed, never Restartable).
   `sdf_role_failsafe()` answers the "declared" boolean the compose check needs, with a
   `// M12: payload columns` marker for the safe-output / quiesce columns. `sdf_role_channels()`:
   SUPERVISOR returns 1 × `{ChannelKind::DEATH_NOTIFY}`, every other role 0.

10. `tcb_control.cpp`: update both static_asserts (lines 44–51) to the 16-role anchor and extend the
    recorded revisit comment: the M5 supervisor is a **kernel task**, so Q9's "never kernel tasks"
    exclusion already refuses TCB_SUSPEND/RESUME against it, and it gains no Untyped possession so
    layer (b) does not fire either. No predicate change.

11. `daemon_mgr.hpp`: (a) `DaemonEntry` gains `uint8_t sdf_role = 0xFF;` (0xFF = no SDF row — the
    non-composed daemons vfsd / iocd / watchdogd / ramdiskd); (b) `register_daemon_ex()` gains a
    trailing `uint64_t sdf_role = 0xFF` parameter (source-compatible; the one caller at
    taskdefs.cpp:873 passes `def.sdf_role`); (c) new `enum class RestartOutcome : uint8_t { OK,
    NOT_STALE, LIMIT, MISSING_IMAGE, BAD_ELF, LOAD_FAILED, ADMISSION_DENIED, INDEX_RANGE }`;
    (d) `RestartOutcome restart_index(uint64_t index)`, `uint64_t entry_count()`,
    `bool daemon_alive(uint64_t pid)` (the existing TU-local `daemon_task_live` promoted — the
    supervisor must not fork the predicate); (e) document that `restart_count` semantics are unchanged.

12. `daemon_mgr.cpp`: move the body of the `restart_stale_daemons()` loop (lines 176–328) verbatim into
    `restart_index(i)`, returning a typed outcome at every existing `continue` (limit ⇒ LIMIT, missing
    file ⇒ MISSING_IMAGE, bad ELF ⇒ BAD_ELF, `elf::load` failure ⇒ LOAD_FAILED, admission deny ⇒
    ADMISSION_DENIED, live pid ⇒ NOT_STALE, success ⇒ OK), keeping every serial line and every dmesg row
    byte-identical. `restart_stale_daemons()` becomes
    `for (i = 0; i < num_daemons_; ++i) (void)restart_index(i);` — no behavioural delta for the legacy
    path.

13. `taskdefs.cpp`: register the row inside `#if CONFIG_SUPERVISOR` —
    `{"supervisor", TaskType::KERNEL, true, kernel::supervisor::main, nullptr, 30, 0, 0, 0, 0, 0,
    nullptr, nullptr, nullptr, 1, 0, false}` — placed after the proc-mgr row so every SPORADIC_SERVER row
    already exists when the supervisor first runs and earlier PIDs stay stable. `priority = 30` is the M5
    declaration (highest SDF priority: max existing row 20, harness 10, `CONFIG_PRIORITY_CEILING` 127);
    `period_ticks = 0` ⇒ aperiodic ⇒ admission-exempt by I-4, no deadline entry, wake source = death /
    pressure pulse plus the tick-tail poke. Pass `def.sdf_role` into `register_daemon_ex` for server
    rows. In the KERNEL spawn arm, for the supervisor row only, call
    `task->set_object_budget(sdf::sdf_role_bounds(sdf::PdRole::SUPERVISOR).object_budget)` (256, Q7) —
    the KERNEL arm never runs `sdf_compose`.

14. `taskdefs.cpp` — declarative composition gate in the **pre-scan** phase (after the ELF pre-scan,
    before the spawn loop): `errors::SdfError sdf_err; if (!sdf::sdf_check_composition(sdf_err))` ⇒ one
    DAEMON+19 ERROR carrying the code and the offending count, then **continue boot** (fail closed per
    row: `sdf_compose`'s per-row `sdf_check_bounds` still refuses individual rows, so nothing starts
    on an unchecked composition). The call is legal in every build because the two bound helpers compile
    unconditionally — state that in the code comment.

15. `supervisor.hpp` (new): `constexpr uint64_t kSupervisorPriority = 30;`;
    `struct ServerRecord { uint64_t pid; uint32_t generation; uint32_t epoch; uint32_t restarts;
    uint32_t denied; uint64_t last_death_tick; uint64_t last_observed_tick; uint64_t pressure_count;
    uint8_t watched; uint8_t restart_class; }`; `void main();` (kernel entry, never returns);
    `bool owns_restart() noexcept;` `void service_pending() noexcept;` `uint32_t epoch() noexcept;`
    `uint32_t server_epoch(sdf::PdRole) noexcept;` `ServerRecord record(sdf::PdRole) noexcept;`
    `ServerRecord record_at(uint64_t index) noexcept;` `uint64_t watched_count() noexcept;`
    `bool alive() noexcept;` `void snapshot_reset() noexcept;` (test seam). The .cpp body sits inside
    `#if CONFIG_SUPERVISOR` (empty TU at OFF — the cap_broker / wdog_mon precedent) while the header
    exposes `#ifndef CONFIG_SUPERVISOR` no-op inlines so no call site needs an `#if`.

16. `supervisor.cpp` (new) — state: `g_slots[kPdRoleCount]` of `ServerRecord`, a parallel daemon map
    `g_entry_role[CONFIG_MAX_DAEMONS]` (entry → role, 0xFF = no row), `g_sup_pid`, `g_sup_gen`,
    `g_ready` (atomic), `g_epoch` (atomic, starts 1), every member explicitly initialised. `main()`:
    capture self via `Scheduler::current_task()`, ensure `notify` is initialised,
    `mem_pressure::register_supervisor(*self)`, then loop:
    (a) reconcile + drain (INV-S4) building `g_entry_role` from `daemon::get_entry(i).sdf_role`;
    (b) publish `g_ready = true` after the first successful pass;
    (c) `uint64_t pulse = 0; if (!self->notify.try_wait(&pulse)) { self->notify.wait(); }` — the waker is
    the death pulse, the R-MEM pulse, or `service_pending()`; a lost pulse is re-covered by the next
    tick-tail poke because `service_pending()` re-arms while a cell is still dead;
    (d) on every wake: drain `recv()` to exhaustion, restart each dead entry per its class (step 17),
    refresh the policy cache (step 21), handle a pressure pulse (INV-S11), loop. Never holds anything
    across `reschedule()`, never spins (§11.3).

17. `supervisor.cpp` — restart decision (per drained record and per poll-scan hit): role =
    `g_entry_role[entry]`; class = `sdf::sdf_role_restart_class(role)` when the role is a real row,
    else `Restartable` for role 0xFF (the non-composed daemons keep pre-M5 behaviour — a **documented**
    exception, not a fail-open: an out-of-range role value yields `Critical` ⇒ no restart + report).
    `Critical` ⇒ no restart + DAEMON+15 WARN (citing §9.3/Q12 "fail-safe drive deferred to M12").
    `Restartable` ⇒ `restart_index(entry)`; on OK bump `g_epoch` and `server_epoch[role]` (publish),
    record `last_observed_tick`; on any failure ⇒ DAEMON+16 ERROR with the outcome code, `denied++`,
    continue (no wedge). Then INV-S7c: `cap_broker_note_dead_owner(dead_id, dead_gen)` when
    `CONFIG_CAP_BROKER`. `restarts` mirrors `daemon::get_entry(i).restart_count` read-only — the
    daemon keeps the authority.

18. `supervisor.cpp` — `service_pending()` (tick tail, no locks): resolve `g_sup_pid` / `g_sup_gen`
    atomically, revalidate via `Scheduler::find_task` + magic + generation + non-terminated (the
    mem_pressure_notify.cpp:85–103 pattern verbatim); return when the slot is dead. Then scan the daemon
    table for an entry with `pid != 0 && !daemon_alive(pid)` or `pid == 0 && restarted_before`; on a hit
    `sup->notify.notify(DEATH_WAKE_PULSE)` and stamp `last_observed_tick`. Bounded by
    `CONFIG_MAX_DAEMONS`, allocation-free, idempotent (a repeated poke is a no-op).

19. `supervisor.cpp` — `owns_restart()` = `CONFIG_SUPERVISOR && g_ready` and the slot live (atomic,
    generation-checked). `alive()`, `epoch()`, `server_epoch()`, `record()`, `watched_count()` and
    `snapshot_reset()` (clears `g_ready`, keeps `g_epoch` monotonic like the mem_pressure slot —
    documented).

20. `scheduler_tick.cpp`: at line 1113 replace the bare call with
    `if (!kernel::supervisor::owns_restart()) { daemon::restart_stale_daemons(); }` and add
    `kernel::supervisor::service_pending();` immediately beside
    `mem_pressure::service_pending()` (line 1141), in the same lock-free tail. Comment the ordering: poke
    after the restart poll so a just-cleared cell is not double-poked.

21. `cap_broker.hpp/.cpp` — policy serving (#515):
    (a) **wire**: rename `CapBrokerRpc.rsvd2` → `uint32_t target_gen` in `cap_broker.hpp` **and**
    `userspace/cap-broker.c` (same offset and size; `static_assert(sizeof(CapBrokerRpc) <= 48)` stays);
    GET_POLICY replies carry `mask`; CLEAR_POLICY clears the entry.
    (b) **cache** (kernel): `struct PolicyWord { uint64_t target_id; uint32_t target_gen; uint32_t mask;
    uint32_t broker_epoch; uint32_t sup_epoch; uint8_t valid; }` in a bounded static array
    `kPolicyCacheSlots = 16` (== `CONFIG_MAX_DAEMONS`; linear probe, replace an invalid or oldest
    entry; no allocation; a Leaf `SpinLock` guards fill only).
    (c) **consult** `bool policy_allows(uint64_t target_id, uint32_t target_gen, uint32_t bit)`: read-only
    fast path — valid and epochs match and generation matches ⇒ return the bit; otherwise
    `miss_count++` and `return false` (deny, INV-S6). Never touches IPC.
    (d) **fill** `bool policy_refresh(uint64_t target_id, uint32_t target_gen)` — supervisor context only
    (documented; a debug ASSERT on the caller id is allowed): GET_POLICY via the existing
    `cap_broker_rpc` (bounded `kRpcGuardTicks` 5000), stamping `broker_epoch = cap_broker_epoch()` and
    `sup_epoch = supervisor::epoch()`; on RPC failure the entry stays invalid (fail closed) + DAEMON+22
    WARN.
    (e) **invalidation** `policy_invalidate_all()` plus the per-entry identity checks: called from
    `cap_broker_bump_epoch()`, from the supervisor epoch bump, and from
    `cap_broker_note_dead_owner()` (which now also invalidates entries naming that `(id, gen)`).
    (f) the two `-ENOSYS` probes become real: `cap_broker_probe_set_policy` / `cap_broker_probe_get_policy`
    perform SET / GET and are the production-reachable consult exercise at
    `CONFIG_CAP_BROKER_ENFORCE = 0`.
    (g) `bool enforce_available() noexcept` = `CONFIG_CAP_BROKER_ENFORCE && cap_broker_alive()`.

22. `syscall_handlers_cap.cpp`: at the top of `sys_cap_grant`, inside
    `#if CONFIG_CAP_BROKER && CONFIG_CAP_BROKER_ENFORCE` —
    `if (!cap_broker::policy_allows(current_id, current_gen, right_bit)) return
    static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);` (fail closed; the syscall face stays frozen per
    T-1/Q3). At `ENFORCE = 0` the block does not compile — no dead code, OFF build unchanged.

23. `nexios_config.h`: add `CONFIG_SUPERVISOR` (`#if defined(CONFIG_DEBUG) 1 #else 0`, the
    `CONFIG_PROC_MGR` precedent and §12's "each server lands behind `CONFIG_<X>_SRV`, default 0"),
    `CONFIG_CAP_BROKER_ENFORCE` (0/0), `CONFIG_SUPERVISOR_MAX_RESTARTS` (= `daemon::MAX_RESTART_COUNT`
    10 — the landed value; TBD at API freeze per §8.7 item 3), each with the file's
    `#ifndef` + 0/1 `#error` pair.

24. `userspace/cap-broker.c`: real store — `struct PolicyEntry { uint64_t target_id; uint32_t
    target_gen; uint32_t mask; uint8_t valid; } store[32];` (static, bounded). SET_POLICY (replace or claim a
    slot, refuse when full with `-ENOSPC`), GET_POLICY (echo `mask`, `-ENOENT` when absent),
    CLEAR_POLICY (idempotent, returns 0); each reply echoes `(op, epoch, owner_id, owner_gen,
    status_op)` exactly as today; `target_gen` is matched and a mismatch reads as absent; a request whose
    `epoch` is lower than the store's last-seen epoch purges every entry first; unknown ops keep the
    `-ENOSYS` default arm.

25. `dmesg_catalog.hpp`: add DAEMON +14 "Supervisor: watch install failed (registry full)" (ERROR),
    +15 "Supervisor: critical member died, restart withheld (Q12)" (WARN), +16 "Supervisor: restart
    failed" (ERROR), +17 "Supervisor: PD left unwatched" (ERROR), +18 "Supervisor: epoch published"
    (INFO), +19 "SDF composition demand exceeds a bound" (ERROR), +20 "Supervisor: pressure warning
    observed" (WARN), +21 "Supervisor: dead, legacy poll resumed" (ERROR), +22 "Cap-broker: policy consult
    failed (fail-closed)" (WARN).

26. Docs: `microkernel-transition.md` §7.1 (SUPERVISOR row present: prio 30, aperiodic interim,
    Untyped 0, watches 16, one DEATH_NOTIFY channel, class critical, demand check live ⇒ INV-MK-2
    PARTIAL → SATISFIED for the composed description with the M12 remainder named), §8.7 item 3 (M5
    interim landed; remainder = the INV-S9 table), §9.1 (supervisor observation consumer), Appendix A commit
    row. `death-notify.md` §Supervisor Protocol: "First implementation (M5): in-kernel supervisor task"
    plus the reconcile / poll rule (INV-S4, INV-S10).

## TEST STRATEGY

Dev lane writes **no** tests (test files are `testbed`-owned). QE stubs to name, all inside the existing
gate classes (§14 M5 names `servers` + `cap_broker` — no new class, no `tools/test-policy.tsv` row):

New `servers_supervisor` sub-group (`register_servers_supervisor_tests()` in test_registry.cpp, folded
into the `servers` aggregate beside `servers_daemon_restart`; test_expected_counts.hpp: new row, and
`servers` 74 → 74+N):
1. `sup_row_shape` — SUPERVISOR role exists, `sdf_row() == 0`, policy-only / zero-cap allowed, class
   `Critical`, one `DEATH_NOTIFY` channel, prio 30, `object_budget == 256`, watches 16.
2. `sup_composition_bounds` — `sdf_check_composition()` true on the shipped description; a synthetic
   over-demand (> 32 watches / > 64 Untyped) returns false with `SDF_ERR_COMPOSITION_EXCEEDED`; a role
   with no restart class / no fail-safe answers the specific code (closes INV-MK-2; supersedes the
   `mk_inv_static_bounds` placeholder).
3. `sup_watch_all_pds` — after boot `watched_count()` equals the number of live managed daemons,
   `owns_restart()` is true, and every live daemon PID appears in `record()` / `record_at()` with
   `watched == 1`.
4. `sup_observe_bounded` (the `mk_death_visible_bounded` sibling) — kill a restartable daemon under
   load; assert `record().last_observed_tick - death_tick <= 2` (Q4/§9.1) and tracker delta 0 after the
   cycle.
5. `sup_restart_cycle` — kill log-srv / term-srv / cap-broker (whichever is ON): the entry pid changes,
   `restart_count` increments, `supervisor::epoch()` and `server_epoch(role)` increase,
   `sdf_role_cap(role, i)` resolves to the **new** task's slots (step 6 fix), the row's composed cap count
   is unchanged, tracker delta 0.
6. `sup_restart_no_leak` — 10 kill/restart cycles of one daemon, tracker delta 0 after every cycle (#191
   acceptance 3 shape).
7. `sup_restart_class_denied` — a `Critical` role's death produces no restart and DAEMON+15; a
   role value outside the enum fails closed the same way.
8. `sup_watch_exhaustion_closed` — fill `DeathNotify` to 32 slots, then force a reconcile: DAEMON+17 is
   reported, the affected PD stays `watched == 0`, and the tick-tail poke still restarts it (no wedge);
   tracker delta 0 after `DeathNotify::snapshot_reset()`.
9. `sup_death_fallback` — kill the supervisor task itself: `owns_restart()` goes false, DAEMON+21
   fires once, and `daemon::restart_stale_daemons()` (tick path) resumes restarting — no hang, no panic.
10. `sup_pressure_sink` — `mem_pressure::latch(BUDGET_DENY)` + `service_pending()`: the supervisor
    records `pressure_count == 1` and one DAEMON+20 row; no fail-safe action (INV-S11).

`cap_broker` class (+4 → 10; test_expected_counts.hpp row 6 → 10):
11. `broker_b7_policy_roundtrip` — SET / GET / CLEAR against the live PD (no `-ENOSYS`);
    `target_gen` mismatch ⇒ `-ENOENT`; full store ⇒ `-ENOSPC`.
12. `broker_b8_consult_cache_epoch` — `policy_refresh` fills; `policy_allows` answers from cache with
    no RPC (assert via a broker-side op counter); `cap_broker_bump_epoch()` ⇒ the next consult denies
    (miss) until refresh; a dead broker ⇒ deny.
13. `broker_b9_owner_death_invalidate` — `cap_broker_note_dead_owner(id, gen)` invalidates the entry;
    a recycled id with a new generation never inherits the mask.
14. `broker_b10_epoch_on_restart` — the supervisor's restart of cap-broker bumps both epochs; a reply
    stamped with the pre-restart epoch is refused by the `cap_broker_rpc` identity check.

Existing classes to run per gate (§14 M5 plus regression for every touched seam):
- `servers` — the class gate (daemon restart, M1 funnel, new supervisor group).
- `cap_broker` — the class gate.
- `capability` — `sdf_check_bounds` / role-table / tcb_control anchors, F2/F4/F5 interplay.
- `ipc` — `DeathNotify` and `wake_reply_waiters_of` co-exercised by the kill cycles.
- `core_sched` — the `scheduler_tick.cpp` edit (restart gate + new service call).
- `core_memory` — the `sdf_compose` budget path (`set_object_budget` 256) and tracker balance.
- `drivers` — the `pd_restart_*` trampolines still reachable through `sdf_rebind`.
Three-arch evidence: `--arch {x86_64,aarch64,riscv64} --build debug` link green (ISO build) with the
`arch_aarch64` / `arch_riscv64` registry legs; the two gate classes run on x86_64 debug (the 2×3
matrix is the M6 pre-flip gate, not this step). Style gate: `make check-style` Errors 0.

## SIL 3 / SAFETY RISKS

- [S1] **`sdf_compose` publishes stale slot handles after a failed rebind** (boot_sdf.cpp:860–868,
  step 6): a restart failure leaves the dead PD's `(slot, gen)` in `g_role_slots` /
  `g_role_slot_count` and `sdf_role_cap()` conveys them to the respawned PD through BIND. The handle
  encodes the dead `cspace_id` so lookups fail closed (no authority widening), but the fresh PD silently
  loses its BIND handles and degrades to the raw fallback with no diagnostic. Mitigation: clear the cell
  before any mint and before the `count == 0` return, so a failed compose publishes nothing; asserted by
  `sup_restart_cycle`.
- [S1] **Two restart drivers race** if the tick-tail gate is wrong (INV-S1): a double respawn of one entry
  leaks an ELF image plus TCB and can double-bump an epoch under a client. Mitigation: one atomic
  `owns_restart()` read at one call site, `restart_index` idempotent on a live pid, epoch bumps only on
  OK; `sup_death_fallback` and `sup_restart_no_leak` (10 cycles) prove it.
- [S1] **A consult from client context would eat a pending message** (LEARNINGS #296): an in-syscall
  `cap_broker_rpc` pops the oldest queued message from the caller's queue with no sender matching, i.e.
  an enforcement consult could destroy a client's in-flight reply. Mitigation: the cache is
  supervisor-filled and client-read-only (INV-S6); the syscall path only reads the cache and **denies on a
  miss**; enforcement stays `CONFIG_CAP_BROKER_ENFORCE = 0` until F3-style sender matching lands.
- [S2] **Stale policy word serving authority after a broker restart** if one of the three identity legs
  (INV-S7) is missed. Mitigation: validity requires broker epoch AND supervisor epoch AND target
  generation; `bump_epoch` / `note_dead_owner` invalidate eagerly as a second line;
  `broker_b8` / `broker_b9` assert both directions (valid → invalid, and no reuse).
- [S2] **Watch-slot leak across a kill cycle** (`DeathNotify` 32 static slots, §10 D8): a slot left ACTIVE
  on a dead task never fires again and permanently consumes one of 32. Mitigation: reconcile unwatches by
  recorded pid before re-arming, `recv()` frees PENDING slots, and the ResourceTracker death-watch
  counter must net to zero per test (INV-S3) — `sup_restart_no_leak` asserts the count, not merely the
  absence of a crash.
- [S2] **Critical-member death silently masked as a normal restart** (§9.3/Q12): restarting the supervisor
  or (later) mem-mgr would violate the two-phase decision. Mitigation:
  `sdf_role_restart_class(SUPERVISOR) == Critical` ⇒ restart withheld + DAEMON+15, and the supervisor is
  not a daemon entry so `restart_stale_daemons()` can never pick it up.
- [S2] **A degraded (unwatched) PD read as supervised**: `record().watched == 0` must not mean "healthy".
  Mitigation: watch failure is reported (DAEMON+17) and the tick-tail poke covers the PD independently, so
  liveness never depends on free registry slots.
- [S3] `sdf_check_bounds` re-ordering could silently change the QE-asserted error codes
  (test_sdf_bounds.cpp:64–97). Mitigation: step 7 freezes the precedence (null → width → cspace → budgets)
  and keeps `max_caps == 8` for every row.
- [S3] Priority 30 and "aperiodic" are M5 declarations, not frozen API numbers (§7.1 asks for a
  budget/period; §8.7 item 3 leaves the policy values TBD). Recorded in the row, the spec note and
  `CONFIG_SUPERVISOR_MAX_RESTARTS`; no backoff value is invented.
- [S3] `supervisor::service_pending()` in the tick tail must stay lock-free and bounded (≤ 16 entry reads
  plus one poke). Mitigation: mirrors `mem_pressure::service_pending()` exactly; no locks, no allocation,
  no Logger call except the bounded dmesg push on a hit.

## OPEN QUESTIONS

- none blocking. Two values are deliberately recorded for owner / API-freeze decision rather than invented:
  (a) the restart-policy numbers §8.7 item 3 leaves "TBD at API freeze" — M5 reuses the landed
  `MAX_RESTART_COUNT = 10` with backoff = none; (b) the supervisor's eventual budget/period once it
  becomes a PD — M5 declares prio 30 + aperiodic. Both are flagged in the row comments and the §7.1 note
  for the plan audit to accept or redirect.
