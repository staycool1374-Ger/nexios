---
tags: [kind/plan, sys/drivers, sys/ipc, sys/test]
---
# PLAN: #476 S5-B/C — Driver-PD idle backoff + message wake (#750) — r6

Issue #750. Branch `main` (dev). Plan-only until SIL 3 plan audit APPROVED.

> **r5 audit-response delta (addresses report-20261224T220500Z-plan-pd-idle-block.md):**
> - **S2 bound:** two-wait loops (console/kbd) split the budget: IRQ wait stays 1 tick
>   (`DRV_IRQ_POLL_TICKS=1`), recv wait is `DRV_RECV_IDLE_WAIT_TICKS=9`, so worst-case
>   total idle sleep = 1+9 = 10 ticks; single-wait loops (serial/net) use 9 ticks.
>   Pre-bind block-forever (`timeout 0`) is explicit for serial/console/kbd/net.
> - **S2 wake_allowed gate:** every one of the four call sites (`serial_tx_push_bytes`,
>   `request_rx_poll`, `console push_text/push_control`, `net tx_send`) checks
>   `driver_client::wake_allowed()` BEFORE touching `wake_flag` or calling `pd_wake`;
>   non-task/ISR/locked contexts only leave bytes queued for bounded loop-head drain.
> - **S3 cleanups:** wake type is positive `MSG_TYPE_PD_WAKE = 0x40000010` (distinct
>   from RPC ops 0..13, MSG_TYPE_REPLY, MSG_DAEMON_READY) and PD loops explicitly
>   `continue` on it (loop head drains); `wake_flag` clear is a single documented
>   `store 0 RELEASE` helper mirrored in userspace (`drv_ring_wake_clear`); vestigial
>   `wake_owed` removed; counters only `wake_sent`/`wake_failed` (no unobservable
>   queue_full); `pd_wake` validates role_pid+role_alive+task magic/state before send
>   and sets `Message.priority` to the current task priority (not default 0); net-pd
>   keeps WAIT-mode arm with no irq_wait call (no inaccurate claim); builddirs named
>   `build/meson-<arch>-<debug|release>-on-s5bc`; doc path `docs/specs/configuration.md`;
>   console IRQ wait stays 1 tick (no latency regression); snapshot inbox/wake-message
>   replay covered by QE pre-snapshot flush + inbox-quiescence check and the <=10-tick
>   loop-head drain self-heal.

## Why r5 replaces r3/r4 (audit response)

r2/r3 attempted a full message-only ISR event path (`pending_event` latch +
recv publish-guard handshake + `take_pending_event`). The SIL 3 plan audit
correctly showed this needs a lock-scoped handshake across the receiver's
probe/state transition, slot/Notify lifetime pinning, and double-wake handling
on the ISR wake path — complexity that cannot be made fail-closed cheaply.
r5 removes all ISR queue-push/contention code and uses the self-review option-3
shape: **bounded idle wait backoff plus task-context message wake**:

- Every driver PD's idle wait gets a bounded timeout (`kPdIdleWaitTicks = 10`,
  down from 1-tick poll). An idle PD therefore sleeps up to 10 ticks and
  re-drains its ring/device at the loop head. Worst-case service latency is
  bounded (<= 10 ticks total across one or two waits) for ANY wake source, including lost/coalesced wakes —
  there is no unbounded sleep and no lost-wake deadlock.
- Kernel producers additionally post a zero-payload wake message on ring
  empty->nonempty (console TX, serial TX, serial RX demand via bounded
  window, net TX) so active traffic is serviced promptly instead of waiting
  for the 10-tick backstop. The wake message is sent from task context only
  through existing `IPC::send(..., NONBLOCK)` (it runs the existing
  blocked_in_recv wake gate); if the send fails (queue full / lock held), the
  bounded idle timeout still services the ring. No ISR takes a Queue/Notify
  lock; no new TCB fields.
- IRQ-driven PDs (kbd, console virtio-gpu, net) keep the existing WAIT-mode
  IRQ wait but with a 10-tick timeout instead of 1 (console already calls
  `nexios_cap_irq_wait_timeout(...,1)`; kbd too; net arms WAIT mode and drains
  on its bounded loop). An IRQ still wakes the PD immediately through the
  existing WAIT path; an idle timeout bounds latency when no IRQ arrives.
- Because the backstop is bounded, no new `pending_event` latch, no recv
  syscall publish-guard change, no blocked_in_recv atomic migration, and no
  ISR-side queue push are needed. The same mechanism works on all three
  arches (WAIT-mode IRQ delivery path already arch-neutral).

