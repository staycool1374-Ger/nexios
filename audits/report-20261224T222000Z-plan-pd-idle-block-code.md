# AUDIT REPORT 20261224T222000Z
PATCH: audits/pending_patch.diff
PLAN: audits/plan-476-pd-idle-block.md r5 (plan audit APPROVED audits/report-20261224T221500Z-plan-pd-idle-block.md); issue #750/#476 S5-B/C; main tip 69d02a92f + worktree
FILES: docs/specs/configuration.md, docs/specs/console-pd.md, docs/specs/driver-pds.md, docs/specs/microkernel-transition.md, docs/specs/shm.md, src/kernel/input/serial_input.cpp, src/kernel/ipc/driver_client.hpp, src/kernel/ipc/ipc.cpp, src/kernel/ipc/net_client.hpp, src/kernel/ipc/pd_registry.cpp, src/kernel/ipc/serial_client.hpp, src/kernel/ipc/shm_ring.hpp, src/kernel/log/console_client.hpp, src/kernel/log/console_tx.cpp, userspace/console.c, userspace/driver_pd.h, userspace/kbd-pd.c, userspace/net-pd.c, userspace/serial-pd.c

## FINDINGS
No S1 production-code defects found. Production code review (verified below) is
sound; rejection is for mandatory verification-evidence gaps versus the
approved plan (check 8 / check 11, process S2) plus S3 notes.

- [S2] audit-verify (plan §3, plan lines 188-223; check 8 + check 11) — **Approved-plan verification matrix not executed/evidenced; runtime parity evidence is x86_64-only.**
  WHY: Artifacts on disk show (a) no ON build/link for AArch64/RISC-V: the only
  builddir with the ON recipe in `meson-private/cmd_line.txt` is
  `build/meson-x86_64-on750`; rebuilt `build/meson-aarch64` and
  `build/meson-riscv64` (22:11 today) have empty `config_defs`; no off-x86 ON
  runtime rows exist in any `*-testhistory.txt` for the plan-required classes
  (`servers_daemon_restart`, `drivers`, `ipc`, `hal`, `network_core`, `ui`,
  `vfsd_live`, `arch_aarch64`, `arch_riscv64`, `arch_cross`); (b) no release
  build with the patch on any arch (`build/meson-{x86_64,aarch64,riscv64}-release/src/kernel-*.elf`
  are dated 21 Dec 17:58, pre-patch) and no ON release compile/link (plan lines
  189-193, 210-212); (c) 6 plan-listed ON x86_64 debug classes unrun
  (`shell_redirect`, `shell_textutils`, `testrunner`, `block_srv_live`,
  `cross_boundary`, `cap_irq`) and 28 of 31 plan-listed OFF x86_64 debug
  classes unrun (only `selftest`, `ipc`, `core_sched`); (d) host gates
  (`meson test --suite host`, `validate_style.py`, `check_footprint.py`,
  `sched_lock_scan.py --gate`) are claimed without logs (footprint ceilings
  were verified statically and pass; style / sched-lock scan are not
  verifiable from artifacts).
  Code note: the new kernel driver-client code (`console_tx.cpp`
  serial/console clients, `ipc.cpp` net_client, `pd_registry.cpp`, `shm_ring.hpp`)
  is unconditional, so the 22:11 aarch64/riscv64 OFF debug builds do compile it
  and the userspace PD ELFs (`kbd-pd.c`, `net-pd.c`, `serial-pd.c`, `console.c`)
  are compiled for all three arches in `/tmp/{a64,rv64}-build.log`; the only
  ON-gated new compile unit is the `#if CONFIG_DRIVER_PD_SERIAL` call site at
  `serial_input.cpp:132-139`, which is compiled only in ON builds and therefore
  never compiled off-x86. The runtime behaviour change (9-tick recv idle wait,
  10-tick two-wait bound, `MSG_TYPE_PD_WAKE` wake delivery) is active on all
  three arches and is evidenced only on x86_64 -> single-arch runtime evidence
  for arch-visible behaviour.

