# PLAN: F12 — sync-srv PD (EVENT_SET/EVENT_WAIT externalization behind `CONFIG_SYNC_SRV`, #565)

Source: planner subagent (session ses_dd909eb62ffejBSdn1to9z9a82), 2026-11-29. Issue #565, branch main, dev lane.

## AFFECTED FILES

- `src/kernel/nexios_config.h` — new knobs `CONFIG_SYNC_SRV` (default 0, both builds), `CONFIG_SYNC_SRV_MAX_GROUPS` (=`CONFIG_MAX_TASKS`, derived), `CONFIG_SYNC_SRV_RPC_TIMEOUT_TICKS` (5000, Q5 interim uniform guard), `CONFIG_SYNC_SRV_FAULT_INJECT` (0); paired `#ifndef` + value `#error` block next to the `CONFIG_TIMER_SRV`/`CONFIG_PROC_MGR` validation group.
- `src/kernel/task/boot_sdf.hpp` — append `PdRole::SYNC_SRV = 16` after `SUPERVISOR`; `kPdRoleCount` doc + `static_assert == 17`.
- `src/kernel/task/boot_sdf.cpp` — five `PdRole` switches gain a `SYNC_SRV` arm (`sdf_row` → 0 caps; `pd_owns_device` → policy-only group; restart class → `Restartable`; failsafe → true); `sdf_zero_caps_allowed` + `sdf_policy_only` gain `SYNC_SRV`; both compose-gate macro lists gain `CONFIG_SYNC_SRV`.
- `src/kernel/task/tcb_control.cpp` — INV-ADM-15(c) tripwires: `SUPERVISOR + 1 == kPdRoleCount` → `SYNC_SRV + 1 == kPdRoleCount`, literal 16 → 17; comment records Q9 gate stays property-based (no Untyped, no SUPERVISOR scope).
- `src/kernel/task/taskdefs.cpp` — new `TaskDef` row for sync-srv (SPORADIC, prio 20, period 10, appended after proc-mgr before supervisor) under `#if CONFIG_SYNC_SRV`; `pd_restart/pid/set_sync_srv` helpers; `server_params_valid` ceiling → `SYNC_SRV`; any-server macro list gains `CONFIG_SYNC_SRV`.
- `src/kernel/task/task.hpp` — new TCB field `sync_srv_wait_token = 0` (owner-written, memset-zero disarmed).
- `src/kernel/sync/notify.hpp/.cpp` — add `bool remove_waiter(TaskControlBlock&)` (generation-checked detach, mirrors `EventGroup::remove_waiter`).
- `src/kernel/sync/sync_srv.hpp` (new, `#if CONFIG_SYNC_SRV`) — `SyncSrvOp` (BIND/SET/WAIT_ARM/WAIT_CANCEL/WAKE/OWNER_DEAD/LOOPBACK), flags, `SyncRpc` (static_assert ≤ 48 B), wake tag `kSyncSrvWakeTag`, wire version 1, mismatch limit = CONFIG_MAX_TASKS, PID/epoch/RPC/restart/dead-owner/syscall-srv API.
- `src/kernel/sync/sync_srv.cpp` (new, whole TU `#if CONFIG_SYNC_SRV`) — PID cell, epoch, tombstone ring[16] + drops, `sync_srv_rpc` (self-RPC refusal, NO_SERVER, bounded `send_sync_bounded_err`, timeout→RPC_BOUND dmesg, full reply identity validation), `sys_event_set_srv` (find_task parity, no validate_id), `sys_event_wait_srv` (token stamp, ARM→park loop with Dekker recheck, foreign-value restore + capped retry, server-gone→WAIT_CANCEL best-effort + typed fail, WEDGE exit arms = timer-srv `wait_for_fire` set).
- `src/kernel/syscall/syscall_handlers_sync.cpp` — both bodies become `#if CONFIG_SYNC_SRV` → proxy / `#else` → current code verbatim (OFF comparator leg).
- `src/kernel/task/task.cpp` — death-funnel `note_dead_owner(id, gen)` latch after timer-srv latch, `#if CONFIG_SYNC_SRV`, lock-free, no IPC.
- `userspace/sync-srv.c` (new) — static group table (one per owner, `SYNC_MAX_GROUPS` = `CONFIG_MAX_TASKS` + shape assert), main loop `ipc_recv_timeout(rbuf,64,0)` forever, SET/WAIT_ARM/WAIT_CANCEL/OWNER_DEAD/LOOPBACK dispatch, sticky bits, clear_on_exit, tagged-notify wake, disarm, typed errors, no allocation, no locks, no 29/30 self-calls.
- `docs/specs/sync-srv.md` (new) + `docs/specs/microkernel-transition.md` (§7.1, §13.3 `srv_sync`, §15 F12, Appendix A).