## Retrieval artifacts (check 7)

- `graphify query "driver PD idle blocking wake message IPC recv serial console net kbd IRQ event"` (1921 nodes) — USED: wake must reach `IPC::recv`/blocked waiters; confirmed `IPC::send` wake gate on `blocked_in_recv`, existing WAIT-mode IRQ wake path in `irq_delivery.cpp`, and PD loops in `userspace/{serial-pd,console,kbd-pd,net-pd}.c`.
- `graphify query "snapshot restore SHM ring wake_flag test isolation serial console driver PD"` (473 nodes) — USED: SHM ring pages are PMM-captured; client wake state and rings must be reset after restore; `test_isolate.cpp` VFS reset boundary located.
- `graphify query "irq_delivery NOTIFY IrqDelivery ISR recipient notify wake"` (482 nodes) — USED: NOTIFY-only Notify poke cannot wake recv; hence keep WAIT-mode bounded IRQ wait rather than converting PD IRQs to NOTIFY.
- `graphify query "net_client tx_send net-pd TX ring wake"` (301 nodes) — USED: found kernel-produced NET TX ring path (`net_client::tx_send` in `src/kernel/ipc/ipc.cpp`) needing a wake source.
- `obsidian_search_vault(vault="jarvis", query="pd-idle-block", mode="filename")` — USED: prior plan/audit reports found (r2/r3 rejection findings incorporated; r5 removes the rejected ISR handshake). Vault specs consulted: `docs/specs/driver-pds.md`, `console-pd.md`, `shm.md`, `microkernel-transition.md`.

## Scope / non-goals

In scope: bounded driver-PD idle backoff; task-context ring wake messages
(console TX, serial TX/RX demand, net TX); check `NET_IRQ_WAIT_MODE`/IRQ wait
timeouts; per-client `snapshot_reset()` production APIs; wake counters;
docs; ON-override verification.
Out of scope: ISR queue-push/NOTIFY event-message redesign (no pending_event,
no TCB layout change, no sys_receive/recv_fast changes, no blocked_in_recv
atomic migration); config default flips (deferred until QE ON matrix PASS as
#750 states: driver PDs, VFS_SRV, BLOCK_SRV, SERIAL_TX_SHM, budgets, thread
stack base remain S5-A defaults); QE-owned tests (handoff list only; dev does
not edit test files). QE test bug for station core_sched SNAP-MATCH panic is
filed as #755 (`test_scheduler.cpp:1102` `uint32_t saved_magic` truncation),
not a dev production patch.

## Design

### 1. Bounded idle wait (all four PD loops)
- `userspace/driver_pd.h`: `#define DRV_RECV_IDLE_WAIT_TICKS 9UL`,
  `#define DRV_IRQ_POLL_TICKS 1UL`, `#define DRV_IDLE_BOUND_TICKS 10UL`,
  `#define MSG_TYPE_PD_WAKE 0x40000010UL` (positive, zero-payload wake, distinct
  from RPC ops 0..13, `MSG_TYPE_REPLY` 0xF0000002, `MSG_DAEMON_READY` 0xF0000001).
- `userspace/serial-pd.c`: `drv_recv(rbuf, sizeof(rbuf),
  (g_tx_mapped || g_rx_mapped) ? DRV_RECV_IDLE_WAIT_TICKS : 0)` (pre-bind
  block-forever; once a ring is mapped <=9 ticks). Loop head: clear TX ring
  wake_flag (`drv_ring_wake_clear`), tx_drain(), rx_poll().
- `userspace/console.c`: `drv_recv(..., (g_ring_mapped || g_virtio_irq_armed)
  ? DRV_RECV_IDLE_WAIT_TICKS : 0)` (pre-bind block-forever); keep
  `nexios_cap_irq_wait_timeout(..., DRV_IRQ_POLL_TICKS)` = 1 tick when
  `g_virtio_irq_armed && g_virtio_irq_seen` (no latency regression); worst-case
  idle sleep 1+9 = 10 ticks; `console_drain()` at loop head; clear console
  ring wake_flag with `drv_ring_wake_clear`.
- `userspace/kbd-pd.c`: `nexios_cap_irq_wait_timeout(...,
  DRV_IRQ_POLL_TICKS)` = 1 tick; `drv_recv(...,
  (g_ring_mapped || g_kbd_mapped) ? DRV_RECV_IDLE_WAIT_TICKS : 0)`
  (pre-bind block-forever); worst-case idle sleep 1+9 = 10 ticks.