- [S2] src/kernel/test/{hal,capability,cap-proc}-testhistory.txt (worktree, excluded from patch) + verification evidence (check 11) — **Plan-listed ON x86_64 classes are red / PANIC and the submission carries no root-cause or tracked follow-up.**
  WHY: `hal` 121/135 (14 fails: `test_keyboard_decode.cpp`, `test_serial_logic.cpp`
  direct-controller keyboard/16550 access while kbd/serial PDs own the devices),
  `capability` 174/218 (44 fails: `IrqDelivery::occupied_count()==0` /
  IOPB / mmio-user-map assertions while PDs own IRQ slots/IOPB/caps),
  `cap_irq_notify` 1/7 (6 `occupied_count()==0` fails), and `proc_elf` PANIC at
  `src/kernel/elf/elf_loader.cpp:1205` (`ENSURE(state() == IDLE)` in
  `wait_loader_idle`). Static root-cause: the tests are ON device-ownership /
  fixture-limit / timing surfaces, not patch regressions (fault 1:
  `test_elf_loader.cpp:538` writes 32888 B to a /tmp file while
  `userspace/vfsd.c:279` `VFS_TMPFS_SIZE=16384`, deterministic fixture-limit
  failure; fault 2: `test_elf_loader.cpp:582` `loader_already_loading` assumes
  no dispatch between two `request_load` calls, but each call probes the path
  via `vfs_channel_client` open/fstat IPC (`elf_loader.cpp:170-187`), letting
  the prio-15 loader complete between calls; the following
  `request_cancel`/`wait_loader_idle` then hits the ENSURE panic). These are
  QE/testbed-owned test migrations, but a red class + kernel PANIC in the
  plan's ON verification list must be documented with root cause and a tracked
  QE follow-up, not summarised as "QE ON test migration surface".

- [S3] src/kernel/log/console_tx.cpp:537-538 — stale comment on `try_tx_putc` still says "PD polls 1-tick latency backstop"; the bounded idle backstop is now 9 ticks (`DRV_RECV_IDLE_WAIT_TICKS`).
  WHY: Misleading latency contract in the lock-free/ISR-safe producer comment; comment-only doc drift.

- [S3] userspace/driver_pd.h:143-171 — mirrored `drv_ring_header` comment block still documents only "v3 epoch at offset 32" and does not mention the new `wake_flag` at offset 40; the wire field is only indirectly guarded by `sizeof == 256`.
  WHY: The kernel side pins `offsetof(wake_flag) == 40` via `__builtin_offsetof` (`shm_ring.hpp:158-160`), but the userspace mirror has no `offsetof` assert for `wake_flag`/`head`, so an ABI drift could pass the size check.

- [S3] src/kernel/ipc/ipc.cpp:61-65, userspace/driver_pd.h:181-185 — `shm_ring_wake_is_set()` and userspace `drv_ring_wake_arm()` have no callers in tree (masked by non-static linkage / `static inline` header helper).
  WHY: Unused API surface added beyond the live producer/consumer contract (clear/arm); harmless but dead code unless reserved for the QE tests.

- [S3] src/kernel/log/console_tx.cpp:331-333,587-608 — `request_rx_poll()` throttle state (`s_rx_wake_epoch`, `s_rx_wake_tick`, `s_rx_wake_valid`) is updated without atomics from potentially concurrent kernel callers; the `s_rx_wake_tick != 0` guard also skips suppression when `now == 0`.
  WHY: Worst case is a duplicate wake message at tick 0 / under SMP contention (bounded, benign); making the fields atomic or documenting the benign race would harden it.

- [S3] src/kernel/log/console_tx.cpp:610-644,1695-1719; src/kernel/ipc/ipc.cpp:2628-2648 — `snapshot_reset()` zeroes shared ring head/tail/wake_flag/drain_hold via cached phys after only a `shm_ring_valid` check; the IF=0/quiescence precondition is documented in headers only, and the three implementations are near-duplicated lambdas.
  WHY: Contract is correct (precondition stated in `serial_client.hpp`/`console_client.hpp`/`net_client.hpp`), but a shared helper/one-line precondition comment in the definitions would make the single-writer invariant explicit at the write site.

