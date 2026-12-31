# Microkernel Transition — Normative System Transformation Spec

**Milestone:** `v0.6.1 Transition to full Microkernel` (GitHub milestone #18).
The separate milestone `v0.7.0 Audit Specifications for Transition to
Microkernel` (#20) is a different milestone and is not the target of this spec.
**Phase:** 8 (microkernel transition).
**Anchor issues:** #512 (plan), #547 (evidence audit).
**Component issues:** #190, #191, #192, #193, #194, #516, #517, #476, #545,
#546, #49, #50, #398, #515; closed predecessors #47, #48, #51, #52, #53, #54,
#76, #105.
**Milestone gap / coverage issues:** #528 (aarch64 ioport/IOMMU dispatch
tests, §11), #544 (riscv64 debug-syscall flake, KEEP-D 86–90, §11), #89
(v0.6.1 test coverage tracker, §13).

## 0. Scope, language, evidence rules

### 0.1 Language

MUST / MUST NOT / SHALL / SHALL NOT are normative. "Should" is advisory.
A value written `TBD at API freeze` is an owner decision that has not been
made (see §16). No other unmeasured number is normative in this document.

### 0.2 Evidence rule

Every factual claim cites `path:symbol`. Line numbers are advisory and
SHALL NOT be treated as normative (they drift; prior audit
`audits/report-2026-09-19T22:14:29Z.md` S3 recorded one such drift).
Performance figures are allowed only when measured in this tree; external
literature figures are not requirements.

### 0.3 Scope

In scope: the kernel mechanism boundary, the invariants every component must
keep, the inter-server contracts, the failure and reclaim rules, the per-arch
parity matrix, and the gated migration sequence.

Out of scope: the scheduler core algorithm (O(1) bitmap + RMS/EDF,
`scheduler.md`), TCP/IP and USB stacks (Phase 9), new server internals beyond
their kernel-facing contracts.

R-SCOPE (owner, #512): internal implementation bugs are not an architecture
input. Fault containment (F6/M1 latch, supervision restart) and the contracts
below are defense-in-depth; no protocol assumes a buggy peer, and every
protocol survives one (R-INPUT validation, bounded calls, death wake).

### 0.4 Design references

The target follows three established patterns, used only as structure:
seL4 MCS (passive servers on donated scheduling contexts, timeout faults),
LionsOS / Microkit (static system description, strictly sequential servers,
SPSC shared-memory channels), MINIX 3 (reincarnation of failed servers).

### 0.5 Normative in-tree references

| Spec | Binds |
|---|---|
| `ipc.md`, `ipc-fastpath.md`, `syscall-fastpath.md` | message queues, deferred switch, FAST tier |
| `scheduler.md`, `schedoracles.md`, `rms-rework.md`, `deadline.md`, `wcet-reaudit-v0.4.5.md` | scheduler, oracles, breaker, budgets, WCET |
| `memory.md`, `oom-rt.md`, `configuration.md` | PMM/MemPool/VMM, budgets, CONFIG_* |
| `cspace.md`, `shm.md`, `iommu.md`, `external-pager.md` | capabilities, frames, DMA, pager |
| `death-notify.md`, `zombie-list.md`, `idle_monitor.md`, `watchdog.md` | death, teardown, supervision inputs |
| `irq-early-init.md`, `per-cpu-smp.md`, `threads.md` | IRQ init, per-CPU, threads |
| `driver-pds.md`, `block-srv.md`, `vfs-srv.md`, `timer-srv.md`, `term-srv.md` | existing PD contracts |
| `boundary.md`, `privilege-audit.md` | trust boundary, ring inventory |

## 1. Normative invariants

Each invariant states its enforcement point and its current status. An
invariant with a known violation is tagged `STATUS: VIOLATED` with the
tracking issue; it is never presented as already true.

| ID | Invariant | Enforcement point | Status / evidence |
|---|---|---|---|
| INV-MK-1 | After boot ownership handover the kernel SHALL NOT allocate physical memory on behalf of a task. Every kernel object SHALL be created by `CAP_RETYPE` from a user-held Untyped, except the fixed boot pool set (§7.2). | `CONFIG_STATIC_POOLS_ONLY` asserts in `memory/pmm.cpp` over all 14 alloc entry points (7 primaries + 7 `_err` twins), page-table pool fast path included (closed: M4 + F21/#573) | VIOLATED (#193): `syscall_handlers_shm.cpp:sys_frame_create` (PMM), `ipc/buffer_pool.cpp:BufferPool::alloc_page` (PMM fallback), `elf/elf_loader.cpp` page allocation, `memory/vmm.cpp` page-table allocation on map — each deny-gated post-freeze |
| INV-MK-2 | Every scarce resource SHALL have a compile-time bound, and the composed system description SHALL be checked against it at compose time. | `task/boot_sdf.hpp:sdf_compose` | PARTIAL: bounds exist (§7.3); demand-vs-bound check absent |
| INV-MK-3 | Every client-visible server RPC SHALL have a finite, documented bound. Unbounded `send_sync` SHALL NOT appear on any server path. | proxy call sites | PARTIAL: proxies use `kRpcGuardTicks = 5000` (5 s at `CONFIG_TICK_HZ 1000`) in `log/log_srv.cpp`, `time/timer_srv.cpp`, `cap/cap_broker.cpp`, `term/term_srv.cpp`, `vfs/procfs_srv.cpp`, `vfs/vfs_srv.cpp`, `driver/block_srv.cpp`, `driver/driver_pds.hpp`, `watchdog/wdog_mon.cpp`; per-server bounds `TBD at API freeze` (Q5) |
| INV-MK-4 | Task context runs with IF=1 except inside an explicit `IrqGuard`; syscall entry owns IF=0 until the handler blocks or returns; no spinlock SHALL be held across a blocking point or `reschedule()`; every IRQ-off region SHALL be bounded. | debug assertions (§6) | VIOLATED (#545 S1, #546 S2); contract currently implicit |
| INV-MK-5 | A context switch is applied only at an ISR epilogue at nesting depth 1, at a nested timer epilogue at depth 2, or at a nested self-triggered apply epilogue at depth 2 (M3 `sched_apply_trigger`: x86_64 vector 0xE1, aarch64 SGI 11, riscv64 SSIP). | `arch/x86_64/isr_stubs.asm` epilogue, `arch/aarch64/vectors.S`, `arch/riscv64/syscall_entry.S` + `interrupt_controller.cpp` (§11); `ipc.md` §4 | TRUE; fast path removes the tick wait per hop (M3 structural gate slope < 1.0), tick remains the fallback |
| INV-MK-6 | Exactly one death record per task, latched at a single funnel, visible to a watching supervisor within a bounded number of ticks. | `ipc/death_notify.cpp:DeathNotify::on_task_death` | SATISFIED (M1: funnel latch at `Scheduler::publish_task_death` for every terminate path incl. fault kills, `complete_teardown` backstop; daemon PID cell cleared at the same funnel, #516; record carries id + generation + cause + tick) |
| INV-MK-7 | Capabilities SHALL be non-amplifying. Revoke SHALL invalidate derivations only; deleting one's own cap SHALL NOT invalidate other holders. | `cap/cap.cpp` | TRUE (F2 #555: `cap::remove` N6 slot-only, `revoke_derivations` 53 derivations-only, named survives) |
| INV-MK-8 | Bulk channels SHALL be single-producer / single-consumer: `head` written only by the producer, `tail` only by the consumer. | `ipc/shm_ring.hpp` | TRUE; ring header lacks an epoch (§5.4) |
| INV-MK-9 | An absent mechanism SHALL deny, never degrade silently: no IOMMU domain ⇒ no DMA cap; stale IRQ slot ⇒ refuse; missing cap ⇒ typed error. | `syscall_handlers_iommu.cpp`, `syscall_handlers_irq.cpp` | TRUE for IOMMU/IRQ arm paths |
| INV-MK-10 | Every mechanism SHALL exist on x86_64, aarch64 and riscv64, or carry a documented arch-equivalent and a tracked issue (§11). | per-arch matrix | PARTIAL (§11) |
| INV-MK-11 | A server death SHALL wake or error-reply every client blocked on it, including reply waiters. | death funnel + IPC teardown | SATISFIED for reply waiters (M1: `IPC::wake_reply_waiters_of` READY-marks at the funnel; waiter exits with typed PEER_DIED; queue-full senders intentionally left to the queue-destructor drain, bounded by the zombie-starvation trigger, §9.2) |
| INV-MK-12 | Priority boosts and donations SHALL be revertible and symmetric, mutated only through scheduler helpers, and bounded in chain depth. | `Scheduler::move_priority` | PARTIAL: single-level boost in `IPC::block_sender` only; not transitive (§8.1) |
| INV-CTX-1/INV-CTX-2/INV-BLK-1/INV-BLK-2 | Wait-context legality, sti-owning-wait ownership, post-store BLOCKED notes, SELF/FOREIGN actor attribution (issue #546-A; taxonomy + failure policy in `irq-preemption-contract.md` §9). | `sync/irq_contract.{hpp,cpp}`, `Scheduler::note_block_transition`, `DeclaredWaitScope` (W-1..W-4) | PARTIAL: asserted at all BLOCKED stores + syscall exits; de-gated INV-C1 log-only matrix pending (A.5); certification-halt path wired but not default |

## 2. Kernel mechanism boundary (current vs end state)

| Subsystem | Now (verified) | End state | Issue |
|---|---|---|---|
| Scheduler | O(1) bitmap, RMS + sporadic budget, EDF peek, affinity; no scheduling-context object (no `SchedContext` symbol in tree) | keep core; add SchedContext object, bind/unbind/donate, passive servers, timeout faults | #190 |
| IPC | per-task `MessageQueue`; `send` / `recv` (optional arg3 timeout, 0 = forever) / `send_sync`; FAST register path (48 B); SHM SPSC rings; Notify | keep core; add reply object + `REPLY_RECV`, direct switch on Call/ReplyRecv, death wake of reply waiters | #190, F3, F7 |
| Memory | PMM + `MemPool` (hard-coded table `memory/mempool.cpp:MemPool::init`) + `BufferPool`; Untyped carve (`CAP_RETYPE`, single fixed target); `FRAME_CREATE` allocates from PMM | kernel allocation-free after handover; frame/region manager PD owns Untyped; creation by retype only | #193 |
| IRQ | `IrqDelivery` slots; modes WAIT / NOTIFY / WAIT_ACK; MSI-X; storm limiter on aarch64 + riscv64 only | kernel routes direct to the owning PD; irq-mux owns configuration, sharing and IRTE only | #192, F8 |
| Time | 80–83 + 34 served by the timer-srv PD via the kernel proxy (`CONFIG_TIMER_SRV` default 1, M6 flip; `0` retired `#error`; in-kernel POSIX registries deleted) | kernel keeps tick + replenishment + timeout faults; POSIX time is timer-srv RPC | #194 |
| VFS / FS | `vfs.cpp` core + 7 backends + fd table; vfs-srv shadows the kernel path (`vfs/vfs_srv.cpp`) | capability-mediated split with per-open channels; backends in PD | #517 (supersedes #47) |
| Block | in-kernel AHCI / ATA / virtio; block-srv live path (`driver/block_srv.cpp`) | block PD owns device via SDF caps + IOMMU domain | #517 |
| Drivers | PD sources `userspace/console.c` + `userspace/{serial,kbd,rtc,net}-pd.c` (legacy fb/block artifacts pending S5 deletion); kernel probing retained behind per-role knobs (NET row/PD + `net_client` landed in #476 S3; kernel virtio-net probe gated OFF under `CONFIG_DRIVER_PD_NET=1`) | PDs own devices; kernel keeps routing slots only | #476 |
| Console / FB | `userspace/console.c` on `PdRole::FB` (tagged FB caps, bounded render/status/capture); kernel legacy `Framebuffer`/`Terminal` only when `CONFIG_DRIVER_PD_FB=0` and panic raw write | emulation in PD (#476 S2 landed; demo unregistered; legacy `fb-pd`/`term-srv` artifacts pending S5 deletion) | #476 |
| Supervision | in-kernel `daemon_mgr` (`MAX_RESTART_COUNT = 10`, no backoff, polled from `on_tick`); death notify syscalls 66–68 | supervisor PD with restart policy, cap re-derive, client rebind | #191, #516 |
| Caps | `CapType` {Null, Task, Endpoint, Frame, CNode, Untyped, Mmio, Irq, IoMmuDma, Msix, Wdog} | add TCB, VSpace, PageTable, Notification, SchedContext; split delete/revoke | #50, F1, F2 |
| Process mgmt | `FORK/EXEC/WAITPID/KILL/GETPID` in kernel | proc-mgr PD over TCB/VSpace mechanisms | F11 |
| Syscalls | `MAX_SYSCALL = 105` (`syscall/syscall.hpp:SyscallNumber`) | closed certified set (§3) | #49 |

### 2.1 Authoritative release profile (WP1)

`tools/meson/release-profile.tsv` is the machine-checked twin of this table;
both change in the same commit. Statuses: `ENFORCED` (shipped default == target,
including arch-scoped fail-closed `target=0`), `PENDING:WPn` (target flip owned by
WPn), `TEST_ONLY` (debug-only fault injection), `HARD_ERROR` (retired `#error`).
Spec-only rows (no knob yet): WP6 `PdRole::IRQ_MUX` / `userspace/irq-mux.c`
(direct delivery invariant, per-line NOTIFY bitmask), WP7 certified syscall
surface, WP8 passive-server donation / SDF RPC bounds, WP9 final 2x3 + audit.

| Subsystem | Knob(s) | Debug / Release | Target | PD ELF / role | Kernel mechanism retained | SDF composition row | Fallback status | Owner WP |
|---|---|---|---|---|---|---|---|---|
| time | `CONFIG_TIMER_SRV` | 1 / 1 | 1 | PdRole::TIMER_SRV / bin/timer-srv.c.elf | tick + budget + timeout faults | declared | `hard-error` | WP1 |
| vfs | `CONFIG_VFS_SRV` | 1 / 1 | 1 | PdRole::VFS_SRV / bin/vfsd.c.elf | fd-table + authorize + per-open channel transport | declared | `pending:WP9` | WP1 |
| block | `CONFIG_BLOCK_SRV` | 1 / 1 | 1 | PdRole::BLOCK_SRV / bin/block-srv.c.elf | SDF cap routing + channel transport | declared | `pending:WP9` | WP1 |
| serial | `CONFIG_SERIAL_TX_SHM` | 1 / 1 | 1 | - / - | SHM ring transport + panic raw output | kernel mechanism | `pending:WP9` | WP1 |
| serial | `CONFIG_DRIVER_PD_SERIAL` | 1 / 1 | 1 | PdRole::SERIAL / bin/serial-pd.c.elf | SDF IRQ/cap routing | declared | `pending:WP9` | WP1 |
| rtc | `CONFIG_DRIVER_PD_RTC` | 1 / 1 | 1 | PdRole::RTC / bin/rtc-pd.c.elf | SDF IRQ/cap routing | declared | `pending:WP9` | WP1 |
| fb | `CONFIG_DRIVER_PD_FB` | 1 / 1 | 1 | PdRole::FB / bin/console.c.elf | panic raw write only | declared | `pending:WP9` | WP1 |
| net | `CONFIG_DRIVER_PD_NET` | 1 / 1 | 1 | PdRole::NET / bin/net-pd.c.elf | SDF IRQ/cap routing | declared | `pending:WP9` | WP1 |
| kbd | `CONFIG_DRIVER_PD_KBD (x86_64)` | 1 / 1 | 1 | PdRole::KBD / bin/kbd-pd.c.elf | SDF IRQ/cap routing | declared | `pending:WP9` | WP1 |
| kbd | `CONFIG_DRIVER_PD_KBD (aarch64)` | 0 / 0 | 0 | PdRole::KBD / bin/kbd-pd.c.elf | fail-closed off-x86 | declared | `hard-error` | WP1 |
| kbd | `CONFIG_DRIVER_PD_KBD (riscv64)` | 0 / 0 | 0 | PdRole::KBD / bin/kbd-pd.c.elf | fail-closed off-x86 | declared | `hard-error` | WP1 |
| term | `CONFIG_TERM_SRV` | 0 / 0 | 0 | - / - | panic raw write only | kernel mechanism | `hard-error` | WP1 |
| block | `CONFIG_DRIVER_PD_BLOCK` | 0 / 0 | 0 | - / - | none (block-srv sole owner) | kernel mechanism | `hard-error` | WP1 |
| time | `CONFIG_TIMER_SRV_FAULT_INJECT` | 0 / 0 | 0 | - / - | debug-only fault shell command | kernel mechanism | `test-only` | WP1 |
| vfs | `CONFIG_VFS_SRV_FAULT_INJECT` | 0 / 0 | 0 | - / - | debug-only fault shell command | kernel mechanism | `test-only` | WP1 |
| block | `CONFIG_BLOCK_SRV_FAULT_INJECT` | 0 / 0 | 0 | - / - | debug-only fault shell command | kernel mechanism | `test-only` | WP1 |
| driver | `CONFIG_DRIVER_PD_FAULT_INJECT` | 0 / 0 | 0 | - / - | debug-only fault shell command | kernel mechanism | `test-only` | WP1 |
| proc | `CONFIG_PROC_MGR_FAULT_INJECT` | 0 / 0 | 0 | - / - | debug-only fault shell command | kernel mechanism | `test-only` | WP1 |
| sync | `CONFIG_SYNC_SRV_FAULT_INJECT` | 0 / 0 | 0 | - / - | debug-only fault shell command | kernel mechanism | `test-only` | WP1 |
| shm | `CONFIG_SHM_MGR_FAULT_INJECT` | 0 / 0 | 0 | - / - | debug-only fault shell command | kernel mechanism | `test-only` | WP1 |
| entropy | `CONFIG_ENTROPY_SRV_FAULT_INJECT` | 0 / 0 | 0 | - / - | debug-only fault shell command | kernel mechanism | `test-only` | WP1 |
| sched | `CONFIG_SCHED_POLICY_SRV_FAULT_INJECT` | 0 / 0 | 0 | - / - | debug-only fault shell command | kernel mechanism | `test-only` | WP1 |
| log | `CONFIG_LOG_SRV_FAULT_INJECT` | 0 / 0 | 0 | - / - | debug-only fault shell command | kernel mechanism | `test-only` | WP1 |
| memory | `CONFIG_MEM_MGR_BOOTSTRAP` | 0 / 0 | 1 | PdRole::MEM_MGR / userspace/mem-mgr-pd.c | boot handover + fixed pools | declared | `pending:WP2` | WP2 |
| memory | `CONFIG_STATIC_POOLS_ONLY` | 0 / 0 | 1 | - / - | post-freeze PMM deny | kernel mechanism | `pending:WP2` | WP2 |
| memory | `CONFIG_MEM_MGR_SRV` | 0 / 0 | 1 | PdRole::MEM_MGR / userspace/mem-mgr-pd.c | handover target + MemRpc serve (ALLOC/STATS; FREE unsupported) | declared | `pending:WP2` | WP2 |
| proc | `CONFIG_PROC_MGR` | 1 / 0 | 1 | PdRole::PROC_MGR / bin/proc-mgr.c.elf | clone/ELF/waitpid/trap mechanism in caller context | declared | `pending:WP3` | WP3 |
| proc | `CONFIG_PROC_MGR_CARVE_FORK` | 1 / 0 | 1 | PdRole::PROC_MGR / bin/proc-mgr.c.elf | retype + VSPACE_MAP mechanism | declared | `pending:WP3` | WP3 |
| supervision | `CONFIG_SUPERVISOR` | 1 / 0 | 1 | PdRole::SUPERVISOR / userspace/supervisor.c | death latch + TCB suspend/resume | declared | `pending:WP4` | WP4 |
| supervision | `CONFIG_DAEMON_CRASH_RESTART` | 0 / 0 | 1 | PdRole::SUPERVISOR / userspace/supervisor.c | SDF compose/rebind mechanism | declared | `pending:WP4` | WP4 |
| sync | `CONFIG_SYNC_SRV` | 1 / 0 | 1 | PdRole::SYNC_SRV / bin/sync-srv.c.elf | Notify wake + death/restart | declared | `pending:WP5` | WP5 |
| shm | `CONFIG_SHM_MGR` | 0 / 0 | 1 | PdRole::SHM_MGR / bin/shm-mgr.c.elf | capability map + ring header/epoch check | declared | `pending:WP5` | WP5 |
| shm | `CONFIG_SHM_MGR_ENFORCE` | 0 / 0 | 1 | PdRole::SHM_MGR / bin/shm-mgr.c.elf | capability map + ring epoch check | declared | `pending:WP5` | WP5 |
| entropy | `CONFIG_ENTROPY_SRV` | 0 / 0 | 1 | PdRole::ENTROPY_SRV / bin/entropy-srv.c.elf | hardware entropy mechanism | declared | `pending:WP5` | WP5 |
| entropy | `CONFIG_ENTROPY_SRV_ENFORCE` | 0 / 0 | 1 | PdRole::ENTROPY_SRV / bin/entropy-srv.c.elf | hardware entropy mechanism | declared | `pending:WP5` | WP5 |
| sched | `CONFIG_SCHED_POLICY_SRV` | 0 / 0 | 1 | PdRole::SCHED_POLICY_SRV / bin/sched-policy.c.elf | admission/clamp/mutation mechanism | declared | `pending:WP5` | WP5 |
| sched | `CONFIG_SCHED_POLICY_SRV_ENFORCE` | 0 / 0 | 1 | PdRole::SCHED_POLICY_SRV / bin/sched-policy.c.elf | admission/clamp/mutation mechanism | declared | `pending:WP5` | WP5 |
| log | `CONFIG_LOG_SRV` | 0 / 0 | 1 | PdRole::LOG_SRV / bin/log-srv.c.elf | fixed dmesg/klog rings + panic raw write | declared | `pending:WP5` | WP5 |
| log | `CONFIG_LOG_SRV_ENFORCE` | 0 / 0 | 1 | PdRole::LOG_SRV / bin/log-srv.c.elf | fixed dmesg/klog rings + renderer | declared | `pending:WP5` | WP5 |
| cap | `CONFIG_CAP_BROKER` | 0 / 0 | 1 | PdRole::CAP_BROKER / bin/cap-broker.c.elf | capability enforcement/cache lookup | declared | `pending:WP5` | WP5 |
| cap | `CONFIG_CAP_BROKER_ENFORCE` | 0 / 0 | 1 | PdRole::CAP_BROKER / bin/cap-broker.c.elf | capability enforcement/cache lookup | declared | `pending:WP5` | WP5 |
| procfs | `CONFIG_PROCFS_SRV` | 0 / 0 | 1 | PdRole::PROCFS_SRV / bin/procfs-srv.c.elf | fd-table + authorize + readdir listing | declared | `pending:WP5` | WP5 |
| watchdog | `CONFIG_WDOG_MON` | 0 / 0 | 1 | PdRole::WDOG_MON / bin/wdog-mon.c.elf | tick scan + death pulses + watchdogd | declared | `pending:WP5` | WP5 |

---
## 3. Target kernel API

### 3.1 Rule

The certified kernel API is a **closed set** of numbered entries. The set is
defined by Table T-1, not by a count in prose. `syscall_surface` SHALL assert
the exact set. Any addition requires SIL 3 justification (feeds #80). Retired
numbers SHALL NOT be reused.

Legend: **KEEP** certified mechanism · **KEEP-D** `CONFIG_DEBUG`-only,
excluded from the certified set · **MOVE** behaviour moves to a server RPC,
number retired · **RETIRE** number retired without replacement ·
**GATED** live, retirement gated on a migration step.

### 3.2 Table T-1 — disposition of every number 0–104

| Nr | Name | Today | Disposition |
|---|---|---|---|
| 0 | YIELD | live | KEEP |
| 1 | SEND | live | KEEP |
| 2 | RECEIVE | live; `arg3` = timeout ticks, 0 = forever (`syscall_handlers_ipc.cpp:sys_receive`) | KEEP |
| 3 | SEND_SYNC | live; Call semantics (`ipc.cpp:IPC::send_sync`) | KEEP |
| 4 | PRINT | live | RETIRE → log-srv RPC; panic raw write stays (not a syscall) |
| 5 | GET_TICKS | live | KEEP |
| 6 | EXIT | live, self only | KEEP |
| 7 | CREATE_MAILBOX | no-op stub returning success | RETIRE |
| 8 | DESTROY_MAILBOX | no-op stub | RETIRE |
| 9–19 | OPEN, READ, CLOSE, FSTAT, WRITE, LSEEK, IOCTL, READDIR, STAT, DUP, CHDIR | live | MOVE → vfs-srv |
| 20 | EXEC | live | MOVE → proc-mgr (mechanism in caller context; verdict under `CONFIG_PROC_MGR`, debug 1 / release 0; retirement gated on the release flip) |
| 21 | FORK | live | MOVE → proc-mgr (mechanism in caller context; verdict under `CONFIG_PROC_MGR`, debug 1 / release 0; retirement gated on the release flip) |
| 22 | WAITPID | live | MOVE → proc-mgr (mechanism in caller context; verdict under `CONFIG_PROC_MGR`, debug 1 / release 0; retirement gated on the release flip) |
| 23 | GETPID | live | MOVE → proc-mgr (mechanism in caller context; verdict under `CONFIG_PROC_MGR`, debug 1 / release 0; retirement gated on the release flip) |
| 24 | KILL | POSIX signal delivery | MOVE → proc-mgr; stop authority via N2 (mechanism in caller context; verdict under `CONFIG_PROC_MGR`, debug 1 / release 0; retirement gated on the release flip) |
| 25 | PIPE | live | MOVE → vfs-srv (SHM-backed) |
| 26 | DUP2 | live | MOVE → vfs-srv |
| 27 | NOTIFY | live | KEEP |
| 28 | NOTIFY_WAIT | live | KEEP |
| 29 | EVENT_SET | live | MOVE → sync-srv |
| 30 | EVENT_WAIT | live | MOVE → sync-srv |
| 31 | SIGNAL | live | MOVE → proc-mgr (#164) (mechanism in caller context; verdict under `CONFIG_PROC_MGR`, debug 1 / release 0; retirement gated on the release flip) |
| 32 | SIGRETURN | live | MOVE → proc-mgr (#164) (mechanism in caller context; verdict under `CONFIG_PROC_MGR`, debug 1 / release 0; retirement gated on the release flip) |
| 33 | ALARM | live | KEEP (per-task tick-counter signal delivery stays kernel-internal; #194 decided STAYS, sleeper-wake leg dead under ON) |
| 34 | GETTOD | live | SHIPPED → timer-srv anchor cell (M6) |
| 35 | UNAME | live | MOVE → supervisor RPC (static data) |
| 36 | PAUSE | RETIRED (landed, F20 #572: 0 libc callers; slot = sys_unimplemented) | — |
| 37–40 | BUF_ALLOC, BUF_FREE, BUF_MAP, BUF_UNMAP | live | MOVE → SHM-manager |
| 41–43 | MKDIR, UNLINK, RMDIR | live | MOVE → vfs-srv |
| 44–46 | BRK, GETRLIMIT, SETRLIMIT | live | MOVE → mem-mgr |
| 47 | GETRANDOM | live | MOVE → entropy-srv (proxy landed, knob 0; flip at M15) |
| 48 | KLOG | live | MOVE → log-srv |
| 49 | REBOOT | live | KEEP, supervisor-cap-gated |
| 50 | HALT | live | KEEP, supervisor-cap-gated |
| 51 | CAP_GRANT | live | KEEP |
| 52 | CAP_COPY | live | KEEP |
| 53 | CAP_REVOKE | live, object-wide | KEEP, semantics redefined: derivations only (INV-MK-7) |
| 54 | CAP_MINT | live | KEEP |
| 55 | IOPORT_GRANT | live, x86_64 only | KEEP; aarch64/riscv64: not applicable, fail-closed |
| 56 | CAP_RETYPE | live; target type per invocation (F1 #554) | KEEP, extended: target type per invocation (F1) |
| 57 | IRQ_REGISTER | live; mode 0 WAIT, 1 NOTIFY, 2 WAIT_ACK | KEEP |
| 58 | IRQ_WAIT | live; arg1 timeout ticks, 0 = forever (`syscall_handlers_irq.cpp:sys_irq_wait`) | KEEP |
| 59 | IOMMU_MAP | live, x86_64 VT-d only | KEEP; other arches fail-closed (§11) |
| 60 | IOMMU_UNMAP | live, x86_64 only | KEEP |
| 61 | MMIO_MAP | live | KEEP (mechanism; policy in mem-mgr) |
| 62 | MMIO_UNMAP | live | KEEP |
| 63 | FRAME_CREATE | live; allocates from PMM | GATED → RETIRE at M12 |
| 64 | FRAME_MAP | live | KEEP |
| 65 | FRAME_UNMAP | live | KEEP |
| 66 | DEATH_WATCH | live | KEEP |
| 67 | DEATH_RECV | live | KEEP |
| 68 | DEATH_UNWATCH | live | KEEP |
| 69–73 | PAGER_REGISTER, PAGER_RECV, PAGER_MAP, PAGER_ABORT, PAGER_UNREGISTER | live | KEEP |
| 74 | SEND_FAST | live, register passing | KEEP |
| 75 | RECV_FAST | live; arg3 timeout ticks, 0 = forever (`syscall_handlers_ipc.cpp:sys_recv_fast`) | KEEP |
| 76 | SEND_SYNC_FAST | live; calls blocking `IPC::send_sync` | KEEP |
| 77 | SET_AFFINITY | live (`Scheduler::set_affinity_err`) | KEEP mechanism; placement policy → sched-policy srv (proxy landed, knob 0; flip at M15) |
| 78 | GET_AFFINITY | live | KEEP |
| 79 | TIMES | live (`Scheduler::read_times`) | KEEP |
| 80–83 | CLOCK_GETTIME, NANOSLEEP, TIMER_CREATE, TIMERFD_CREATE | live | SHIPPED → timer-srv (M6 flip) |
| 84 | ABI_VERSION | live | KEEP |
| 85 | TLS_SET | live | KEEP |
| 86–90 | TASK_DEBUG_ATTACH / READ_REGS / WRITE_REGS / READ_MEM / WRITE_MEM | live under `CONFIG_DEBUG`, ENOSYS in release | KEEP-D |
| 91 | WATCHDOG_CREATE | live, WdogCap-gated | KEEP |
| 92 | WATCHDOG_KICK | live | KEEP |
| 93–96 | THREAD_CREATE, THREAD_EXIT, THREAD_JOIN, THREAD_WRAP | live (#52, #53) | KEEP |
| 97 | REPLY_RECV | live (M3, F3/Q2 #556) | KEEP |
| 98 | CAP_DELETE | live (M11, F2 #555) | KEEP |
| 99 | TCB_CONFIGURE | live (F4 N1 #557) | KEEP |
| 100 | TCB_SUSPEND | live (F4 N2 #557) | KEEP |
| 101 | TCB_RESUME | live (F4 N3 #557) | KEEP |
| 102 | VSPACE_MAP | live (M11, F5 #558) | KEEP |
| 103 | VSPACE_FRAME_MAP | live (F11 Stage C, N10 #564) | KEEP |
| 104 | VSPACE_ACTIVATE | live (F11 Stage C, N11 #564) | KEEP |

### 3.3 New entries (numbers `TBD at API freeze`)

| ID | Name | Justification |
|---|---|---|
| N1 → 99 | TCB_CONFIGURE | RESOLVED at F4 as syscall 99 (#557): priority, affinity, SchedContext binding and fault endpoint as one cap-gated invocation (schedctx/endpoint UNSUPPORTED at F4) |
| N2 → 100 | TCB_SUSPEND | RESOLVED at F4 as syscall 100 (#557): supervisor must stop a hung PD; no mechanism exists (KILL is signal delivery) |
| N3 → 101 | TCB_RESUME | RESOLVED at F4 as syscall 101 (#557): counterpart of N2; also starts a retyped TCB |
| N4 → 102 | VSPACE_MAP | RESOLVED at F5 as syscall 102 (#558): one PageTable object linked at a 9-bit-component path under a VSpace root; WRITE on the VSpace + READ on the PageTable, zero allocation, destructive delete |
| N10 → 103 | VSPACE_FRAME_MAP | RESOLVED at F11/M14 as syscall 103 (#564): map a FrameCap into a VSpace other than the caller's; WRITE on the VSpace + READ on the Frame, explicit VA, unmapped-window probe |
| N11 → 104 | VSPACE_ACTIVATE | RESOLVED at F11/M14 as syscall 104 (#564): bind a carved VSpace root to the TcbCap-named unpublished target; kernel-half converge + subtree re-validation, no register write |
| N5 | REPLY_RECV | RESOLVED at M3 as syscall 97 (F3/Q2 #556): reply to the recorded caller and receive the next request, dest + token implicit kernel-held |
| N6 → 98 | CAP_DELETE | delete one's own slot without invalidating other holders |
| N7 | SC_BIND | bind a SchedContext to a TCB |
| N8 | SC_UNBIND | counterpart of N7 |
| N9 | SC_DONATE | explicit donation where Call-implicit donation does not apply (if Q1 selects donation) |

FAST-tier membership of N1–N9 is decided at API freeze under the
pointer-free rule of `syscall-fastpath.md` §0.

### 3.4 Derived counts (informative; the set in T-1 is normative)

KEEP: 0, 1, 2, 3, 5, 6, 27, 28 (8), 49, 50 (2), 51–62 (12), 64–79 (16),
84, 85 (2), 91–104 (14) = 54.
New: N7–N9 = 3 (N4 resolved to 102 at F5 #558; N1–N3 resolved to 99–101 at F4 #557; N5 resolved to 97 at M3; N6 resolved to 98 at F2 #555) + N10–N11 = 2 (resolved to 103–104 at F11 #564). Certified total = 57. KEEP-D: 86–90 = 5 (debug builds only).
MOVE/RETIRE/GATED: 4 (1), 7–26 (20), 29–48 (20), 63 (1), 80–83 (4) = 46.
KEEP 54 + KEEP-D 5 + MOVE/RETIRE/GATED 46 = 105 numbers (0–104), and
`MAX_SYSCALL` = 105, so every existing number has exactly one
disposition.

### 3.5 Affinity and accounting split

The mechanism stays in the kernel: `Scheduler::set_affinity_err` (admission
probe), `Scheduler::queue_target`, `Scheduler::read_times`, and
`Scheduler::is_current_on_any_cpu`. Pinning per #167 is honoured: isolated RT
cores are excluded from the balancer. Placement policy moves to the
scheduler-policy server (F15). Violations fail with a typed error.

F15 (#568) has landed as strangler step a at knob 0
(`CONFIG_SCHED_POLICY_SRV`, proxy + PD + SDF row, no dispatch move). The
split is verdict-only (D1/D2): the PD decides cross-family authority, the
per-class envelope and the per-owner churn budget; the kernel keeps the
clamp chain, the Liu-Leyland admission arithmetic, the quiesce/lock
windows and the mutation, and intersects the PD envelope
(`requested & granted`) before running the unchanged mechanism. A PD
reply can only remove a placement change, never widen one. See
`docs/specs/sched-policy-srv.md`.

## 4. Kernel object model

### 4.1 Object types

Existing `CapType` (`cap/cap_types.hpp`): Null, Task, Endpoint, Frame, CNode,
Untyped, Mmio, Irq, IoMmuDma, Msix, Wdog.
Required additions (F1): TCB (split from Task as the schedulable object),
VSpace, PageTable, Notification, SchedContext, Reply (if Q2 selects reply
objects).

### 4.2 Retype

- The target type is a per-invocation argument of `CAP_RETYPE` (F1 #554).
  The Untyped records its physical range and watermark only.
- REQUIRED: the target type is a per-invocation argument of `CAP_RETYPE`. The
  Untyped records its physical range and watermark only.
- Every object type SHALL have a fixed, compile-time size; retype SHALL fail
  with a typed error if the remaining range is too small. No partial object.
- Retyped kernel objects SHALL be reclaimable only by revoking the parent
  Untyped's derivations, which destroys every object carved from it.

### 4.3 Delete vs revoke

- `CAP_DELETE` (N6): removes the caller's slot. If it was the last reference
  the object is destroyed; otherwise other holders are unaffected.
- `CAP_REVOKE` (53): destroys all derivations of the named cap; the named
  cap itself survives. Requires a derivation tree per object (#50).
- Both SHALL be bounded: derivation depth is bounded at creation by
  `CONFIG_CAP_MAX_DEPTH` = 8 (deeper derivations fail closed with
  `CAP_ERR_DEPTH_EXCEEDED`, F2 #555); a revoke that exceeds its per-call
  work budget (`kRevokeEdgeBudget` = 64) returns typed
  `CAP_ERR_REVOKE_INCOMPLETE` and is resumable by re-invocation (Q2: the
  depth dimension is enforced at creation, the revoke-time typed-error /
  resume contract on the work dimension).

### 4.3b VSPACE_MAP (N4, F5 #558)

`VSPACE_MAP` (102) links one carved PageTable object at a packed
9-bit-component path under a carved VSpace root (WRITE on the VSpace,
READ on the PageTable, one 8-byte table-link store, zero allocation).
Single parent per table (INV-VS-1: registry phys-identity scan refuses a
second parent), full TLB shootdown before the zero on every removal
(INV-VS-5, amended), and destructive delete — CAP_DELETE on a mapped cap
destroys its link on the last release (INV-VS-8, never a revoke).  No
carved space is ever activated at F5; **M14 inherits and spends the
activation guard through the surface below.**
Activation (`VSPACE_ACTIVATE` (104), or the fork composer's internal
`CarveBinding::activate`) requires WRITE on the VSpace and a TcbCap
naming the target; refuses a root that is the caller's active space,
already activated, or owned by a RUNNING/TERMINATING task;
re-validates the whole subtree top-down through the per-arch codec
before install (`SUBTREE_INVALID`); writes **no** arch control register
(the scheduler publishes the root at the target's first dispatch —
x86_64 CR3 via `context_id_tag`, aarch64 TTBR0 with the task's ASID,
riscv64 SATP); and pins the VSpace cap until the binding drains at
teardown.  While activated the root refuses `VSPACE_MAP` links
(`VSPACE_ERR_ACTIVATED`) and `CAP_DELETE`; deactivation performs a full
shootdown, and every teardown path flushes **before** zeroing
(INV-VS-5, amended).  Frames enter a carved space only through
`VSPACE_FRAME_MAP` (103), which requires WRITE on the VSpace and READ
on the FrameCap, refuses a kernel-backed frame, requires an unmapped
target window, and maps NX unless the executable flag is set.

### 4.4 Receive with timeout

`RECEIVE` (2) and `RECV_FAST` (75) already accept a timeout in ticks
(`syscall_handlers_ipc.cpp`). No new timeout-receive entry is required.

## 5. IPC contracts

### 5.1 Call

`SEND_SYNC` (3) and `SEND_SYNC_FAST` (76) are Call: send, then wait for a
reply from that receiver. Today the caller waits in a halt loop inside the
syscall (`ipc.cpp:IPC::send_sync`); the wait ends on reply, on bounded
timeout (`send_sync_bounded`), or never. REQUIRED: every Call on a server path
is bounded (INV-MK-3), and the death of the receiver wakes the caller with a
typed error (INV-MK-11).

### 5.2 Reply matching

Today replies are matched by sender id. `ipc.md` §2 accepts same-sender stale
replies as a residual. REQUIRED (Q2 DECIDED, owner, #512): each Call carries a
one-shot generation-tagged reply id (kernel-held token, Q1-style tag extended
to the call); a reply without a live token is dropped, and a consumed token
never matches again. The kernel stamps the caller identity on the Call request
path (plain `send_sync` included, mirroring `send_via_cap`), so token plus
stamped identity is unforgeable by a local peer. R-INPUT (owner, #512): every
server RPC validates its input first and rejects malformed messages with a
typed error; a service SHALL NEVER terminate because of a communication error.
No delegation: reply rights are not transferable in v0.6.1 (revisit only if a
protocol ever requires handoff; reply objects stay deferred with F1/F2).

### 5.3 FAST tier

`CONFIG_IPC_FAST_PAYLOAD_BYTES = 48`, pointer-free, oversize fail-closed
(`syscall-fastpath.md`, `ipc-fastpath.md`). FAST is register passing only. It
is not a direct switch and does not bypass the scheduler. Every control
message between servers SHALL fit 48 B (`BlockRpc` is `static_assert`ed
`== 48`, `TimerRpc` and `VfsRpc` `<= 48`); bulk data SHALL use §5.4.

### 5.4 Bulk channels

- SPSC rings in capability-mapped shared frames (`shm.md`,
  `ipc/shm_ring.hpp`), INV-MK-8.
- REQUIRED: the ring header gains an `epoch` field (header version bump). A
  peer SHALL reject a ring whose epoch differs from the epoch it bound to,
  and rebind (§10 D5).
- IMPLEMENTED (F14 #567, strangler step-a): `epoch` at offset 32
  (`SHM_RING_VERSION = 3`); kernel-only writer; `epoch == 0` sentinel =
  unmanaged ring (pre-F14 behaviour, byte-identical); `shm_ring_epoch_ok`
  at batch entry; mismatch ⇒ drop + one re-resolve (INV-SHM6/INV-SHM7).
- Wake-ups for rings use Notify, never polling loops without a bound.

### 5.5 Donation (if Q1 selects donation)

- Donated: the caller's SchedContext (budget, period, priority).
- Lifetime: lent on Call, returned exactly once on reply, on timeout fault,
  or on server death. A SchedContext SHALL NOT be held by two TCBs at once.
- Chain depth bound: `kSchedContextMaxChainDepth = 4` (#190 M13); a Call
  that would exceed it fails with typed `DEPTH_EXCEEDED` (IPC
  DONATION_DEPTH) before blocking.
- Overrun: budget exhaustion inside a passive server is handled
  kernel-side (`reset_with_notify`): the chain unwinds, SC returns to
  root exactly once, the server is parked/reset to receive with
  `reset_pending`, root observes `IPC_ERR_BUDGET_OVERRUN` (614–620 block),
  and a 48 B timeout fault record (`SchedContextFaultMsg`, type
  0x53434654, sender_id=0 kernel-origin sentinel, consumed/budget ticks)
  is delivered to the handler bound via `Endpoint::bind_receiver` (task
  msg_queue; no endpoint syscall; handler is application-level recovery
  only, kernel reset is authoritative). Explicit loans reset to UNBOUND
  with deferred loan-pin release. Fault queue-full: attempts < 4
  retained, attempt 4 dropped and counted; `service_pending` is invoked
  only in task context at Syscall/receive/send_sync/idle sites.
- Passive server initialisation: a passive server SHALL be started on a
  temporary SchedContext, reach its receive point, and then unbind (N8). The
  same sequence is mandatory after every restart (§9.3).
- IMPLEMENTED (F18, #571): the external-pager inversion acceptance
  (`external-pager.md` B9) is replaced by this rule - B9 now states the
  donated-context end state (transitive donation, depth bound 4, returned
  exactly once) and the enforced-priority interim checked by
  `sdf_compose`, with no inversion accepted.

If Q1 selects "no donation", the alternative is normative: every server's
priority SHALL be at least the highest priority of any client that calls it,
checked by `sdf_compose`; a composition that violates it fails.
R-TIME (owner, #512): Q1 is DECIDED for transitive donation (depth bound 4);
time exhaustion is PREVENTED by donation, not merely detected — every server
call runs under a donated context. Until M13 lands donation, the
enforced-priority rule above applies to every SDF row.

### 5.6 Latency model

- Mechanism: a blocking hop is applied at the next timer interrupt
  (INV-MK-5). At `CONFIG_TICK_HZ = 1000` each hop costs up to 1 ms. A file read
  routed client → vfs-srv → block-srv → vfs-srv → client has four blocking
  hops.
- REQUIRED: direct switch on Call and REPLY_RECV (migration M3, Q3 DECIDED scope):
  when the receiver is blocked in receive and runnable on this core, the kernel
  switches to it inside the syscall, without waiting for a tick. No
  synchronous-SEND switch (deferred to a follow-up only with new evidence).
  IMPLEMENTED (M3): the Call publish arms a one-shot reply ticket; the waiter
  attempts `Scheduler::try_direct_switch` (single publisher
  `switch_to_task`, H2 single-writer; refusal falls through to the tick
  path); the arch trigger (x86_64 self-IPI 0xE1, aarch64 SGI 11, riscv64
  SSIP) applies the arm at a nested depth-2 epilogue, or the depth-1
  syscall-tail epilogue applies it when no trigger arrives before the
  syscall returns. At-most-once, loss degrades to one tick — never a strand.
  Context admission is the shared #583 predicate (`arch::
  isr_context_park_denied`, #645): an own syscall-trap level is admitted
  (x86_64/riscv64 own frame; aarch64 nesting counter vacuously 0, INV-NEST-2;
  rv64 per-task depth #641/#678), while hardware/nested ISRs and stale
  nesting with IF==0 keep the tick path.
- Per-hop bound and end-to-end overhead target (Q3 numbers frozen post-M0,
  TCG-debug record; HW re-ratification required per §7.4 before any
  certification claim): M0 (QE, #570, `docs/specs/ipc-baseline.md` §4)
  measured slope_ticks_per_hop_x100 = 100 (exactly 1.00 tick/hop,
  INV-MK-5 limit directly visible; p50 = p99 = pmax per depth, TCG debug).
  Frozen: `per_hop_bound = ceil(3 × p99_hop) = 3 ticks` (3 ms at 1 kHz);
  `end_to_end_overhead(depth) = depth × per_hop_bound + C_kernel`,
  `C_kernel = 0` (hop=0 intercept of the M0 slope fit).
  Structural gate (no measurement needed): a direct-switched M3 hop must
  satisfy `slope_ticks_per_hop(M3) < 1.0` — reaching one full tick falsifies
  "no tick wait". Split-core numbers excluded (unavailable single-CPU gate,
  Q11; #525 owns the multi-hart record).
  Enforcement (M3 hardening, #556): the observable family
  `Scheduler::read_direct_switch_oracles()` (armed/waived/refused counters,
  DEBUG-only) and the `bench` FAIL gate on `slope_x100 < 100` with
  `armed_delta > 0` and `unmarked_delta == 0` (arms by an unmarked task
  under an open park window must be 0 — the seam-carried engagement proof;
  the `waived` branch is defence-in-depth and structurally inert in the
  depth-0 bench flow, `test-harness.md` §5.2); the in-harness waiver
  (`direct_switch_ctx_waivable()`, DEBUG-only, no release code) covers the
  depth conjunct only.

## 6. Preemption, IRQ and lock discipline (#545, #546)

### 6.1 Facts

- x86_64 syscall entry is `int 0x80` through an interrupt gate (`0xEE`,
  `arch/x86_64/hal/idt.cpp:IDT::init`), so IF=0 on entry.
- `sync::SpinLock` is not priority-inheriting and publishes `locked_` before
  `holder_` (`sync/spinlock.hpp`); #545 observed a waiter spinning on
  `(locked=1, holder=NULL)`.
- The lock order `scheduler_lock_ → endpoint/queue lock` used by
  `IPC::block_sender` and the leaf locks `DeathNotify::s_lock_`,
  `g_iopb_lock`, `MessageQueue::lock_` are documented but not enforced.

### 6.2 Contract

1. Syscall handlers run with IF=0 until they block or return; a handler that
   re-enables interrupts SHALL do so only through `IrqGuard` scoping.
2. No spinlock SHALL be held at `reschedule()` or at any BLOCKED transition.
   DEBUG builds SHALL assert this at every `reschedule()` entry.
3. A task SHALL publish its wait channel before it becomes BLOCKED
   (reference pattern: `syscall_handlers_ipc.cpp:sys_receive`).
4. A task holding a non-PI spinlock SHALL NOT block or be descheduled
   voluntarily. Locks shared between task context and ISRs SHALL be taken
   with IRQs disabled.
5. Every IRQ-off region SHALL have a WCET bound recorded in the WCET table.
6. A tick watchdog in the TSC domain SHALL detect a stalled tick (#546).
7. Lock order (outer → inner): `scheduler_lock_` → endpoint / queue lock →
   leaf locks. DEBUG builds SHALL record and check acquisition order.

Landed for M2 (no semantic change to the contract above, code pointers
only): `ParkLockGuard` bounded-spin→timed-park (`sync/park_lock.*`),
lock ranks + per-CPU order bookkeeping (`sync/spinlock_order.*`,
ranks `Sched(1) > Queue(2) > Leaf(3)`), reschedule-entry INV-C1 check
(`scheduler_tick.cpp`), TSC tick watchdog (`task/tick_watchdog.*`,
TIMING+8), per-CPU `IrqGuard` depth + `irq_guard_depth_own()`
(`arch/hal/irq_guard.hpp`, `core/global_state.cpp`), 12-site
ISR-reachability audit (all task-context; `Keyboard::try_forward_to_iocd`
as the fenced precedent). Full instance:
`docs/specs/irq-preemption-contract.md`; ledger:
`docs/irqguard-ledger.md` §"Lock order and acquisition ranks".
Park legs are QE-reachable under the #578 test context (waiver predicate
in `kernel/test/park_seam.hpp`; per-TCB marked members only; depth-1
suite premise unchanged for unflagged tests): timed-park entry asserts
`park_seam_active()`, gate-negative legs keep their denied counters.
The direct-switch sibling (#556): `try_direct_switch`'s IRQ-guard depth
conjunct consults `direct_switch_ctx_waivable()`; release-compiled-out,
production path unconditional; same depth-1 suite premise.

## 7. Static architecture, resources and budgets

### 7.1 System description

The SDF already exists: `task/boot_sdf.hpp` with `sdf_row` / `sdf_compose`
(all-or-nothing with rollback) and cap kinds IRQ, MSIX, MMIO, DMA, FRAME, SHM,
DMA_REGION. Roles: SERIAL, KBD, RTC, FB, BLOCK, NET, VFS_SRV, BLOCK_SRV,
TERM_SRV, LOG_SRV, CAP_BROKER, WDOG_MON, PROCFS_SRV, PROC_MGR, TIMER_SRV,
SUPERVISOR, SYNC_SRV, SHM_MGR, ENTROPY_SRV, SCHED_POLICY_SRV (20; timer-srv
#194, supervisor #191, sync-srv #565, shm-mgr #567, entropy-srv #566 and
sched-policy #568 landed — knobs 0, flips at M15).
REQUIRED additions: rows for mem-mgr, irq-mux; per row a
priority, a budget/period, an Untyped quota, its channels, and its restart
class (§9.3). `sdf_compose` SHALL reject a description whose demand exceeds
any bound in §7.3 (INV-MK-2: `sdf_check_composition`, issue #191 — the
composed description's declared demand is now checked). Each row
additionally carries a core-affinity mask
(Q11-A: placement hint for future #167 pinning only; no cross-core
donation semantics in v0.6.1).

### 7.2 Fixed kernel pools

After handover the kernel keeps only fixed pools sized at build time: MemPool
classes (hard-coded in `memory/mempool.cpp:MemPool::init`: 16…8192 B, last
class 16384 B on aarch64), the IRQ slot table, the death-watch table, IOMMU
tables, IOPB pool. `sizeof(TaskControlBlock)` SHALL be checked by
`static_assert` against the largest MemPool class. The dead
`CONFIG_MEMPOOL_*` macros in `nexios_config.h` SHALL be removed or wired to
the table (F21). `CONFIG_STATIC_POOLS_ONLY` (default 0) is the certification
switch. All seven PMM entry-point pairs (`alloc_page`, `alloc_contiguous`,
`alloc_page_colored`, `alloc_user_page`, `alloc_user_contiguous`,
`alloc_page_table` and their `_err` twins — 14 entry points) deny
post-freeze, including the reserved page-table pool fast path (F21, #573).
REQUIRED (F21, before M4's gate): every post-init PMM entry point SHALL be covered.
Static policy-store budgets (#515): the PD store is 32 entries × 24 B =
768 B PD BSS (`userspace/cap_broker_policy.h`); the kernel cache is 16
slots × 24 B plus 8 counters, all static BSS, boot-reserved, no dynamic
allocation and no new ResourceTracker counters (INV-MK-1 unaffected).
Status (F21, #573): landed + audited — dead macros deleted with resurrection
guard (`tools/check-config.py`, permanent regression fixture
`host/test_check_config_dead`), single live TCB size assert (`task.hpp`),
14/14 deny legs (`pmm.cpp`) with validation-before-deny twin consistency
(INV-F21-6) and the `kPoolCounts`-to-bitmap capacity pin
(`MemPool::kPoolBitmapBits` + compile-time fit assert, INV-F21-7);
close-out chain `a004f9753`/`e51347e0d`/`87d1c4cff` +
`audits/report-20261201-134500-573-code.md`. Harness
verdict path hardened this cycle (fragment-tolerant serial recovery,
`tools/meson/qemu_test.py`); root fix = QE atomic single-write summary
(test scope), tracked on #573. The REQUIRED
sentence above is retained as the invariant the gates enforce.

### 7.3 Bounds vs demand

| Bound | Value (`nexios_config.h`) | Demand / conflict |
|---|---|---|
| `CONFIG_MAX_TASKS` | 64 | all PDs + clients |
| `CONFIG_MAX_CPUS` | 8 | — |
| `CONFIG_CSLOT_COUNT` | 64 per CNode | SDF caps per PD + derived caps |
| `CONFIG_MAX_PER_TASK_OBJECTS` | 32 | mem-mgr owning many objects |
| `CONFIG_CAP_MAX_UNTYPED` | 64 live system-wide | CONFLICT: mem-mgr owning all free memory as Untyped |
| `CONFIG_CAP_MAX_DEATH_WATCHES` | 32 | supervisor watching every PD (≥ 13 roles + new rows) |
| `CONFIG_IOMMU_MAX_DOMAINS` / `_MAPPINGS` | 8 / 128 per domain | net RX rings, block DMA |
| `CONFIG_IOPB_MAX_TASKS` | 8 (x86_64) | CONFLICT: serial, kbd, rtc, ATA block all need port caps |
| `CONFIG_MAX_DAEMONS` | 16 | interim `daemon_mgr` |
| `CONFIG_IPC_FAST_PAYLOAD_BYTES` | 48 | all control RPCs |
| `CONFIG_ZOMBIE_STARVATION_LIMIT` | 32 | death latency (§9.1) |
| `CONFIG_IRQ_STORM_LIMIT` | 256 (all three arches; x86 PIC lines 33–47) | F8 #561: x86 gate in `handle_interrupt_c`, tick vectors 32/0xE0 exempt by name |

New values for conflicting bounds are an owner decision (Q7, F9).

### 7.4 WCET inputs

`scan_deadlines` worst case 2,030,000 cycles with 30 overrun tasks, measured
under TCG (`wcet-reaudit-v0.4.5.md` §3). It runs under `scheduler_lock_` in
the timer ISR. The composed system's task count SHALL be re-measured at each
gate; hardware measurement is required before certification.

## 8. Components

Each subsection gives: (1) current vs end state and syscall mapping,
(2) invariants and safety requirements, (3) protocols and IPC contracts,
(4) failure and supervision, (5) verification.

### 8.1 Scheduler and scheduling-context donation (#190)

1. **State.** No SchedContext object exists. Budgets live in the sporadic
   server (`task/sporadic_server.hpp`); an exhausted server drops to
   `bg_priority` (0 for vfsd and iocd, `taskdefs.cpp`). The only priority
   boost is in `IPC::block_sender` on a full queue. Syscalls: keeps 0, 77–79;
   adds 99 (N1, F4 #557), N7–N9.
2. **Invariants.** SchedContexts are fixed-size retyped objects (INV-MK-1).
   A donated SchedContext is returned exactly once (INV-MK-12). Boost or
   donation SHALL propagate along a blocked chain up to the depth bound, or
   the Call fails. The starvation breaker excludes level 0
   (`ready_queue_manager.cpp`); REQUIRED: an exhausted server SHALL NOT be
   demoted to level 0 unless the SDF declares it background-only, or the
   breaker SHALL be able to serve it.
3. **Protocol.** §5.5. `extra_refills = 0`; window advance
   `remaining = budget_c`, `period_t >= budget_c >= 1`; tick scan charges
   the running holder once (BOUND depth 0 / DONATED / LOANED) and skips
   the legacy TCB `remaining_ticks` charge for SC-held tasks. Depth-0
   owner overrun demotes to `kSchedContextExhaustedPriority = 1` until
   the next window. N7–N9 syscalls 108–110 (`MAX_SYSCALL = 111`),
   typed error block 1301–1320 and IPC block 614–620; implicit Call
   donation only targets PASSIVE servers (NORMAL path byte-identical);
   plain sends to PASSIVE require an explicit LOANED holder; explicit
   loan nesting is refused (`DONATED`); return-on-reply fires at all
   receive exits (publish guard close and RUNNING exits) with deferred
   client wake flags.
4. **Failure.** Timeout fault → kernel reset + 48 B fault record to the
   bound handler (queue-full attempts ≤ 4, then counted drop); server
   death → total chain unwind (dead intermediate/root included, direct
   `(id,gen)` sidecar lookup, purge stale queued requests via
   `probe_pop_from_sender`) and SC returned once with root
   `abort_code = DONATION_UNWOUND` → IPC `DONATION_UNWOUND` (§10 D1).
5. **Verification.** `cap_schedctx`: donate/return exactly once; overrun
   fault; three-hop chain keeps the client's priority at every hop; server
   killed mid-call returns the donation; return-on-reply all sites;
   explicit-loan nesting refusal; purge drain; fault delivery/payload;
   lock-free readers under held lock; ResourceTracker delta 0.

### 8.2 Memory manager and frame/region manager (#193)

1. **State.** Kernel allocates from PMM, MemPool and BufferPool on client
   behalf (INV-MK-1 violations). `FRAME_CREATE` (63) allocates; `CAP_RETYPE`
   (56) carves Frames only. `PMM::alloc_user_page` performs no budget check
   or attribution, while `alloc_page` and `alloc_page_colored` do. End state:
   mem-mgr PD owns all free memory as Untyped; the kernel creates objects only
   by retype. Syscalls: keeps 56, 61, 62, 64, 65; adds N4 (landed, 102);
   retires 63 at M12; moves 44–46 to mem-mgr RPC.
2. **Invariants.** Split into **bootstrap** (M4: root task receives all free
   memory as Untyped, kernel pools frozen) and **policy** (M12: retype-only
   creation). After M4 the BufferPool PMM fallback is removed; exhaustion
   returns a typed error. Every allocation path checks the per-task budget.
   R-MEM (owner, #512, mechanism #575): exhaustion/pressure past the
   threshold latches an explicit unstable-state warning (diagnostic +
   supervisor notify, zero-alloc), never silent coping — the supervisor
   answers by driving the §9.3 fail-safe rows. Mechanism LANDED (Increment
   1+2, #575): trip latches in PMM/MemPool/BufferPool/untyped + waterline
   (oom-rt.md §6); supervisor observation seam with ≤ 2-tick bound (§9.1);
   SUPERVISOR `PdRole` landed (#191) with per-row/per-composition
   fail-safe validation (#634); the residual follow-up is the fail-safe
   **drive** (safe outputs, quiesce order, Q12-A reboot) + the
   supervisor PD itself, both M12.
3. **Protocol.** Clients request memory by RPC (≤ 48 B); mem-mgr retypes from
   its Untyped and grants the resulting cap. The kernel SHALL NOT need memory
   from mem-mgr to deliver mem-mgr's own IPC: every IPC object used by
   mem-mgr is allocated before handover.
4. **Failure.** mem-mgr is a critical server (§9.3): its death is a system
   fault, policy Q12. Revoking an Untyped destroys all objects carved from it;
   in-flight DMA to those frames is handled by §10 D2.
5. **Verification.** `mm_usermgr`: client RPC leaves PMM free count unchanged
   after M4; OOM returns a typed error, never a panic; partition isolation;
   `CONFIG_STATIC_POOLS_ONLY=1` build passes the class once the switch covers
   every post-init PMM entry point (§7.2, F21).
6. **Stage A status (WP2, #49).** Landed (`CONFIG_MEM_MGR_SRV=0` default):
   `PdRole::MEM_MGR` row (`CapKind::CNODE`/`ENDPOINT`, §6.1 19+45=64 slot
   budget), 48 B `MemRpc` (BIND/ALLOC/STATS; FREE → `MEM_ERR_UNSUPPORTED`),
   map-page publication + `transfer_all_to` handover, `userspace/mem-mgr-pd.c`
   skeleton, kernel-origin identity bit (`IpcFlags::KERNEL_ORIGIN` / bit 63)
   and `ipc_recv_from`; see `docs/specs/mem-mgr.md`. Stage B (reclaim flip)
   and Stage C (creation flip) remain open.

### 8.3 IRQ routing and multiplexer (#192)

1. **State.** `IrqDelivery` slots with WAIT / NOTIFY / WAIT_ACK. The storm
   limiter exists on all three arches (F8 #561): aarch64/riscv64 as before,
   x86 via the `handle_interrupt_c` dispatch gate over PIC lines 33–47 with
   the tick vectors 32 (PIT/HPET) and 0xE0 (xAPIC timer) exempt by name; a
   tripped x86 line is masked on the PIC mirror line AND the live I/O APIC
   entry (the `mask_on_delivery` twin). Residual (S3): vectors 34 (PIC
   cascade) and 39/47 (spurious IRQ7/15) sit inside the 33–47 window but map
   by identity to their own line, so no foreign line is ever masked. A
   storm-masked line is fail-closed sticky: it stays masked until its owning
   slot releases it (or reboot); `storm_reset()` restores burst state only
   and is a test-isolation seam, not an unmask path. On x86 every PIC-kind
   arm programs a level-triggered IOAPIC entry (`irq_delivery.cpp`), and
   `mask_on_delivery` runs in WAIT_ACK mode only, so a WAIT-mode level line
   is not masked on delivery — after F8 the x86 WAIT-mode level line is
   bounded by the limiter, i.e. exactly aarch64's contract (WAIT-mode
   mask-on-delivery is deliberately NOT added: it would diverge from
   aarch64, change `pending` accumulation for WAIT users, and alter the
   WAIT/WAIT_ACK mode split; end-state mask semantics belong to the #192
   irq-mux config role). On
   aarch64 the GIC line is masked on delivery in WAIT_ACK mode only; on
   riscv64 the PLIC line is deliberately never masked (edge semantics,
   `irq_delivery.cpp:mask_on_delivery`). `pending` is a saturating
   `uint32_t` counter with a saturating `pending_overflow` side counter (F8
   #561); NOTIFY keeps only the last vector. `sys_irq_wait`
   accepts only the slot's recipient (`r->recipient != t` refused under the
   slot lock), and a second distinct waiter is refused with the typed
   `SYS_ERR_IRQ_ALREADY_WAITING` (1201) under the slot lock before
   `unmask_for_wait` — the single-waiter rule below is a hardening assertion,
   not a defect fix.
   Syscalls: keeps 57–60.
2. **Invariants.** Delivery goes from the kernel directly to the owning PD's
   waiter or Notify; the mux SHALL NOT be in the delivery path. Level lines
   SHALL be masked on delivery (end state, mux era — #192 owns the mask
   semantics; until then WAIT-mode level lines are bounded by the per-arch
   storm limiter) and unmasked only by the owner's ack. Per-line storm
   limiting SHALL exist on all three arches. `pending` SHALL saturate
   and count overflow. A second waiter on a slot SHALL fail with a typed error.
3. **Protocol.** irq-mux holds IrqCaps for shared or remappable lines and
   grants per-line or per-MSI-X-entry caps to drivers; IRTE programming is a
   mux request to the kernel. NOTIFY delivery SHALL carry a per-line pending
   bitmask, not a single last vector.
4. **Failure.** Owner death masks the line, drains `pending`, clears the
   waiter, and bumps the slot generation (§10 D3). Mux death leaves existing
   routes live; only reconfiguration is unavailable.
5. **Verification.** `irq_mux`: owner-only routing; storm on a stuck level
   line is bounded on each arch; revoke and death drain; MSI-X entry
   isolation; double-waiter refusal.

### 8.4 Timer service and timekeeping (#194)

1. **State.** Shipped (M6 flip): `CONFIG_TIMER_SRV` default 1; the
   timer-srv PD serves the full deadline engine and `time/timer_srv.cpp`
   proxies it (wire v2). `CONFIG_TIMER_SRV=0` is retired (`#error`); the
   in-kernel POSIX timer/timerfd/anchor registries and OFF handler bodies
   are deleted. Kernel keeps tick, budget replenishment and timeout
   faults (closed-reference follow-ups #190 fault design/budget and #192
   irq-mux — periodic RTC ticks remain polled-only in #194); timer-srv
   multiplexes all POSIX time. The kernel-internal timed-park sleep
   registry (`PosixTime::sleep_arm/sleep_cancel/sleep_fire/drain_owner/
   reapply_wakes/snapshot_reset` + conversions) stays (INV-T2-R).
   Syscalls: moves 34, 80–83; keeps 5 and 33 (ALARM stays — per-task
   tick-counter signal delivery is kernel-internal; sleeper-wake dead).
2. **Invariants.** timer-srv state is fixed-size; the client table size is an
   SDF parameter. Sleeping clients block in bounded `RECEIVE` or
   `NOTIFY_WAIT`, never in a kernel timer wheel after the flip.
3. **Protocol.** 48 B `TimerRpc`; sync replies (`0xF0000002`) validated
   on type + sender + op echo + epoch + owner id/generation; async fire
   events use `0xF0000003` + token + slot generation (INV-D5 typed
   replies, `reply_type` filter; `timer-srv.md`). Unarmed slots carry
   `deadline_ns == 0` and never fire / never set the idle wait (INV-D2/
   D3). Anchor uses monotone offset floors on both sides (INV-D4).
   timer-srv's own wake source is a tick Notify from the kernel —
   satisfied BY the wheel-expiry message wake (`ipc_recv_timeout`
   returns on it; no per-tick broadcast exists or is added).
4. **Failure.** Epoch bump on restart; clients re-arm. Tombstone overflow
   SHALL be counted and reported, not silently dropped (§10 D6).
5. **Verification.** `srv_timer`: no kernel blocking for sleep after flip;
   50-timer multiplex; restart re-arm; drift bound against the tick.

### 8.5 VFS backends and block storage server (#517)

1. **State.** Under `CONFIG_VFS_SRV=1` (default since #750 S5-C; explicit 0
   override keeps legacy in-kernel VFS) the vfs-srv PD
   is the namespace/data authority: the kernel routes FS syscalls through
   a claim-serialized 48 B `VfsRpc` control plane (RESOLVE/OPEN/STAT/
   READDIR/CREATE/UNLINK/MKDIR/RMDIR/CHANNEL_BIND/CHANNEL_SERVICE) and
   per-open channels (`vfs-srv.md` §#517 Option C). REMOTE TMPFS opens
   own a 4-page shared SPSC ring frame (FrameCap installed in the PD
   CSpace, one of 4 channel slots; `PMM::alloc_user_contiguous(4)` +
   `is_user_page` check); LOCAL backends (INITRD/FAT32/RAMDISK/PROCFS)
   stage into a kernel-private 4 KiB buffer, with writes/mutators
   `-EROFS`. `/dev` (DEVFS), ioctl, chdir, anonymous `sys_pipe`, PIPE
   proxy and timerfd/stdio stay kernel-local. OFF (`CONFIG_VFS_SRV=0`,
   explicit override) keeps the in-kernel VFS authoritative and emits zero
   new symbols/fields. ON config guard: `45 <= CONFIG_CAP_MAX_FRAME_MAPS
   <= 64` (13 static + 2*16 channels) and
   `CONFIG_USER_SHM_VA_BASE + CONFIG_CAP_MAX_FRAME_MAPS *
   CONFIG_USER_SHM_REGION_SIZE <= CONFIG_USER_THREAD_STACK_BASE`; the
   ON gate recipe is `meson setup build/meson-<arch>-vfssrv --cross-file
   cross/<arch>-elf.txt -Darch=<arch>
   "-Dconfig_defs=-DCONFIG_VFS_SRV=1,-DCONFIG_CAP_MAX_FRAME_MAPS=64"`
   (64 × 2 MiB ends at `0x6A000000 <= 0x6C000000` default thread-stack
   base ≤ `mem::STACK_VADDR 0x70000000`; 13 minimum, 19 spares). `task.cpp`
   derives the block's disjointness bound instead of hardcoding
   `0x63000000`. Block-srv has a live path with IRQ delegation
   (`block-srv.md`). #47 is closed; remaining scope is #517. Syscalls:
   moves 9–19, 25, 26, 41–43.
2. **Invariants.** Per-open channels are capabilities; `FrameCap::create
   (phys,4,true)` + PD `CNode::install(Frame,READ|WRITE)` with no outer
   `IrqGuard` around CNode/IPC/Notify/TimerWheel (short lock-free guard
   only pins the PD CSpace); binding/reclaim races resolve through a
   unique owner (state machine `FREE → MINTING → MINTED → BINDING →
   BINDING_RPC → OPEN → CLOSING|REVOKED → RECLAIMING → FREE`, op pins
   defer reclaim). Kernel `OpenDescription` pool is static `.bss`
   `[CONFIG_MAX_FDS*4]` (128 max, `-ENFILE`), `FileDescription::open_id`
   at offset 28 in the existing padding (1-based; 0 none), shared across
   dup/dup2/fork/thread-clone via `fd_share`/`fd_release`, with an
   exclusive `io_busy` token (`-EAGAIN` on concurrent ops) and shared
   atomic offset/size/mode (local lseek/fstat/fcntl). PD-mediated
   namespace ownership (`RESOLVE` inos) + unchanged kernel broker/vfsd
   authorization anchored on ino + reply ino/precondition equality close
   TOCTOU; authorization is done once at the boundary. Block DMA only
   into frames mapped in the block PD's IOMMU domain (INV-MK-9).
3. **Protocol.** 48 B `VfsRpc` / `BlockRpc` control; data through SPSC
   rings per open channel (req/cpl `SharedRingHeader`s at frame 0x000/
   0x100, `VfsChannelHeader`@0x200, data@0x1000, 32 B ring elements at
   0x2000/0x3000; wake tag `0xA5C3|slot|seq|gen_lo12`, bounded wait
   `kVfsChanWaitTicks=1000`, seq-first stale-cpl discard, malformed/
   future cpl revokes). Release-coded kernel→PD `CHANNEL_SERVICE` wake
   is sent with NONBLOCK outside locks after publishing the ring head;
   empty wake is a no-op; wake pulses are authenticated by PD id/gen +
   waiter tuple. Every RPC is bounded (INV-MK-3). Pending-close ring 32
   (teardown enqueue-only, no IPC; drain ≤2 per controlled wrapper).
4. **Failure.** vfs-srv death/restart bumps epoch (CAS skip-0), revokes
   bound channels and wakes waiters with typed `-EIO`; clients receive
   typed errors on open channels and reopen/rebind after restart. Task
   death clears only that task's op/waiter state outside locks (sibling
   shared-fd refs keep OPEN). block-srv death: device quiesced and IOMMU
   domain detached before frames are reclaimed (§10 D2).
5. **Verification.** ON gate per arch: `vfsd_live` (replaces retired
   `vfs_srv_live`; #476 S4), `vfs_chan_live` (7), `vfs_route_live` (5),
   `vfs_chan_fault` (8), `vfs_chan_epoch` (2); `block_srv_live` parity
   (byte-identical to the kernel path); `vfs_server_restart`;
   `block_dma_isolated`; `vfs_authorize_toctou`. OFF gate: full 2×3
   `run_all_classes.sh`.
   Overhead counters assert zero kernel-task LOCAL vfs/channel/wake/
   notify/auth, zero REMOTE VFS RPC with `service==ops`, `notify==ops`,
   and `auth_calls==ops` separately on the user path. Shadow-mode flip
   criterion: §12.

### 8.6 Drivers and console / framebuffer PDs (#476; #48, #51 closed)

1. **State.** PDs exist for serial, kbd, rtc, fb, block, net. The console PD
   renders over SHM (4 ring pages + 1 status page, scanout in 2 MiB chunks,
   `boot_sdf.hpp`). The in-kernel `Terminal` and shell remain. Syscalls: keeps
   55, 57–62; retires 4 and 48 into log-srv.
2. **Invariants.** One owner per device; no ambient authority; restart
   re-derives caps via `sdf_compose` (`driver-pds.md`). Render work per pass
   is bounded. Port-using PDs fit `CONFIG_IOPB_MAX_TASKS` (§7.3 conflict).
3. **Protocol.** Console text over SPSC ring; status page counters; kbd input
   via ring + Notify.
4. **Failure.** fb-pd death: kernel panic path keeps raw write; console
   output buffers in the ring up to its capacity, then drops with a counter.
5. **Verification.** `fb_bounded_render`, `driver_crash_isolated`,
   `irq_no_ambient`, `fb_fault_isolated`, `scroll_bounded`, `log_no_block`.

### 8.7 Supervisor and death notification (#191, #516)

1. **State.** M5 supervisor skeleton LANDED (issue #191): in-kernel
   supervisor task (prio 30, aperiodic, `CONFIG_SUPERVISOR` debug-1 /
   release-0) watches all PDs, restarts per SDF restart class (interim:
   dispose own slots + `sdf_rebind`, epoch publish), and sinks the R-MEM
   observation; in-kernel `daemon_mgr` remains the restart driver while
   `owns_restart()` is false. Death records latch at the funnel incl.
   fault kills (#516). Syscalls: keeps 49, 50, 66–68; adds N2 (100),
   N3 (101); receives 35.
   TCB_CONFIGURE (99) is the N1 companion: one cap-gated invocation for
   priority, affinity, SchedContext binding and fault endpoint (schedctx
   and endpoint fields UNSUPPORTED at F4 — typed refusal, never silent).
   Static format (INV-MK-2). The composed description is the role-indexed
   table set in `task/boot_sdf.{hpp,cpp}`: one row per `PdRole`
   (`kPdRoleCount` = `static_cast<uint64_t>(PdRole::SYNC_SRV) + 1` = 17;
   `SUPERVISOR` = 15), each row a `CapSpec[kMaxCapsPerRole]` cap list
   (`kMaxCapsPerRole` = `CONFIG_DRIVER_PD_MAX_CAPS`) plus a `RowBounds`
   record carrying both the ceilings (`max_caps`, `object_budget`,
   `untyped_quota`, `death_watches`) and the row's own declared demand
   (`declared_caps`, `declared_channels`, `declared_watches`,
   `declared_untyped`). Restart class reads from
   `sdf_role_restart_class`, the fail-safe declaration from
   `sdf_role_failsafe`, declared channels from `sdf_role_channels`. Two
   checks run, both fail closed with a typed `SdfError` and nothing
   minted: `sdf_check_bounds` (one row against its own bound, before a
   single cap installs) and `sdf_check_composition` (the composed
   description against the §7.3 system bounds — `CONFIG_CAP_MAX_UNTYPED`
   64, `CONFIG_CAP_MAX_DEATH_WATCHES` 32, `CONFIG_CSLOT_COUNT` 64 per
   CNode — plus a restart class per role and a fail-safe contribution per
   Critical/Restartable row). Demand ≤ bound is therefore checked, not
   asserted: that is the INV-MK-2 close. The SUPERVISOR row is
   policy-only (`sdf_policy_only`: no IRQ/MSIX/MMIO/DMA), zero caps,
   `object_budget` = `CONFIG_MAX_PER_TASK_OBJECTS_INFRA` (256, Q7),
   `death_watches` = `declared_watches` = `CONFIG_MAX_DAEMONS` (16 — half
   of the 32 system-wide watch slots, §7.3 / §10 D8),
   `declared_channels` = 1 (`DEATH_NOTIFY`), `declared_untyped` = 0, and
   restart class Critical.
   Boot derivation. The supervisor row is the last enabled `TaskDef` in
   `task/taskdefs.cpp` (`{"supervisor", KERNEL, true, supervisor::main}`,
   prio 30, period 0) and is appended AFTER every `SPORADIC_SERVER` row:
   the daemon set is complete when the supervisor first reconciles, and
   earlier PIDs stay stable (vfsd 2, iocd 3, …). Prio 30 is the highest
   SDF priority (highest PD row 20, harness 10, ceiling 127). Period 0
   makes the row aperiodic — no deadline entry, I-4-exempt, and the one
   deliberate KERNEL-type exception to the sporadic-server parameter rule.
   Wake sources are the death pulse (`DeathNotify` poke at the M1 funnel),
   the R-MEM pulse (`mem_pressure::pulse_for`) and the tick-tail poke
   (`supervisor::service_pending`, called from `scheduler_tick.cpp`). The
   row exists only under `CONFIG_SUPERVISOR` (debug 1 / release 0): at 0
   no row is appended, the boot table is row-for-row the pre-#191 table,
   and every entry point resolves to the inline no-op stubs in
   `daemon/supervisor.hpp` (OFF leg behaviourally identical).
   `kSupervisorPriority` = 30 mirrors the table value.
2. **Invariants.** INV-MK-6 and INV-MK-11. The supervisor SHALL hold a
   death watch for every supervised PD (bound §7.3). Restart SHALL revoke the
   dead PD's derivations before re-derive (§10 D4).
3. **Protocol.** Death record → supervisor Notify → `DEATH_RECV`; restart =
   revoke derivations, retype fresh objects from the PD's Untyped quota,
   `sdf_compose` the row, bump the server epoch, publish the new endpoint.
   Clients rebind on epoch change. This full protocol needs F1/F2/F4 (M11)
   and the Untyped quota (M4, M12) and applies from M12. Interim (M5 to
   M12): dispose the dead PD's own slots, re-mint via `task/boot_sdf.hpp:
   sdf_rebind`, bump the epoch; no revoke of other holders' caps. #515
   (cap-broker policy serving) lands alongside, its kernel consult
   invalidated by the same epoch bump.
   Restart policy (M5 interim, landed). One decision pass per wake
   (`daemon/supervisor.cpp:service_pass`) and a single restart authority
   (INV-S1): while `supervisor::owns_restart()` holds (knob on, slot
   published, id + generation revalidated) the tick tail does NOT call
   `daemon::restart_stale_daemons()`; with `CONFIG_SUPERVISOR` = 0
   `daemon_mgr` remains the driver unchanged (interim, no behavioural
   delta).

   | Observed | M5 behaviour |
   |---|---|
   | Critical class stale | restart withheld — `Logger::warn` + `DAEMON+15` WARN + role `denied++`; the Q12 fail-safe drive is M12 (R-FAILSAFE, #634), never a silent restart |
   | Restartable stale | `daemon::restart_index(i)` — the single restart mutator (INV-S2); its per-entry busy mask makes the supervisor/tick-tail overlap benign (`NOT_STALE` skip, next pass retries) |
   | Crash-path stale (`pid == 0`, a death record armed, `CONFIG_DAEMON_CRASH_RESTART=1`) | one `restart_index(i)` attempt, then the existing budget/latch governs (issue #515 R3) |
   | Never-spawned entry (`pid == 0`, no death record) | not stale (unchanged — the boot path owns it) |
   | Admin stop (`daemon::terminate`, `DeathCause::Admin`) | never restarts, in either regime (#564 precedent) |
   | Restart OK | global `epoch++`, `g_server_epoch[role]++`, slot `epoch` / `restarts++` / `last_observed_tick`, `DAEMON+18` INFO row |
   | Restart failed | WARN + `DAEMON+16` ERROR carrying the `RestartOutcome` value + role `denied++` |
   | Bound | interim `MAX_RESTART_COUNT` = 10 per daemon entry, flat, no backoff, `DAEMON+7` on give-up; the interim counter is `DaemonEntry::restart_count`, the supervisor's per-role `restarts` is its own |

   Accounting lives in the per-role `ServerRecord` (`daemon/supervisor.hpp`:
   `pid`, `generation`, `epoch`, `restarts`, `denied`, `last_death_tick`,
   `last_observed_tick`, `pressure_count`, `watched`, `restart_class`),
   read lock-free through `supervisor::record(role)` — the supervisor-side
   restart accounting at M5 and the surface the QE legs assert on (the
   interim per-entry bound counter lives in `DaemonEntry::restart_count`).
   Still owed: per-role maximum restarts and backoff (M5 ships the flat entry bound
   above), the full revoke-then-retype restart path, and the Q12
   fail-safe / reboot-loop drive (M12).

   Scope of item 2's revoke clause: revoke-before-re-derive is M12. The M5
   interim path disposes only the dead PD's own slots and re-mints that
   row, so no other holder's caps are revoked (INV-MK-7's D4 leg is
   M12-scoped), which is exactly the interim/full split item 3 states.
   Client-rebind contract (M5 interim). Published per role and per restart:
   `g_server_epoch[role]` (`supervisor::server_epoch`), the role slot's
   `epoch`, its `last_observed_tick`, and the new endpoint identity (pid +
   TCB generation). Clients SHALL treat that epoch as the rebind trigger: a
   bump means the row was re-minted and any authority derived from the old
   instance is stale. A rebind re-derives and never inherits —
   `task/boot_sdf.hpp:sdf_rebind` re-mints the row from the static table
   (fresh mints, all-or-nothing, typed `SDF_ERR_*` refusal) and the role's
   PID cell is republished by its per-role `on_restart_fn`
   (`taskdefs.cpp:pd_rebind_role` → `driver_pds::pd_on_restart`). A stale
   (pid, generation) pair fails closed at IPC and at scheduler lookup, so a
   client that has not yet observed the bump cannot reach the new instance
   by luck; and no rebind occurs without an epoch change, since a withheld
   or failed restart leaves the epoch untouched.

   #515 (cap-broker policy serving) shares that trigger: the broker's
   policy cache is invalidated by the same per-role epoch bump and by owner
   death, so a cached word stamped with a superseded epoch never
   authorizes. Death observation: the supervisor holds one `DEATH_NOTIFY`
   watch per supervised PD (bound §7.3, §10 D8), fed by syscalls 66–68 and
   drained through 67 (`SYS_DEATH_RECV`) to exhaustion on every wake — the
   record carries id + generation + cause + tick — with stop authority
   (N2/100, N3/101) coming from a compose-minted TcbCap held by the
   supervisor, never from a watch slot (Q9).

   Cap-broker policy serving (#515, kernel consult landed behind
   `CONFIG_CAP_BROKER_ENFORCE=0`; authorize flip is the next milestone).
   Reply `status` is a 16-bit two's-complement negated errno, sign-extended
   by every consumer (`block_srv` precedent); a reply echoes `target_id` /
   `target_gen`; the kernel publishes a cache word only on `status == 0`
   plus a matching echo (FALLBACK-4: an error answer is never a word).
   Crash-path restart rides `CONFIG_DAEMON_CRASH_RESTART` (default 0, flip
   with the authorize flip — §13.3).
   FALLBACK-1: `ENFORCE=0` → no *production* caller reaches the consult
   (the syscall/VFS helpers compile it away); the gate itself remains
   callable and consults while the PD is live (diagnostics/tests).
   DENY-1 (replaces the deleted FALLBACK-2, #656): `ENFORCE=1` and the
   broker unreachable (pid 0, TCB missing/TERMINATED/REAPED, RPC timeout,
   reply identity/epoch mismatch) → **deny, never allow**;
   `unreachable_deny++` (delegation bits only; the VFS advisory allow is
   excluded), rate-limited `DAEMON+24` (the `DAEMON+23` row is retired,
   a permanent hole). SELF-1: caller == bound broker has no answer path
   (cache-only, no self-RPC); delegation bits deny, `self_rpc_skip++`,
   never an allow. FALLBACK-3: `ENFORCE=1` with the broker live — delegation
   bits (GRANT/COPY/MINT/RETYPE): an absent entry denies (broker is
   authoritative, this is what makes SET_POLICY meaningful). VFS bit: an
   absent entry allows (advisory pre-flip: vfsd authorize stays the VFS
   authority this milestone; the broker may only restrict when it has an
   entry). Both legs count miss/deny and emit rate-limited `DAEMON+24`.
   FALLBACK-4: a valid cached word that denies is final; unreachability is
   not an answer and is never substituted for one. Composed bound:
   ≤1 bounded consult × `kRpcGuardTicks` + the existing unbounded vfsd
   `send_sync` authorize (unchanged); no new unbounded path is introduced.
4. **Failure.** Supervisor death and mem-mgr death are critical (§9.3,
   Q12). Watch-table exhaustion fails the restart closed and is reported.
5. **Verification.** M5 (landed): class `supervisor` (8 tests,
   `test_supervisor.cpp`) — `sup_composition_holds` (boot composition
   grants exactly the SDF caps) and `sup_sdf_rows_declared` (the static
   format above), `sup_epoch_monotonic`, `sup_slot_empty_after_boundary`,
   `sup_refresh_fail_closed`, plus `failsafe_row_declaration`,
   `failsafe_watch_table_bounded`, `failsafe_two_phase_drive`;
   `mk_death_visible_bounded` (§13.3, class `servers`) under full CPU
   load — a fault-killed PD is reported (#516); `cap_broker_live` (#515, landed — §13.3).
   M12 (planned, §13.3): `srv_supervisor` — crash-restart loop with
   tracker delta 0, restart-count and backoff legs, Q12 fail-safe drive
   and reboot-loop guard.

### 8.8 Process manager (F11)

1. **State.** Stage B landed (issue #564): the proc-mgr PD exists
   (`userspace/proc-mgr.c`, sporadic server SS(1,10,0), `CONFIG_PROC_MGR`
   — debug 1 / release 0 since the Stage D flip (the 2x3 matrix re-run is
   the release-flip gate, still open). 20–24 + 31–32 dispatch through
   `ProcSvc` with a verdict-only proxy call in caller context; the
   mechanism (clone, ELF load/swap, waitpid block/reap, terminate,
   trap-frame restore) never leaves caller context. Stage C landed:
   carve-composed fork under `CONFIG_PROC_MGR_CARVE_FORK` (debug 1 /
   release 0 until the 2x3 matrix re-runs). Stage D landed: debug knobs
   1/1, release 0/0; the diagnostic surface is `CONFIG_PROC_MGR_FAULT_INJECT`
   (`procfault`, compiled out by default) plus the `procprobe`
   BIND/LOOPBACK seam.
2. **Invariants.** Requires N1–N4 and the retype types of §4.1. `fork` is
   built from retype + VSpace map (Stage C): the child's VSpace root,
   every page-table page and every frame it maps are carved with
   `CAP_RETYPE`, linked top-down with `VSPACE_MAP`, populated with
   `VSPACE_FRAME_MAP` and installed with `VSPACE_ACTIVATE`;
   `VMM::deep_copy_user_pages` is not on the fork path (INV-CARVE-2). The
   Stage B interim waiver is **lifted**, not extended: the kernel-composed
   `clone` survives only as the knob-OFF comparator and the release
   default until the 2x3 matrix re-runs. INV-PROC-11/12/13 are unchanged.
   Verdicts are deny-only (INV-PROC-11): after an OK verdict
   the kernel still runs every existing gate, so a compromised PD can
   only reduce availability, never widen authority. INV-PROC-11-KS (#819):
   the verdict gates user-process policy only — SIGNAL and non-self-fatal
   KILL callers that are bare kernel tasks (`!syscall_is_user_task()`)
   bypass the RPC and run the unchanged mechanism, matching WAITPID and
   giving identical behaviour under `CONFIG_PROC_MGR=1` and `0`. The fork hold is
   installed pre-publication (INV-PROC-12): the target resolves by
   caller-owned pointer since id-table membership is a consequence of
   publication; hold failure destroys the
   child with no death record and no waiter wake. The diagnostic surface
   is `CONFIG_PROC_MGR_FAULT_INJECT` (`procfault`, compiled out by
   default, requires the master knob) plus the `procprobe` BIND/LOOPBACK
   seam; neither carries authority. `procfault` is an **Admin** stop
   (`daemon::terminate`) and therefore pins `admin-stop-never-restarts`
   (#515 R3, I5); it is **not** a crash injector. The crash path is
   reached from the test lane via
   `Scheduler::terminate_err(*find_task(pid), 0, DeathCause::Fault)` and
   restarts only under `CONFIG_DAEMON_CRASH_RESTART=1` (default 0; flip
   rides the #515 ENFORCE milestone).
3. **Protocol.** proc-mgr holds TCB caps for every task it created
   (CREATOR holds, lifecycle tracking only — no stop power, INV-PROC-6);
   the fork-path entry point is `hold_unpublished` (caller-owned
   not-yet-published target); every hold releases from the M1 death
   funnel by (pid, generation)
   (Stage A mechanism, #564). The funnel clears by index only and never
   dereferences a foreign CNode*; a dead target with a live holder parks
   the slot for lazy gen-checked reclaim in the holder's own syscall
   context (drain at the top of hold()/release(); lookup stays
   read-only).
4. **Failure.** Critical-server class decided by Q12.
5. **Verification.** `proc_mgr_parity` (per-op kernel vs PD path),
   `pid_reuse_safe` (generation-keyed stale-hold refusal), plus
   `proc_mgr_crash_restart`, `proc_mgr_stop_authority`,
   `proc_mgr_hold_full`, `proc_mgr_death_visible` (reusing
   `mk_death_visible_bounded`); `proc_elf` parity is the blast-radius
   gate. Fault-drill leg (Stage E, Admin): `procfault` ⇒ death record
   latched, pid cell 0, `proc_mgr_probe_bind() == -38`, **no** restart,
   **no** epoch bump, single `[DAEMON] 'proc-mgr' died` line; then
   `daemon::ensure_running("proc-mgr")` restores a live PD at
   `priority == base_priority == 4` (G1 conviction), epoch +1, probes
   rc 0 with echo, ResourceTracker delta 0. Crash-restart leg
   (`CONFIG_DAEMON_CRASH_RESTART=1` leg only): Fault-cause kill ⇒
   exactly one restart, one proxy epoch bump **and** one
   `supervisor::server_epoch(PROC_MGR)` bump, `restart_count` 0 → 1,
   new pid at priority 4, holds released for dead children only, typed
   `PROC_ERR_NO_SERVER` to in-flight
   callers (never a hang), tripwire = no second pid/epoch change. On
   the shipped debug default the crash path does **not** restart
   (knob 0) ⇒ post-crash proc-mgr is fail-closed (deny-only verdicts);
   the flip is an owner decision (#515), not a #564 close item.
   Loopback leg: `procprobe` rc 0 + matching
   echo, oracle-checked (`tools/proc-mgr-parity.sh`). The C4 coverage
   ledger maps each §8.8.5 name to a passing class or a filed coverage
   issue (owner: QE); zero `proc_mgr_*` classes exist in-tree at this
   revision.  Stage C adds `carve_fork_parity`, `carve_fork_rollback`,
   `carve_activation_guard`, `carve_foreign_frame_map`,
   `pid_reuse_safe_carved`, `carve_tcb_storage` (testbed lane). §8.10 ordering (literal): the SDF zero-cap row plus the
   taskdefs restart row land BEFORE the dispatch MOVE takes effect —
   the knob-gated flip is the last step, policy-gated on parity green.
   ON-world test rule (Stage D evidence, #564): (a) `state == BLOCKED` is not a wait point under `CONFIG_PROC_MGR=1` — use the INV-WAIT-4 publication (`waiting_child_pid != 0` via `wait_point_reached()`) or an explicit caller-published flag (`g_reached_wait`); (b) any harness wait spanning a verdict RPC must set `Scheduler::SwSlots::need_resched()` before `hlt` (via `wait_until_yielding()`) because the PD (prio 4, SS bg 0) lies below the harness (prio 10, BUGS#021 non-preempt band, higher numeric = higher priority); (c) a deny surfaces as `SYS_ERR_GENERIC_FAIL` and is diagnosable only via the `TASK + 21` dmesg row (`kDmesgBase_TASK + 21` "Proc-mgr RPC bound expired"), so tests must surface that counter in FAIL messages.

### 8.9 Log server

1. **State.** `log::DmesgService` and `log::KlogService` singletons in the
   kernel are the authoritative rings; `log/log_srv.cpp` is the kernel
   proxy and `userspace/log-srv.c` the PD. F16 (#569) landed the record
   forward into the PD mirror, the read verdict on syscall 48 and the
   wire-v2 protocol, all behind `CONFIG_LOG_SRV` (default 0).
2. **Invariants.** The kernel keeps a fixed ring, the renderer, the user
   copy, the clear arm and the panic raw path; log-srv is a sink and mirror.
   Early boot logs stay in the kernel ring until the drain task forwards
   them. Non-goal (D7): the `KlogService` text stream is not mirrored into
   the PD - it is the `Logger` fast path, and an IPC send behind every
   `Logger::info` would be worse than the problem it solves.
3. **Protocol.** Ring + Notify; producers never block on log-srv: the sink
   forward is one-way `IPC::send(NONBLOCK)` (at most 4 chunks per record, a
   refusal is a counted drop), and the read verdict is one bounded RPC
   (`CONFIG_LOG_SRV_RPC_TIMEOUT_TICKS`, 5000, the Q5 interim guard) with a
   fully validated reply identity.
4. **Failure.** log-srv death drops nothing from the kernel ring; the
   drain resumes after restart (forward resumption only - the pre-restart
   mirror is not replayed and the gap is counted as `mirror_gap`). A deny
   or an unreachable PD falls back to the kernel leg at `ENFORCE=0`; an
   unreachable PD falls back even at `ENFORCE=1`; a deny at `ENFORCE=1`
   fails closed with the frozen generic error, never a 0-byte success.
5. **Verification.** `logging_debug`; `log_no_block` under log-srv kill;
   `log_srv`/`log_srv_live` (QE-owned, `docs/specs/log-srv.md`).

### 8.10 Servers without code

proc-mgr (F11), sync-srv (F12), entropy-srv (F13), SHM-manager (F14),
scheduler-policy server (F15). Each SHALL get an SDF row, a restart class and
a test class before its MOVE rows in T-1 take effect. F15 (#568) has landed
its row (`PdRole::SCHED_POLICY_SRV`, policy-only empty set, Restartable,
fail-safe bit declared) plus the kernel proxy and the PD at knob 0; the
dispatch MOVE and the flip follow at M15.

## 9. Failure, supervision and death semantics

### 9.1 DEATH-1 — death record latency

`DeathNotify::on_task_death` runs only inside
`TaskControlBlock::complete_teardown()`, reached from
`TaskControlBlock::cleanup()` and `TaskControlBlock::destroy()`. Callers of
`cleanup()`, by death path:

- `Scheduler::terminate` deaths (kill, fault, watchdog; `scheduler_terminate.cpp`)
  call `Scheduler::release_zombie`, which removes the task from `all_tasks_`,
  so `Scheduler::reap_orphans` never reaches it. `cleanup()` then runs only
  from: idle `Scheduler::cleanup_step` (`memory/integrity.cpp`), VMM teardown
  `Scheduler::cleanup_step_try` (`memory/vmm_teardown.cpp`),
  `Scheduler::flush_zombies` when the zombie count exceeds
  `CONFIG_ZOMBIE_STARVATION_LIMIT` (checked every 100 ticks,
  `scheduler_tick.cpp`), and `Scheduler::drain_zombie_list`, driven by the
  PID 1 reaper loop (`kernel.cpp`, poked on every zombie birth but running at
  priority 0 outside the shell `selftest` run, which raises it to 10) and by
  `irq_thread.cpp` / `taskdefs.cpp` teardown helpers.
  Idle and the priority-0 reaper are both outside the starvation breaker,
  so under sustained load visibility is bounded only by the zombie-count
  trigger, not by time.
- Self-exit (`syscall_handlers_misc.cpp:sys_exit` →
  `Scheduler::switch_away_from_terminating`) does not call `release_zombie`;
  the task stays in `all_tasks_` and is torn down by the parent's
  `syscall_handlers_process.cpp:sys_waitpid` (synchronous `cleanup()`), or by
  `Scheduler::reap_orphans` → `note_termination_and_free` (every 100 ticks
  from `on_tick`, when `parent_id == 0`, when the parent is a RUNNING PID 1,
  or when the parent is TERMINATED or absent from the id table).
  Issue #672: the self-exit corpse is also releasable by the next
  `terminate_err` on that reference (idempotent late-corpse leg — release +
  parent-wake + death-publish re-entry, both re-entries harmless), which is
  the path the harness teardown (`terminate_and_drain`, `cleanup_test_tasks`)
  takes inside test mode where `reap_orphans` is suppressed.
- `TaskControlBlock::destroy` covers creation and compose failures.
REQUIRED (F6): the death record is latched at the terminate funnel (state
transition to zombie) for every death cause including fault kills (#516);
resource teardown may stay deferred. Visibility bound (Q4 DECIDED, owner,
#512): synchronous latch; supervisor-observable ≤ 2 ticks given the
supervisor is runnable at highest priority.
IMPLEMENTED (M1): `Scheduler::publish_task_death(dead, cause)` runs at every
terminate funnel (kill/fault/signal paths, trap prefix, self-exit, thread
exit, self-fatal kill, daemon terminate, arch post-syscall stubs) plus the
`complete_teardown` backstop; first-writer-wins `death_cause` (Exit/Fault/
Kill/Admin/Teardown, plus Watchdog for the watchdog-expiry KILL arm —
first in-tree producer, #516) + generation + tick in the record; daemon
PID cell cleared at the same funnel with a stale-cell self-heal in
`restart_stale_daemons` (+12 dmesg row).
IMPLEMENTED (#516): deferred watchdog/deadline kills queue a (task,
generation, cause) intent and publish at the kill decision in the `on_tick`
lock-free tail — AP-live retention first (never announce a still-executing
corpse), publish only for non-AP-live `TERMINATED` corpses (Q1 DECIDED,
owner: deadline arm latches `Kill`, watchdog arm latches `Watchdog`; Q2b
DECIDED, owner: parent-retained corpses latch with their true cause at the
decision, retained AP-live entries announce on the pass after deschedule).
Bound: announce ≤ 2 ticks after deschedule given the supervisor is
runnable at highest priority (extends the Q4 bound to the retained path).

WARN-1 — unstable-state warning latency (R-MEM, #575): latch at tick T
(any context, lock-free) → `service_pending()` at the next tick tail
(≤ 1 tick) → `Notify::notify` READY-marks the registered supervisor →
`rate_monotonic_schedule()` in the same tail dispatches it (supervisor
runnable at highest priority) → supervisor reads the record at T+1,
worst case T+2. Bound: supervisor-observable ≤ 2 ticks from the latch,
given a live tick and a supervisor runnable at highest priority; with
no supervisor registered the bound does not apply and the pending flag
is retained. Full semantics in `docs/specs/oom-rt.md` §6.

### 9.2 DEATH-2 — reply waiters

`MessageQueue::~MessageQueue` wakes queue-full senders only. A client in
`reply_wait` on a dead server is not woken and waits until its own bound
(or forever on plain `send_sync`). REQUIRED (F7): on server death the kernel
wakes every reply waiter targeting that server with a typed error.
IMPLEMENTED (M1): `IPC::wake_reply_waiters_of` READY-marks waiters whose
published (id, generation) tag names the dead task; the waiter exits with
typed `PEER_DIED` (reply already queued still wins, #296); parked callers
resume via the park's state-flip observation with queue-membership repair
in the exit arms. Queue-full senders stay on the destructor drain
(deliberate, handshake-preserving).

### 9.3 Restart classes

| Class | Members | Policy |
|---|---|---|
| critical | supervisor, mem-mgr | death is a system fault; two-phase recovery (Q12 DECIDED, owner, #512): drive the SDF-declared fail-safe state FIRST (R-FAILSAFE — safe outputs, quiesce), THEN reboot. Reboot-loop guard required (consecutive-early-death counter → fail-stop, mechanism TBD with watchdog work). Redundant supervisor is a post-v0.6 follow-up only if availability analysis demands it; never for mem-mgr |
| restartable | drivers, block-srv, vfs-srv, timer-srv, log-srv, term, procfs, irq-mux | supervisor restart per §8.7 |
| client | applications | reported to proc-mgr / supervisor; no restart by default |

A restarted passive server is initialised per §5.5 before it serves.

R-MEM (owner, #512): memory exhaustion is unrecoverable — the manager MUST emit an explicit unstable-state warning (diagnostic + supervisor notify, zero-alloc latched path, mechanism #575) instead of failing silently. The supervisor reacts to the warning by driving the fail-safe rows above. Every SDF row SHALL declare its fail-safe contribution (safe output values, quiesce order); `sdf_compose` rejects a description without one for restartable/critical members.

## 10. Reclaim and leak rules on death or restart

| Rule | Resource | Requirement |
|---|---|---|
| D1 | donated SchedContext | returned to the donor with a typed error before the server's objects are reclaimed |
| D2 | in-flight DMA | quiesce the device (mask its IRQ, bounded wait) and detach its IOMMU domain before any of its frames are reclaimed; no domain ⇒ no DMA cap (INV-MK-9) |
| D3 | IRQ slot | mask the line, drain `pending`, clear `waiter`, bump slot generation |
| D4 | capability derivations | revoke the dead PD's derivations (not other holders, INV-MK-7) before `sdf_compose` re-derives |
| D5 | SHM rings | epoch-tagged (offset 32, single kernel writer); peers check at batch entry, drop the batch, re-resolve once, and rebind on mismatch; epoch 0 = unmanaged (pre-F14 behaviour, byte-identical); re-init resets to 0 (fail-closed ABA) |
| D6 | timer tombstones | ring overflow is counted and reported; capacity from SDF |
| D7 | BufferPool handles | released on owner death; no PMM fallback after M4 |
| D8 | death-watch slots | 32 static slots fail closed (Q7); a supervisor with more watched PDs SHALL be split or the bound raised |

Every rule is verified by a kill/restart cycle under `test_isolate` with
`ResourceTracker::check` delta 0.

## 11. Cross-architecture parity matrix

| Mechanism | x86_64 | aarch64 | riscv64 | Issue |
|---|---|---|---|---|
| Syscall entry IF state | interrupt gate, IF=0 | `svc` entry, IRQs masked | `ecall` entry, SIE cleared | #546 |
| IRQ controller | PIC / IOAPIC / MSI-X | GICv2 (v3 path) | PLIC | #192 |
| IRQ storm limiter | present (PIC 33–47, `handle_interrupt_c` gate) | present | present | F8 |
| Line mask on delivery (`irq_delivery.cpp:mask_on_delivery`) | WAIT_ACK only; WAIT mode programs a level IOAPIC entry and is not masked | WAIT_ACK only (GIC mask); WAIT mode relies on the storm limiter | never masked (PLIC edge semantics); storm limiter only | F8 |
| Deferred-switch apply point (INV-MK-5) | `isr_stubs.asm` epilogue | `vectors.S` epilogue | `syscall_entry.S` / `interrupt_controller.cpp` trap epilogue | #546 |
| IOMMU | VT-d | SMMUv3 pending; `sys_iommu_map`/`unmap` dispatch tests fail instead of being arch-scoped (#528) | none: DMA PDs fail closed (Q10) | #168, #528 |
| I/O ports | IOPB, 8 tasks | not applicable, fail-closed; ioport dispatch tests fail instead of being arch-scoped (#528) | not applicable, fail-closed | F9, #528 |
| Debug syscalls 86–90 (KEEP-D) | green (`core_syscall` debug, `test-history.txt` 2026-11-13) | green (`core_syscall` debug, `test-history.txt` 2026-11-13) | `debug_launch_entry_trap_parks` flakes under load (#544) | #544 |
| SMP tests | `smp`, `smp_multicpu` | not run | not run | #525 |
| Console PD runtime | green | green | was blocked by #513 (closed); re-verify at next gate | #476 |
| Cross-core IPC / donation | out of scope unless Q11 decides otherwise | same | same | #167 |

## 12. Configuration and build modes

- `CONFIG_IRQ_CONTRACT_ASSERT` (0 = checks compiled out, 1 = count + one
  dmesg WARN per class per boot, shipped default both builds, 2 =
  certification-only deferred halt): the IRQ-contract failure policy
  (issue #546-A, taxonomy in `irq-preemption-contract.md` §9).

- The frozen profile is §2.1 / `tools/meson/release-profile.tsv`, evaluated
  by `python3 tools/check-config.py --arch <arch> --build release|debug`
  (header defaults only; `--build debug` seeds `CONFIG_DEBUG=1`).
  **A certified build SHALL select exactly one path per subsystem at compile
  time.** Runtime failover from a crashed server back into kernel code
  SHALL NOT exist.
- The kernel fallback is kept for one milestone after a flip, as a build
  option only, then deleted after the subsystem's gate. Explicit `-Dconfig_defs`
  OFF override legs for already-flipped subsystems (VFS, BLOCK, driver PDs,
  `CONFIG_SERIAL_TX_SHM`) remain available as **QE-only / non-certified**
  builddirs and do not satisfy the frozen profile; they are recorded as
  `fallback=pending:WP9` and retired by WP9/owning WP (no WP1 `#error`
  conversion). `CONFIG_TIMER_SRV=0`, `CONFIG_TERM_SRV` and
  `CONFIG_DRIVER_PD_BLOCK` are hard errors.
- Master-switch coverage is header-driven (`discover_master_switches()` in
  `tools/check-config.py`): every `Master switch` / `externalization master`
  label minus the documented debug kill-switch exclusions
  (`CONFIG_LOCK_PARK_ENABLE`, `CONFIG_IDLE_MONITOR_ENABLED`) must have a
  manifest row; a stale exclusion or new unmanifested master switch fails the
  gate. `ENFORCED` requires release effective == release_default == target
  (target may be 0) and debug effective == debug_default; `PENDING:WPn`
  requires current defaults to match the manifest with target != release
  default and owner_wp == WPn; `HARD_ERROR` requires an active token-bounded
  `#error` guard.
- vfs-srv shadow-mode exit criterion (Q6 DECIDED, owner, #512 — closed list, no
  further TBD): (a) byte-identical results across the parity class;
  (b) tracker delta 0; (c) zero fallback hits over the full gate run on all
  three arches; PLUS (d) fault-injection parity (corrupt image, full
  filesystem, I/O-error legs return identical errors, not just identical
  bytes on success); (e) restart-in-flight proven pre-flip
  (`vfs_server_restart`, `vfs_authorize_toctou` green, tracker delta 0 across
  the kill cycle); (f) performance ceiling (VFS op latency within the M3
  per-hop budget × chain depth, TCG-relative with headroom, absolute numbers
  HW-only); (g) soak + concurrency (3 consecutive full-gate greens incl. the
  `storage` class under concurrent multi-client load, not just sequential
  parity). Happy-path-only equivalence is explicitly insufficient.

## 13. Verification plan

### 13.1 Entry points

Only these are valid:
- `python3 tools/meson/qemu_test.py --arch <arch> --build <build> --class <class>`
- `bash scripts/run_all_classes.sh {x86_64,aarch64,riscv64} {debug,release}`
  (26 generic classes on x86_64; aarch64 and riscv64 append their per-arch
  extras from `tools/meson/list_tests.py`; the 2×3 matrix is the release
  gate, 0 failures, no arch exempt). The `all` class and `test-full` are not valid entry points.

### 13.2 Rules

- New tests start as `JARVIS_TEST_PASS()` stubs with `JARVIS_REGISTER_TEST`
  and a `test_expected_counts.hpp` update on `testbed`; real asserts follow.
- Every test runs under `test_isolate` snapshot/restore with
  `ResourceTracker::check` delta 0, including kill/restart cycles. Drain paths
  respect `Scheduler::is_current_on_any_cpu`.
- A test for a VIOLATED invariant is marked known-fail until its fix lands;
  it is never registered as green.

### 13.3 Planned tests

| Test | Asserts |
|---|---|
| `syscall_surface` | exact T-1 KEEP set + N1–N9; KEEP-D only under `CONFIG_DEBUG` |
| `mk_inv_no_kernel_alloc` | INV-MK-1 after M4 |
| `mk_inv_static_bounds` | INV-MK-2 demand ≤ bound for the composed SDF |
| `mk_rpc_bound` | INV-MK-3 typed error at each declared bound |
| `mk_death_visible_bounded` | INV-MK-6 under full CPU load |
| `mk_reply_waiter_wake` | INV-MK-11 |
| `mk_cap_delete_vs_revoke` | INV-MK-7 |
| `mk_retype_target_types` | §4.2 |
| `mk_supervisor_stop` | N2 (100) / N3 (101); also exercises the N1 (99) authority gate (same TcbCap, same Q9 rule) |
| `mk_vspace_map_*` (`cap_vspace`, F5 #558) | N4 (102): link at depth 1–3, occupied/aliased/kernel-half/path-bits refusals, ownership mismatch, delete-unlinks, vspace-delete zeroes tree, revoke cascade, dispatch end-to-end (13-test QE sketch, plan-558 TEST STRATEGY) |
| `mk_ring_epoch_reject` | D5: `shm_ring_epoch_ok` false on stale bound, true on rebind, false after re-init (header epoch 0); driver `shm_epoch_rejects` increments on a forced bump (QE-owned, `test_shm_mgr.cpp`) |
| `shm_mgr_live` | F14 #567: 8-test kernel↔PD contract — BIND/LOOPBACK echo, GRANT round-trip, ENFORCE deny, RPC bound, PD-restart FALLBACK-2 with ring epochs unchanged, owner-death bump, revoke bump, max-rings no-leak (QE-owned, `test_shm_mgr_live.cpp`). The grant cache + ring registry are kernel `.bss` and are not snapshot-restored — every test body SHALL `snapshot_reset()` at entry |
| `mk_irq_slot_death_drain` | D3 |
| `cap_schedctx`, `mm_usermgr`, `irq_mux`, `srv_supervisor`, `srv_timer` | §8.1–§8.4, §8.7 |
| `srv_sync` | §8.10, T-1 29/30 (F12 #565; flips at M15) |
| `srv_sched_policy` | §8.10, T-1 77 (F15 #568; placement verdict only — the clamp chain and admission stay kernel mechanism; flips at M15) |
| `srv_log` | §8.10, T-1 4/48 (F16 #569; sink/mirror + read verdict only — the rings, renderer, user copy, clear arm and panic path stay kernel mechanism; flips at M7) |
| `revoke_cascade`, `stale_use_fails`, `death_drain` | #50 |
| `core_footprint` | #49 WP1 kernel minimality: build-aware profile constants (manifest `debug_default` under `CONFIG_DEBUG`, `release_default` otherwise; ENFORCED shipped-ON knobs; fault-inject == 0), build-aware mechanism boundary (kernel supervisor/proc-mgr/sync branch matches active knob; SDF role row count matches enabled profile), `test_isolate` snapshot/restore + `ResourceTracker` delta 0 |
| `no_kernel_fs` | #49 WP1 kernel minimality: with vfsd absent/crashed, FS syscalls return typed fail-closed error with no kernel backend fallback; legacy kernel FS identities unreachable in shipped profile; `test_isolate` snapshot/restore + `ResourceTracker` delta 0 |
| `vfs_server_restart`, `block_dma_isolated`, `vfs_authorize_toctou` | §8.5 |
| `driver_crash_isolated`, `irq_no_ambient`, `fb_fault_isolated`, `scroll_bounded`, `log_no_block` | §8.6, §8.9 |
| `pid_reuse_safe` | §8.8 |
| `cap_broker_live` | #515 policy serving: 13-test contract — SET/GET/CLEAR round-trip, forget-after-SET, epoch bump, owner death, gen mismatch, authority gate, PD-restart deny-closed (no fallback, #656), crash-restart (knob leg), fault-drill (admin-stop fail-closed), consult-on-miss + refresh-once-hit, RPC bound, tracker delta 0 (QE-owned, `test_cap_broker_live.cpp`). The policy cache is kernel `.bss` and is not snapshot-restored — every test body SHALL `policy_invalidate_all()` at entry |

### 13.4 Existing classes per step

`core_sched`, `core_sync`, `ipc`, `capability`, `servers`, `cap_broker`,
`cap_broker_live` (QE-owned, #515 contract above), `shm_mgr`,
`shm_mgr_live` (QE-owned, #567 contract above),
`sched_policy_srv`, `sched_policy_live` (QE-owned, #568 contract in
`audits/plan-568.md`),
`log_srv`, `log_srv_live` (QE-owned, #569 contract in
`docs/specs/log-srv.md`),
`block_srv_live`, `vfs_srv_live`, `storage`, `drivers`, `ui`,
`logging_debug`, `deadline`, `proc_elf`, `bench`, `smp` / `smp_multicpu` (x86_64
only, per `tools/test-policy.tsv`).

## 14. Migration sequence

Every step's gate: (a) the named classes green on all three arches, (b)
fault injection (kill, overrun, revoke) green, (c) SIL 3 audit APPROVED, (d)
tracker delta 0 on kill/restart. The 2×3 matrix runs before every flip and
before every kernel deletion.

| # | Step | Needs | Gate classes |
|---|---|---|---|
| M0 | IPC baseline: define the workload, record per-hop cost of the current path (F17) | — | `ipc`, `bench` |
| M1 | DEATH-1 and DEATH-2: latch at terminate funnel incl. fault kills; wake reply waiters (F6, F7, #516) | — | `capability`, `servers`, `ipc` |
| M2 | Preemption / lock contract: fix #545, add §6.2 assertions and tick watchdog (#546) | — | `core_sched`, `core_sync`, `ipc` |
| M3 | Direct switch on Call / REPLY_RECV; reply token (F3, #398, Q2, Q3) | M2 | `ipc`, `bench` |
| M4 | mem-mgr bootstrap: root task Untyped handover, frozen pools, BufferPool fallback removed, user-page budget (F10) | M3 | `core_memory`, `capability` |
| M5 | Supervisor skeleton: watches all PDs, interim restart (dispose own slots + `sdf_rebind`, §8.7 item 3), epoch publish; cap-broker policy serving (#515, landed behind `ENFORCE=0`; authorize flip is the next milestone); `daemon_mgr` interim. Full revoke-then-retype restart and N2/N3 follow at M12 | M1 | `servers`, `cap_broker` |
| M6 | timer-srv flip SHIPPED (`CONFIG_TIMER_SRV=1`, OFF leg deleted, D1–D5 fixed; close needs `srv_timer` 3/3 + 2×3 matrix) | M3, M5 | `deadline` |
| M7 | log-srv flip | M3, M5 | `logging_debug` |
| M8 | IRQ hardening (x86 limiter, level mask, `pending` saturation, single waiter), then irq-mux config role (F8, #192) | M2 | `capability`, `drivers` |
| M9 | Driver PDs → block-srv → VFS (#476, #517) | M4, M8 | `drivers`, `storage`, `block_srv_live`, `vfs_srv_live` |
| M10 | Console / term and procfs | M9 | `ui`, `servers` |
| M11 | Object model: CapType additions, per-invocation retype, CAP_DELETE, TCB_*, VSPACE_MAP (F1, F2, F4, F5 — F5 #558 landed: syscall 102) | M3 | `capability`, `proc_elf` |
| M12 | mem-mgr policy: retype-only creation; retire FRAME_CREATE; supervisor switches to the full §8.7 item 3 restart protocol | M4, M5, M11 | `core_memory`, `capability`, `servers` |
| M13 | SchedContext donation or enforced priority rule (#190, Q1) | M3, M11 | `cap_schedctx`, `core_sched` |
| M14 | proc-mgr | M11, M12 | `proc_elf`, `core_task` |
| M15 | sync-srv, entropy-srv, SHM-manager, sched-policy | M11 | `srv_sync` (sync-srv flipped, debug 1) + `shm_mgr` (shm-mgr landed step-a knob 0; flip at M15) + `entropy_srv`/`entropy_live` (entropy-srv landed knob 0; flip at M15) + `srv_sched_policy` (sched-policy landed step-a knob 0; flip at M15) |
| M16 | Per-subsystem kernel deletion after its gate, then 2×3 matrix | each flip | 2×3 matrix |

Rationale: mem-mgr is bootstrap-early and policy-late because every server
needs frames at its first RPC. Donation (M13) follows the object model; until
it lands the §5.5 enforced-priority rule applies to every SDF row.

## 15. Follow-up issues

| ID | Issue | Title | Scope |
|---|---|---|---|
| F1 | #554 | Object model: CapType additions + per-invocation retype target | `cap/cap_types.hpp`, `cap/untyped.*` |
| F2 | #555 | Split CAP_DELETE from CAP_REVOKE | `cap/cap.cpp` |
| F3 | #556 | Reply token + REPLY_RECV + direct switch on Call (hardening leftovers landed: counters + waiver + bench slope gate) (#641 rv64 gate closed; S3 doc residuals closed in the close-out) | `ipc/ipc.cpp`, ISR epilogue |
| F4 | #557 | TCB_CONFIGURE (99) / TCB_SUSPEND (100) / TCB_RESUME (101) — cap-gated Q9 stop authority (TcbCap), orthogonal admin latch, pause-and-shift supervision | `syscall/syscall_handlers_tcb.cpp`, `task/scheduler_suspend.cpp`, `task/tcb_control.*`, `cap/tcb_cap.*` |
| F5 | #558 | VSPACE_MAP (syscall 102: VSpaceMap registry + link, carved-object teardown hooks, VMM arch seams, 1100-block face) | `cap/cap_types.hpp`, `cap/vspace_map.*`, `cap/vspace_errors.hpp`, `cap/carved_object.*`, `memory/vmm.*`, `syscall/syscall_handlers_vspace.cpp` |
| F6 | #559 | Death record at terminate funnel, bounded visibility | extends #516 |
| F7 | #560 | Wake reply waiters on server death | `ipc/ipc.cpp` |
| F8 | #561 | x86_64 IRQ parity: storm limiter, level mask, `pending` saturation, single waiter | `irq_delivery.cpp`, `syscall_handlers_irq.cpp` |
| F9 | #562 | Static bound re-sizing (Untyped, per-task objects, CNode slots, IOPB, death watches) | `nexios_config.h` |
| F10 | #563 | mem-mgr bootstrap handover | #193 part a |
| F11 | #564 | proc-mgr PD | landed, Stages A–D + Stage E (Admin fault-drill + loopback surface; crash-restart on the `CONFIG_DAEMON_CRASH_RESTART=1` leg; docs truth); restart fidelity: respawn rejoins with the row priority (proc-mgr prio 4; `daemon_mgr` previously forced 20 on every restart — fixed #564 residuals); release default 0 until the 2x3 matrix; close pending QE C1/C2/C4 + #627 aarch64 leg |
| F12 | #565 | sync-srv PD | landed, knob 0 (flip at M15) |
| F13 | #566 | entropy-srv PD | landed, knob 0 (flip at M15) |
| F14 | #567 | SHM-manager PD + ring epoch | landed step-a (knobs 0, flip at M15) |
| F15 | #568 | Scheduler-policy server | landed step-a (knob 0, flip at M15) — verdict-only proxy on syscall 77, PD `userspace/sched-policy.c`, `docs/specs/sched-policy-srv.md` |
| F16 | #569 | log-srv completion: PRINT/KLOG retirement | `log/log_srv.cpp` |
| F17 | #570 | IPC baseline and overhead harness | `bench` |
| F18 | #571 | Reconcile `external-pager.md` B9 with §5.5 | spec — landed: B9 states donation (M13) + enforced-priority interim (sdf_compose), no inversion accepted |
| F19 | done (file deleted) | Retire `docs/specs/microkernel-transition-udpate.md` (superseded; owner approval required to delete) | doc |
| F20 | #572 | libc dependency audit for PAUSE and 80–83 retirement | `src/libc/syscall.h` (audit: audits/f20-libc-syscall-audit-572.md; PAUSE retired, 34/80–83 parked on #194) |
| F21 | #573 | Remove or wire dead `CONFIG_MEMPOOL_*`; TCB size `static_assert`; extend the `CONFIG_STATIC_POOLS_ONLY` assert to `alloc_user_page`, `alloc_user_contiguous`, `alloc_page_table` — landed + audited (#573 close-out); harness verdict recovery hardened, atomic-summary root fix QE-owned (this cycle) | `nexios_config.h`, `mempool.cpp`, `pmm.cpp` |

## 16. Owner decisions (Q1–Q12 DECIDED per #512)

| Q | Decision |
|---|---|
| Q1 | DECIDED (owner, #512): transitive SchedContext donation, depth bound 4; enforced SDF priority rule as M5–M12 interim gate (§5.5) |
| Q2 | DECIDED (owner, #512): generation-tagged reply id (kernel-held one-shot token); kernel stamps sender_id on the Call path; no-delegation note in §5.2; reply objects deferred until a protocol needs handoff |
| Q3 | DECIDED scope + frozen numbers (owner, #512; M0 #570 landed): direct switch on Call + REPLY_RECV only; per_hop_bound = 3 ticks, end-to-end = depth × 3 ticks + 0 (TCG-debug, HW re-ratification per §7.4); structural gate slope_ticks_per_hop(M3) < 1.0. See §5.6 |
| Q4 | DECIDED (owner, #512): latch synchronous at terminate funnel (all death causes); supervisor-observable ≤ 2 ticks given supervisor runnable at highest priority (see §9.1) |
| Q5 | DECIDED mechanism (owner, #512): per-server SDF-declared RPC bounds, values set post-M0 (TCG-relative, ≥3× headroom); uniform 5000-tick guard stays as interim ceiling; per-operation-class refinement deferred to #574 (v1.1.0) |
| Q6 | DECIDED closed list (owner, #512): byte-identity + tracker-0 + zero fallback hits, PLUS fault-injection parity, restart-in-flight proven pre-flip, performance ceiling (M3 budget × depth), soak + concurrency (3 consecutive greens). See §12 |
| Q7 | DECIDED values (owner, #512; landed via F9/#562): CAP_MAX_UNTYPED 64; MAX_PER_TASK_OBJECTS 256 for mem-mgr/supervisor rows, 32 elsewhere; CSLOT_COUNT 64 per CNode with 2 CNodes for infra servers; CAP_MAX_DEATH_WATCHES 32; IOPB_MAX_TASKS 8 (x86_64); IOMMU 8 domains / 128 mappings per domain; MAX_TASKS 64, FAST_PAYLOAD 48, ZOMBIE_LIMIT 32, STORM_LIMIT 256 unchanged |
| Q8 | DECIDED (owner, #512): port the identical limiter to x86 (one `g_storm`, same 256/tick same-INTID rule, explicit timer-vector exemption named in the port); extend the stuck-line test to x86. Per-vector knob rejected (unmeasured need, wrong layer for MSI-X floods). Single-slot A/B-alternation blind spot noted as a follow-up candidate only (per-slot counters, filed if demonstrated) |
| Q9 | DECIDED subtree-only (owner, #512): N2/N3 supervisor-cap-gated + supervised-set membership check (SDF watches = authority, compose-checked); exclusions hardcoded (never self, never mem-mgr, never kernel tasks); proc-mgr owns client stop, supervisor owns server stop; cross-subtree attempts fail closed with a typed error. Multi-supervisor delegation is a post-v0.6 protocol |
| Q10 | DECIDED gated follow-up (owner, #512): #577 tracks RISC-V IOMMU (criteria-gated: QEMU virt emulation + stable programming interface + in-tree test gate; v0.8.0 family with #168/#525); interim riscv64 DMA PDs stay fail-closed. Permanent fail-closed REJECTED (two-tier drivers vs INV-MK-10) |
| Q11 | DECIDED single-core scope (owner, #512): IPC + donation semantics are single-core in v0.6.1; cross-core wake stays tick-deferred via mailbox/IPI; SDF carries a core-affinity field (needed by #167) but cross-core donation transfer is out of scope. Accepted as an explicit fidelity gap (unprovable on single-hart QEMU); follow-up #576 filed (depends on #525 SMP coverage) so the gap cannot fossilize |
| Q12 | DECIDED uniform two-phase (owner, #512): critical-server death (supervisor, mem-mgr) drives the system into an SDF-declared fail-safe state FIRST (R-FAILSAFE), THEN reboots (MINIX-RS/seL4-init precedent). Reboot-loop guard required (consecutive-early-death counter → fail-stop, mechanism TBD with watchdog work). Redundant supervisor filed as post-v0.6 follow-up only if availability analysis demands it; never for mem-mgr (revoke-cascade makes survival incoherent). Kernel recovery path REJECTED (violates INV-MK-1, reintroduces kernel omnipotence) |

## Appendix A — Implementation record (non-normative)

| Commit | Content |
|---|---|
| `66e698281` | #554 F1 object model: CapType += TCB/VSpace/PageTable/Notification/SchedContext; per-invocation retype target; fixed-size carved storage; X-macro CapError |
| uncommitted | #558 F5 VSPACE_MAP: N4 as syscall 102 (MAX_SYSCALL 103) — VSpaceMap bounded registry + single-mutation link, carved-object dispose/revoke hooks, 5 VMM arch seams, 1100-block face, destructive delete — SIL 3 justification posted as #558 comment (T-1 §3.1, feeds #80) |
| uncommitted | #557 F4 TCB control: TcbCap + Q9 authority gate, admin suspend/resume with pause-and-shift supervision, syscalls 99–101 (MAX_SYSCALL 102) — SIL 3 justification posted as #557 comment (T-1 §3.1, feeds #80) |
| `d1b44d849` | #47 step-a vfs + block PDs: SDF, PDs, parity, fault demo (no flip) |
| `960b27673` | #51 step-c-prime serial SHM SPSC ring TX |
| uncommitted | #563 M4 mem-mgr bootstrap: freeze at composition end, root Untyped handover, BufferPool PMM-fallback removal, STATIC_POOLS_ONLY coverage, TCB static_assert, dead CONFIG_MEMPOOL_* removal |
| `fc4a5e0e8` | #47 step-b1 block-srv live path |
| `ace5c4da1` | #47 step-b2 block-srv IRQ delegation (WAIT_ACK, bounded wait, poll fallback) |
| `579605bd4` | #47 step-b3 vfs-srv backends live path |
| `27842ffa2` | #51 console PD substrate (SDF FB row, fb-pd render, `fb_bounded_render`) |
| Stage B (#564 F11) | proc-mgr PD + MOVE of 20–24/31–32 behind CONFIG_PROC_MGR (knob OFF until parity green; release stays 0); kernel-composed `clone` fork retained (fresh generation per child, INV-PROC-13); carve composition in Stage C below (F11a superseded) |
| Stage C (#564 F11) | carve-composed fork: N10 as syscall 103 (VSPACE_FRAME_MAP — FrameCap into a non-caller VSpace), N11 as syscall 104 (VSPACE_ACTIVATE — carved root onto the unpublished composer child), retype + top-down VSPACE_MAP composition, no kernel deep copy (INV-CARVE-2), Stage B interim waiver LIFTED |
| Stage D (#564 F11) | debug flip 1/1 (`70ee29440`), self-call guard INV-PROC-14 + terminate-self INV-PROC-15 (`e019cc467`), carve_fork include order (`6ff2207d7`), waitpid verdict bypass for kernel tasks (`3982bf537`); tagged live-CR3 retarget + tag-preserving flush (`afc3c693b`); parity oracle `tools/proc-mgr-parity.sh` |
| Stage E residuals (#564 F11) | restart priority fidelity (G1: `DaemonEntry::priority`, respawn rejoins with the row priority — proc-mgr prio 4, legacy 20 otherwise); `procfault`/`procprobe` surface truth (Admin stop, not a crash injector); §8.8.5 two-leg split (fault-drill default-builddir + crash-restart knob leg); blocked legs #627 aa64 + #657 off-x86 release link |
| uncommitted | #191/#515 M5 supervisor skeleton + cap-broker policy: SUPERVISOR SDF row + sdf_check_composition (INV-MK-2 close), in-kernel supervisor task (prio 30, aperiodic; watch all PDs, interim restart, epoch publish), cap-broker policy cache + consult + epoch/owner-death invalidation |
| uncommitted | #565 F12 sync-srv PD: SYNC_SRV SDF row + restart class, policy-only, zero caps (INV-MK-2 sums unchanged); Notify::remove_waiter; in-kernel proxy (PID cell, epoch, tombstone ring, bounded RPC, tagged-notify park with reply_wait death cover + foreign-pulse hold-aside); taskdefs row + CONFIG_SYNC_SRV knob (debug 1 / release 0, OFF leg byte-identical); userspace/sync-srv.c (static group table, sticky + clear-on-exit, BIND/SET/WAIT_ARM/WAIT_CANCEL/OWNER_DEAD); docs/specs/sync-srv.md |
| edbb38450 | #556 F3 M3 hardening: DirectSwitchOracles family + DEBUG-only increments (INV-DS-4/5); TF_DIRECT_DEPTH0 + DirectSeamScope + direct_switch_ctx_waivable (INV-DS-2/3, no IF==1 / BLOCKED-caller deviations documented); seam_mark_on_create at 4 creation sites (release-identical); bench M3 REPLY_RECV relay + slope_x100<100 FAIL gate + engagement asserts; docs (ipc §2, transition §5.6/§6.2/§13.4/§15, ipc-baseline §4/§5, test-harness §5.2, irqguard-ledger exclusion) — S3 doc residuals (F1/F2/F4) closed in the #556 close-out; F3 bench comment QE-owned |

## #476 S0 — full-microkernel closure contract (planned; no default change)

Approved plan: `audits/plan-476.md` (r8; audit `audits/report-20261221T164623Z-476-plan-r8.md` APPROVED).
Slices are S0 contracts/guardrails (no default/assert flips), S1 serial/kbd/rtc + input/verdict/
deferred restart, S2 single `userspace/console.c` on `PdRole::FB` + tagged FB caps + demo/legacy
term cleanup, S3 NET row/PD + aarch64/riscv no-SMMU fail-closed, S4 VFSD/block externalization +
mapping-budget flip (64 FrameUserMap slots / 64 SHM rings / thread base 0x6C000000 / initrd chunks
≤3×2 MiB / 16 channels; legacy `"vfsd"` entry + compatibility accessor + expected-row migrations),
S5 single kernel-directory deletion (zero files in `src/kernel/vfs/`, `src/kernel/driver/`,
`src/kernel/block/` absent, `src/services/terminal/`) and footprint proof
`179 − 30 + 1 = 150 <= 150` for `find src/kernel -type f -name '*.cpp' -not -path 'src/kernel/test/*' -not -path 'src/kernel/arch/*' | wc -l`
(the issue's historical `~444` scan predates earlier refactors). S0 keeps all runtime defaults
(`CONFIG_CAP_MAX_FRAME_MAPS=8`, `CONFIG_SHM_MGR_MAX_RINGS=8`, thread base `0x64000000`,
`CONFIG_DRIVER_PD_*=0`, `CONFIG_VFS_SRV=0`, `CONFIG_BLOCK_SRV=0`) unchanged; shared cap-tag
vocabulary is published in `src/kernel/task/boot_sdf.hpp` (`CapTag`) and mirrored in
`userspace/driver_pd.h` (`DRV_CAP_TAG_*`). KBD PD is compile-guarded x86_64-only.
S0 contract details (normative; implemented per slice):
- **Ownership:** single owner at compile time per device/service — serial-pd
  UART, x86 kbd-pd IRQ33/port, rtc-pd RTC after boot, console PD
  display/terminal, block-srv block, net-pd net, vfsd VFS
  namespace/backends/policy; kernel keeps boot discovery metadata, cap/IRQ
  delegation, PMM frame minting, panic/emergency raw paths only; no runtime
  failback after flip; PD-dead is typed fail-closed/degraded.
- **Deferred restart / lock:** timer-ISR tick tail only sets a lock-free
  deferred restart flag and wakes init/service via safe Notify (never
  `restart_stale_daemons`/compose/rebind/PMM/cap/blocking IPC);
  `supervisor::service_pending()` stays a lock-free Notify poke; init/reaper
  drains in task context without scheduler lock; compose/rebind serialized
  boot/task-only; `g_pd_state_lock` is `LockRank::Leaf` with bounded
  publication only (no PMM/cap allocation, IPC, `find_task`, reschedule);
  lock order stays Sched -> Queue -> Leaf, never upward.
- **Test verdict / input / RTC:** x86 test-active verdict uses debugcon
  (`0xE9`) as the `serial.log` backend; normal wire TX/RX/input rides
  serial-pd/kbd-pd rings; `serial_input.cpp`/`input_clients.hpp` are the sole
  kernel input consumers; RTC boot discovery/cache (incl. riscv DTB Goldfish
  fallback) feeds `rtc_client`; raw UART/debugcon and final system-reset
  emergency (`src/lib/test.cpp` `0x64/0xFE`, `Shell::cmd_reboot`,
  `Syscall::sys_reboot` after IRQ quiesce/scheduler stop) are explicit
  final-exit paths only, never runtime ownership.
- **FB tags:** `CONSOLE_RING`, `CONSOLE_STATUS`, up to four `SCANOUT` chunks
  (row slots 2..5); x86 scanout MMIO only, no transport caps; aarch64/riscv
  discovery-gated virtio-gpu `VIRTIO_MMIO` (0x200 region) + `DMA_REGION` or
  ramfb `FWCFG_MMIO` (0x09020000 aarch64 / 0x10100000 riscv64, 4 KiB) +
  `DMA_REGION` (polled; no `VIRTIO_IRQ`, #774); no fw_cfg I/O-port caps and
  no x86 fw_cfg/ramfb.
- **DMA / no-SMMU:** x86_64 VT-d is the only probed DMA gate; aarch64 SMMU
  (#168) and riscv64 IOMMU (#577) pending ⇒ net-pd receives no DMA/IRQ/MMIO
  device caps and runs degraded/fail-closed until those land.  Exceptions:
  block-srv emits its captured virtio-blk MMIO+IRQ pair (#773 BLOCK_SRV-only
  trusted-QEMU exception) and the FB display row is discovery-gated (#774
  owner-approved display-DMA exception; page-granular MMIO cap covers
  co-located virtio-mmio slots); #168/#577 tracked.
- **#517/VFSD ABI:** `VFS_SRV` TaskDef entry remains `"vfsd"`; kernel
  `cap/fd_table` owns per-task fd→channel cap/ref/flags/offset, local
  lseek/fstat/fcntl/dup/fork and special kinds `PIPE_CHANNEL`,
  `DEV_NULL/TTY/CONSOLE/KBD/RANDOM`, `TIMERFD`; `VfsStat`, `Dirent`,
  `OpenChannelDesc`, `VfsRpc` live in `ipc/vfs_types.hpp`; per-open SPSC
  channels make map/read/write/fstat zero-RPC after map; close/revoke is
  async and epoch invalidation wakes clients with typed errors; initrd is
  chunked (`≤3×2 MiB`, symbols `_binary_initrd_cpio_start/_end`); see §8.5.

## #476 S3 — NET row/PD, HAL/virtio split, DMA policy (landed; default 1 since #750 S5-C)

S3 lands the NET SDF row (`NET_MMIO`, `NET_IRQ`, `NET_DMA`, `NET_RX_RING`,
`NET_TX_RING`, `NET_SHARED_WINDOW`; zero caps = explicit degraded no-device
row in `sdf_zero_caps_allowed`), HAL-only `capture_net_topology()` +
`arch::virtio_find_device_topology` (topology metadata only; no queue/device
programming), `userspace/net-pd.c` real virtio-net PD + `userspace/driver_lib.h`
static-inline helpers, `kernel/ipc/net_client.hpp` implementation in
`kernel/ipc/ipc.cpp` (bounded RX/TX packet rings, epoch validation, no
register access), and the temporary `src/kernel/net/net.cpp` consumer.
`CONFIG_DRIVER_PD_NET` is 1 by default since #750 S5-C (explicit 0 override
retained); QE owns the post-flip `net_pd_caps`/`net_degraded_no_device`/
`net_aarch64_riscv_fail_closed_no_iommu` plus `drivers`/`network_core` matrix
rows; the row/code builds with NET=1 on all three arches.
`CONFIG_DRIVER_PD_BLOCK` is retired and now directs to `CONFIG_BLOCK_SRV`;
`drv-block` is not registered/spawned. DMA-owner policy is enforced by the
row: x86_64 is the VT-d gate and carries the DMA caps; aarch64 (SMMU #168) and
riscv64 (IOMMU #577) emit no DMA/IRQ/MMIO device caps for net-pd and run
degraded fail-closed; block-srv emits its captured virtio-blk pair (#773)
and the FB display row is discovery-gated (#774) as documented exceptions.
Legacy `driver/virtio_*` net programming is compiled out under
the flip (old files remain for S5 deletion).


## #476 S4/S5-C — VFSD/block externalization, mapping budgets, final defaults (landed; #750 flipped defaults ON)

S4 landed the VFSD/block ABI and budget code on all three arches; S5-C
(#750) flipped the final defaults ON (`VFS_SRV/BLOCK_SRV=1`, driver PDs
`SERIAL/RTC/FB/NET=1`, `KBD` x86-only, `SERIAL_TX_SHM=1`, frame maps 64,
SHM rings 64, thread base `0x6C000000`; `DRIVER_PD_MAX_CAPS` stays 8 pending the `test_sdf_bounds` migration):

- **VFSD ABI/homes.** `ipc/vfs_types.hpp` publishes `VfsStat`, `Dirent`,
  `OpenChannelDesc`, `VfsRpc`, the 48 B wire layout, per-open channel
  layout/wake tag and VFS error table; `ipc/vfs_client.hpp` owns
  bind/PID/epoch/restart/fault hooks; `ipc/vfs_channel_client.hpp`
  owns the route/channel/close/revoke/fault operations (both impls
  retained in `vfs/vfs.cpp` until S5 so callers never include legacy
  `kernel/vfs` headers);
  `cap/fd_table.hpp` (`cap/cap.cpp`) owns `FdKind` (`CHANNEL`,
  `PIPE_CHANNEL`, `DEV_NULL/TTY/CONSOLE/KBD/RANDOM`, `TIMERFD`),
  channel cap/gen/epoch/owner/offset/refcount and local lseek/fstat/
  fcntl/dup/fork; `cap/cwd.hpp` owns packed cwd handle/epoch + cached
  path (legacy vnode side table until S5); `elf/boot_image.hpp`
  (`elf_loader.cpp`) reads uniform `_binary_initrd_cpio_start/_end` and
  fails closed above `CONFIG_VFS_INITRD_MAX_BYTES`; `time/timerfd.hpp`
  (`posix_time.cpp`) owns timerfd fd-kind semantics (no vnode);
  `ipc/block_client.hpp` is the block client header home.
- **Userspace.** `userspace/vfsd.c` is authoritative (16 channels,
  control cap index 0 + initrd chunks index 1..3, bounded VfsRpc,
  close/revoke/epoch restart, legacy VfsdMsg 100..113 compatibility
  policy); `userspace/block-srv.c` remains sole block owner; legacy
  `vfs-srv.c`/`vfs-srv-parity.c`/`block-pd.c` files stay for S5 but
  packaging no longer stages their ELFs. `tools/vfsd-parity.sh` targets
  `vfsd_live`; `tools/vfs-srv-parity.sh` is a compatibility stub.
- **SDF/TaskDef.** `sdf_row(VFS_SRV)` = `TAG_VFS_CONTROL` (4 pages) +
  up to 3 `TAG_VFS_INITRD_CHUNK` caps ≤2 MiB each; compose copies the
  initrd via HHDM and refuses oversize. `sdf_row(BLOCK_SRV)` emits
  tagged `[BLOCK_SHARED, BLOCK_MMIO?, BLOCK_IRQ?]` real caps (x86 ATA/
  AHCI; off-x86 virtio-blk only with probed IOMMU; else degraded zero).
  `taskdefs.cpp` has exactly one `"vfsd"` row (`bin/vfsd.c.elf`,
  VFS_SRV role/hooks when enabled) and one `block-srv` row; `vfs-srv`
  alias and `drv-block` are gone. `vfsd.hpp/.cpp` is a thin PID
  accessor forwarding to `pd_registry::role_pid(VFS_SRV)`; `pd_registry`
  snapshot/reset covers VFS_SRV and iocd PID cells; `src/lib/test.cpp`
  logs via `pd_registry`/`iocd_client`.
- **Budget.** 64 FrameUserMap slots / 64 SHM rings / 128 foreign slots
  / SHM VA `0x62000000..0x6A000000` / thread base `0x6C000000` /
  16 channels / initrd 6 MiB in 3×2 MiB chunks: implemented and pinned
  by static asserts; verified by the target-budget override build
  (`-DCONFIG_VFS_SRV=1,-DCONFIG_BLOCK_SRV=1,-DCONFIG_CAP_MAX_FRAME_MAPS=64,
  -DCONFIG_SHM_MGR_MAX_RINGS=64,-DCONFIG_USER_THREAD_STACK_BASE=0x6C000000`)
  on x86_64/aarch64/riscv64. Defaults stay 8/8/`0x64000000`/VFS_SRV=0/
  BLOCK_SRV=0 until the S4 QE gate flips them with the test migrations
  (exact pending hunks in `configuration.md` §1.14a).
- **S4 caller migration.** Production callers (`kernel.cpp`,
  `syscall_handlers_fs.cpp`, `syscall.cpp`, `proc_svc.cpp`,
  `elf.cpp`/`elf_shared.cpp`/`elf_loader.cpp`, `shell.cpp`, `cap.cpp`,
  `ipc.cpp`) no longer include legacy `kernel/vfs` or `kernel/driver`
  headers; they call the S4 clients/facades (`vfs_client`,
  `vfs_channel_client`, `driver_client`, `procfs_client`,
  `arch/hal/fw_cfg.hpp`) whose implementations remain in retained legacy
  TUs (`vfs.cpp`, `driver/driver.cpp`, `driver_pds.cpp`,
  `driver/virtio_net.cpp`) until S5. Remaining legacy includes live only
  in those retained dirs, tests and userspace. S5 migrates the 62-entry
  test scan and removes `src/kernel/vfs/**` + `src/kernel/driver/**`
  (keeping only the new client/header homes and `ipc/pd_registry.cpp`).

## #476 S5-A — legacy directory closure and VFSD LOCAL ownership (landed; defaults OFF)

S5-A closes the legacy production directories: `src/kernel/vfs/`,
`src/kernel/driver/`, `src/kernel/term/`, `src/kernel/console/` and
`src/services/terminal/` are deleted together with the retired userspace
legacy PDs/parity tooling and `src/programs/demo/`.  Retained client/protocol
homes are the S4 headers plus `ipc/ipc.cpp`, `ipc/pd_registry.cpp`,
`cap/cap.cpp`, `proc/proc_svc.cpp`, `task/boot_sdf.cpp`,
`log/console_tx.cpp`, `input/serial_input.cpp` and
`arch/x86_64/keyboard.cpp`; boot-time read-only Virtio/fw_cfg discovery
lives in `arch/boot_discovery.cpp` (honest `fw_cfg_*` probe names, no
`fw_cfg_dma_write`/device programming).  VFSD owns INITRD/FAT32/RAMDISK/PROCFS
validation/DEVFS metadata/PIPE data reads; kernel keeps boot initrd parsing,
the bounded procfs renderer, capability/fd semantics and raw panic/debug
paths.  The footprint gate (`tools/meson/check_footprint.py` +
`tools/meson/footprint-manifest.txt`) pins 506 files / 155,081-line ceiling (canonical production `.cpp` 155)
and rejects `.inl`/`.inc` absorption; legacy driver/terminal/console
identities are denied except the named read-only discovery probe symbols.
S5-A kept the S4 defaults OFF; **S5-C (#750) flipped the final defaults ON**
(`CONFIG_VFS_SRV=1`, `CONFIG_BLOCK_SRV=1`, driver-PD `SERIAL/RTC/FB/NET=1`,
`KBD=1` x86_64 / `0` off-x86, `SERIAL_TX_SHM=1`, frame maps 64, SHM rings 64,
thread base `0x6C000000`; `DRIVER_PD_MAX_CAPS` stays 8).  #750 S5-B/C also landed
the bounded idle backoff (99/100 ticks) + task-context ring wake messages.
The full default 2x3 runtime matrix (loader/shell/ui/ipc/capability/core/
proc_elf/testrunner, off-x86 defaults and release) is the post-flip QE gate.
The compile-time `kernel_footprint_no_vfs_driver_terminal` test and host
`host/test_footprint_gate` pin the closure.