- `userspace/net-pd.c`: `drv_recv(..., (g_ready || g_rx_ring.mapped ||
  g_tx_ring.mapped) ? DRV_RECV_IDLE_WAIT_TICKS : 0)` (pre-bind block-forever;
  net-pd keeps WAIT-mode IRQ arm and has no irq_wait call; bounded recv timeout
  + net_service() loop-head drain); clear TX ring wake_flag with
  `drv_ring_wake_clear` at loop head.
- `userspace/rtc-pd.c`: unchanged (`drv_recv(...,0)`; timer-srv epoch RPC
  wakes it).
- `sporadic-server periods/budgets`: driver PD task defs keep existing
  prio 20/budget; idle wake rate drops from every tick to at most every 10
  ticks per PD (5 PDs => <=0.5 wakes/tick average), so the prio-20 band no
  longer starves harness prio 10 / loader prio 15. At most one 1-tick
  context switch per PD per 10 ticks.

### 2. Ring wake latch + task-context wake message
`SharedRingHeader`: add `uint64_t wake_flag` at offset 40 (existing padding in
cache line 0; `sizeof == 256`, v3 wire-compatible; add
`static_assert(offsetof(wake_flag) == 40)`); initialize 0 in `shm_ring_init`.
Mirror in `userspace/driver_pd.h` (`pad0[24]` -> `volatile uint64_t
wake_flag; uint8_t pad0[16];`, size check 256).
Helpers in `shm_ring.hpp` (mirrored as `drv_ring_wake_*` in driver_pd.h):
`shm_ring_wake_arm()` = `__atomic_exchange_n(&hdr->wake_flag, 1,
__ATOMIC_SEQ_CST)` returning previous; `shm_ring_wake_clear()` =
`__atomic_store_n(&hdr->wake_flag, 0, __ATOMIC_RELEASE)`; 
`shm_ring_wake_is_set()` acquire load. Producer/consumer order: consumer
calls clear BEFORE draining; producer arms only after `wake_allowed()`. Producer (kernel, task context
only, after successful ring push): if `driver_client::wake_allowed()`:
`prev = atomic_exchange(&hdr->wake_flag, 1)`; if `prev == 0`, post zero-payload
`kPdWakeMessage` to owning role via `driver_client::pd_wake(role)`; on post
failure count and leave wake_flag=1 (bounded idle wait still services ring).
If !wake_allowed (ISR/panic/lock context): do not touch wake_flag; bytes stay
for next task-context push or bounded idle timeout. Consumer (PD): clear
wake_flag (store release 0) at loop head BEFORE draining; drain ring; then
wait bounded `DRV_RECV_IDLE_WAIT_TICKS` (9 ticks; two-wait loops add 1-tick IRQ poll = 10 total). Coalescing/backstop proof: if a push lands
before clear, consumer drain sees it; if after clear, producer attempts wake
message; if that wake is lost/coalesced/full, the 10-tick bounded wait wakes
the consumer within 10 ticks and loop-head drain sees the ring data. No PD is
ever asleep longer than 10 ticks; no lost-wake deadlock.
- `driver_client.hpp`: `kPdWakeMessage = 0x40000010`, `wake_allowed()`,
  `pd_wake(sdf::PdRole role)` (checks role_pid !=0 && role_alive; resolves task
  via find_task and validates magic/state/generation; builds `Message m{}` with
  `m.type=kPdWakeMessage, m.priority = Scheduler::current_task()->priority,
  m.data_size=0`; `IPC::send(pid, m, IpcFlags::NONBLOCK)`), counters
  `wake_sent/wake_failed` only (bool failure; no unobservable queue-full
  counter). Implemented in `pd_registry.cpp` (namespace driver_client; already
  includes ipc.hpp/Scheduler/task.hpp). `wake_allowed()` mirrors
  `serial_isr_or_invalid_context` (task != null, IF=1, isr_nesting_own==0,
  !scheduler_lock_held, spinlock_held_by_current_count==0). Task context only;
  every call site gates before touching wake_flag or calling pd_wake.