- [S3] src/kernel/ipc/pd_registry.cpp:438-470 — `pd_wake()` validates pid, `role_alive`, `TaskControlBlock::is_valid` (magic only) and TERMINATED/REAPED state, but performs no task-generation check (plan wording "magic/state/generation").
  WHY: The pid is re-resolved fresh from the role registry (no stale generation token), and `IPC::send` re-resolves/fails closed, so this is only a wording/plan-fidelity gap; noting for completeness.

- [S3] src/kernel/ipc/pd_registry.cpp:418-436 — `wake_allowed()` is a fifth copy of the "valid task context" predicate already duplicated at `console_tx.cpp:335-352`, `console_tx.cpp:783-800`, `ipc.cpp:2315-2332`.
  WHY: Predicate parity must be kept manually; a single shared helper would prevent drift between the four context gates.

- [S3] src/kernel/test/core-testhistory.txt (worktree, excluded from patch) — OFF `core_sched` 170/2 failed row remains (`test_scheduler.cpp:1172`, `test_preemption.cpp:434`), rerun 172/172 green; the submission reports only the rerun.
  WHY: The scheduler/preemption code is untouched by the patch and OFF config gates the driver-PD runtime paths inactive (`pd_owns_device` false), so this is the known pre-existing scheduler/H2 timing family, but per the "never dismiss pre-existing" rule the failed row needs a one-line root-cause note/tracking rather than silence.

