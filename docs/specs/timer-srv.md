# timer-srv — Timer/Event Externalization Proxy (issue #194)

Shipped contract (`CONFIG_TIMER_SRV` default 1, issue #194 M6): the
userspace timer-srv PD serves the complete POSIX time surface
(CLOCK_GETTIME/NANOSLEEP/TIMER_*/TIMERFD_*) and `time/timer_srv.cpp`
proxies it. `CONFIG_TIMER_SRV=0` is retired with a compile-time `#error`;
the in-kernel POSIX timer/timerfd registries and the OFF handler bodies
are deleted (INV-T7 single compile path). Only the kernel-internal
timed-park sleep registry (`PosixTime::sleep_arm/sleep_cancel/sleep_fire/
drain_owner/reapply_wakes/snapshot_reset` + value conversions) stays in
`time/posix_time.cpp` (INV-T2-R: park_lock, task cleanup, tick re-apply).

## Wire

48 B `TimerRpc` (`timer_srv.hpp`, fits `CONFIG_IPC_FAST_PAYLOAD_BYTES`):
op/flags/rsvd/epoch/owner_id/owner_gen/timer_id/value_ns/interval_ns/
clock_id/status/rsvd2. Wire v2 ops: BIND(0), CLOCK_GETTIME(1),
TIMER_CREATE(2), TIMER_SETTIME(3), TIMER_DELETE(4), TIMERFD_CREATE(5),
TIMERFD_SETTIME(6), CANCEL_OWNERS(7), ANCHOR_PUSH(8), TIMERFD_EXPIRED(9,
server→kernel fire only), SLEEP_REQUEST(10), SLEEP_CANCEL(11),
TIMER_GETTIME(12). `static_assert(sizeof(TimerRpc) <= 48)` both sides;
kernel stamps `kSrvWireVersion = 2` in BIND, the server rejects mismatch
with `-EPROTO` (fail-closed, never guesses).

Flags: bit0 DEGRADED (RTC unavailable, tick-derived), bit1 RTC_NEVER
(device absent — riscv no-goldfish refuses the mtime-1970 lie), bit2
STALE_TOKEN (named slot missed). Message types (INV-D5): sync RPC replies
use `0xF0000002` (`kTimerSrvReplyType` / `MSG_TYPE_REPLY`), async fire
events (`TIMERFD_EXPIRED`, `SLEEP_REQUEST`) use `0xF0000003`
(`kTimerSrvEventType` / `MSG_TYPE_EVENT`). Sync reply matching requires
type + sender + op echo + epoch + owner (`rpc_once` / `check_reply`), and
the kernel reply selectors take a `reply_type` filter (0 = wildcard for
all other IPC callers) so a queued fire event can never be consumed as a
sync RPC reply; async waiters match type + token + epoch + owner.

## Lifecycle / epoch / tombstones

- PID cell (`set/get_timer_srv_pid`); `alive()` = present and not
  TERMINATED/REAPED.
- Epoch bumps on `on_restart`, snapshot reset, boot table; server purges
  all slots on epoch increase (fail-closed reset). BIND re-runs per epoch
  (version gate) and re-rendezvouses rtc-pd (`pd_bind_rtc` +
  `pd_rtc_push_epoch`, task context only — restart hooks run in tick).
- Teardown path (`TaskControlBlock::cleanup`) only appends (owner_id, gen)
  to a bounded (16) lock-free tombstone ring; the next proxy RPC drains
  it one-way (`CANCEL_OWNERS`, NONBLOCK, no reply — the server sends none,
  so a bounded wait would only burn the guard and litter the client
  queue). Ring-full drops the NEWEST (code is truth) and counts
  `tombstone_drops_total_` (§8.4/§10 D6: counted and reported).
- Replies validated on (server pid, epoch, owner id+gen, timer id+slot
  gen); mismatch is re-queued (never eaten) or dropped at the INV-T5
  site, never consumed.
- Timer table bounds mirror each other (`CONFIG_TIMER_SRV_MAX_TIMERS` 50 /
  `_MAX_TIMERFDS` 32 = server `TIMER_SRV_MAX_*`); mismatch is a BIND
  `-EPROTO`, never an index overflow.

## Wake model (server)

Fire-due FIRST on every wake (including spurious), then the wait:
`timeout_ticks = ceil((earliest - now) / ns_per_tick)` with overflow-safe
ceil (`(a/b) + ((a/b) != 0)`), clamped to `[1, kMaxWaitTicks]`
(`kMaxWaitTicks = 4000`). `timeout_ticks == 0` means block-forever, so a
due deadline with no further traffic would hang server + client forever
if 0 were passed for a live deadline — the clamp floor is 1 exactly for
that case; idle (no deadline) blocks forever and is purely
message-woken. Boot tick-rate calibration is bounded (64 iterations,
division-by-zero guarded → 1 ms/tick + DEGRADED).

Unarmed sentinel (INV-D2/D3): `deadline_ns == 0` means "occupies a slot,
not armed" in `g_timers`, `g_timerfds` and `g_sleeps` (set by
TIMER_CREATE / TIMERFD_CREATE / SETTIME(value=0)). `tmr_fire_due` skips
`deadline_ns == 0` (an unarmed slot never fires, never auto-deletes,
never bumps its generation) and `tmr_next_deadline` skips it too (an
unarmed slot never makes `best` 0; `tmr_next_deadline() == 0` iff no
armed deadline exists).