- `serial_client` (`console_tx.cpp`): replace `was_empty && allow_notify`
  Notify-only with latch+wake (keep legacy `serial_tx_notify_pd()` Notify);
  add `request_rx_poll()` (bounded 10-tick/epoch-aware suppression; calls
  `pd_wake(SERIAL)`), called from `serial_input::pump` on RX ring miss; add
  `snapshot_reset()` (clear cached phys/epoch/bind/fail, RX pending bytes,
  RX demand window/epoch; zero ring head/tail/wake_flag/drain_hold
  on cached TX/RX rings). No wake_owed field in r5. `request_rx_poll()` checks
  `wake_allowed()` first and returns without arming/advancing state otherwise.
- `console_client` (`console_tx.cpp`): in `push_text` after successful push,
  arm wake_flag and wake FB role (only task context); add `snapshot_reset()`
  (clear capture state/cached ring/status/epoch/bind/fail; zero ring
  head/tail/wake_flag/drain_hold). `push_control`/`write_fb` paths that call
  `push_text` covered; control-only paths call `push_control` directly — add
  same arm+wake after successful `push_control` (tiny helper
  `arm_console_wake()` called by both).
- `net_client` (`ipc.cpp` namespace net_client): in `tx_send` after
  `shm_ring_push` success arm net TX ring wake_flag and `pd_wake(NET)` (task
  context only; check `driver_client::wake_allowed()` BEFORE arming wake_flag
  or posting); add `snapshot_reset()`
  (clear cached phys/epoch/bind/fail + zero TX/RX ring headers' head/tail/
  wake_flag/drain_hold).
- Snapshot/harness: production `snapshot_reset()` APIs added for serial,
  console, net. QE handoff (test-lane; dev does not edit): call them
  unconditionally in `test_isolate.cpp` snapshot_restore after PMM/ring
  restore before next dispatch (not inside `if (vfs_touched)`); add
  `test_verdict::flush_before_exit()` before `snapshot_create` and off-x86
  before per-test `snapshot_restore` in `src/lib/test.cpp`; optional
  `test_mk_death.cpp` kill_tick IRQ-window move. Existing baseline IOPB
  re-grant loop untouched. Snapshot inbox/wake-message replay is covered by
  the QE pre-snapshot flush + existing inbox-quiescence check
  (`ipc_snapshot_baseline_inbox_quiescent` must read 0) and by the <=10-tick
  loop-head drain self-heal; production reset APIs keep it deterministic.

### 3. Verification (bounded, executable class names from test_registry.cpp)
- Builds: x86_64/aarch64/riscv64 debug+release OFF via `tools/meson/build.sh`;
  ON override separate builddirs `build/meson-<arch>-debug-on-s5bc` and
  `build/meson-<arch>-release-on-s5bc` with
  `ON_COMMON=-DCONFIG_VFS_SRV=1,-DCONFIG_BLOCK_SRV=1,-DCONFIG_CAP_MAX_FRAME_MAPS=64,-DCONFIG_SHM_MGR_MAX_RINGS=64,-DCONFIG_USER_THREAD_STACK_BASE=0x6C000000,-DCONFIG_DRIVER_PD_SERIAL=1,-DCONFIG_DRIVER_PD_RTC=1,-DCONFIG_DRIVER_PD_FB=1,-DCONFIG_DRIVER_PD_NET=1,-DCONFIG_SERIAL_TX_SHM=1`
  (+ `-DCONFIG_DRIVER_PD_KBD=1` on x86_64); verify config_defs.
- OFF x86_64 debug classes: `selftest`, `core_sched`, `core_sync`,
  `core_task`, `ipc`, `ipc_core`, `ipc_blocking`, `servers`,
  `servers_daemon_restart`, `drivers`, `hal`, `storage`, `capability`,
  `proc_elf`, `syscall_core`, `logging_debug`, `random`,
  `scheduler_core`, `scheduler_preemption`, `scheduler_starvation`,
  `sched_edf`, `sched_admission`, `sched_model`, `network_core`, `ui`,
  `vfsd_live`, `block_srv_live`, `cap_irq`, `cap_irq_notify`,
  `smp_multicpu`, `tlb_shootdown`, `testrunner`.