## VERIFIED (production code, static)
- Patch scope: 19 files, no `src/kernel/test/**` edit in `pending_patch.diff` (test history rows are worktree-only, excluded from the patch as requested).
- Wake message: positive `kPdWakeMessage = 0x40000010` (`driver_client.hpp:140`) distinct from RPC ops 0..13, `MSG_TYPE_REPLY`/`MSG_DAEMON_READY`; userspace `MSG_TYPE_PD_WAKE` positive as signed `int` (`userspace/driver_pd.h:14`); each of the four PD loops compares `(unsigned long)rc == MSG_TYPE_PD_WAKE` and `continue`s before the `DriverRpc` shape check (`serial-pd.c:306`, `console.c:1456`, `kbd-pd.c:237`, `net-pd.c:636`); `sys_receive` returns `msg.type` on delivery and a negative error (`SYS_ERR_GENERIC_FAIL`) on timeout, so `rc < 0` and the wake-type check are correct.
- Context gate: all four producer call sites check `driver_client::wake_allowed()` before touching `wake_flag` or calling `pd_wake` (`serial_tx_push_bytes` via `console_tx.cpp:482`, `request_rx_poll` `console_tx.cpp:592`, `arm_console_wake` `console_tx.cpp:1006`, `net_client::tx_send` `ipc.cpp:2531`); `wake_allowed()` mirrors `serial_isr_or_invalid_context()` exactly (current task != null, IF=1, `isr_nesting_own()==0`, `!scheduler_lock_held()`, `spinlock_held_by_current_count()==0`). `pd_wake()` re-checks the gate, clamps `priority < IPC_PRIORITY_LEVELS` (avoiding `1ULL << priority` UB in `MessageQueue::push_locked`), zeroes `data_size`, and sends via `IPC::send(..., NONBLOCK)`; non-task/ISR/locked contexts leave bytes for the <=10-tick loop-head drain.
- Ring wire: `SharedRingHeader::wake_flag` at offset 40 in existing cache-line-0 padding, `sizeof == 256`, `__builtin_offsetof` asserts (`shm_ring.hpp:158-160`), version stays 3, initialized 0 in `shm_ring_init` (all kernel-created SHM caps go through `boot_sdf.cpp:409` / `ipc.cpp:6306-6307`); userspace `drv_ring_header` layout matches byte-for-byte (epoch 32, wake_flag 40, pad0[16], head 64, tail 128, drain_hold 192, size 256).
- Ordering/coalescing: producer pushes data before arm (`console_tx.cpp:1048`, `ipc.cpp:2526-2535`, `console_tx.cpp:477-486`), arm is atomic exchange 0->1; consumer clears (store 0 RELEASE) at loop head before drain (`serial-pd.c:295-299`, `console.c:1436-1440`, `net-pd.c:622-625`); failed `pd_wake` leaves wake_flag=1 and is counted (`wake_failed`), with the bounded recv wait as liveness backstop; no `wake_owed`, counters are `wake_sent`/`wake_failed` only.
- Bounded waits: console/kbd two-wait loops = 1-tick IRQ wait (`DRV_IRQ_POLL_TICKS`) + 9-tick recv = <=10 ticks; serial/net single 9-tick recv; pre-bind block-forever (`: 0`) explicit for serial/console/kbd/net; net-pd has no `irq_wait` call; rtc-pd unchanged; console IRQ wait stays 1 tick (no latency regression).
- Snapshot/reset: `serial_client::snapshot_reset`, `console_client::snapshot_reset`, `net_client::snapshot_reset` clear cached phys/pages/epochs/bind/fail state, RX pending bytes + wake window (serial), capture state (console), and zero ring head/tail/wake_flag/drain_hold; IF=0/quiesce precondition documented in the three public headers; lifetime counters intentionally retained. Not yet wired into `test_isolate.cpp` (QE handoff per plan; bounded wait self-heals).
- Lock order / critical sections: no lock acquired under ISR/locked contexts; the gate rejects IF=0/scheduler-lock/spinlock-held/ISR before any `IPC::send`; `pd_wake` is reached only from task context after the ring push completes (no client lock held); no dynamic allocation in wake path (`Message msg{}` stack only); no TCB layout/size change; no new cap or cross-domain channel (role-PID kernel->PD zero-payload message, existing NONBLOCK send).
- Fail-closed: missing/zero role pid, dead role, invalid/magic-bad/terminated/reaped task, non-task context, and send failure all return false with no ring corruption; producers keep bytes queued and rely on the bounded loop-head drain.
- Footprint: static line counts under manifest ceilings (`pd_registry.cpp` 765 <= 833, `ipc.cpp` 8338 <= 8410, `console_tx.cpp` 1786 <= 2030, `serial_input.cpp` 466 <= 499).
- Docs updated (driver-pds.md wake contract, console-pd.md, shm.md offset 40, microkernel-transition.md, configuration.md deferred defaults); defaults stay OFF (no config flip).

## LIMITATIONS
Static audit only; no test/QEMU/build/style/sched-lock tool execution. Evidence inspected statically from `audits/pending_patch.diff`, the worktree, `audits/plan-476-pd-idle-block.md`, prior reports, `/tmp/on750-*.log`, `/tmp/off-*.log`, `/tmp/{a64,rv64}-build.log`, worktree `*-testhistory.txt` rows, and builddir config/timestamps. No issue-thread comments were accessible from the repo; the ON red-class root causes above are derived from the logs and source, not from an issue note.

## PATCH
Rejection is evidence/triage-only: no production code change is required for the code findings (all S3). `audits/rejected_patch.diff` was NOT rewritten (the existing tracked file is from an earlier, unrelated audit — do not apply it). Corrective action: run and attach the plan §3 missing verification legs (aarch64/riscv64 ON build/link + off-x86 ON runtime classes, ON release compile/link + TF_RELEASE subset, x86_64 debug ON/OFF classes missing from the list, release rebuilds all arches, host gate logs) and record root-cause + tracked QE follow-up for the red plan-listed ON classes (`hal`, `capability`, `cap_irq_notify`, `proc_elf`) and the residual `core_sched` 170/2 failed row; optionally fold the S3 comments/asserts.

DECISION: REJECTED