QE/testbed (dev writes none): `test_srv_sync.cpp` class `srv_sync` (10 stubs), registry + expected-counts rows, `srv-testhistory.txt` via `test_history.py auto:srv_sync`.

## INVARIANTS

I1 OFF-leg identity (compile-time only, no runtime knob branch). I2 caller-context park (server never parks for caller, no scheduler services from PD). I3 bounded RPC (5000-tick interim, typed fail-closed + dmesg). I4 one waiter per group (single registration field). I5 wake never droppable (notify store + READY flip, non-zero tag, collision-free). I6 shared-notify discipline (restore + re-park, retries ≤ CONFIG_MAX_TASKS, then cancel + typed fail). I7 WEDGE exit arms (RUNNING/dequeue/reply_wait clear/remove_waiter/budget restore/IRQ restore on every path). I8 lock order (notify lock only, no scheduler lock across reschedule). I9 parked liveness via INV-MK-11 `wake_reply_waiters_of`. I10 zero RT allocation (static tables, ring 16 + counted drops). I11 generation safety (owner id+gen + epoch + op echo). I12 SDF demand unchanged (0/0/0, sums within bounds). I13 ceiling saturation recorded (16 rows == CONFIG_MAX_DAEMONS; SUPERVISOR watches 16; F13–F15 raise is owner/F9 decision, not this issue). I14 no arch conditional (shared C++ only).

Build order: commit 1 = knobs + SDF + tripwires + notify.remove_waiter (green, knob 0); commit 2 = proxy + gating + funnel latch (knob 0); commit 3 = PD + docs (knob 0); commit 4 (separate, policy-gated on QE green) = flip debug 1 / release 0.

## TEST STRATEGY (QE-owned stubs, class `srv_sync`, 10 tests)

off_leg_parity, set_wait_roundtrip, bits_sticky_no_lost_set, clear_on_exit, parity_matrix, rpc_bound (fault-inject), crash_restart (kill → typed wake → rebind + epoch +1, tracker 0), group_table_full (−EAGAIN), dead_owner_reclaim, stale_wake_token (+ foreign pulse restore). Plus `core_sync_notify_remove_waiter` in core_sync. Gates per arch: core_sync, ipc, core_sched, servers, deadline, capability, selftest; knob-ON adds srv_sync, proc_elf, storage.

## RISKS

S1: parked hang on death; stale self-registration; wake loss; WEDGE breach; shared-notify interference; parity drift; ceiling saturation. S2: tripwire literals; partial PdRole coverage (‑Wswitch enforces); TCB growth (static_assert); reply spoof; self-RPC; tombstone overflow. S3: wire-version drift; doc drift. Mitigations per planner text (verbatim in audit record).

## OPEN QUESTIONS

Q-A wake primitive: NOTIFY(27) tagged nonce on caller TCB + `Notify::remove_waiter` (plan default) vs server→client wake message + `blocked_in_recv` park (no primitive change, droppable on full queue). Blocks proxy steps. Q-B spec placement: full §8.11 subsection vs §7.1/§13.3/§15 rows only. Blocks docs shape only.