- ON x86_64 debug classes (#750 deferred list + affected): `shell_commands`,
  `shell_interaction`, `shell_redirect`, `shell_textutils`, `ui`, `ipc`,
  `capability`, `core_syscall`, `proc_elf`, `testrunner`,
  `servers_daemon_restart`, `hal`, `drivers`, `storage`, `network_core`,
  `logging_debug`, `vfsd_live`, `block_srv_live`, `servers_iocd`,
  `servers_vfsd_auth`, `cross_boundary`, `cap_irq`, `cap_irq_notify`.
- Off-x86 ON: aarch64/riscv64 debug+release **build/link** is the dev-lane
  gate (done); off-x86 ON runtime classes (`drivers`, `ipc`, `hal`,
  `network_core`, `ui`, `vfsd_live`, `arch_aarch64`/`arch_riscv64`,
  `arch_cross`) and the QE-harness snapshot isolation hooks
  (`test_isolate.cpp` serial/console/net `snapshot_reset()` calls +
  `test_verdict::flush_before_exit()` before snapshot create/restore) are
  **QE-lane handoff** under #763 (dev lane does not edit test files without
  owner authorization). Local off-x86 ON runs already executed for evidence:
  aarch64 servers_daemon_restart/drivers/hal/network_core/arch_aarch64/
  arch_cross pass; riscv64 servers_daemon_restart/network_core/arch_cross
  pass; remaining reds/timeouts are test-migration/P4-snapshot items
  tracked in #763 (aarch64 ipc timeout shows `[SNAP:IPC] non-empty inbox
  id=7 count=1` from the not-yet-applied P4 flush/reset; riscv64 drivers
  direct `serial_putchar_bounded_ok` under serial-PD ownership).
- Host gates: `meson test -C <builddir> --suite host` (21 tests),
  `tools/validate_style.py` Errors 0, `tools/meson/check_footprint.py`,
  `tools/sched_lock_scan.py --gate` 0 new.
- Liveness evidence: ON `servers_daemon_restart` completes (was hang);
  `shell_commands` 35/35; serial log shows no prio-20 ready starvation;
  optional GDB sample: idle drv-serial/drv-fb not READY between wake events.
- Station KVM (nexios-qe): long runs only via `./scripts/wait_station.sh 750
  qe-station` (never fast polling); record remote tip + log path. Local
  `python3 tools/meson/qemu_test.py --arch x86_64 --build debug --class <c>
  --builddir build/meson-x86_64-debug-on-s5bc` for quick iterations; station for
  gate matrix.
- New QE stub-first tests (testbed lane): `pd_idle_serial_tx_wake`,
  `pd_idle_console_tx_wake`, `pd_idle_net_tx_wake`, `pd_idle_irq_wake_bounded`
  (verify IRQ serviced within 10 ticks), `pd_idle_backoff_no_starvation`
  (idle PD wake rate <=1 per 9-10 ticks; harness executes), `pd_idle_wake_lost_
  backstop` (force wake send failure; still serviced <=10 ticks),
  `pd_idle_snapshot_restore_ring_reset`.
- S3 `c_api`/doc updates: docs/specs/driver-pds.md (wake contract: bounded
  idle wait 9/10 ticks + ring wake message + backstop proof), console-pd.md,
  shm.md (wake_flag offset 40), microkernel-transition.md (#750 S5-B/C
  status), docs/specs/configuration.md (ON recipe/defaults remain OFF), nexios_config.h
  comments. No default flips.

## Invariants
- Bounded sleep: every bound PD recv/IRQ wait timeout is >0, with total per-iteration idle sleep <= 10 ticks (single wait 9; two-wait console/kbd 1+9); pre-bind block-forever (timeout 0) for serial/console/kbd/net is intentional and wakes by BIND_CAP RPC; rtc-pd stays block-forever on its timer-srv epoch RPC.
- No ISR queue/Notify lock; no TCB layout/size change; `sizeof(TaskControlBlock)
  <= kMemPoolMaxBlockSize` unchanged.
- Lock order untouched: production wake uses `IPC::send` task-context path
  only; `wake_allowed()` predicate mirrors `serial_isr_or_invalid_context`.
- Ring SPSC layout unchanged except defined wake_flag in padding; v3 256 B.
- Snapshot reset APIs clear cached state + ring headers; bounded timeout also
  self-heals if a test restores before QE adds calls.
- Cross-arch: all changes arch-neutral userspace/shared headers; KBD x86-only
  by existing config.

## Risks/caveats
- Idle PDs wake every 9-10 ticks (not never): 5 PDs => <=0.55 wake/tick; must be
  confirmed not to starve harness in ON runtime (prior 1->2 experiment fixed
  shell 35/35; 10x backoff has more headroom). If a class still starves at 10,
  revisit backoff/progress accounting before changing design.
- `try_tx_putc`/verdict/ISR pushes do not post wake messages; bounded idle
  timeout + next task-context push covers; off-x86 verdict flush handoff.
- Config defaults stay OFF until QE ON matrix PASS; separate flip commit.
