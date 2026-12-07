# sync-srv — Sync Externalization Proxy (issue #565, F12)

Kernel proxy: `src/kernel/sync/sync_srv.{hpp,cpp}` (whole TU
`#if CONFIG_SYNC_SRV`). PD: `userspace/sync-srv.c`. Knob
`CONFIG_SYNC_SRV` (default debug 1 / release 0; OFF leg is the current
in-kernel `EventGroup` path verbatim). Debug flip at M15 (needs `srv_sync`
green + the Q6 closed list, spec §12); release leg stays 0 pending Q6.

## Wire

`SyncRpc`, 44 B (fits `CONFIG_IPC_FAST_PAYLOAD_BYTES = 48`):

| Field | SET | WAIT_ARM | BIND | CANCEL / OWNER_DEAD |
|---|---|---|---|---|
| `op` | SET | WAIT_ARM | BIND | WAIT_CANCEL / OWNER_DEAD |
| `flags` | 0 | CLEAR_ON_EXIT? | 0 | 0 |
| `epoch` | proxy epoch | proxy epoch | proxy epoch | proxy epoch |
| `owner_*` | caller id+gen (reply target) | waiter id+gen | caller id+gen | waiter/dead id+gen |
| `bits` | bits to apply | wanted bits | — | — |
| `arg0` | target id | client token (low 32) | wire version (1) | client token |
| `arg1` | target gen (low 32) | clear_on_exit (0/1) | — | — |
| `status` | reply: 0 / -errno | reply: 0 / -errno | reply: 0 / -EPROTO | — (no reply) |

Requests ride `msg.type = op` (torn-payload guard: type must equal body
op). Replies ride `MSG_TYPE_REPLY` to `owner_id` (the M3 rendezvous routes
by sender + live token stamp, so the reply target is always the caller —
the SET target rides `arg0/arg1`, never `owner_*`).

## Lifecycle / epoch / tombstones

- PID cell (`g_sync_srv_pid`), epoch (`g_sync_srv_epoch`, starts 1).
- BIND on first RPC per epoch (version gate, fail-closed on mismatch).
- `on_restart(pid)` stores the pid and bumps the epoch; the server purges
  all groups on a newer epoch.
- `note_dead_owner(id, gen)` latches from the death funnel (lock-free,
  no IPC, no dmesg); `drain_tombstones()` piggybacks one one-way
  OWNER_DEAD per latched owner on every RPC. Ring sized
  `CONFIG_SYNC_SRV_MAX_GROUPS` (= `CONFIG_MAX_TASKS`, F10 adopted sizing),
  drops counted (`tombstone_drops_total`, +22 row reported from task
  context, never from the funnel).

## Wake model

- The waiter parks on its own TCB notify with a tagged wake word
  (`kSyncSrvWakeTag | token`, token = per-wait stamp, never 0).
  `waiter_` registration gives immediate wake (no tick wait); a value
  stored between the Dekker recheck and the park is consumed by the
  error-returning wait — never slept through.
- Death cover: `reply_wait` tags armed for the whole park; the death
  funnel READY-flips via `wake_reply_waiters_of` (INV-MK-11) and the
  loop exits typed on the liveness recheck. A restart voids the arm via
  the epoch check.
- `blocked_in_recv` stays clear: a message arrival is not a wake event
  for this wait (the queue retains it for a later receive — no loss, no
  spurious wakeups).
- Sticky satisfaction: bits already present answer SATISFIED with no park
  (server-side, race-free with the kernel Dekker recheck).

## Foreign-pulse discipline (I6)

The TCB notify is shared (IRQ NOTIFY, death/pager pulses, syscalls
27/28). A non-matching word is held aside (never silently consumed) and
re-injected with `notify()` on every exit (OK or FAIL), so a later
NOTIFY_WAIT still observes it. The hold slot is last-wins, matching
Notify overwrite semantics. Past `kSyncWakeMismatchLimit`
(= `CONFIG_MAX_TASKS`) distinct mismatches the proxy cancels and fails
typed (+21 row). Stale own-tag wakes (token mismatch) are consumed and
counted (`stale_wake_drops_total`), never re-injected.

## Cancellation exactness

WAIT_CANCEL is one-way NONBLOCK (best-effort; the server may be dying —
a bounded wait would burn the guard on the exact path that must stay
fast). CANCEL carries the ARM token in `arg0` low32 and the server
disarms only on a token match (issue #565 audit S3-R3 b) — a late cancel
must never disarm a newer wait of the same owner. A stale armed
registration whose waiter is gone is harmless: the wake carries the dead
wait's token and the kernel rejects it, and the next SET re-keys the
group. Table-full answers `-EAGAIN` (typed end-to-end; no PD-side
counter — the kernel `SYNC+21`/`+22` rows are the evidence channel).
Forged-wire note (audit S3-R3 e): any task able to address the server PID
can forge `OWNER_DEAD`/`CANCEL` with a victim `(id, gen)` (raw IPC
bypasses the kernel proxy stamp) — same exposure as the timer PD's forged
`CANCEL_OWNERS`, no worse than the OFF leg where any task may
`sys_event_set` any target; out of the non-malicious-task threat model.

## Bounded wait (INV-MK-3)

Every kernel→server call is `send_sync_bounded_err` with
`CONFIG_SYNC_SRV_RPC_TIMEOUT_TICKS` (5000, Q5 interim guard). Expiry is
fail-noisy (+20 row) and typed, never a held block. Self-RPC (server
issuing 29/30) is refused typed.

## Parity table (OFF leg = comparator)

| Behavior | OFF (EventGroup) | ON (sync-srv) |
|---|---|---|
| SET unknown target | GENERIC_FAIL | GENERIC_FAIL |
| SET applies bits | immediate | immediate (group sticky) |
| SET before WAIT | WAIT returns at once | SATISFIED, no park |
| WAIT no bits | parks | parks (ARMED) |
| clear_on_exit=1 | matched bits cleared | matched bits cleared |
| clear_on_exit=0 | bits kept | bits kept |
| wanted=0 | parks (no match) | parks (no match) |
| no validate_id on SET | find_task only | find_task only |

## What stays in kernel (decided)

Notify wake, death funnel latch, restart/rebind, epoch, tombstones, PID
cell, RPC bound, reply validation, park discipline. Only the bit state +
matching policy move to the PD.

## Fault drill (diagnostic)

`syncfault` shell command (double-guarded `CONFIG_SYNC_SRV_FAULT_INJECT
&& CONFIG_SYNC_SRV`, verbatim `timerfault` shape): terminates the sync-srv
PD so the supervisor path (death-notify → restart → cap re-derive →
rebind, epoch +1) can be demonstrated. Debug-only; compiled out by
default (never shipped). ON-leg builddir recipe: `meson setup
build/meson-<arch>-syncfault --cross-file cross/<arch>-elf.txt
-Darch=<arch> -Dconfig_defs=-DCONFIG_SYNC_SRV=1,-DCONFIG_SYNC_SRV_FAULT_INJECT=1`
(meson array syntax — comma-separated; never reconfigure `build/meson-<arch>`).

## Pre-flip status

Knob 0 (shipped default): proxy TUs empty, handlers run the OFF leg,
no `TaskDef`/SDF row composed, `srv_sync` unwritten (QE testbed owns the
10 stubs + `core_sync_notify_remove_waiter` per plan-565 §TEST
STRATEGY). Flip (commit 4, policy-gated): `CONFIG_SYNC_SRV` debug 1 /
release 0 after `srv_sync` green + Q6 closed list + 2×3 matrix.