## Cancellation exactness (INV-T5)

Every server-issued client event carries
`token = (owner_id, owner_gen, slot, slot_gen, epoch)`. The kernel drops
any event whose token does not match the live registration before waking
anybody: the vnode carries the server-issued `(slot, slot_gen)` opaquely
in its tag (never a kernel deadline table — INV-T2 holds);
`timerfd_read_entry` compares event token vs tag (stale reuse and
post-delete in-flight events die there). A freed slot bumps `slot_gen`
(timerfd disarm also bumps and returns the new token; the kernel
re-tags the vnode before re-arming). Plain-timer disarm does not bump
(the opaque handle stays re-armable; plain timers have no async
in-flight events). `timer_delete`/close frees the registration first.

Timerfd expiry is deliver-and-clear per period: each expiry is delivered
exactly once; periods that pass between reads arrive as one fire per
period (counts split across reads, never lost, never doubled).

## Anchor (wall clock)

`rtc-pd` feeds the server (`ANCHOR_PUSH`: value_ns = wall ns,
interval_ns = mono ns at read, flags = `RTC_NEVER` when the device is
absent). INV-D4 — monotone offset floors on both sides: the server keeps
`g_anchor_off_ns = max(0, wall_ns - mono_ns)` (a lagging RTC sample holds
the floor and counts `g_rewind_events`; a forward sample raises it) and
reports the clamped pair `(mono_ref + floor, mono_ref)`. The kernel keeps
one atomic floor `g_anchor_offset_ns` updated by a bounded CAS-max in
`publish_anchor` (`anchor_ns - mono_at_anchor_ns`, never lowered); the
lock-free `anchor_realtime_ns()` returns `sat_add(ns_monotonic(), floor)`
— monotone in both arguments by construction. `anchor_invalidate()`
(rtc-pd restart path) clears validity only, never the floor, so an
invalidate/refresh/re-feed cycle can never step CLOCK_REALTIME backwards.
Boot fallback (one RTC read) covers early boot; the cell refreshes by
poll-on-stale (sync proxy RPCs and REALTIME/GETTOD while invalid,
bounded fail-closed). No client ever blocks on a wall-clock read; no
per-tick broadcast exists.
MONOTONIC answers from the HRT clock directly (no RPC — this is also
what lets the server itself call `clock_gettime` without recursing).

Degraded mode: no anchor (or `RTC_NEVER`) serves REALTIME as
tick-derived ns-since-boot with DEGRADED set; a later anchor push clears
it and resyncs forward monotonically (never backwards).

## Bounded wait

Sync RPCs: `IPC::send_sync_bounded(dest, msg, reply, timeout_ticks,
reply_type)` with guard `kRpcGuardTicks` (5000) and typed reply matching
(`reply_type = kTimerSrvReplyType`; trailing default 0 = wildcard for all
other IPC callers). Expiry returns false (`-EAGAIN` at the syscall) —
never a silent success, never a held block.

Async waits (`nsleep_wait`, `timerfd_deliver`): BLOCKED + dequeue +
reschedule (§11.1/§11.2), no locks held, no kernel timer. Wakers: (a)
the server's expiry message (arrival wakes via `blocked_in_recv`, never
cleared by send; Dekker recheck under the publish guard), (b) server
death (death-wake via `reply_wait` tags → `-EINTR` for sleep, `-EAGAIN`
for timerfd reads). Stale queue traffic is re-queued, never eaten;
generation-tagged death checks close the recycle window.

Carried limitation (explicit, QE-pinned): signal-EINTR for recv-parked
sleepers has no pending-signal probe under ON (the sleeper parks with
`sleep_armed == false`, unreachable by delivery wakes). A signal
arriving mid-sleep is deferred until the sleep completes; server death
still wakes with `-EINTR` (with `rem` reported).

## What stays in kernel (decided)

Syscall 33 ALARM stays: per-task tick-counter signal delivery is
kernel-internal; only the ALARM sleeper-wake leg is dead (no POSIX
sleeper sets `sleep_armed`). `PosixTime::reapply_wakes` is a no-op stub
(the `scheduler_tick.cpp` scan stays but finds nothing — bounded reads,
fence intact). The event-timer wheel stays for kernel-internal waits
only (bounded IPC receives, delivery timeouts, watchdog, and the
kernel-internal park_lock sleep registry); the POSIX path's only `arm()`
callers are those paths. The timed-park sleep registry
(`sleep_arm/sleep_cancel/sleep_fire/drain_owner/snapshot_reset` on
`PosixTime`) is retained kernel-internal state (INV-T2-R).

## Shipped state (issue #194 M6)

80–83 + 34 handlers delegate unconditionally to timer-srv (no runtime
dual path; the OFF bodies and retired `PosixTime` timer/timerfd/anchor
registries are deleted). `CONFIG_TIMER_SRV=0` fails compilation with
`#error` ("retired (#194 M6)"). `test_isolate.cpp` wires
`timer_srv::snapshot_reset()` per test boundary (INV-T6, landed on
`testbed`). `tools/timer-srv-parity.sh` is the shipped-ON acceptance
gate (`srv_timer` 3/3 + `posix_time` 13/13).
