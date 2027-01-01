#pragma once

#ifndef JARVIS_CONFIG_H
#define JARVIS_CONFIG_H

/// @file nexios_config.h
/// @brief Central compile-time configuration for NexIOS RTOS.
/// All tunables currently scattered as constexpr in 20+ files
/// get a single configuration home.
///
/// Every #define has a Doxygen comment explaining its effect,
/// valid range, and default value. Override any define before
/// including this header to customise the build.

// ---------------------------------------------------------------------------
// Version
// ---------------------------------------------------------------------------
#define CONFIG_VERSION "0.3.10-dev"
#define CONFIG_VERSION_MAJOR 0
#define CONFIG_VERSION_MINOR 3
#define CONFIG_VERSION_PATCH 10
#define CONFIG_VERSION_NUM                                                     \
    ((CONFIG_VERSION_MAJOR << 16) | (CONFIG_VERSION_MINOR << 8) |              \
     CONFIG_VERSION_PATCH)

// ---------------------------------------------------------------------------
// Architecture Detection (set by Makefile ARCH variable)
// ---------------------------------------------------------------------------
// Exactly one of these is defined by the build system:
//   ARCH=x86_64   → -DCONFIG_ARCH_X86_64
//   ARCH=aarch64  → -DCONFIG_ARCH_AARCH64
//   ARCH=riscv64  → -DCONFIG_ARCH_RISCV64

#ifndef CONFIG_ARCH_X86_64
#ifndef CONFIG_ARCH_AARCH64
#ifndef CONFIG_ARCH_RISCV64
// Fallback: detect from compiler defines
#if defined(__x86_64__)
#define CONFIG_ARCH_X86_64 1
#elif defined(__aarch64__)
#define CONFIG_ARCH_AARCH64 1
#elif defined(__riscv64)
#define CONFIG_ARCH_RISCV64 1
#else
#error                                                                         \
    "Unknown architecture — define CONFIG_ARCH_X86_64, CONFIG_ARCH_AARCH64, or CONFIG_ARCH_RISCV64"
#endif
#endif
#endif
#endif

// ---------------------------------------------------------------------------
// Scheduling Tunables
// ---------------------------------------------------------------------------
/// Maximum number of tasks managed by the scheduler (including idle).
/// Valid range: 2–4096. Default: 64.
#ifndef CONFIG_MAX_TASKS
#define CONFIG_MAX_TASKS 64
#endif

/// Maximum number of logical CPUs (per-CPU state sizing, issue #25).
/// Single-socket SMP: BSP + APs. Default: 8 (matches MADT_MAX_CPUS).
#ifndef CONFIG_MAX_CPUS
#define CONFIG_MAX_CPUS 8
#endif

/// Scheduling tick rate in Hz.
/// Valid range: 100–100000. Default: 1000.
/// Must divide the timer clock frequency evenly (PIT: 1193182).
#ifndef CONFIG_TICK_HZ
#define CONFIG_TICK_HZ 1000
#endif

/// Highest schedulable priority (0 = lowest).
/// Valid range: 1–127. Default: 127.
/// Limited to 128 levels for O(1) bitmap scheduler (2 × uint64_t).
#ifndef CONFIG_PRIORITY_CEILING
#define CONFIG_PRIORITY_CEILING 127
#endif

/// Enable preemptive scheduling. Set to 0 for cooperative-only.
/// Default: 1 (enabled).
#ifndef CONFIG_PREEMPTION
#define CONFIG_PREEMPTION 1
#endif

/// Idle task yields to lower power / background hooks.
/// Default: 0 (busy-wait).
#ifndef CONFIG_IDLE_YIELD
#define CONFIG_IDLE_YIELD 0
#endif

/// Enable round-robin time-slicing within the same priority.
/// Default: 1 (enabled).
#ifndef CONFIG_TIME_SLICING
#define CONFIG_TIME_SLICING 1
#endif

/// Maximum number of priority levels for the scheduler bitmap.
/// Default: 128. Must match CONFIG_PRIORITY_CEILING + 1.
#ifndef CONFIG_MAX_PRIORITY
#define CONFIG_MAX_PRIORITY 128
#endif

/// Maximum number of tasks with a SporadicServer attached.
/// Used to bound the O(n) scan in Scheduler::on_tick().
/// Valid range: 0–CONFIG_MAX_TASKS. Default: 8.
#ifndef CONFIG_SPORADIC_SERVER_MAX_TASKS
#define CONFIG_SPORADIC_SERVER_MAX_TASKS 8
#endif

/// Number of ticks per budget unit for SporadicServer consume().
/// Individual servers may override via init() granularity param.
/// Default: 1 (every tick consumes 1 unit).
#ifndef CONFIG_SPORADIC_SERVER_BUDGET_GRANULARITY
#define CONFIG_SPORADIC_SERVER_BUDGET_GRANULARITY 1
#endif

/// Same-INTID dispatches per tick before the storm limiter masks the line
/// (issue #349). The timer INTID is never fed to the limiter.
/// Default: 256.
#ifndef CONFIG_IRQ_STORM_LIMIT
#define CONFIG_IRQ_STORM_LIMIT 256
#endif

// ---------------------------------------------------------------------------
// Memory Layout Tunables (Architecture-Overridable)
// ---------------------------------------------------------------------------
/// Number of PML4 entries reserved for userspace (0–255).
/// Common to all 48-bit-VA architectures (512-entry page table, split 256/256).
#ifndef CONFIG_PML4_USER_COUNT
#define CONFIG_PML4_USER_COUNT 256
#endif

#if CONFIG_ARCH_X86_64
/// Physical page size in bytes. Must be 4096 on x86_64.
#ifndef CONFIG_PAGE_SIZE
#define CONFIG_PAGE_SIZE 4096
#endif

/// Higher-half direct-map offset for physical memory.
#ifndef CONFIG_HHDM_OFFSET
#define CONFIG_HHDM_OFFSET 0xFFFF800000000000ULL
#endif

/// Maximum user-space virtual address.
#ifndef CONFIG_USER_SPACE_LIMIT
#define CONFIG_USER_SPACE_LIMIT 0x00007FFFFFFFFFFFULL
#endif

#elif CONFIG_ARCH_AARCH64
#ifndef CONFIG_PAGE_SIZE
#define CONFIG_PAGE_SIZE 4096
#endif
#ifndef CONFIG_HHDM_OFFSET
#define CONFIG_HHDM_OFFSET 0xFFFF800000000000ULL
#endif
#ifndef CONFIG_USER_SPACE_LIMIT
#define CONFIG_USER_SPACE_LIMIT 0x0000FFFFFFFFFFFFULL
#endif

#elif CONFIG_ARCH_RISCV64
#ifndef CONFIG_PAGE_SIZE
#define CONFIG_PAGE_SIZE 4096
#endif
#ifndef CONFIG_HHDM_OFFSET
#define CONFIG_HHDM_OFFSET 0xFFFFFFC000000000ULL
#endif
#ifndef CONFIG_USER_SPACE_LIMIT
#define CONFIG_USER_SPACE_LIMIT 0x000000FFFFFFFFFFULL
#endif
#endif

/// Kernel stack size per task in bytes. Must be >= CONFIG_MIN_STACK_SIZE.
/// Default: 65536 (64 KiB).
#ifndef CONFIG_STACK_SIZE
#define CONFIG_STACK_SIZE 65536
#endif

/// Minimum allowed kernel stack size in bytes.
/// Default: 4096.
#ifndef CONFIG_MIN_STACK_SIZE
#define CONFIG_MIN_STACK_SIZE 4096
#endif

/// Total kernel heap size in bytes (used by MemPool and early allocators).
/// Default: 16777216 (16 MiB).
#ifndef CONFIG_HEAP_SIZE
#define CONFIG_HEAP_SIZE 16777216
#endif

// ---------------------------------------------------------------------------
// Subsystem Sizing Constants
// ---------------------------------------------------------------------------
/// Maximum open file descriptors per task.
#ifndef CONFIG_MAX_FDS
#define CONFIG_MAX_FDS 32
#endif

/// Maximum number of mount points.
#ifndef CONFIG_MAX_MOUNTS
#define CONFIG_MAX_MOUNTS 32
#endif

/// Maximum number of registered device drivers.
#ifndef CONFIG_MAX_DRIVERS
#define CONFIG_MAX_DRIVERS 16
#endif

/// Maximum number of daemon tasks (vfsd, iocd, etc).
#ifndef CONFIG_MAX_DAEMONS
#define CONFIG_MAX_DAEMONS 16
#endif

/// Maximum number of programs in the program registry.
#ifndef CONFIG_MAX_PROGRAMS
#define CONFIG_MAX_PROGRAMS 32
#endif

/// Maximum IPC message payload size in bytes.
#ifndef CONFIG_IPC_MAX_MSG_SIZE
#define CONFIG_IPC_MAX_MSG_SIZE 64
#endif

/// Register-payload budget for the in-register IPC fastpath (issue #11).
/// Must be <= CONFIG_IPC_MAX_MSG_SIZE (static_assert in task.hpp).
#ifndef CONFIG_IPC_FAST_PAYLOAD_BYTES
#define CONFIG_IPC_FAST_PAYLOAD_BYTES 48
#endif

/// Maximum number of messages in an IPC queue.
#ifndef CONFIG_IPC_MAX_QUEUE_MSG
#define CONFIG_IPC_MAX_QUEUE_MSG 16
#endif

/// Number of IPC priority levels.
#ifndef CONFIG_IPC_PRIORITY_LEVELS
#define CONFIG_IPC_PRIORITY_LEVELS 32
#endif

/// Maximum shared memory pages for IPC between user-space and drivers.
#ifndef CONFIG_IPC_SHMEM_MAX_PAGES
#define CONFIG_IPC_SHMEM_MAX_PAGES 64
#endif

/// @brief Number of physical pages pre-allocated for the zero-copy BufferPool.
///        Each page is 4096 bytes.  Boot-time PMM reservation; no dynamic
///        alloc after init.  Must be >= max expected concurrent buffers.
#ifndef CONFIG_BUFFER_POOL_PAGES
#define CONFIG_BUFFER_POOL_PAGES 128
#endif

/// Maximum physical pages for a user-space process loaded via runelf.
#ifndef CONFIG_MAX_PROCESS_PAGES
#define CONFIG_MAX_PROCESS_PAGES 512
#endif

/// Size of the dedicated page-table pool in pages (4 KiB each).
/// Page tables are allocated from this pool to avoid general PMM pressure.
/// Default: 4096 pages = 16 MiB (enough for ~128 user processes with 32
/// page-table pages each).
#ifndef CONFIG_PAGE_TABLE_POOL_SIZE
#define CONFIG_PAGE_TABLE_POOL_SIZE 4096
#endif

/// Maximum number of signal handlers per task.
#ifndef CONFIG_MAX_SIGNAL_HANDLERS
#define CONFIG_MAX_SIGNAL_HANDLERS 32
#endif

/// Maximum length of a VFS path string.
#ifndef CONFIG_VFS_MAX_PATH
#define CONFIG_VFS_MAX_PATH 256
#endif

/// Maximum length of a task name (including null terminator).
#ifndef CONFIG_TASK_NAME_LEN
#define CONFIG_TASK_NAME_LEN 16
#endif

/// Maximum number of waiters in a sync primitive (Mutex, Semaphore, Queue,
/// etc).
#ifndef CONFIG_SYNC_MAX_WAITERS
#define CONFIG_SYNC_MAX_WAITERS 32
#endif

/// Kernel log (dmesg) ring buffer capacity in entries. Must be a power of 2.
/// Default: 4096 (~256 KiB at ~64 bytes/entry).
#ifndef CONFIG_DMESG_CAPACITY
#define CONFIG_DMESG_CAPACITY 4096
#endif

// ---------------------------------------------------------------------------
// MemPool Configuration (F21, #573)
// ---------------------------------------------------------------------------
/// MemPool classes are hard-coded in memory/mempool.cpp (single source of
/// truth: kMemPoolMaxBlockSize, proven equal to the table's top class by a
/// file-scope static_assert). The CONFIG_MEMPOOL_* macros were dead
/// (referenced nowhere) and are deleted — do not reintroduce them; size
/// the table in mempool.cpp and pin it with the TCB static_assert in
/// task.hpp.

// ---------------------------------------------------------------------------
// Mem-Mgr Bootstrap (M4 #563) / userspace mem-mgr PD (WP2 Stage A)
// ---------------------------------------------------------------------------
/// Master switch for the mem-mgr bootstrap handover (root-task Untyped
/// handover, frozen kernel pools). Default 0: composition unchanged;
/// freeze still lands (STATIC_POOLS_ONLY point) with no handover.
#ifndef CONFIG_MEM_MGR_BOOTSTRAP
#define CONFIG_MEM_MGR_BOOTSTRAP 0
#endif
/// Master switch for the userspace mem-mgr PD (role/SDF/RPC/handover).
#ifndef CONFIG_MEM_MGR_SRV
#define CONFIG_MEM_MGR_SRV 0
#endif
/// Bounded static tables of the mem-mgr PD (zero heap, INV-MK-2).
#ifndef CONFIG_MEM_MGR_MAX_CLIENTS
#define CONFIG_MEM_MGR_MAX_CLIENTS 16
#endif
#ifndef CONFIG_MEM_MGR_MAX_CLIENT_CNODES
#define CONFIG_MEM_MGR_MAX_CLIENT_CNODES 16
#endif
#ifndef CONFIG_MEM_MGR_MAX_RUNS
#define CONFIG_MEM_MGR_MAX_RUNS 32
#endif
#ifndef CONFIG_MEM_MGR_MAX_REGIONS
#define CONFIG_MEM_MGR_MAX_REGIONS 48
#endif
#ifndef CONFIG_MEM_MGR_MAX_GRANTS
#define CONFIG_MEM_MGR_MAX_GRANTS 64
#endif
/// Max hole descriptors tracked by the mem-mgr PD (WP2 Stage B).
#ifndef CONFIG_MEM_MGR_MAX_HOLES
#define CONFIG_MEM_MGR_MAX_HOLES 4
#endif
/// Static return-slot ring capacity (kernel gift / PD receipt).
#ifndef CONFIG_MEM_MGR_RETURN_SLOTS
#define CONFIG_MEM_MGR_RETURN_SLOTS 4
#endif
/// Max quarantined regions awaiting dry pulse (WP2 Stage B).
#ifndef CONFIG_MEM_MGR_MAX_QUARANTINE
#define CONFIG_MEM_MGR_MAX_QUARANTINE 4
#endif
/// Max strong-ref death-donation slots (cap 8, INV-811-10).
#ifndef CONFIG_MEM_MGR_DONATION_RING
#define CONFIG_MEM_MGR_DONATION_RING 8
#endif
/// Max unclaimed gifts pending PD drain (WP2 Stage B).
#ifndef CONFIG_MEM_MGR_UNCLAIMED
#define CONFIG_MEM_MGR_UNCLAIMED 4
#endif
/// Master switch for composed-app mem-mgr reachability (WP2 Stage B/C).
#ifndef CONFIG_MEM_MGR_APPS
#define CONFIG_MEM_MGR_APPS 0
#endif
/// Max free runs the handover registry tracks; surplus stays retained.
#ifndef CONFIG_MEM_HANDOVER_MAX_RUNS
#define CONFIG_MEM_HANDOVER_MAX_RUNS 64
#endif
/// Kernel reserve withheld from handover (pages, Q-M4-3: 2 MiB).
#ifndef CONFIG_MEM_HANDOVER_KERNEL_RESERVE_PAGES
#define CONFIG_MEM_HANDOVER_KERNEL_RESERVE_PAGES 512
#endif
/// Pressure-latch threshold, percent of PMM window consumed (R-MEM #575).
#ifndef CONFIG_MEM_PRESSURE_THRESHOLD_PCT
#define CONFIG_MEM_PRESSURE_THRESHOLD_PCT 90
#endif

// ---------------------------------------------------------------------------
// Syscall Inclusion Gating
// ---------------------------------------------------------------------------
/// Each syscall can be individually enabled/disabled.
/// Set to 0 to strip the syscall at compile time.
#ifndef CONFIG_INCLUDE_SYS_YIELD
#define CONFIG_INCLUDE_SYS_YIELD 1
#endif
#ifndef CONFIG_INCLUDE_SYS_EXIT
#define CONFIG_INCLUDE_SYS_EXIT 1
#endif
#ifndef CONFIG_INCLUDE_SYS_FORK
#define CONFIG_INCLUDE_SYS_FORK 1
#endif
#ifndef CONFIG_INCLUDE_SYS_CLONE
#define CONFIG_INCLUDE_SYS_CLONE 1
#endif
#ifndef CONFIG_INCLUDE_SYS_EXECVE
#define CONFIG_INCLUDE_SYS_EXECVE 1
#endif
#ifndef CONFIG_INCLUDE_SYS_WAITPID
#define CONFIG_INCLUDE_SYS_WAITPID 1
#endif
#ifndef CONFIG_INCLUDE_SYS_NANOSLEEP
#define CONFIG_INCLUDE_SYS_NANOSLEEP 1
#endif
#ifndef CONFIG_INCLUDE_SYS_GETPID
#define CONFIG_INCLUDE_SYS_GETPID 1
#endif
#ifndef CONFIG_INCLUDE_SYS_GETPPID
#define CONFIG_INCLUDE_SYS_GETPPID 1
#endif
#ifndef CONFIG_INCLUDE_SYS_SETPRIO
#define CONFIG_INCLUDE_SYS_SETPRIO 1
#endif
#ifndef CONFIG_INCLUDE_SYS_GETPRIO
#define CONFIG_INCLUDE_SYS_GETPRIO 1
#endif
#ifndef CONFIG_INCLUDE_SYS_SENDSYNC
#define CONFIG_INCLUDE_SYS_SENDSYNC 1
#endif
#ifndef CONFIG_INCLUDE_SYS_RECV
#define CONFIG_INCLUDE_SYS_RECV 1
#endif
#ifndef CONFIG_INCLUDE_SYS_REPLY
#define CONFIG_INCLUDE_SYS_REPLY 1
#endif
#ifndef CONFIG_INCLUDE_SYS_NOTIFY
#define CONFIG_INCLUDE_SYS_NOTIFY 1
#endif
#ifndef CONFIG_INCLUDE_SYS_NOTIFY_WAIT
#define CONFIG_INCLUDE_SYS_NOTIFY_WAIT 1
#endif
#ifndef CONFIG_INCLUDE_SYS_EVENT_POST
#define CONFIG_INCLUDE_SYS_EVENT_POST 1
#endif
#ifndef CONFIG_INCLUDE_SYS_EVENT_WAIT
#define CONFIG_INCLUDE_SYS_EVENT_WAIT 1
#endif
#ifndef CONFIG_INCLUDE_SYS_BRK
#define CONFIG_INCLUDE_SYS_BRK 1
#endif
#ifndef CONFIG_INCLUDE_SYS_MMAP
#define CONFIG_INCLUDE_SYS_MMAP 1
#endif
#ifndef CONFIG_INCLUDE_SYS_MUNMAP
#define CONFIG_INCLUDE_SYS_MUNMAP 1
#endif
#ifndef CONFIG_INCLUDE_SYS_OPEN
#define CONFIG_INCLUDE_SYS_OPEN 1
#endif
#ifndef CONFIG_INCLUDE_SYS_CLOSE
#define CONFIG_INCLUDE_SYS_CLOSE 1
#endif
#ifndef CONFIG_INCLUDE_SYS_READ
#define CONFIG_INCLUDE_SYS_READ 1
#endif
#ifndef CONFIG_INCLUDE_SYS_WRITE
#define CONFIG_INCLUDE_SYS_WRITE 1
#endif
#ifndef CONFIG_INCLUDE_SYS_SEEK
#define CONFIG_INCLUDE_SYS_SEEK 1
#endif
#ifndef CONFIG_INCLUDE_SYS_IOCTL
#define CONFIG_INCLUDE_SYS_IOCTL 1
#endif
#ifndef CONFIG_INCLUDE_SYS_STAT
#define CONFIG_INCLUDE_SYS_STAT 1
#endif
#ifndef CONFIG_INCLUDE_SYS_MKDIR
#define CONFIG_INCLUDE_SYS_MKDIR 1
#endif
#ifndef CONFIG_INCLUDE_SYS_UNLINK
#define CONFIG_INCLUDE_SYS_UNLINK 1
#endif
#ifndef CONFIG_INCLUDE_SYS_RENAME
#define CONFIG_INCLUDE_SYS_RENAME 1
#endif
#ifndef CONFIG_INCLUDE_SYS_MOUNT
#define CONFIG_INCLUDE_SYS_MOUNT 1
#endif
#ifndef CONFIG_INCLUDE_SYS_UMOUNT
#define CONFIG_INCLUDE_SYS_UMOUNT 1
#endif
#ifndef CONFIG_INCLUDE_SYS_REBOOT
#define CONFIG_INCLUDE_SYS_REBOOT 1
#endif
#ifndef CONFIG_INCLUDE_SYS_HALT
#define CONFIG_INCLUDE_SYS_HALT 1
#endif
/// Computed count of enabled syscalls (used for dispatch table sizing).
#define CONFIG_SYSCALL_COUNT                                                   \
    (CONFIG_INCLUDE_SYS_YIELD + CONFIG_INCLUDE_SYS_EXIT +                      \
     CONFIG_INCLUDE_SYS_FORK + CONFIG_INCLUDE_SYS_CLONE +                      \
     CONFIG_INCLUDE_SYS_EXECVE + CONFIG_INCLUDE_SYS_WAITPID +                  \
     CONFIG_INCLUDE_SYS_NANOSLEEP + CONFIG_INCLUDE_SYS_GETPID +                \
     CONFIG_INCLUDE_SYS_GETPPID + CONFIG_INCLUDE_SYS_SETPRIO +                 \
     CONFIG_INCLUDE_SYS_GETPRIO + CONFIG_INCLUDE_SYS_SENDSYNC +                \
     CONFIG_INCLUDE_SYS_RECV + CONFIG_INCLUDE_SYS_REPLY +                      \
     CONFIG_INCLUDE_SYS_NOTIFY + CONFIG_INCLUDE_SYS_NOTIFY_WAIT +              \
     CONFIG_INCLUDE_SYS_EVENT_POST + CONFIG_INCLUDE_SYS_EVENT_WAIT +           \
     CONFIG_INCLUDE_SYS_BRK + CONFIG_INCLUDE_SYS_MMAP +                        \
     CONFIG_INCLUDE_SYS_MUNMAP + CONFIG_INCLUDE_SYS_OPEN +                     \
     CONFIG_INCLUDE_SYS_CLOSE + CONFIG_INCLUDE_SYS_READ +                      \
     CONFIG_INCLUDE_SYS_WRITE + CONFIG_INCLUDE_SYS_SEEK +                      \
     CONFIG_INCLUDE_SYS_IOCTL + CONFIG_INCLUDE_SYS_STAT +                      \
     CONFIG_INCLUDE_SYS_MKDIR + CONFIG_INCLUDE_SYS_UNLINK +                    \
     CONFIG_INCLUDE_SYS_RENAME + CONFIG_INCLUDE_SYS_MOUNT +                    \
     CONFIG_INCLUDE_SYS_UMOUNT + CONFIG_INCLUDE_SYS_REBOOT +                   \
     CONFIG_INCLUDE_SYS_HALT)

// ---------------------------------------------------------------------------
// Architecture Feature Detection Flags
// ---------------------------------------------------------------------------
#if CONFIG_ARCH_X86_64
#ifndef CONFIG_HAS_FPU
#define CONFIG_HAS_FPU 1
#endif
#ifndef CONFIG_HAS_RDRAND
#define CONFIG_HAS_RDRAND 1
#endif
#ifndef CONFIG_HAS_APIC
#define CONFIG_HAS_APIC 1
#endif
#endif

#if CONFIG_ARCH_AARCH64
#ifndef CONFIG_HAS_FPU
#define CONFIG_HAS_FPU 1
#endif
#ifndef CONFIG_HAS_GIC
#define CONFIG_HAS_GIC 1
#endif
#endif

#if CONFIG_ARCH_RISCV64
#ifndef CONFIG_HAS_FPU
#define CONFIG_HAS_FPU 1
#endif
#ifndef CONFIG_HAS_PLIC
#define CONFIG_HAS_PLIC 1
#endif
#ifndef CONFIG_HAS_SBI
#define CONFIG_HAS_SBI 1
#endif
#endif

#ifndef CONFIG_HAS_MPU
#define CONFIG_HAS_MPU 0
#endif
#ifndef CONFIG_HAS_HPET
#define CONFIG_HAS_HPET 0
#endif

// ---------------------------------------------------------------------------
// Emulation vs. Silicon Behaviour
// ---------------------------------------------------------------------------
/// Barrier strength for the aarch64 TLB / address-space paths
/// (hal/io_impl.hpp: tlbi_aside1, tlbi_alle1, write_cr3).
///   1 = QEMU/TCG-safe: emit `dmb sy` (default; the only path every QEMU
///       gate exercises).
///   0 = hardware: emit `dsb sy` (architecturally required for TLB
///       maintenance ordered against page-table walks).
/// Only aarch64 consumes this; x86_64 has no substitution and riscv64
/// already emits hardware-correct fence/sfence.vma semantics.
/// Silicon proof for the 0 build is tracked in issue #397 (split from
/// #309) — do NOT flip the default before that evidence lands.
#ifndef CONFIG_TCG_BARRIERS
#define CONFIG_TCG_BARRIERS 1
#endif

// ---------------------------------------------------------------------------
// HRT monotonic clock (issue #16, v0.4.7 "Enhance HRT")
// ---------------------------------------------------------------------------
/// 64-bit nanosecond width for ns_monotonic() (documents wrap period).
#ifndef CONFIG_HRT_NS_WIDTH
#define CONFIG_HRT_NS_WIDTH 64
#endif
/// PIT-anchored TSC calibration attempts (x86_64, bounded loop).
#ifndef CONFIG_HRT_CALIBRATION_RETRIES
#define CONFIG_HRT_CALIBRATION_RETRIES 12
#endif
/// Wall-clock bound for the whole TSC calibration (ms, 50 MHz floor).
#ifndef CONFIG_HRT_CALIBRATION_TIMEOUT_MS
#define CONFIG_HRT_CALIBRATION_TIMEOUT_MS 500
#endif
/// Tick-source preference: 0 = auto, 1 = prefer TSC(-deadline),
/// 2 = prefer HPET when probed.
#ifndef CONFIG_HRT_SOURCE_PREFERENCE
#define CONFIG_HRT_SOURCE_PREFERENCE 1
#endif

/// Enable Priority Ceiling Protocol for Mutex.
/// When set, each mutex has a static priority_ceiling (= max priority of any
/// task that may lock it). The system ceiling is the max of all held mutex
/// ceilings. A task is blocked from acquiring a mutex if its priority is
/// ≤ the current system ceiling, preventing deadlock and chained blocking.
/// Can be combined with CONFIG_MUTEX_PIP (PIP+PCP). Default: 0 (disabled).
#ifndef CONFIG_PRIORITY_CEILING_PROTOCOL
#define CONFIG_PRIORITY_CEILING_PROTOCOL 1
#endif

/// Maximum number of simultaneously held mutexes per task (for PCP ceiling
/// tracking). Only used when CONFIG_PRIORITY_CEILING_PROTOCOL > 0.
#ifndef CONFIG_MAX_HELD_CEILINGS
#define CONFIG_MAX_HELD_CEILINGS 16
#endif

// ---------------------------------------------------------------------------
// Per-Task Intrusive Object List Configuration
// ---------------------------------------------------------------------------
/// Maximum number of heap-allocated, KernelObject objects a single task may own
/// (attached to its intrusive per-task object list).  Bounds the teardown and
/// snapshot-restore walks.  One SporadicServer per daemon is the common case.
#ifndef CONFIG_MAX_PER_TASK_OBJECTS
#define CONFIG_MAX_PER_TASK_OBJECTS 32
#endif

/// Ceiling for the per-row TCB object budget (F10, #563; Q7: 256 for the
/// future mem-mgr/supervisor rows, 32 elsewhere). No row uses 256 yet — it
/// is the ceiling TaskControlBlock::set_object_budget() clamps to. The
/// TCB field is uint16_t, so the guard below keeps the assignment lossless.
#ifndef CONFIG_MAX_PER_TASK_OBJECTS_INFRA
#define CONFIG_MAX_PER_TASK_OBJECTS_INFRA 256
#endif

// ---------------------------------------------------------------------------
// Capability (CSpace) Configuration
// ---------------------------------------------------------------------------
/// Number of slots in each capability node (CNode).  The task's root CNode is
/// its CSpace.  Slot index bits are carved from the capability handle, so a
/// power of two is preferred.
#ifndef CONFIG_CSLOT_COUNT
#define CONFIG_CSLOT_COUNT 64
#endif

/// Maximum cascade-revoke depth.  Revoking a CNode recursively revokes every
/// capability reachable through it; the walk is iterative (explicit work
/// list), bounded by this depth.
#ifndef CONFIG_CAP_MAX_DEPTH
#define CONFIG_CAP_MAX_DEPTH 8
#endif

/// Maximum number of live Untyped memory objects (ROADMAP 0.4.1 item 3).
/// Enforced by a TU-local live counter in untyped.cpp. Raised for the M4
/// handover (Q-M4-2: M4 raises the bound itself; F9/#562 tracks the full
/// static-bound review): the handover mints up to
/// CONFIG_MEM_HANDOVER_MAX_RUNS Untypeds plus headroom.
#ifndef CONFIG_CAP_MAX_UNTYPED
#define CONFIG_CAP_MAX_UNTYPED 64
#endif

/// Maximum number of live MmioCap objects (v0.4.2, issue #3).  Enforced by a
/// TU-local live counter in mmio.cpp.
#ifndef CONFIG_CAP_MAX_MMIO
#define CONFIG_CAP_MAX_MMIO 16
#endif

/// Maximum number of live IrqCap objects and IRQ delivery-table entries
/// (v0.4.2, issue #2).  The delivery table is a static bounded array — no
/// dynamic allocation on real-time paths.  Enforced by a TU-local live
/// counter in irq.cpp.
#ifndef CONFIG_CAP_MAX_IRQ
#define CONFIG_CAP_MAX_IRQ 16
#endif

/// Maximum number of live MsixCap objects (v0.4.2, issue #10).  Enforced by a
/// TU-local live counter in cap/msix.cpp.  Each MsixCap wraps one MSI-X vector
/// on a PCI device and shares the IRQ delivery table with IrqCap — the table
/// is the real bound (CONFIG_CAP_MAX_IRQ slots), this counter bounds the
/// MsixCap objects themselves (mmio.cpp pattern).
#ifndef CONFIG_CAP_MAX_MSIX
#define CONFIG_CAP_MAX_MSIX 8
#endif

/// Maximum number of live WdogCap objects (issue #277).  Enforced by a
/// TU-local live counter plus a static single-owner claim registry in
/// cap/wdog.cpp (MsixCap entry-claim precedent).
#ifndef CONFIG_CAP_MAX_WDOG
#define CONFIG_CAP_MAX_WDOG 8
#endif

/// Boot-grace ticks for the watchdog daemon handover (issue #277): the
/// kernel-local boot budget enforcement stays authoritative until
/// watchdogd reports READY (or this grace expires, then degraded mode).
#ifndef CONFIG_WATCHDOG_GRACE_TICKS
#define CONFIG_WATCHDOG_GRACE_TICKS 500
#endif

/// Timer-srv table bounds (issue #194): kernel-side mirror of the
/// userspace wire table (`userspace/timer-srv.c` TIMER_SRV_MAX_*). The two
/// sides must match — a mismatched BIND is rejected with -EPROTO.
#ifndef CONFIG_TIMER_SRV_MAX_TIMERS
#define CONFIG_TIMER_SRV_MAX_TIMERS 50
#endif

/// Timer-srv timerfd table bound (issue #194, mirrors the server).
#ifndef CONFIG_TIMER_SRV_MAX_TIMERFDS
#define CONFIG_TIMER_SRV_MAX_TIMERFDS 32
#endif

/// Timer/Event externalization master switch (issue #194, M6 flip).
/// Shipped default 1: timer-srv PD serves all POSIX time (CLOCK_GETTIME/
/// NANOSLEEP/TIMER_*/TIMERFD_*); kernel keeps tick + budget only.
/// 0 is RETIRED (#error below): POSIX is out of the kernel.
#ifndef CONFIG_TIMER_SRV
#define CONFIG_TIMER_SRV 1
#endif

/// Timer-srv fault-injection surface (issue #241, strangler step c).
/// 1 = compile the diagnostic `timerfault` shell command (terminate the
/// timer-srv PD). Debug-only; never shipped. Default: 0.
#ifndef CONFIG_TIMER_SRV_FAULT_INJECT
#define CONFIG_TIMER_SRV_FAULT_INJECT 0
#endif

/// Timer-srv RTC-degrade leg (issue #241, #194 RTC-degrade probe).
/// 1 = serve wall-clock tick-derived (RTC unavailable path). Default: 0.
#ifndef CONFIG_TIMER_SRV_RTC_DEGRADE
#define CONFIG_TIMER_SRV_RTC_DEGRADE 0
#endif

/// Sync-srv externalization master switch (issue #565, F12 strangler a).
/// 0 = in-kernel EventGroup (shipped default; bit-identical behavior).
/// 1 = sync-srv PD serves EVENT_SET/EVENT_WAIT; kernel keeps Notify wake
/// + death/restart machinery only. All sync-srv kernel code is
/// `#if CONFIG_SYNC_SRV`-guarded (empty TU when 0); no runtime `if` on
/// this knob. Default: debug 1 / release 0 (commit 4; release leg
/// pending Q6).
#ifndef CONFIG_SYNC_SRV
#if defined(CONFIG_DEBUG)
#define CONFIG_SYNC_SRV 1
#else
#define CONFIG_SYNC_SRV 0
#endif
#endif

/// Sync-srv group table bound (issue #565, F12): one group per owner task.
/// Mirrors userspace SYNC_MAX_GROUPS; derived, not tuned.
#ifndef CONFIG_SYNC_SRV_MAX_GROUPS
#define CONFIG_SYNC_SRV_MAX_GROUPS CONFIG_MAX_TASKS
#endif

/// Sync-srv RPC bound (issue #565, F12; Q5 interim uniform guard): every
/// kernel→server call is bounded by this many ticks, fail-closed past it.
#ifndef CONFIG_SYNC_SRV_RPC_TIMEOUT_TICKS
#define CONFIG_SYNC_SRV_RPC_TIMEOUT_TICKS 5000
#endif

/// Sync-srv fault-injection surface (issue #565, F12).
/// 1 = compile the diagnostic `syncfault` shell command (terminate the
/// sync-srv PD). Debug-only; never shipped. Default: 0.
/// ON leg (separate builddir; never reconfigure `build/meson-<arch>`):
/// `meson setup build/meson-<arch>-syncfault --cross-file cross/<arch>-elf.txt -Darch=<arch> -Dconfig_defs=-DCONFIG_SYNC_SRV=1,-DCONFIG_SYNC_SRV_FAULT_INJECT=1`
/// (meson array syntax: comma-separated; a space-separated single string
/// becomes one broken -D flag).
#ifndef CONFIG_SYNC_SRV_FAULT_INJECT
#define CONFIG_SYNC_SRV_FAULT_INJECT 0
#endif

/// SHM-manager externalization master switch (issue #567, F14 strangler a).
/// 0 = kernel BufferPool path (shipped default; bit-identical behavior).
/// 1 = shm-mgr PD owns SHM bind authority + ring epochs; kernel keeps
/// page-table/PMM mechanism only. All shm-mgr kernel code is
/// `#if CONFIG_SHM_MGR`-guarded (empty TUs when 0); no runtime `if` on
/// this knob. Default: 0.
/// ON leg (separate builddir; never reconfigure `build/meson-<arch>`):
/// `meson setup build/meson-<arch>-shm --cross-file cross/<arch>-elf.txt -Darch=<arch> "-Dconfig_defs=-DCONFIG_SHM_MGR=1"`
/// (ENFORCE leg adds `-DCONFIG_SHM_MGR_ENFORCE=1`).
#ifndef CONFIG_SHM_MGR
#define CONFIG_SHM_MGR 0
#endif

/// SHM-manager enforcement switch (issue #567, F14). 1 = an absent grant
/// entry denies BUF_ALLOC/BUF_FREE/BUF_MAP/BUF_UNMAP (the manager is
/// authoritative); 0 = advisory consult only. Requires CONFIG_SHM_MGR.
/// Default: 0 (the M15 flip turns it on).
#ifndef CONFIG_SHM_MGR_ENFORCE
#define CONFIG_SHM_MGR_ENFORCE 0
#endif

/// SHM-manager ring table bound (issue #567, F14): one registry entry per
/// composed SHM ring. Mirrors the frame-map bound (same backing objects).
#ifndef CONFIG_SHM_MGR_MAX_RINGS
#define CONFIG_SHM_MGR_MAX_RINGS CONFIG_CAP_MAX_FRAME_MAPS
#endif

/// SHM-manager RPC bound (issue #567, F14; Q5 interim uniform guard):
/// every kernel→server call is bounded by this many ticks, fail-closed
/// past it.
#ifndef CONFIG_SHM_MGR_RPC_TIMEOUT_TICKS
#define CONFIG_SHM_MGR_RPC_TIMEOUT_TICKS 5000
#endif

/// SHM-manager fault-injection surface (issue #567, F14).
/// 1 = compile the diagnostic `shmfault` shell command (terminate the
/// shm-mgr PD). Debug-only; never shipped. Default: 0.
#ifndef CONFIG_SHM_MGR_FAULT_INJECT
#define CONFIG_SHM_MGR_FAULT_INJECT 0
#endif

/// Entropy-srv PD externalization (issue #566, F13, strangler step a).
/// 0 = kernel GETRANDOM path (shipped default; bit-identical behavior).
/// 1 = entropy-srv PD serves GETRANDOM draw authority + per-request seed
/// material; the kernel keeps the CSPRNG and the SMAP-guarded user copy.
/// All entropy-srv kernel code is `#if CONFIG_ENTROPY_SRV`-guarded
/// (empty TUs when 0); no runtime `if` on this knob.
/// ON leg (separate builddir; never reconfigure `build/meson-<arch>`):
/// `meson setup build/meson-<arch>-entropy --cross-file cross/<arch>-elf.txt -Darch=<arch> "-Dconfig_defs=-DCONFIG_ENTROPY_SRV=1"`
/// (ENFORCE leg adds `-DCONFIG_ENTROPY_SRV_ENFORCE=1`).
#ifndef CONFIG_ENTROPY_SRV
#define CONFIG_ENTROPY_SRV 0
#endif

/// Entropy-srv enforcement (issue #566): 0 = advisory (a PD deny or
/// timeout still serves from the kernel CSPRNG, counted); 1 = a
/// non-grant denies with the frozen SYS_ERR_GENERIC_FAIL. Requires
/// CONFIG_ENTROPY_SRV.
#ifndef CONFIG_ENTROPY_SRV_ENFORCE
#define CONFIG_ENTROPY_SRV_ENFORCE 0
#endif

/// Entropy-srv RPC bound (issue #566; Q5 interim uniform guard): every
/// kernel→server call is bounded by this many ticks, fail-closed past it.
#ifndef CONFIG_ENTROPY_SRV_RPC_TIMEOUT_TICKS
#define CONFIG_ENTROPY_SRV_RPC_TIMEOUT_TICKS 5000
#endif

/// Entropy-srv owner-table bound (issue #566): one budget row per task,
/// so a kill burst can never overflow the tombstone ring.
#ifndef CONFIG_ENTROPY_SRV_MAX_OWNERS
#define CONFIG_ENTROPY_SRV_MAX_OWNERS CONFIG_MAX_TASKS
#endif

/// Entropy-srv per-owner budget per epoch (issue #566), in bytes.
#ifndef CONFIG_ENTROPY_SRV_OWNER_BUDGET_BYTES
#define CONFIG_ENTROPY_SRV_OWNER_BUDGET_BYTES (1ULL << 20)
#endif

/// Entropy-srv fault-injection surface (issue #566).
/// 1 = compile the diagnostic `entropyfault` shell command (terminate the
/// entropy-srv PD). Debug-only; never shipped. Default: 0.
#ifndef CONFIG_ENTROPY_SRV_FAULT_INJECT
#define CONFIG_ENTROPY_SRV_FAULT_INJECT 0
#endif

/// Sched-policy-srv PD externalization (issue #568, F15, strangler step a).
/// 0 = kernel placement path (shipped default; bit-identical behaviour).
/// 1 = sched-policy PD serves the placement verdict; the kernel keeps the
/// clamp chain, the admission arithmetic and the mutation. All sched-policy
/// kernel code is `#if CONFIG_SCHED_POLICY_SRV`-guarded (empty TUs when 0);
/// no runtime `if` on this knob.
/// ON leg (separate builddir; never reconfigure `build/meson-<arch>`):
/// `meson setup build/meson-<arch>-schedpol --cross-file cross/<arch>-elf.txt -Darch=<arch> "-Dconfig_defs=-DCONFIG_SCHED_POLICY_SRV=1"`
/// (ENFORCE leg adds `-DCONFIG_SCHED_POLICY_SRV_ENFORCE=1`).
#ifndef CONFIG_SCHED_POLICY_SRV
#define CONFIG_SCHED_POLICY_SRV 0
#endif

/// Sched-policy enforcement (issue #568): 0 = advisory (a PD deny still
/// runs the kernel mechanism, counted); 1 = a PD deny fails the call with
/// the frozen SYS_ERR_GENERIC_FAIL. An unreachable PD or an invalid reply
/// always falls back to the kernel mechanism (even at 1). Requires
/// CONFIG_SCHED_POLICY_SRV.
#ifndef CONFIG_SCHED_POLICY_SRV_ENFORCE
#define CONFIG_SCHED_POLICY_SRV_ENFORCE 0
#endif

/// Sched-policy RPC bound (issue #568; Q5 interim uniform guard): every
/// kernel->server call is bounded by this many ticks, fail-closed past it.
#ifndef CONFIG_SCHED_POLICY_SRV_RPC_TIMEOUT_TICKS
#define CONFIG_SCHED_POLICY_SRV_RPC_TIMEOUT_TICKS 5000
#endif

/// Sched-policy owner-table bound (issue #568): one churn-budget row per
/// task, so a kill burst can never overflow the tombstone ring.
#ifndef CONFIG_SCHED_POLICY_SRV_MAX_OWNERS
#define CONFIG_SCHED_POLICY_SRV_MAX_OWNERS CONFIG_MAX_TASKS
#endif

/// Sched-policy per-owner churn budget per epoch (issue #568): placement
/// moves one owner may request before the PD crosses its budget.
#ifndef CONFIG_SCHED_POLICY_SRV_OWNER_MOVE_BUDGET
#define CONFIG_SCHED_POLICY_SRV_OWNER_MOVE_BUDGET 64
#endif

/// Sched-policy placement classes (issue #568): USER/KERNEL_RT/KERNEL/PD.
/// Pinned at 4 - the wire enum carries the class in one byte and the PD's
/// compiled-in envelope table is indexed by it.
#ifndef CONFIG_SCHED_POLICY_SRV_MAX_CLASSES
#define CONFIG_SCHED_POLICY_SRV_MAX_CLASSES 4
#endif

/// Sched-policy fault-injection surface (issue #568).
/// 1 = compile the diagnostic `schedfault` shell command (terminate the
/// sched-policy PD) plus the forced-target seams. Debug-only; never
/// shipped. Default: 0.
#ifndef CONFIG_SCHED_POLICY_SRV_FAULT_INJECT
#define CONFIG_SCHED_POLICY_SRV_FAULT_INJECT 0
#endif

/// Driver PD externalization (issue #48, strangler step a). One knob per
/// role so each PD flips independently; 1 = driver PD owns the device
/// (default since #750 S5-C; 0 = legacy in-kernel fallback). All driver-PD
/// kernel code is `#if`-guarded (empty TUs when 0); no runtime `if` here.
///
/// DMA-owner policy (#476 S3): only x86_64 has a probed IOMMU gate
/// (VT-d, issues #4/#9).  aarch64 SMMU (#168) and riscv64 IOMMU (#577)
/// are pending: net-pd receives no DMA/IRQ/MMIO device caps off-x86 and
/// runs fail-closed/degraded until those land.  block-srv emits its
/// captured virtio-blk pair (#773 BLOCK_SRV-only exception); the display
/// row is discovery-gated (#774 owner-approved FB exception; 0x200 MMIO
/// page-granular).  x86_64 is the DMA gate; the SDF NET row returns zero
/// caps (explicit degraded allowlist) when no device or DMA gate exists.
#ifndef CONFIG_DRIVER_PD_SERIAL
#define CONFIG_DRIVER_PD_SERIAL 1
#endif
/// Serial TX via SHM SPSC ring to drv-serial PD (issue #51 step-c-prime).
/// 1 = kernel console TX pushes into the SDF-composed SHM ring and the PD
/// drains to UART (bounded, drop-on-full, empty-to-nonempty NOTIFY);
/// 0 = 51c behavior (per-char WRITE RPC when CONFIG_DRIVER_PD_SERIAL, else
/// raw UART). Default: 1 (#750 S5-C; explicit 0 keeps 51c reversibility).
// #476 S5-A: legacy TERM_SRV retired; reject explicit enable loudly.
#ifdef CONFIG_TERM_SRV
#error "CONFIG_TERM_SRV retired in #476 S5-A (console PD owns display)"
#endif

#ifndef CONFIG_SERIAL_TX_SHM
#define CONFIG_SERIAL_TX_SHM 1
#endif
#ifndef CONFIG_DRIVER_PD_KBD
#if defined(CONFIG_ARCH_X86_64)
#define CONFIG_DRIVER_PD_KBD 1
#else
#define CONFIG_DRIVER_PD_KBD 0
#endif
#endif
#ifndef CONFIG_DRIVER_PD_RTC
#define CONFIG_DRIVER_PD_RTC 1
#endif
#ifndef CONFIG_DRIVER_PD_FB
#define CONFIG_DRIVER_PD_FB 1
#endif
/// Retired (#476): block-srv is the sole block owner; enabling this
/// build-errors below directing to CONFIG_BLOCK_SRV.  Kept defined only
/// so existing `#if` guards stay well-formed.
#ifndef CONFIG_DRIVER_PD_BLOCK
#define CONFIG_DRIVER_PD_BLOCK 0
#endif
/// NET PD externalization (issue #48 + #476 S3 real SDF row/PD).
/// 0 = legacy in-kernel virtio-net probe (explicit override only);
/// 1 = net-pd owns the NIC via tagged NET caps/rings; kernel keeps a
/// net_client ring consumer and never probes/programs the device.
#ifndef CONFIG_DRIVER_PD_NET
#define CONFIG_DRIVER_PD_NET 1
#endif

/// Driver-PD fault-injection surface (issue #48, strangler step c).
/// 1 = compile the diagnostic `driverfault` shell command (terminate a
/// driver PD by role; supervisor restarts it). Debug-only, never shipped.
#ifndef CONFIG_DRIVER_PD_FAULT_INJECT
#define CONFIG_DRIVER_PD_FAULT_INJECT 0
#endif

/// Maximum caps minted per driver PD in one SDF compose (issue #48).
/// Bounds the all-or-nothing install chain. Default: 8 (issue #47
/// step-b2: the BLOCK_SRV row carries IRQ caps alongside the transport
/// window + shared window).
#ifndef CONFIG_DRIVER_PD_MAX_CAPS
#define CONFIG_DRIVER_PD_MAX_CAPS 8
#endif

/// Maximum number of concurrent per-task I/O-port bitmap (IOPB) slots
/// (x86_64, sys_ioport_grant).  Each slot is an 8 KiB all-1s bitmap in a
/// static pool.  Bounded so the pool is a fixed .bss allocation — no
/// dynamic allocation on real-time paths.
#ifndef CONFIG_IOPB_MAX_TASKS
#define CONFIG_IOPB_MAX_TASKS 8 // F9/Q7: 8 (was 4; 64 KiB .bss on x86_64)
#endif

/// Maximum number of concurrent IOPB grant-ledger entries (issue #8).  The
/// ledger tracks which capability-backed grants are live so revoking/disposing
/// an IO MmioCap retroactively clears the granted port bits in a live task's
/// bitmap (closing the #3 revocation gap).  Static bounded array — no dynamic
/// allocation on real-time paths.
#ifndef CONFIG_IOPB_MAX_GRANTS
#define CONFIG_IOPB_MAX_GRANTS 8
#endif

/// Maximum number of concurrent user-space MMIO page-frame mappings per
/// registry (issue #8).  Each entry reserves one slot in a fixed user VA
/// window (CONFIG_USER_MMIO_VA_BASE + slot*CONFIG_USER_MMIO_REGION_SIZE).
/// Static bounded array — no dynamic allocation on real-time paths.
#ifndef CONFIG_CAP_MAX_MMIO_MAPS
#define CONFIG_CAP_MAX_MMIO_MAPS 8
#endif

/// Base of the fixed user-space MMIO mapping window (issue #8).  Lies below
/// mem::STACK_VADDR (0x70000000) and above the heap (mem::HEAP_VADDR +
/// mem::HEAP_SIZE = 0x60100000), clear of ELF segments (which must end below
/// mem::HEAP_VADDR).  A static_assert in cap/mmio.cpp pins the window bounds.
#ifndef CONFIG_USER_MMIO_VA_BASE
#define CONFIG_USER_MMIO_VA_BASE 0x61000000ULL
#endif

/// Size of one user MMIO mapping region (issue #8).  Each registry slot maps
/// its device BAR range into this many bytes of the user VA window.
#ifndef CONFIG_USER_MMIO_REGION_SIZE
#define CONFIG_USER_MMIO_REGION_SIZE 0x200000ULL // 2 MiB
#endif

/// Maximum number of concurrent user-space frame (shared-memory) mappings per
/// registry (issue #106 Part B).  Each entry reserves one slot in a fixed
/// user VA window (CONFIG_USER_SHM_VA_BASE + slot*CONFIG_USER_SHM_REGION_SIZE).
/// Static bounded array — no dynamic allocation on real-time paths.
/// #750 S5-C: 64 slots (2 MiB/slot; SHM VA window 0x62000000..0x6A000000)
/// with the 64-slot SHM ring table; explicit override 8 keeps S0 budget.
#ifndef CONFIG_CAP_MAX_FRAME_MAPS
#define CONFIG_CAP_MAX_FRAME_MAPS 64
#endif

/// Maximum number of concurrent death-watch slots in the DeathNotify registry
/// (issue #105 Part B).  Each slot pairs one watched task with one supervisor;
/// registration fails closed when the registry is exhausted.  Static bounded
/// array — no dynamic allocation on real-time paths.
#ifndef CONFIG_CAP_MAX_DEATH_WATCHES
#define CONFIG_CAP_MAX_DEATH_WATCHES 32 // M1/Q7: 22 SDF rows + spares (was 16)
#endif

/// Maximum number of queued debugger stop events in the DebugStop ring
/// (issue #226, spec docs/specs/debugd.md §4).  One extra slot is reserved
/// for task-death events (never dropped); normal events drop-oldest with a
/// counter when full.  Static bounded array — no dynamic allocation.
#ifndef CONFIG_DEBUG_MAX_STOPS
#define CONFIG_DEBUG_MAX_STOPS 16
#endif

/// Maximum number of kernel-owned software-breakpoint shadows across all
/// debug targets (issue #226, spec docs/specs/debugd.md §4).  Each entry
/// shadows the original instruction bytes for one breakpoint VA.  Mirrors
/// the controller-side table capacity.  Static bounded array.
#ifndef CONFIG_DEBUG_MAX_BREAKS
#define CONFIG_DEBUG_MAX_BREAKS 64
#endif

/// Maximum number of concurrent pager-client registrations in the PagerRegistry
/// (issue #107).  Each slot pairs one client with its designated pager; a
/// client with a pending fault is BLOCKED and cannot fault again, so at most
/// one outstanding fault exists per slot.  Registration fails closed when the
/// registry is exhausted.  Static bounded array — no dynamic allocation on
/// real-time paths.
#ifndef CONFIG_CAP_MAX_PAGER_CLIENTS
#define CONFIG_CAP_MAX_PAGER_CLIENTS 8
#endif

/// Hard deadline (in ticks) for one delegated page-fault round-trip (issue
/// #107).  The watchdog expires an overdue fault and wakes the client
/// regardless of pager liveness; per-fault fail-closed (registration kept,
/// poisoned-VA latch set).  The map-in-progress deferral adds at most one map
/// window.  Must be positive.
#ifndef CONFIG_PAGER_FAULT_TIMEOUT_TICKS
#define CONFIG_PAGER_FAULT_TIMEOUT_TICKS 1000
#endif

/// Maximum number of pages a pager may map in a single SYS_PAGER_MAP (issue
/// #107).  Bounds the fault ledger and the timeout/abort rollback.
#ifndef CONFIG_PAGER_MAX_PAGES_PER_FAULT
#define CONFIG_PAGER_MAX_PAGES_PER_FAULT 4
#endif

/// Maximum number of committed (resolved) pager-mapped pages kept per client
/// registration (issue #107).  After a fault completes, the mapped pages stay
/// pinned in a per-slot committed table until the client dies, the cap is
/// revoked, or the registration is removed — so the pager's frames are never
/// freed while the client's PML4 still references them.  Fails closed when
/// full.
#ifndef CONFIG_PAGER_MAX_COMMITTED_PAGES
#define CONFIG_PAGER_MAX_COMMITTED_PAGES 16
#endif

/// Base of the fixed user-space shared-memory mapping window (issue #106
/// Part B).  Lies below mem::STACK_VADDR (0x70000000), above the heap
/// (mem::HEAP_VADDR + mem::HEAP_SIZE = 0x60100000) and above the MMIO window
/// (0x61000000 + 8*2MiB = 0x61100000).  A static_assert in cap/frame_map.cpp
/// pins the window bounds.
#ifndef CONFIG_USER_SHM_VA_BASE
#define CONFIG_USER_SHM_VA_BASE 0x62000000ULL
#endif

/// Size of one user shared-memory mapping region (issue #106 Part B).
#ifndef CONFIG_USER_SHM_REGION_SIZE
#define CONFIG_USER_SHM_REGION_SIZE 0x200000ULL // 2 MiB
#endif

/// Base of the fixed user-space thread-stack window (issue #52).  Each
/// thread sharing an address space owns a private stack carved from this
/// window (slot = CONFIG_THREAD_STACK_SIZE + one guard page).  Lies above
/// the SHM window (0x62000000 + 8*2MiB = 0x63000000) and below
/// mem::STACK_VADDR (0x70000000); a static_assert in task.cpp pins the
/// window bounds (disjoint from HEAP/MMIO/SHM/STACK, no wrap).
/// #750 S5-C: 0x6C000000 with the 64-slot frame-map budget
/// (0x62000000 + 64*2MiB = 0x6A000000); explicit override keeps old base.
#ifndef CONFIG_USER_THREAD_STACK_BASE
#define CONFIG_USER_THREAD_STACK_BASE 0x6C000000ULL
#endif

/// Maximum number of thread-stack slots in the window (issue #52).
/// Bounded static freelist — no dynamic allocation on real-time paths.
#ifndef CONFIG_THREAD_MAX_STACKS
#define CONFIG_THREAD_MAX_STACKS 64
#endif

/// Maximum number of live thread address-space groups (issue #52).  One
/// group per shared root PML4; independent of any single TCB so owner
/// death never frees a live root.
#ifndef CONFIG_THREAD_MAX_GROUPS
#define CONFIG_THREAD_MAX_GROUPS 16
#endif

/// Maximum user stack size (bytes) accepted by SYS_THREAD_CREATE (issue
/// #52).  Must be a multiple of the page size; fail-closed EINVAL above.
#ifndef CONFIG_THREAD_MAX_STACK_SIZE
#define CONFIG_THREAD_MAX_STACK_SIZE 0x10000ULL // 64 KiB
#endif

/// Maximum number of live IoMmuDmaCap objects (v0.4.2, issue #4).  Enforced
/// by a TU-local live counter in cap/iommu.cpp.
#ifndef CONFIG_CAP_MAX_IOMMU
#define CONFIG_CAP_MAX_IOMMU 16
#endif

/// Maximum number of concurrent IOMMU DMA protection domains (v0.4.2, issue
/// #4).  The domain table is a static bounded array — no dynamic allocation
/// on real-time paths.  Each domain owns one PMM page-table root page.
#ifndef CONFIG_IOMMU_MAX_DOMAINS
#define CONFIG_IOMMU_MAX_DOMAINS 8
#endif

/// Maximum number of outstanding DMA mappings per IOMMU domain (v0.4.2,
/// issue #4).  Bounded per-domain record table; exhausting it fails closed.
#ifndef CONFIG_IOMMU_MAX_MAPPINGS
#define CONFIG_IOMMU_MAX_MAPPINGS 128 // F9/Q7: 128 per domain (was 32; +18 KiB .bss)
#endif

/// Maximum number of PCI buses with a static IOMMU context table (v0.4.2,
/// issue #4).  Each bus table is a fixed .bss allocation (256 x 16-byte
/// context entries) — no dynamic allocation on real-time paths.
#ifndef CONFIG_IOMMU_MAX_BUSES
#define CONFIG_IOMMU_MAX_BUSES 8
#endif

/// Default VT-d MMIO register base (v0.4.2, issue #9).  QEMU's intel-iommu
/// device places the remapping unit at 0xFED90000; real hardware DMAR
/// DRHD discovery overrides this when the ACPI table is present.  Page-
/// aligned; the 4 KiB MMIO page is mapped once by probe_hardware().
#ifndef CONFIG_IOMMU_MMIO_BASE
#define CONFIG_IOMMU_MMIO_BASE 0xFED90000ULL
#endif

/// Maximum number of kernel-owned devices given a T=0 passthrough context
/// entry during live enablement (v0.4.2, issue #9).  Kernel DMA (AHCI/virtio
/// buffers) is NOT routed through a translation domain in this issue — the
/// passthrough pre-pass guarantees TE=1 never blocks kernel DMA.  Static
/// bounded array, no dynamic allocation on real-time paths.
#ifndef CONFIG_IOMMU_MAX_KERNEL_DEVICES
#define CONFIG_IOMMU_MAX_KERNEL_DEVICES 16
#endif

// ---------------------------------------------------------------------------
// Priority Inheritance Protocol Configuration
// ---------------------------------------------------------------------------
/// Enable Priority Inheritance Protocol for Mutex.
/// When set, a lower-priority task holding a mutex inherits the priority of
/// a higher-priority task waiting on the same mutex. Prevents priority
/// inversion. Set to 0 for soft-RT builds (no PI overhead). Default: 1
/// (enabled).
#ifndef CONFIG_MUTEX_PIP
#define CONFIG_MUTEX_PIP 1
#endif

/// Enable Priority Inheritance Protocol for Semaphore.
/// When set, if a higher-priority task is blocked waiting on a semaphore and
/// a lower-priority task currently holds/controls it, the lower-priority task
/// inherits the higher priority. Set to 0 for soft-RT builds.
/// Default: 1 (enabled).
#ifndef CONFIG_SEMAPHORE_PIP
#define CONFIG_SEMAPHORE_PIP 1
#endif

/// Enable Priority Inheritance Protocol for Queue (sync::Queue).
/// Boosts the receiver when a high-priority sender is blocked on a full queue,
/// and boosts the sender when a high-priority receiver is blocked on an empty
/// queue. Set to 0 for soft-RT builds. Default: 1 (enabled).
#ifndef CONFIG_QUEUE_PIP
#define CONFIG_QUEUE_PIP 1
#endif

/// Maximum allowed cycles with interrupts disabled (preempt-off region).
/// Used by CONFIG_ASSERT in debug builds to catch overly long critical
/// sections that would increase interrupt latency beyond the hard-RT
/// bound. Measured via rdtsc around arch::cli()/arch::sti() pairs.
/// Set to 0 to disable the assertion. Default: 0 (disabled).
#ifndef CONFIG_PREEMPTION_LATENCY_MAX_CYCLES
#define CONFIG_PREEMPTION_LATENCY_MAX_CYCLES 0
#endif

/// Base virtual address of the kernel-stack window (guard page capable).
#ifndef CONFIG_KSTACK_WINDOW_BASE
#define CONFIG_KSTACK_WINDOW_BASE 0xFFFF900000000000ULL
#endif

/// Total VA space reserved for kernel stacks.
#ifndef CONFIG_KSTACK_WINDOW_SIZE
#define CONFIG_KSTACK_WINDOW_SIZE 0x1000000ULL // 16 MiB
#endif

/// Base virtual address of the per-kernel-task private-data window
/// (v0.4.0 MP-1.5).  Tests map one private page here in a task's PML4 and
/// prove cross-task isolation.  The PML4 index must NOT be present in the
/// boot kernel PML4 (kernel_init asserts this).
#ifndef CONFIG_KERNEL_PRIV_DATA_BASE
#define CONFIG_KERNEL_PRIV_DATA_BASE 0xFFFFA00000000000ULL
#endif
#if defined(CONFIG_ARCH_RISCV64)
// Issue #540: the x86-shaped base is non-canonical on Sv39 (bit38=0 with
// top bits set, so no mapping can ever make it accessible) and its Sv39
// root slot is L0[0] (the shared low-half identity block). Sv39-canonical
// equivalent in the same root slot 320 the boot overlap check pins, so
// cross-arch slot numbering stays uniform.
#undef CONFIG_KERNEL_PRIV_DATA_BASE
#define CONFIG_KERNEL_PRIV_DATA_BASE 0xFFFFFFD000000000ULL
#endif

/// Kernel stack sizes per priority tier (bytes).  Indexed by priority.
#ifndef CONFIG_STACK_SIZE_TABLE
#define CONFIG_STACK_SIZE_TABLE                                                \
    {65536, 16384, 65536, 65536, 65536, 65536, 65536, 65536}
#endif

// Instrumented (coverage) builds call the profiling hook on every function
// entry, which deepens every frame.  The 16 KiB tier-1 stack overflows on the
// deepest task paths (issue #122), so all tiers are doubled here.  Guarded so
// production builds keep the audited sizes.
#ifdef CONFIG_COVERAGE
#undef CONFIG_STACK_SIZE
#define CONFIG_STACK_SIZE 131072
#undef CONFIG_STACK_SIZE_TABLE
#define CONFIG_STACK_SIZE_TABLE                                                \
    {131072, 65536, 131072, 131072, 131072, 131072, 131072, 131072}
// The kstack VA window is intentionally left at its default: alloc_kslot()
// can only map 8 page tables (~16 MiB), so raising it would silently break
// the fail-closed behaviour instead of helping.  16 MiB still allows ~124
// concurrent 128 KiB stacks — far above CONFIG_MAX_TASKS.
#endif

/// Maximum number of zombies in the zombie list before the on_tick watchdog
/// force-flushes.  0 disables the watchdog (idle-only cleanup).
/// Default: 32.
#ifndef CONFIG_ZOMBIE_STARVATION_LIMIT
#define CONFIG_ZOMBIE_STARVATION_LIMIT 32
#endif

/// Enable IRQ latency histogram (64 buckets, 0-100 μs).
/// Records latency at ISR entry via rdtsc. When enabled, the histogram is
/// populated on every IRQ and can be dumped via kernel shell or API.
/// Set to 0 to disable (zero overhead). Default: 0 (disabled for stability).
#ifndef CONFIG_IRQ_LATENCY_HISTOGRAM
#define CONFIG_IRQ_LATENCY_HISTOGRAM 1
#endif

/// Maximum allowed IRQ latency in nanoseconds (debug assert).
/// When > 0 and CONFIG_IRQ_LATENCY_HISTOGRAM is enabled, the interrupt
/// handler panics if any single IRQ exceeds this threshold. Set to 0 to
/// disable.
#ifndef CONFIG_IRQ_LATENCY_MAX_NS
#define CONFIG_IRQ_LATENCY_MAX_NS 0
#endif

/// Use the local APIC timer instead of the PIT for system ticks.
/// When enabled, replaces the PIT (IRQ0) with the APIC timer in TSC-deadline
/// or periodic mode.  Requires APIC support on the CPU (CPUID.01H:EDX[9]).
/// Default: 1 (enabled) on x86_64.
#ifndef CONFIG_USE_APIC_TIMER
#define CONFIG_USE_APIC_TIMER 1
#endif

/// Enable threaded interrupt handling (CONFIG_THREADED_IRQS).
/// When non-zero, nominated IRQ vectors run their handler in a dedicated kernel
/// task (IrqThread) instead of raw ISR context.  The ISR does minimal work
/// (ack + data capture + Notify), while the handler runs at task priority.
/// Default: 0 (all IRQs handled in ISR context).
#ifndef CONFIG_THREADED_IRQS
#define CONFIG_THREADED_IRQS 1
#endif

/// Maximum number of simultaneous threaded IRQ handler tasks.
#ifndef CONFIG_MAX_THREADED_IRQS
#define CONFIG_MAX_THREADED_IRQS 16
#endif

// ---------------------------------------------------------------------------
// Hook Configuration Points
// ---------------------------------------------------------------------------
/// If non-zero, declares weak symbol idle_hook() called each idle iteration.
#ifndef CONFIG_IDLE_HOOK
#define CONFIG_IDLE_HOOK 0
#endif

/// If non-zero, declares weak symbol tick_hook(uint64_t ticks) called on tick.
#ifndef CONFIG_TICK_HOOK
#define CONFIG_TICK_HOOK 0
#endif

/// If non-zero, declares weak symbol stack_overflow_hook(TaskControlBlock&,
/// FirstChanceFrame) returning bool (issue #308). v0.4.0 MP-6.2: enabled —
/// the hook is invoked on a kernel-stack guard-page #PF before the raw-dump
/// + halt (belt-and-braces; tests override it strongly).
#ifndef CONFIG_STACK_OVERFLOW_HOOK
#define CONFIG_STACK_OVERFLOW_HOOK 1
#endif

/// If non-zero, the kernel verifies per-task software sentinel canaries
/// (v0.4.0 MP-3) on syscall entry (user segments) and on context switch
/// (kernel-stack canary).  Mismatch → controlled panic (or test latch).
#ifndef CONFIG_CANARY_GUARD
#define CONFIG_CANARY_GUARD 1
#endif

/// Issue #92 canary relocation: cadence (in ticks) at which the scheduler
/// samples the current user task's segment canaries on the timer tick.  A
/// power of two so the cadence check is a cheap mask.  MUST be > 1 so the
/// per-tick overhead stays bounded; FAST-only user tasks that never hit a
/// FULL syscall are still corruption-checked at this interval AND on every
/// context switch (canary_check_in_scheduler_hooks).
#ifndef CONFIG_CANARY_SAMPLE_TICKS
#define CONFIG_CANARY_SAMPLE_TICKS 64
#endif

/// v0.4.0 MP-4: SMEP (supervisor-mode execution prevention) — CR4 bit 20.
/// On x86_64 the boot path sets it when CPUID leaf 7 EBX[7] is supported.
#ifndef CONFIG_SMEP
#if defined(CONFIG_ARCH_X86_64)
#define CONFIG_SMEP 1
#else
#define CONFIG_SMEP 0
#endif
#endif

/// v0.4.0 MP-4: SMAP (supervisor-mode access prevention) — CR4 bit 21.
/// On x86_64 the boot path sets it when CPUID leaf 7 EBX[20] is supported.
/// Every kernel->user deref is stac/clac-wrapped (checked_ptr.hpp + syscall
/// handlers) so enabling this is safe.  The stac/clac emission itself is
/// gated on the same CPUID capability via arch::g_smap_supported (issue
/// #606): a CPU without SMAP runs the copy paths unlocked rather than
/// faulting (#UD), while CR4.SMAP stays off.
#ifndef CONFIG_SMAP
#if defined(CONFIG_ARCH_X86_64)
#define CONFIG_SMAP 1
#else
#define CONFIG_SMAP 0
#endif
#endif

/// v0.4.6 issue #156: PCID (process-context identifiers) — CR4 bit 17.
/// On x86_64 the boot path sets it when CPUID leaf 1 ECX[17] is supported;
/// CR3 publishes then carry the TCB's PCID in the low 12 bits so switches
/// retain TLB entries.  Unsupported CPUs keep raw-phys publish (full flush).
#ifndef CONFIG_PCID
#if defined(CONFIG_ARCH_X86_64)
#define CONFIG_PCID 1
#else
#define CONFIG_PCID 0
#endif
#endif
/// Maximum PCID value lives as arch::PCID_MAX (4095, 12-bit field with 0
/// reserved) next to the allocator — no duplicate macro here by design
/// (a second constant invites off-by-one drift).

/// v0.4.2 MP-4.4: PAN (privileged access never) — SCTLR_EL1 bit 23 (aarch64).
/// Enabled at boot when ID_AA64MMFR1_EL1.PAN[23:20] != 0 (see
/// arch::pan_init()); PSTATE.PAN is toggled via the S3_0_C4_C2_4 sysreg for
/// stac/clac (mirror of x86_64 SMAP).  Runtime-gated by arch::g_pan_supported.
#ifndef CONFIG_PAN
#if defined(CONFIG_ARCH_AARCH64)
#define CONFIG_PAN 1
#else
#define CONFIG_PAN 0
#endif
#endif

/// If non-zero, declares weak symbol oom_hook(size_t requested_size).
#ifndef CONFIG_OOM_HOOK
#define CONFIG_OOM_HOOK 0
#endif

/// OOM reaction policy when PMM::alloc_page() cannot satisfy a request.
/// 0 = LOG_ONLY — log warning and return 0 (caller must check).
/// 1 = PANIC — panic with diagnostic (debug builds only; test-only
///     escape hatch via CONFIG_OOM_HOOK disables this).
/// Default: 0 (compatible with existing tests).
#ifndef CONFIG_OOM_POLICY
#define CONFIG_OOM_POLICY 0
#endif

/// When non-zero, disables PMM::alloc_page() and alloc_contiguous() after
/// kernel::init() completes (PMM::mark_init_done()).  All memory must be
/// pre-allocated at boot from static pools — any post-init allocation
/// triggers an assertion failure.  Default: 0 (dynamic allocation allowed).
#ifndef CONFIG_STATIC_POOLS_ONLY
#define CONFIG_STATIC_POOLS_ONLY 0
#endif

/// Per-task memory budget enforcement.
/// When non-zero, TaskControlBlock::create() deducts stack pages from a
/// global system budget; alloc_page() checks the calling task's budget.
/// Default: 1 (budget enforcement on — issue #20; sized at boot from the
/// drainable PMM window capacity (INV-PMM-1, issue #649) via
/// Scheduler::init_memory_budget; per-task 0 == unlimited).
#ifndef CONFIG_MEMORY_BUDGET
#define CONFIG_MEMORY_BUDGET 1
#endif

/// If non-zero, declares weak symbol init_hook() after daemon init complete.
#ifndef CONFIG_INIT_HOOK
#define CONFIG_INIT_HOOK 0
#endif

/// If non-zero, declares weak symbol sporadic_server_deadline_handler(...).
#ifndef CONFIG_SPORADIC_SERVER_DEADLINE_HOOK
#define CONFIG_SPORADIC_SERVER_DEADLINE_HOOK 1
#endif

/// Enable deadline miss detection in on_tick(). Default: 1 (enabled).
#ifndef CONFIG_DEADLINE_MISS_DETECTION
#define CONFIG_DEADLINE_MISS_DETECTION 1
#endif

/// Enable WCET overrun detection in on_tick(). Default: 1 (enabled).
/// When enabled, tasks with wcet_ticks > 0 are monitored for execution-
/// time overrun (executed_ticks > wcet_ticks).
#ifndef CONFIG_WCET_OVERRUN_DETECTION
#define CONFIG_WCET_OVERRUN_DETECTION 1
#endif

/// When set, SporadicServer budget exhaustion (consume()->budget→0) also
/// sets task->deadline_missed = true, mapping exhaustion to a deadline miss.
#ifndef CONFIG_SPORADIC_SERVER_EXHAUSTION_IS_DEADLINE
#define CONFIG_SPORADIC_SERVER_EXHAUSTION_IS_DEADLINE 0
#endif

/// Deadline-monotonic priority band for assign_deadline_priority()
/// (issue #19).  DM maps shorter relative deadlines to higher priorities
/// within [MIN, MAX]; 0-1 stay idle/background-adjacent, 121-127 stay
/// reserved for system tasks (deadline monitor runs at 127).
#ifndef CONFIG_DM_PRIO_MIN
#define CONFIG_DM_PRIO_MIN 2
#endif
#ifndef CONFIG_DM_PRIO_MAX
#define CONFIG_DM_PRIO_MAX 120
#endif

/// Decouple deadline scanning from the timer ISR via a dedicated watchdog task.
/// When >0, scheduler spawns [deadline-mon] at priority 127 during init().
/// The monitor waits on an atomic flag (lock-free handoff) and calls
/// scan_deadlines() in task context where full scheduler_lock_ and inline
/// KILL cleanup are safe.  When 0, inline scanning in on_tick() is used.
/// Default: 0 (inline).
#ifndef CONFIG_DEADLINE_MONITOR_TASK
#define CONFIG_DEADLINE_MONITOR_TASK 1
#endif

/// Default action on deadline miss (used by default handler):
///   0 = LOG_ONLY, 1 = PANIC, 2 = DEMOTE (priority /= 2), 3 = KILL (deferred
///       cleanup via remove_task + cleanup + free), 4 = NOTIFY_MONITOR (send
///       SIGUSR1 to CONFIG_DEADLINE_MONITOR_PID)
#ifndef CONFIG_DEADLINE_ACTION
#define CONFIG_DEADLINE_ACTION 0
#endif

/// Default action on per-task watchdog expiry (issue #41): mirrors the
/// CONFIG_DEADLINE_ACTION 0..4 contract (LOG_ONLY/PANIC/DEMOTE/KILL/
/// NOTIFY_MONITOR, KILL via defer_kill). Default 3 (KILL, fail-closed).
#ifndef CONFIG_WATCHDOG_ACTION
#define CONFIG_WATCHDOG_ACTION 3
#endif

/// M2 lock contract (issues #545/#546). Bounded spin-then-park knobs.
/// CONFIG_LOCK_SPIN_ROUNDS: pause-spin iterations before parking (0 =
/// park immediately after a failed try; watch the Q3 direct-switch
/// window — spinning holds no lock, parking deschedules).
/// Default: 1024.
#ifndef CONFIG_LOCK_SPIN_ROUNDS
#define CONFIG_LOCK_SPIN_ROUNDS 1024
#endif

/// Issue #546-B: pause-spin iterations per bounded round inside
/// SpinLock::lock() before exactly one spin_contended_hook decision.
/// Default: 1024 (range 64..65536).
#ifndef CONFIG_LOCK_CONTEND_ROUNDS
#define CONFIG_LOCK_CONTEND_ROUNDS 1024
#endif

/// Issue #546-B: exhaustion-path holder probe (0 = compiled out).
/// Default: 1.
#ifndef CONFIG_LOCK_HOLDER_PROBE
#define CONFIG_LOCK_HOLDER_PROBE 1
#endif

/// Ticks to sleep per park attempt before re-checking the lock.
/// Default: 2 (bounded added latency per attempt, ≤ MAX_ATTEMPTS).
#ifndef CONFIG_LOCK_PARK_TICKS
#define CONFIG_LOCK_PARK_TICKS 2
#endif

/// Master switch for timed park (1 = park when INV-L1 allows, 0 = pure
/// spin status quo ante).  Kill-switch for bisecting park regressions.
#ifndef CONFIG_LOCK_PARK_ENABLE
#define CONFIG_LOCK_PARK_ENABLE 1
#endif

/// F1 (#545 wedge hunt, INV-4a): park a BLOCKED caller inside
/// Scheduler::reschedule() until it is dispatched (woken) instead of
/// returning to it while it is still BLOCKED-and-not-queued.  A caller
/// that keeps executing while marked BLOCKED strands any lock it takes:
/// the tick-tail direct switch has no INV-C1 check and nobody will
/// reschedule it back.  0 restores the status-quo-ante arm-only return
/// (callers keep the pre-F1 zombie window).  Kill-switch for bisecting
/// reschedule-park regressions.  Default: 1.
#ifndef CONFIG_RESCHED_PARK_ON_BLOCKED
#define CONFIG_RESCHED_PARK_ON_BLOCKED 1
#endif

/// Maximum park attempts per acquire before falling back to pure spin
/// (never blocks forever on a dead holder — the holder may be gone).
/// Default: 32 (issue #637: 8 x 2-tick windows = 16 ticks left ~6-tick
/// slack over a 10-tick holder hold, which KVM timing variance flips;
/// 32 x 2 = 64 ticks worst-case park latency per acquire).
#ifndef CONFIG_LOCK_PARK_MAX_ATTEMPTS
#define CONFIG_LOCK_PARK_MAX_ATTEMPTS 32
#endif

/// Wedge hunt (#545): re-arm budget for the exhausted fallback.  After
/// MAX_ATTEMPTS parks fail, the guard re-arms the park (timer kept alive,
/// entry IRQ state restored per window) instead of spinning with IF=0 —
/// an unbounded IF=0 spin starves the tick that would dispatch a live
/// holder (self-completing wedge).  One loud line per site when the
/// budget is spent, then re-arming continues.  Default: 64 (~128 ms at
/// 2-tick parks) before the line.
#ifndef CONFIG_LOCK_PARK_REARM_BUDGET
#define CONFIG_LOCK_PARK_REARM_BUDGET 64
#endif

/// Wake/dispatch tail hunt (#647, Q1): DEBUG-only opt-in park/sleep
/// diagnostic stores (one [PARK-DIAG] line at exhaustion, TU-local
/// counters only). Default OFF everywhere — enable explicitly with
/// -DCONFIG_PARK_DIAG=1 (a separate builddir keeps the observer-effect
/// control source-identical). Cost when on: ~8 word stores per park
/// attempt, ~3 per sleep arm/fire; no hot-path logging, no control-flow
/// change. Forced off outside CONFIG_DEBUG (fail-closed: diagnostics
/// must never ship in release kernels).
#ifndef CONFIG_PARK_DIAG
#define CONFIG_PARK_DIAG 0
#endif
#if CONFIG_PARK_DIAG && !defined(CONFIG_DEBUG)
#error "CONFIG_PARK_DIAG requires CONFIG_DEBUG (diagnostic-only instrument)"
#endif

/// M2 follow-up (#545 FIRE): bounded iterations for the denied/exhausted
/// pure-spin fallback.  The spin stays loud (tick_watchdog checkpoint every
/// 256) and diagnosed (one ERROR on first escape); it never spins silently
/// forever.  Default: 65536.
#ifndef CONFIG_LOCK_DENIED_SPIN_ROUNDS
#define CONFIG_LOCK_DENIED_SPIN_ROUNDS 65536
#endif

/// M2 follow-up (#545 FIRE, INV-L4): allow the timed park when the live
/// IrqGuard depth is owned by a *foreign* context (depth > 0 but the owner
/// token is neither the calling task nor the ISR sentinel).  The syscall
/// trap path holds no IrqGuard, so any depth seen there is foreign/leaked
/// and parking is safe.  0 restores the status-quo-ante deny.  Default: 1.
#ifndef CONFIG_LOCK_PARK_FOREIGN_OWNER_ALLOW
#define CONFIG_LOCK_PARK_FOREIGN_OWNER_ALLOW 1
#endif

/// M2 follow-up (#545 FIRE): last-resort sti window inside the denied
/// fallback.  A bare sti widens someone else's live IrqGuard scope (S1),
/// so this stays 0 (diagnose-only loud spin) unless Phase-1 evidence
/// demonstrates a genuine own-guard denial shape.  Default: 0.
#ifndef CONFIG_LOCK_DENIED_SPIN_STI_ALLOW
#define CONFIG_LOCK_DENIED_SPIN_STI_ALLOW 0
#endif

/// M2 follow-up (#545 SILENT): drop orphaned IrqGuard depth whose owner
/// task is dead (TERMINATED/REAPED/gone) at switch time.  A live owner's
/// suspended scope is never cleared (its dtor still owns the count).
/// Default: 1.
#ifndef CONFIG_LOCK_PARK_SELFHEAL
#define CONFIG_LOCK_PARK_SELFHEAL 1
#endif

/// M2 follow-up (#545 SILENT): level-triggered IPC wake sweep (recv
/// channel only — BLOCKED recv-waiter with non-empty own inbox). Sender
/// and reply channels are deliberately excluded (see sweep comment for
/// the convicted reasons).  Default: 1.
#ifndef CONFIG_IPC_WAKE_SWEEP_ENABLE
#define CONFIG_IPC_WAKE_SWEEP_ENABLE 1
#endif

/// reschedule()-entry lock-hygiene assertion (issue #546 §6.2 item 2):
/// no order-table spinlock may be held at reschedule() or a BLOCKED
/// transition (scheduler_lock_ itself is covered by its own T2b depth
/// ENSUREs). 0 = check compiled out; 1 = dmesg + warn on violation
/// (default, DEBUG only); 2 = panic.  Release builds: no-op (the park
/// predicate gates on depth counters instead — see
/// irq_guard_depth_own/scheduler_lock_depth_own).
#ifndef CONFIG_IRQ_CONTRACT_ASSERT
#define CONFIG_IRQ_CONTRACT_ASSERT 1
#endif

/// TSC-domain tick watchdog (issue #546 §6.2 item 6): fires when raw TSC
/// advances past grace while the tick count is frozen (stalled tick with
/// the CPU out of idle). 1 = enabled (default). 0 = compiled out.
#ifndef CONFIG_TICK_WATCHDOG_ENABLE
#define CONFIG_TICK_WATCHDOG_ENABLE 1
#endif

/// Grace period for the tick watchdog, in ticks (converted with
/// raw_counter_freq_hz at init; disabled when either frequency is 0).
/// Default: 500.
#ifndef CONFIG_TICK_WATCHDOG_GRACE_TICKS
#define CONFIG_TICK_WATCHDOG_GRACE_TICKS 500
#endif

/// Tick-watchdog fire action: 0 = dmesg ERROR + serial evidence + one-shot
/// latch (default; Q4-A fail-safe hook, never panic here). 1 = reserved.
/// 2 = panic (Q12-A reboot hook; M2 forbids wiring it — policy lands M3+).
#ifndef CONFIG_TICK_WATCHDOG_ACTION
#define CONFIG_TICK_WATCHDOG_ACTION 0
#endif

/// Liveness escalation action (issue #546-D): 0 = compiled out (no
/// counters, no lines), 1 = count + one dmesg WARN per task per boot, wait
/// continues unchanged (shipped default, both builds), 2 = certification
/// builds only: count + deferred halt, one fire, never re-entered.
/// Default: 1.
#ifndef CONFIG_LIVENESS_ACTION
#define CONFIG_LIVENESS_ACTION 1
#endif

/// Boot-time admission self-test (issue #24): read-only probes of the
/// frozen LUB/WCET/budget gate math + miss-action range check, run once
/// after Scheduler::init (zero alloc, zero table mutation, one success
/// line).  Default: 1 (on).
#ifndef CONFIG_ADMISSION_SELFTEST
#define CONFIG_ADMISSION_SELFTEST 1
#endif

/// PID of the monitor task to notify when CONFIG_DEADLINE_ACTION == 4.
/// Set to 0 to disable notification delivery at compile time.
#ifndef CONFIG_DEADLINE_MONITOR_PID
#define CONFIG_DEADLINE_MONITOR_PID 0
#endif

/// Deterministic boot budget (issue #45): wall-clock milliseconds from
/// kernel entry to the first RT task activation gate in kernel_init
/// (before reboot_from_table()). CONFIG-only by owner decision (no
/// cmdline override). Default 30000 ms: measured QEMU-TCG boots land in
/// the low seconds; 30 s keeps >=3x headroom per the relative-timing
/// rule. 0 disables the gate (diagnostic only, never deny-all).
#ifndef CONFIG_BOOT_BUDGET_MS
#define CONFIG_BOOT_BUDGET_MS 30000
#endif

// ---------------------------------------------------------------------------
// Custom Assertion Macro
// ---------------------------------------------------------------------------
/// Overridable assertion macro. Default calls panic on failure.
#ifndef CONFIG_ASSERT
extern "C" void panic(const char *msg);
#define CONFIG_ASSERT(expr)                                                    \
    do {                                                                       \
        if (!(expr)) {                                                         \
            panic("CONFIG_ASSERT: " #expr " at " __FILE__);                    \
        }                                                                      \
    } while (0)
#endif

// ---------------------------------------------------------------------------
// User-Fault Verbosity (issue #270)
// ---------------------------------------------------------------------------
/// ISSUE-270-USER-FAULT-VERBOSE: when defined, a faulting user task dumps
/// registers/CR2/stack-trace on the console (kernel.cpp deliver path +
/// EL0 pre-signal warn). Undefined (default): console shows only the
/// one-line fault summary (report_user_task_end, dmesg 0xDC02); full
/// detail stays reachable via the remote debug stub (StopEvent +
/// read_regs/read_mem). Re-enable by defining; remove permanently by
/// deleting the marked blocks in kernel.cpp.
// #define CONFIG_USER_FAULT_VERBOSE 1

// ---------------------------------------------------------------------------
// Idle-Task Safety Monitors (issues #43/#282)
// ---------------------------------------------------------------------------
/// Master switch for the idle-monitor slice (spec docs/specs/idle_monitor.md
/// M1-M6). 1 on DEBUG (qualified incrementally), 0 on release until the
/// P1a+P2 sub-issue (#282) qualifies it.
#ifndef CONFIG_IDLE_MONITOR_ENABLED
#if defined(CONFIG_DEBUG)
#define CONFIG_IDLE_MONITOR_ENABLED 1
#else
#define CONFIG_IDLE_MONITOR_ENABLED 0
#endif
#endif

/// Per-metric kill-switches (0/1).
#ifndef CONFIG_IDLE_MONITOR_STACK_CHECK
#define CONFIG_IDLE_MONITOR_STACK_CHECK 1
#endif
#ifndef CONFIG_IDLE_MONITOR_UTIL
#define CONFIG_IDLE_MONITOR_UTIL 1
#endif
#ifndef CONFIG_IDLE_MONITOR_STALL
#define CONFIG_IDLE_MONITOR_STALL 1
#endif

/// TCBs scanned per idle pass (M2 chunk budget, crc_process_chunk style).
#ifndef CONFIG_IDLE_MONITOR_CHUNK
#define CONFIG_IDLE_MONITOR_CHUNK 4
#endif

/// Stall threshold in ticks (P6-thin #285 compares now - last_progress_tick).
#ifndef CONFIG_IDLE_MONITOR_STALL_THRESHOLD_TICKS
#define CONFIG_IDLE_MONITOR_STALL_THRESHOLD_TICKS 5000
#endif

/// March C- ALU test period in ms (P3-reserved, inert until P3 lands).
#ifndef CONFIG_IDLE_MONITOR_ALU_TEST_PERIOD_MS
#define CONFIG_IDLE_MONITOR_ALU_TEST_PERIOD_MS 1000
#endif

/// Per-metric kill-switch for the P5a memory heuristic (issues #43/#284).
#ifndef CONFIG_IDLE_MONITOR_MEM
#define CONFIG_IDLE_MONITOR_MEM 1
#endif

/// Consecutive suspicious passes before one leak report (issues #43/#284).
#ifndef CONFIG_IDLE_MONITOR_MEM_PASSES
#define CONFIG_IDLE_MONITOR_MEM_PASSES 3
#endif

/// Minimum outstanding-op growth over the previous pass to count as
/// suspicious (issues #43/#284).
#ifndef CONFIG_IDLE_MONITOR_MEM_MIN_OPS
#define CONFIG_IDLE_MONITOR_MEM_MIN_OPS 1
#endif

// ---------------------------------------------------------------------------
// Compile-time guards (issue #407 item 5, TACT-style)
// ---------------------------------------------------------------------------
// Preprocessor-only range checks (#if/#error, no static_assert): this header
// must stay usable from any preprocessor context. This block runs after all
// defines and the CONFIG_COVERAGE override above, so guards see final values.
// Scope: knobs with no tools/check-config.py rule and no use-site assert.
// Deliberate exclusions are listed at the end of this block.

// --- Scheduling tunables (no validator rule) ---
#if CONFIG_SPORADIC_SERVER_BUDGET_GRANULARITY < 1
#error "CONFIG_SPORADIC_SERVER_BUDGET_GRANULARITY must be >= 1 (default 1)"
#endif
#if CONFIG_IRQ_STORM_LIMIT < 1
#error "CONFIG_IRQ_STORM_LIMIT must be >= 1 (default 256)"
#endif

// --- Memory layout (no validator rule) ---
#if CONFIG_PAGE_TABLE_POOL_SIZE < 1
#error "CONFIG_PAGE_TABLE_POOL_SIZE must be >= 1 (default 4096)"
#endif

// --- Mem-mgr bootstrap M4 / WP2 Stage A (no validator rule) ---
#if CONFIG_MEM_MGR_BOOTSTRAP != 0 && CONFIG_MEM_MGR_BOOTSTRAP != 1
#error "CONFIG_MEM_MGR_BOOTSTRAP must be 0 or 1 (default 0)"
#endif
#if CONFIG_MEM_MGR_SRV != 0 && CONFIG_MEM_MGR_SRV != 1
#error "CONFIG_MEM_MGR_SRV must be 0 or 1 (default 0)"
#endif
#if CONFIG_MEM_MGR_SRV != 0 && CONFIG_MEM_MGR_BOOTSTRAP == 0
#error "CONFIG_MEM_MGR_SRV=1 requires CONFIG_MEM_MGR_BOOTSTRAP=1"
#endif
#if CONFIG_MEM_MGR_MAX_CLIENTS < 1
#error "CONFIG_MEM_MGR_MAX_CLIENTS must be >= 1 (default 16)"
#endif
#if CONFIG_MEM_MGR_MAX_CLIENT_CNODES < 1 || CONFIG_MEM_MGR_MAX_CLIENT_CNODES > 16 || \
    CONFIG_MEM_MGR_MAX_CLIENT_CNODES + 3 + 32 + CONFIG_MEM_MGR_MAX_HOLES + \
        CONFIG_MEM_MGR_RETURN_SLOTS + 1 + 1 + 3 > CONFIG_CSLOT_COUNT
#error "CONFIG_MEM_MGR_MAX_CLIENT_CNODES must fit mem-mgr §6.1 symbolic 64-slot identity"
#endif
#if CONFIG_MEM_MGR_MAX_RUNS < 1 || CONFIG_MEM_MGR_MAX_RUNS > 32
#error "CONFIG_MEM_MGR_MAX_RUNS must be in [1,32]; mem-mgr §6.1 run cap"
#endif
#if CONFIG_MEM_MGR_MAX_RUNS > CONFIG_CAP_MAX_UNTYPED
#error "CONFIG_MEM_MGR_MAX_RUNS must be <= CONFIG_CAP_MAX_UNTYPED"
#endif
#if CONFIG_MEM_MGR_MAX_REGIONS < 1 || CONFIG_MEM_MGR_MAX_GRANTS < 1
#error "CONFIG_MEM_MGR_MAX_REGIONS/GRANTS must be >= 1 (defaults 48/64)"
#endif
#if CONFIG_MEM_MGR_MAX_HOLES < 1 || CONFIG_MEM_MGR_MAX_HOLES > 8 || \
    CONFIG_MEM_MGR_MAX_QUARANTINE < 1 || CONFIG_MEM_MGR_MAX_QUARANTINE > 8
#error "MAX_HOLES / MAX_QUARANTINE must be in [1,8] (defaults 4/4)"
#endif
#if CONFIG_MEM_MGR_RETURN_SLOTS < 1 || CONFIG_MEM_MGR_RETURN_SLOTS > 8 || \
    CONFIG_MEM_MGR_UNCLAIMED < 1 || CONFIG_MEM_MGR_UNCLAIMED > 8
#error "RETURN_SLOTS / UNCLAIMED must be in [1,8] (defaults 4/4)"
#endif
#if CONFIG_MEM_MGR_DONATION_RING < 1 || CONFIG_MEM_MGR_DONATION_RING > 8
#error "CONFIG_MEM_MGR_DONATION_RING must be in [1,8] (default 8, INV-811-10)"
#endif
#if CONFIG_MEM_MGR_APPS != 0 && CONFIG_MEM_MGR_APPS != 1
#error "CONFIG_MEM_MGR_APPS must be 0 or 1 (default 0)"
#elif CONFIG_MEM_MGR_APPS && !CONFIG_MEM_MGR_SRV
#error "CONFIG_MEM_MGR_APPS=1 requires CONFIG_MEM_MGR_SRV=1"
#endif
#if CONFIG_MEM_HANDOVER_MAX_RUNS < 1
#error "CONFIG_MEM_HANDOVER_MAX_RUNS must be >= 1 (default 64)"
#endif
#if CONFIG_MEM_HANDOVER_KERNEL_RESERVE_PAGES < 0
#error "CONFIG_MEM_HANDOVER_KERNEL_RESERVE_PAGES must be >= 0 (default 512)"
#endif
#if CONFIG_MEM_PRESSURE_THRESHOLD_PCT < 1 || CONFIG_MEM_PRESSURE_THRESHOLD_PCT > 100
#error "CONFIG_MEM_PRESSURE_THRESHOLD_PCT must be 1..100 (default 90)"
#endif

// --- Per-task objects (no validator rule) ---
#if CONFIG_MAX_PER_TASK_OBJECTS < 1
#error "CONFIG_MAX_PER_TASK_OBJECTS must be >= 1 (default 32)"
#endif
#if CONFIG_MAX_PER_TASK_OBJECTS_INFRA < CONFIG_MAX_PER_TASK_OBJECTS || \
    CONFIG_MAX_PER_TASK_OBJECTS_INFRA > 65535
#error "CONFIG_MAX_PER_TASK_OBJECTS_INFRA must be in [MAX_PER_TASK_OBJECTS, 65535]"
#endif

// --- Capabilities / CSpace (no validator rule) ---
// NOTE: a power of two is preferred for CONFIG_CSLOT_COUNT (slot index bits
// are carved from the handle) but cap_slot_bits() rounds up and every use is
// bounds-checked, so the preference stays documented-only. A hard error here
// would over-constrain; a non-fatal check-config.py warning is the follow-up.
#if CONFIG_CSLOT_COUNT < 1
#error "CONFIG_CSLOT_COUNT must be >= 1 (default 64)"
#endif
#if CONFIG_CAP_MAX_DEPTH < 1
#error "CONFIG_CAP_MAX_DEPTH must be >= 1 (default 8)"
#endif
#if CONFIG_CAP_MAX_UNTYPED < 1
#error "CONFIG_CAP_MAX_UNTYPED must be >= 1 (default 64)"
#endif
#if CONFIG_CAP_MAX_MMIO < 1
#error "CONFIG_CAP_MAX_MMIO must be >= 1 (default 16)"
#endif
#if CONFIG_CAP_MAX_IRQ < 1
#error "CONFIG_CAP_MAX_IRQ must be >= 1 (default 16)"
#endif
#if CONFIG_CAP_MAX_MSIX < 1
#error "CONFIG_CAP_MAX_MSIX must be >= 1 (default 8)"
#endif
#if CONFIG_CAP_MAX_WDOG < 1
#error "CONFIG_CAP_MAX_WDOG must be >= 1 (default 8)"
#endif
#if CONFIG_WATCHDOG_GRACE_TICKS < 0
#error "CONFIG_WATCHDOG_GRACE_TICKS must be >= 0 (default 500)"
#endif
#if CONFIG_TIMER_SRV != 1
#error "CONFIG_TIMER_SRV=0 is retired (#194 M6): timer-srv is the only time path"
#endif
#if CONFIG_TIMER_SRV_FAULT_INJECT != 0 && CONFIG_TIMER_SRV_FAULT_INJECT != 1
#error "CONFIG_TIMER_SRV_FAULT_INJECT must be 0 or 1 (default 0)"
#endif
#if CONFIG_TIMER_SRV_RTC_DEGRADE != 0 && CONFIG_TIMER_SRV_RTC_DEGRADE != 1
#error "CONFIG_TIMER_SRV_RTC_DEGRADE must be 0 or 1 (default 0)"
#endif
#if CONFIG_SYNC_SRV != 0 && CONFIG_SYNC_SRV != 1
#error "CONFIG_SYNC_SRV must be 0 or 1 (default 0)"
#endif
#if CONFIG_SYNC_SRV_MAX_GROUPS < CONFIG_MAX_TASKS
#error "CONFIG_SYNC_SRV_MAX_GROUPS must be >= CONFIG_MAX_TASKS (one group per owner)"
#endif
#if CONFIG_SYNC_SRV_RPC_TIMEOUT_TICKS < 1
#error "CONFIG_SYNC_SRV_RPC_TIMEOUT_TICKS must be >= 1 (default 5000, Q5 interim guard)"
#endif
#if CONFIG_SYNC_SRV_FAULT_INJECT != 0 && CONFIG_SYNC_SRV_FAULT_INJECT != 1
#error "CONFIG_SYNC_SRV_FAULT_INJECT must be 0 or 1 (default 0)"
#endif
#if CONFIG_SHM_MGR != 0 && CONFIG_SHM_MGR != 1
#error "CONFIG_SHM_MGR must be 0 or 1 (default 0)"
#endif
#if CONFIG_SHM_MGR_ENFORCE != 0 && CONFIG_SHM_MGR_ENFORCE != 1
#error "CONFIG_SHM_MGR_ENFORCE must be 0 or 1 (default 0)"
#endif
#if CONFIG_SHM_MGR_ENFORCE && !CONFIG_SHM_MGR
#error "CONFIG_SHM_MGR_ENFORCE requires CONFIG_SHM_MGR=1"
#endif
#if CONFIG_SHM_MGR_MAX_RINGS < 1 || \
    CONFIG_SHM_MGR_MAX_RINGS > CONFIG_CAP_MAX_FRAME_MAPS
#error "CONFIG_SHM_MGR_MAX_RINGS must be in [1, CONFIG_CAP_MAX_FRAME_MAPS]"
#endif
#if CONFIG_SHM_MGR_RPC_TIMEOUT_TICKS < 1
#error "CONFIG_SHM_MGR_RPC_TIMEOUT_TICKS must be >= 1 (default 5000, Q5 interim guard)"
#endif
#if CONFIG_SHM_MGR_FAULT_INJECT != 0 && CONFIG_SHM_MGR_FAULT_INJECT != 1
#error "CONFIG_SHM_MGR_FAULT_INJECT must be 0 or 1 (default 0)"
#endif
#if CONFIG_ENTROPY_SRV != 0 && CONFIG_ENTROPY_SRV != 1
#error "CONFIG_ENTROPY_SRV must be 0 or 1 (default 0)"
#endif
#if CONFIG_ENTROPY_SRV_ENFORCE != 0 && CONFIG_ENTROPY_SRV_ENFORCE != 1
#error "CONFIG_ENTROPY_SRV_ENFORCE must be 0 or 1 (default 0)"
#endif
#if CONFIG_ENTROPY_SRV_ENFORCE && !CONFIG_ENTROPY_SRV
#error "CONFIG_ENTROPY_SRV_ENFORCE requires CONFIG_ENTROPY_SRV=1"
#endif
#if CONFIG_ENTROPY_SRV_RPC_TIMEOUT_TICKS < 1
#error "CONFIG_ENTROPY_SRV_RPC_TIMEOUT_TICKS must be >= 1 (default 5000, Q5 interim guard)"
#endif
#if CONFIG_ENTROPY_SRV_MAX_OWNERS < CONFIG_MAX_TASKS
#error "CONFIG_ENTROPY_SRV_MAX_OWNERS must be >= CONFIG_MAX_TASKS"
#endif
#if CONFIG_ENTROPY_SRV_OWNER_BUDGET_BYTES < 32
#error "CONFIG_ENTROPY_SRV_OWNER_BUDGET_BYTES must be >= 32"
#endif
#if CONFIG_ENTROPY_SRV_FAULT_INJECT != 0 && CONFIG_ENTROPY_SRV_FAULT_INJECT != 1
#error "CONFIG_ENTROPY_SRV_FAULT_INJECT must be 0 or 1 (default 0)"
#endif
#if CONFIG_ENTROPY_SRV_FAULT_INJECT && !CONFIG_ENTROPY_SRV
#error "CONFIG_ENTROPY_SRV_FAULT_INJECT requires CONFIG_ENTROPY_SRV=1"
#endif
#if CONFIG_SCHED_POLICY_SRV != 0 && CONFIG_SCHED_POLICY_SRV != 1
#error "CONFIG_SCHED_POLICY_SRV must be 0 or 1 (default 0)"
#endif
#if CONFIG_SCHED_POLICY_SRV_ENFORCE != 0 && CONFIG_SCHED_POLICY_SRV_ENFORCE != 1
#error "CONFIG_SCHED_POLICY_SRV_ENFORCE must be 0 or 1 (default 0)"
#endif
#if CONFIG_SCHED_POLICY_SRV_ENFORCE && !CONFIG_SCHED_POLICY_SRV
#error "CONFIG_SCHED_POLICY_SRV_ENFORCE requires CONFIG_SCHED_POLICY_SRV=1"
#endif
#if CONFIG_SCHED_POLICY_SRV_RPC_TIMEOUT_TICKS < 1
#error "CONFIG_SCHED_POLICY_SRV_RPC_TIMEOUT_TICKS must be >= 1 (default 5000, Q5 interim guard)"
#endif
#if CONFIG_SCHED_POLICY_SRV_MAX_OWNERS < CONFIG_MAX_TASKS
#error "CONFIG_SCHED_POLICY_SRV_MAX_OWNERS must be >= CONFIG_MAX_TASKS"
#endif
#if CONFIG_SCHED_POLICY_SRV_OWNER_MOVE_BUDGET < 1 ||                              \
    CONFIG_SCHED_POLICY_SRV_OWNER_MOVE_BUDGET > 65535
#error "CONFIG_SCHED_POLICY_SRV_OWNER_MOVE_BUDGET must be in [1, 65535]"
#endif
#if CONFIG_SCHED_POLICY_SRV_MAX_CLASSES != 4
#error "CONFIG_SCHED_POLICY_SRV_MAX_CLASSES must be 4 (the wire enum is pinned)"
#endif
#if CONFIG_SCHED_POLICY_SRV_FAULT_INJECT != 0 &&                                  \
    CONFIG_SCHED_POLICY_SRV_FAULT_INJECT != 1
#error "CONFIG_SCHED_POLICY_SRV_FAULT_INJECT must be 0 or 1 (default 0)"
#endif
#if CONFIG_SCHED_POLICY_SRV_FAULT_INJECT && !CONFIG_SCHED_POLICY_SRV
#error "CONFIG_SCHED_POLICY_SRV_FAULT_INJECT requires CONFIG_SCHED_POLICY_SRV=1"
#endif
#if CONFIG_TIMER_SRV_MAX_TIMERS < 1
#error "CONFIG_TIMER_SRV_MAX_TIMERS must be >= 1 (default 50)"
#endif
#if CONFIG_TIMER_SRV_MAX_TIMERFDS < 1
#error "CONFIG_TIMER_SRV_MAX_TIMERFDS must be >= 1 (default 32)"
#endif
#if CONFIG_DRIVER_PD_SERIAL != 0 && CONFIG_DRIVER_PD_SERIAL != 1
#error "CONFIG_DRIVER_PD_SERIAL must be 0 or 1 (default 1)"
#endif
#if CONFIG_SERIAL_TX_SHM != 0 && CONFIG_SERIAL_TX_SHM != 1
#error "CONFIG_SERIAL_TX_SHM must be 0 or 1 (default 1)"
#endif
#if CONFIG_DRIVER_PD_KBD != 0 && CONFIG_DRIVER_PD_KBD != 1
#error "CONFIG_DRIVER_PD_KBD must be 0 or 1 (x86 default 1, off-x86 0)"
#endif
// #476: KBD PD ownership is x86_64-only (no PS/2-equivalent off-x86 hardware);
// off-x86 input uses the all-arch serial RX/input client path.  Fail closed
// at compile time rather than composing an empty KBD row off-x86.
#if CONFIG_DRIVER_PD_KBD != 0 && !defined(CONFIG_ARCH_X86_64)
#error "CONFIG_DRIVER_PD_KBD requires CONFIG_ARCH_X86_64 (#476)"
#endif
#if CONFIG_DRIVER_PD_RTC != 0 && CONFIG_DRIVER_PD_RTC != 1
#error "CONFIG_DRIVER_PD_RTC must be 0 or 1 (default 1)"
#endif
#if CONFIG_DRIVER_PD_FB != 0 && CONFIG_DRIVER_PD_FB != 1
#error "CONFIG_DRIVER_PD_FB must be 0 or 1 (default 1)"
#endif
#if CONFIG_DRIVER_PD_BLOCK != 0 && CONFIG_DRIVER_PD_BLOCK != 1
#error "CONFIG_DRIVER_PD_BLOCK must be 0 or 1 (default 0)"
#endif
#if CONFIG_DRIVER_PD_NET != 0 && CONFIG_DRIVER_PD_NET != 1
#error "CONFIG_DRIVER_PD_NET must be 0 or 1 (default 1)"
#endif
#if CONFIG_VFS_SRV != 0 && CONFIG_VFS_SRV != 1
#error "CONFIG_VFS_SRV must be 0 or 1 (default 1)"
#endif
#if CONFIG_BLOCK_SRV != 0 && CONFIG_BLOCK_SRV != 1
#error "CONFIG_BLOCK_SRV must be 0 or 1 (default 1)"
#endif
#ifndef CONFIG_BLOCK_SRV_AHCI_MSI
#define CONFIG_BLOCK_SRV_AHCI_MSI 0
#endif
#if CONFIG_BLOCK_SRV_AHCI_MSI != 0 && CONFIG_BLOCK_SRV_AHCI_MSI != 1
#error "CONFIG_BLOCK_SRV_AHCI_MSI must be 0 or 1 (default 0)"
#endif
#if CONFIG_LOG_SRV != 0 && CONFIG_LOG_SRV != 1
#error "CONFIG_LOG_SRV must be 0 or 1 (default 0)"
#endif
#if CONFIG_CAP_BROKER != 0 && CONFIG_CAP_BROKER != 1
#error "CONFIG_CAP_BROKER must be 0 or 1 (default 0)"
#endif
#if CONFIG_WDOG_MON != 0 && CONFIG_WDOG_MON != 1
#error "CONFIG_WDOG_MON must be 0 or 1 (default 0)"
#endif
/// Bounded proc-mgr RPC timeout in ticks (issue #564, INV-PROC-2).
/// Caps one proc-mgr Call round-trip; expiry fails closed with a typed
/// error (never an unbounded wait, never a held block). Default: 5000
/// (the interim ceiling shared by the other server proxies; per-server
/// refinement follows #574). Defined before the validator group below
/// (an undefined macro reads as 0 in `#if`, which would trip the >= 1
/// check before the late `#ifndef` default lands).
#ifndef CONFIG_PROC_MGR_RPC_TIMEOUT_TICKS
#define CONFIG_PROC_MGR_RPC_TIMEOUT_TICKS 5000
#endif

/// Maximum TCB-cap holds tracked by the proc-mgr hold table (issue #564,
/// INV-PROC-4). Bounded fixed array, no allocation on the fork path.
/// Overflow fails closed with a typed error (no zombie, no half-hold,
/// never a panic). Default: 32 (fits one CNode; quota extension is a
/// tracked follow-up, not a silent overrun). Placed before the validator
/// group for the same reason as the timeout above.
#ifndef CONFIG_PROC_MGR_MAX_HELD_TCB_CAPS
#define CONFIG_PROC_MGR_MAX_HELD_TCB_CAPS 32
#endif

/// Proc-mgr fault-injection surface (issue #564, F11 gate discipline).
/// 1 = compile the diagnostic `procfault` shell command (Admin-stop
/// drill: the death record, the hold-funnel release and the
/// admin-stop-never-restarts contract). The crash-path restart leg is a
/// QE test leg (`Scheduler::terminate_err(..., DeathCause::Fault)` on a
/// `CONFIG_DAEMON_CRASH_RESTART=1` builddir), not a shell command.
/// Diagnostic only; never shipped. Default: 0.
#ifndef CONFIG_PROC_MGR_FAULT_INJECT
#define CONFIG_PROC_MGR_FAULT_INJECT 0
#endif

/// Carve-composed fork master switch (issue #564, F11 Stage C).
/// 0 = kernel-composed clone (release default; behaviour-identical).
/// 1 = carve-composed fork (retype + VSpace map + foreign-frame map +
/// carved-root activation, no kernel deep copy). Requires
/// CONFIG_PROC_MGR=1 (build-time #error otherwise — S3-3 cross-knob
/// validator). All carve code is `#if
/// CONFIG_PROC_MGR_CARVE_FORK`-guarded (empty TU when 0); no runtime `if`
/// on this knob. Default: 1 on DEBUG, 0 on release (F11 Stage D, 70ee29440;
/// release flip awaits a separate matrix decision).
#ifndef CONFIG_PROC_MGR_CARVE_FORK
#if defined(CONFIG_DEBUG)
#define CONFIG_PROC_MGR_CARVE_FORK 1
#else
#define CONFIG_PROC_MGR_CARVE_FORK 0
#endif
#endif

/// Maximum live VSpace table links kernel-wide (issue #564, F11 Stage C).
/// Replaces the F5 placeholder kMaxVspaceMappings = 32, which sized table
/// links for tests: a carved fork child needs one link per table (capped
/// at CONFIG_CARVE_MAX_TABLES), so 256 = 64 tasks x 4. F9 (#562, Q7) owns
/// the final re-derivation and this key is the handoff, not a second
/// copy. Default: 256.
#ifndef CONFIG_CAP_MAX_VSPACE_MAPPINGS
#define CONFIG_CAP_MAX_VSPACE_MAPPINGS 256
#endif

/// Maximum concurrent carve bindings (issue #564, F11 Stage C).
/// One slot per carved child (64 = CONFIG_MAX_TASKS); exhaustion fails
/// the fork closed with a typed error (never a panic, never a partial
/// child). Default: 64.
#ifndef CONFIG_CARVE_BINDINGS
#define CONFIG_CARVE_BINDINGS 64
#endif

/// Maximum user regions enumerated per carve-composed fork (issue #564,
/// F11 Stage C). A legitimately more-fragmented process is refused fork
/// with a typed error (never a panic); raising the bound is a config
/// change, not a code change. Default: 16.
#ifndef CONFIG_CARVE_MAX_REGIONS
#define CONFIG_CARVE_MAX_REGIONS 16
#endif

/// Maximum page tables carved per carve-composed fork (issue #564,
/// F11 Stage C). Covers a fully-populated 4-level chain with spares;
/// exhaustion fails the fork closed with a typed error. Default: 24.
#ifndef CONFIG_CARVE_MAX_TABLES
#define CONFIG_CARVE_MAX_TABLES 24
#endif

/// In-kernel M5 supervisor skeleton (issue #191): watches all PDs,
/// interim restart (dispose own slots + sdf_rebind, epoch publish),
/// R-MEM observation sink. The supervisor is a kernel task (prio 30,
/// aperiodic); the PD form lands at M12. Default: 1 on DEBUG, 0 on
/// release (mirrors the CONFIG_PROC_MGR precedent).
#ifndef CONFIG_SUPERVISOR
#if defined(CONFIG_DEBUG)
#define CONFIG_SUPERVISOR 1
#else
#define CONFIG_SUPERVISOR 0
#endif
#endif

/// Crash-path daemon restart latch (issue #515 R3): 0 = today's shipped
/// predicate (an entry whose PID cell was cleared restarts only when a
/// prior restart exists, restart_count > 0), byte-identical; 1 = a death
/// record arms exactly one restart attempt for that entry, bounded by
/// MAX_RESTART_COUNT and the failure latch, while an explicit
/// daemon::terminate() (Admin) never restarts. Only meaningful with
/// CONFIG_SUPERVISOR=1 (with the supervisor off the legacy tick poll
/// drives restarts and already restarts pid == 0 entries). ON recipe:
/// append -DCONFIG_DAEMON_CRASH_RESTART=1 to config_defs.
#ifndef CONFIG_DAEMON_CRASH_RESTART
#define CONFIG_DAEMON_CRASH_RESTART 0
#endif

/// Cap-broker enforcement hook (issue #515): when 1, sys_cap_grant/copy/
/// mint/retype consult the cached policy word and vfsd_authorize consults
/// the VFS bit. Default 0: consult stays observation-only. Both values
/// compile (ENFORCE=0 emits no enforcement code); the shipped default
/// stays 0/0. ON recipe (dedicated builddir, never the shared gate one):
/// meson setup build/meson-<arch>-cbon --cross-file cross/<arch>-elf.txt
/// -Darch=<arch> -Dconfig_defs=-DCONFIG_CAP_BROKER=1 (and append
/// -DCONFIG_CAP_BROKER_ENFORCE=1 for the enforce leg).
/// FALLBACK-2 was deleted (#656): an unreachable broker now DENIES
/// (delegation bits; the VFS bit keeps its advisory tail). That is safe
/// only with a restart guarantee (CONFIG_DAEMON_CRASH_RESTART=1 or the
/// M12 supervisor). Defaults remain 0/0.
#ifndef CONFIG_CAP_BROKER_ENFORCE
#define CONFIG_CAP_BROKER_ENFORCE 0
#endif

#if CONFIG_PROCFS_SRV != 0 && CONFIG_PROCFS_SRV != 1
#error "CONFIG_PROCFS_SRV must be 0 or 1 (default 0)"
#endif
#if CONFIG_SUPERVISOR != 0 && CONFIG_SUPERVISOR != 1
#error "CONFIG_SUPERVISOR must be 0 or 1 (default 1 on DEBUG, 0 on release)"
#endif
#if CONFIG_DAEMON_CRASH_RESTART != 0 && CONFIG_DAEMON_CRASH_RESTART != 1
#error "CONFIG_DAEMON_CRASH_RESTART must be 0 or 1 (default 0)"
#endif
#if CONFIG_CAP_BROKER_ENFORCE != 0 && CONFIG_CAP_BROKER_ENFORCE != 1
#error "CONFIG_CAP_BROKER_ENFORCE must be 0 or 1 (default 0)"
#endif
#if CONFIG_CAP_BROKER_ENFORCE && !CONFIG_CAP_BROKER
#error "CONFIG_CAP_BROKER_ENFORCE requires CONFIG_CAP_BROKER=1"
#endif
#if CONFIG_PROC_MGR != 0 && CONFIG_PROC_MGR != 1
#error "CONFIG_PROC_MGR must be 0 or 1 (default 0)"
#endif
#if CONFIG_PROC_MGR_RPC_TIMEOUT_TICKS < 1
#error "CONFIG_PROC_MGR_RPC_TIMEOUT_TICKS must be >= 1 (default 5000)"
#endif
#if CONFIG_PROC_MGR_MAX_HELD_TCB_CAPS < 1
#error "CONFIG_PROC_MGR_MAX_HELD_TCB_CAPS must be >= 1 (default 32)"
#endif
#if CONFIG_PROC_MGR_CARVE_FORK != 0 && CONFIG_PROC_MGR_CARVE_FORK != 1
#error "CONFIG_PROC_MGR_CARVE_FORK must be 0 or 1 (default 0)"
#endif
#if CONFIG_PROC_MGR_FAULT_INJECT != 0 && CONFIG_PROC_MGR_FAULT_INJECT != 1
#error "CONFIG_PROC_MGR_FAULT_INJECT must be 0 or 1 (default 0)"
#endif
#if CONFIG_CAP_MAX_VSPACE_MAPPINGS < 1
#error "CONFIG_CAP_MAX_VSPACE_MAPPINGS must be >= 1 (default 256)"
#endif
#if CONFIG_CARVE_BINDINGS < 1
#error "CONFIG_CARVE_BINDINGS must be >= 1 (default 64)"
#endif
#if CONFIG_CARVE_MAX_REGIONS < 1
#error "CONFIG_CARVE_MAX_REGIONS must be >= 1 (default 16)"
#endif
#if CONFIG_CARVE_MAX_TABLES < 1
#error "CONFIG_CARVE_MAX_TABLES must be >= 1 (default 24)"
#endif
#if CONFIG_LOG_SRV_FAULT_INJECT != 0 && CONFIG_LOG_SRV_FAULT_INJECT != 1
#error "CONFIG_LOG_SRV_FAULT_INJECT must be 0 or 1 (default 0)"
#endif
#if CONFIG_LOG_SRV_FAULT_INJECT && !CONFIG_LOG_SRV
#error "CONFIG_LOG_SRV_FAULT_INJECT requires CONFIG_LOG_SRV=1"
#endif

/// log-srv externalization master switch (issue #51, strangler step a;
/// widened by issue #569, F16).
/// 0 = kernel ring read path (shipped default; syscall-result-identical).
/// 1 = log-srv serves the read verdict; the kernel keeps the rings, the
/// renderer, the user copy and the panic path. All log-srv kernel code is
/// `#if CONFIG_LOG_SRV`-guarded (empty TU when 0); no runtime `if` on this
/// knob.
/// ON leg (separate builddir; never reconfigure `build/meson-<arch>`):
/// `meson setup build/meson-<arch>-log --cross-file cross/<arch>-elf.txt -Darch=<arch> "-Dconfig_defs=-DCONFIG_LOG_SRV=1"`
/// (ENFORCE leg adds `-DCONFIG_LOG_SRV_ENFORCE=1`).
#ifndef CONFIG_LOG_SRV
#define CONFIG_LOG_SRV 0
#endif

/// log-srv fault-injection surface (issue #51, strangler step c).
/// 1 = compile the diagnostic `logfault` shell command. Debug-only.
#ifndef CONFIG_LOG_SRV_FAULT_INJECT
#define CONFIG_LOG_SRV_FAULT_INJECT 0
#endif

/// Log-srv enforcement (issue #569, F16): 0 = advisory (a deny, a zero
/// admitted window, a bound expiry, an unreachable PD or an invalid reply
/// still serves from the kernel ring leg, counted); 1 = a deny fails the
/// read with the frozen SYS_ERR_GENERIC_FAIL. An unreachable PD or an
/// invalid reply always falls back to the kernel leg (even at 1). Requires
/// CONFIG_LOG_SRV.
#ifndef CONFIG_LOG_SRV_ENFORCE
#define CONFIG_LOG_SRV_ENFORCE 0
#endif

/// Log-srv read-verdict RPC bound (issue #569; Q5 interim uniform guard):
/// every kernel->server call is bounded by this many ticks, fail-closed
/// past it.
#ifndef CONFIG_LOG_SRV_RPC_TIMEOUT_TICKS
#define CONFIG_LOG_SRV_RPC_TIMEOUT_TICKS 5000
#endif

/// Log-srv owner-table bound (issue #569): one read-window row per task,
/// so a kill burst can never overflow the tombstone ring.
#ifndef CONFIG_LOG_SRV_MAX_OWNERS
#define CONFIG_LOG_SRV_MAX_OWNERS CONFIG_MAX_TASKS
#endif

/// Log-srv PD mirror capacity (issue #569), in bytes; holds 64 B record
/// slots (`CONFIG_LOG_SRV_MIRROR_BYTES / 64`).
#ifndef CONFIG_LOG_SRV_MIRROR_BYTES
#define CONFIG_LOG_SRV_MIRROR_BYTES 8192
#endif

/// Log-srv per-owner read window per epoch (issue #569), in bytes.
#ifndef CONFIG_LOG_SRV_READ_WINDOW_BYTES
#define CONFIG_LOG_SRV_READ_WINDOW_BYTES 65536
#endif

// Log-srv knobs are validated here (not in the earlier log validator group)
// because an undefined macro reads as 0 in `#if`: the `RPC_TIMEOUT_TICKS >= 1`
// check would trip before the late `#ifndef` defaults above land.
#if CONFIG_LOG_SRV_ENFORCE != 0 && CONFIG_LOG_SRV_ENFORCE != 1
#error "CONFIG_LOG_SRV_ENFORCE must be 0 or 1 (default 0)"
#endif
#if CONFIG_LOG_SRV_ENFORCE && !CONFIG_LOG_SRV
#error "CONFIG_LOG_SRV_ENFORCE requires CONFIG_LOG_SRV=1"
#endif
#if CONFIG_LOG_SRV_RPC_TIMEOUT_TICKS < 1
#error "CONFIG_LOG_SRV_RPC_TIMEOUT_TICKS must be >= 1 (default 5000, Q5 interim guard)"
#endif
#if CONFIG_LOG_SRV_MAX_OWNERS < CONFIG_MAX_TASKS
#error "CONFIG_LOG_SRV_MAX_OWNERS must be >= CONFIG_MAX_TASKS"
#endif
#if CONFIG_LOG_SRV_MIRROR_BYTES < 128 || (CONFIG_LOG_SRV_MIRROR_BYTES % 64) != 0
#error "CONFIG_LOG_SRV_MIRROR_BYTES must be a multiple of 64 and >= 128"
#endif
#if CONFIG_LOG_SRV_READ_WINDOW_BYTES < 1
#error "CONFIG_LOG_SRV_READ_WINDOW_BYTES must be >= 1"
#endif

/// cap-broker externalization master switch (issue #240, strangler step a).
/// 0 = ambient delegation authority (shipped default, bit-identical behavior).
/// 1 = cap-broker PD serves delegation policy; kernel enforces a cached
/// per-CNode policy word. All cap-broker kernel code is `#if
/// CONFIG_CAP_BROKER`-guarded (empty TU when 0); no runtime `if` on this
/// knob. Default: 0 (both builds; OFF-identity baseline).
#ifndef CONFIG_CAP_BROKER
#define CONFIG_CAP_BROKER 0
#endif

/// wdog-mon externalization master switch (issue #390, strangler step a).
/// 0 = in-kernel watchdog supervision (shipped default, bit-identical).
/// 1 = wdog-mon PD serves supervision policy; kernel keeps tick-scan +
/// death pulses + watchdogd mechanism. All wdog-mon kernel code is `#if
/// CONFIG_WDOG_MON`-guarded (empty TU when 0); no runtime `if` on this
/// knob. Default: 0 in both builds (target 1 = WP5; stale comment fixed).
#ifndef CONFIG_WDOG_MON
#define CONFIG_WDOG_MON 0
#endif

/// procfs-srv externalization master switch (issue #54, strangler step a).
/// 0 = in-kernel procfs renders (shipped default, bit-identical).
/// 1 = procfs-srv PD serves node renders; kernel keeps fd-table +
/// authorize + readdir_merged listing. All procfs-srv kernel code is `#if
/// CONFIG_PROCFS_SRV`-guarded (empty TU when 0); no runtime `if` on this
/// knob. Default: 0 in both builds (target 1 = WP5; stale comment fixed).
#ifndef CONFIG_PROCFS_SRV
#define CONFIG_PROCFS_SRV 0
#endif

/// proc-mgr externalization master switch (issue #564, strangler step a).
/// 0 = in-kernel process management (shipped default, behavior-identical:
/// fork/exec/waitpid/getpid/kill/signal/sigreturn stay on the kernel path).
/// 1 = proc-mgr PD serves process policy; mechanism stays in caller
/// context (Stage B). All proc-mgr kernel code is `#if
/// CONFIG_PROC_MGR`-guarded (empty TU when 0); no runtime `if` on this
/// knob. Default: 1 on DEBUG, 0 on release (since M14/F11 Stage D b4d5ac153, 2x3 matrix 2026-11-25).
#ifndef CONFIG_PROC_MGR
#if defined(CONFIG_DEBUG)
#define CONFIG_PROC_MGR 1
#else
#define CONFIG_PROC_MGR 0
#endif
#endif
#if CONFIG_PROC_MGR_CARVE_FORK && !CONFIG_PROC_MGR
#error "CONFIG_PROC_MGR_CARVE_FORK requires CONFIG_PROC_MGR=1"
#endif
#if CONFIG_PROC_MGR_FAULT_INJECT && !CONFIG_PROC_MGR
#error "CONFIG_PROC_MGR_FAULT_INJECT requires CONFIG_PROC_MGR=1"
#endif
#if CONFIG_VFS_SRV_FAULT_INJECT != 0 && CONFIG_VFS_SRV_FAULT_INJECT != 1
#error "CONFIG_VFS_SRV_FAULT_INJECT must be 0 or 1 (default 0)"
#endif
#if CONFIG_BLOCK_SRV_FAULT_INJECT != 0 && CONFIG_BLOCK_SRV_FAULT_INJECT != 1
#error "CONFIG_BLOCK_SRV_FAULT_INJECT must be 0 or 1 (default 0)"
#endif
#if CONFIG_BLOCK_SRV && CONFIG_DRIVER_PD_BLOCK
#error "CONFIG_BLOCK_SRV and CONFIG_DRIVER_PD_BLOCK are mutually exclusive (one block owner: #47 block-srv)"
#endif

/// vfs-srv externalization master switch (issue #47, strangler step a).
/// 0 = legacy in-kernel VFS backends (explicit override).
/// 1 = vfs-srv PD serves backends; authorize stays kernel-side (default).
/// All vfs-srv kernel code is `#if CONFIG_VFS_SRV`-guarded (empty TU
/// when 0); no runtime `if` on this knob. Default: 1 (#750 S5-C).
#ifndef CONFIG_VFS_SRV
#define CONFIG_VFS_SRV 1
#endif

/// VFSD initrd handoff budget (issue #476 S4): up to 3 DMA_REGION chunks
/// of 2 MiB each (6 MiB total).  The kernel copies the linked initrd image
/// into the chunks at compose; an oversized image fails closed.
#ifndef CONFIG_VFS_INITRD_MAX_BYTES
#define CONFIG_VFS_INITRD_MAX_BYTES 0x600000ULL
#endif
#ifndef CONFIG_VFS_INITRD_MAX_CHUNKS
#define CONFIG_VFS_INITRD_MAX_CHUNKS 3
#endif
/// Per-open VFS channel budget (issue #476 S4): 16 channels, 2 FrameUserMap
/// slots reserved per channel in the mapping budget (32 slots).
#ifndef CONFIG_VFS_MAX_CHANNELS
#define CONFIG_VFS_MAX_CHANNELS 16
#endif
#if CONFIG_VFS_INITRD_MAX_CHUNKS < 1 || CONFIG_VFS_INITRD_MAX_CHUNKS > 3
#error "CONFIG_VFS_INITRD_MAX_CHUNKS must be in [1, 3] (issue #476 S4)"
#endif
#if CONFIG_VFS_INITRD_MAX_BYTES != \
    (CONFIG_VFS_INITRD_MAX_CHUNKS * CONFIG_USER_SHM_REGION_SIZE)
#error "CONFIG_VFS_INITRD_MAX_BYTES must equal chunks * 2 MiB (CONFIG_USER_SHM_REGION_SIZE)"
#endif
#if CONFIG_VFS_MAX_CHANNELS < 1 || CONFIG_VFS_MAX_CHANNELS > 16
#error "CONFIG_VFS_MAX_CHANNELS must be in [1, 16] (4-bit wake-tag slot field)"
#endif

// Issue #517 (Option C VFS microkernel completion): when the vfs-srv PD is
// authoritative the kernel pins four per-open channels (kVfsMaxChannels=4 /
// the PD's VFS_MAX_CHANNELS=4 — no channel-count knob, the wire ABI literal
// is 4 on both sides).  Each REMOTE channel occupies one FrameUserMap slot
// (a 4-page shared ring), one SDF staging window is reserved, and the
// ramdiskd segment reserve holds eight more: 4 + 1 + 8 = 13 slots minimum.
// The 16-slot recipe (16 * 2 MiB = 32 MiB, window ends at
// CONFIG_USER_THREAD_STACK_BASE exactly) is the ON gate configuration:
//   meson setup build/meson-<arch>-vfssrv --cross-file cross/<arch>-elf.txt
//       -Darch=<arch>
//       "-Dconfig_defs=-DCONFIG_VFS_SRV=1,-DCONFIG_CAP_MAX_FRAME_MAPS=16"
// The SHM window (CONFIG_USER_SHM_VA_BASE + maps * CONFIG_USER_SHM_REGION_SIZE)
// must never overlap the thread-stack window base.
#if CONFIG_VFS_SRV
// #476 S4 mapping budget: 13 static maps (serial TX/RX=2, kbd input=1,
// console text/status/4 scanout=6, VFSD control+up-to-3 initrd chunks=4)
// + 2 maps per per-open channel (CONFIG_VFS_MAX_CHANNELS=16 => 32) = 45
// <= CONFIG_CAP_MAX_FRAME_MAPS <= 64 (19 spare).  S4 target override uses
// CONFIG_CAP_MAX_FRAME_MAPS=64; the default build keeps CONFIG_VFS_SRV=1.
#if CONFIG_CAP_MAX_FRAME_MAPS < \
    (13 + 2 * CONFIG_VFS_MAX_CHANNELS)
#error "CONFIG_VFS_SRV requires CONFIG_CAP_MAX_FRAME_MAPS >= 13 + 2*CONFIG_VFS_MAX_CHANNELS (45 for 16 channels)"
#endif
#if CONFIG_CAP_MAX_FRAME_MAPS > 64
#error "CONFIG_VFS_SRV requires CONFIG_CAP_MAX_FRAME_MAPS <= 64 (S4 mapping budget)"
#endif
#if CONFIG_USER_SHM_VA_BASE + \
        CONFIG_CAP_MAX_FRAME_MAPS * CONFIG_USER_SHM_REGION_SIZE > \
    CONFIG_USER_THREAD_STACK_BASE
#error "CONFIG_VFS_SRV requires the user SHM window to end at/below CONFIG_USER_THREAD_STACK_BASE"
#endif
#endif

/// block-srv externalization master switch (issue #47, strangler step a).
/// 0 = legacy in-kernel block probing (explicit override).
/// 1 = block-srv PD serves block I/O via SDF MMIO/DMA; the kernel skips
#ifndef CONFIG_BLOCK_SRV
#define CONFIG_BLOCK_SRV 1
#endif

/// vfs-srv fault-injection surface (issue #47, strangler step c).
#ifndef CONFIG_VFS_SRV_FAULT_INJECT
#define CONFIG_VFS_SRV_FAULT_INJECT 0
#endif

/// block-srv fault-injection surface (issue #47, strangler step c).
#ifndef CONFIG_BLOCK_SRV_FAULT_INJECT
#define CONFIG_BLOCK_SRV_FAULT_INJECT 0
#endif
#if CONFIG_BLOCK_SRV_AHCI_MSI && !CONFIG_BLOCK_SRV
#error "CONFIG_BLOCK_SRV_AHCI_MSI requires CONFIG_BLOCK_SRV=1"
#endif
#if CONFIG_VFS_SRV_FAULT_INJECT && !CONFIG_VFS_SRV
#error "CONFIG_VFS_SRV_FAULT_INJECT requires CONFIG_VFS_SRV=1"
#endif
#if CONFIG_BLOCK_SRV_FAULT_INJECT && !CONFIG_BLOCK_SRV
#error "CONFIG_BLOCK_SRV_FAULT_INJECT requires CONFIG_BLOCK_SRV=1"
#endif
#if CONFIG_DRIVER_PD_FAULT_INJECT != 0 && CONFIG_DRIVER_PD_FAULT_INJECT != 1
#error "CONFIG_DRIVER_PD_FAULT_INJECT must be 0 or 1 (default 0)"
#endif
#if CONFIG_DRIVER_PD_MAX_CAPS < 1
#error "CONFIG_DRIVER_PD_MAX_CAPS must be >= 1 (default 8)"
#endif
// Issue #48/#476: the FB (#51/#476 S2) and NET (#476 S3) rows exist, so
#if CONFIG_DRIVER_PD_BLOCK
#error "CONFIG_DRIVER_PD_BLOCK is retired (#476): use CONFIG_BLOCK_SRV=1 (block-srv is the sole block owner)"
#endif
#if CONFIG_IOPB_MAX_TASKS < 1
#error "CONFIG_IOPB_MAX_TASKS must be >= 1 (default 8)"
#endif
#if CONFIG_IOPB_MAX_GRANTS < 1
#error "CONFIG_IOPB_MAX_GRANTS must be >= 1 (default 8)"
#endif
#if CONFIG_CAP_MAX_DEATH_WATCHES < 1
#error "CONFIG_CAP_MAX_DEATH_WATCHES must be >= 1 (default 32)"
#endif
#if CONFIG_DEBUG_MAX_STOPS < 1
#error "CONFIG_DEBUG_MAX_STOPS must be >= 1 (default 16)"
#endif
#if CONFIG_DEBUG_MAX_BREAKS < 1
#error "CONFIG_DEBUG_MAX_BREAKS must be >= 1 (default 64)"
#endif
#if CONFIG_CAP_MAX_PAGER_CLIENTS < 1
#error "CONFIG_CAP_MAX_PAGER_CLIENTS must be >= 1 (default 8)"
#endif
#if CONFIG_PAGER_FAULT_TIMEOUT_TICKS < 1
#error "CONFIG_PAGER_FAULT_TIMEOUT_TICKS must be > 0 (default 1000)"
#endif
#if CONFIG_PAGER_MAX_PAGES_PER_FAULT < 1
#error "CONFIG_PAGER_MAX_PAGES_PER_FAULT must be >= 1 (default 4)"
#endif
#if CONFIG_PAGER_MAX_COMMITTED_PAGES < 1
#error "CONFIG_PAGER_MAX_COMMITTED_PAGES must be >= 1 (default 16)"
#endif
#if CONFIG_CAP_MAX_IOMMU < 1
#error "CONFIG_CAP_MAX_IOMMU must be >= 1 (default 16)"
#endif
#if CONFIG_IOMMU_MAX_DOMAINS < 1
#error "CONFIG_IOMMU_MAX_DOMAINS must be >= 1 (default 8)"
#endif
#if CONFIG_IOMMU_MAX_MAPPINGS < 1
#error "CONFIG_IOMMU_MAX_MAPPINGS must be >= 1 (default 128)"
#endif
#if CONFIG_IOMMU_MAX_BUSES < 1
#error "CONFIG_IOMMU_MAX_BUSES must be >= 1 (default 8)"
#endif
#if CONFIG_IOMMU_MAX_KERNEL_DEVICES < 1
#error "CONFIG_IOMMU_MAX_KERNEL_DEVICES must be >= 1 (default 16)"
#endif
#if (CONFIG_IOMMU_MMIO_BASE & 0xFFF) != 0
#error "CONFIG_IOMMU_MMIO_BASE must be 4 KiB page-aligned (default 0xFED90000)"
#endif

// --- Policies (no validator rule) ---
#if CONFIG_WATCHDOG_ACTION < 0 || CONFIG_WATCHDOG_ACTION > 4
#error "CONFIG_WATCHDOG_ACTION must be in [0..4] (default 3)"
#endif
#if CONFIG_LOCK_SPIN_ROUNDS < 0
#error "CONFIG_LOCK_SPIN_ROUNDS must be >= 0 (default 1024)"
#endif
#if CONFIG_LOCK_CONTEND_ROUNDS < 64 || CONFIG_LOCK_CONTEND_ROUNDS > 65536
#error "CONFIG_LOCK_CONTEND_ROUNDS must be in [64..65536] (default 1024)"
#endif
#if CONFIG_LOCK_HOLDER_PROBE < 0 || CONFIG_LOCK_HOLDER_PROBE > 1
#error "CONFIG_LOCK_HOLDER_PROBE must be 0 or 1 (default 1)"
#endif
#if CONFIG_LOCK_PARK_TICKS < 1
#error "CONFIG_LOCK_PARK_TICKS must be >= 1 (default 2)"
#endif
#if CONFIG_LOCK_PARK_ENABLE != 0 && CONFIG_LOCK_PARK_ENABLE != 1
#error "CONFIG_LOCK_PARK_ENABLE must be 0 or 1 (default 1)"
#endif
#if CONFIG_RESCHED_PARK_ON_BLOCKED != 0 && CONFIG_RESCHED_PARK_ON_BLOCKED != 1
#error "CONFIG_RESCHED_PARK_ON_BLOCKED must be 0 or 1 (default 1)"
#endif
#if CONFIG_LOCK_PARK_MAX_ATTEMPTS < 1
#error "CONFIG_LOCK_PARK_MAX_ATTEMPTS must be >= 1 (default 32)"
#endif
#if CONFIG_PARK_DIAG != 0 && CONFIG_PARK_DIAG != 1
#error "CONFIG_PARK_DIAG must be 0 or 1 (default 1 under CONFIG_DEBUG, 0 otherwise)"
#endif
#if CONFIG_LOCK_PARK_REARM_BUDGET < 1
#error "CONFIG_LOCK_PARK_REARM_BUDGET must be >= 1 (default 64)"
#endif
#if CONFIG_LOCK_DENIED_SPIN_ROUNDS < 1024
#error "CONFIG_LOCK_DENIED_SPIN_ROUNDS must be >= 1024 (default 65536)"
#endif
#if CONFIG_LOCK_PARK_FOREIGN_OWNER_ALLOW != 0 && CONFIG_LOCK_PARK_FOREIGN_OWNER_ALLOW != 1
#error "CONFIG_LOCK_PARK_FOREIGN_OWNER_ALLOW must be 0 or 1 (default 1)"
#endif
#if CONFIG_LOCK_DENIED_SPIN_STI_ALLOW != 0 && CONFIG_LOCK_DENIED_SPIN_STI_ALLOW != 1
#error "CONFIG_LOCK_DENIED_SPIN_STI_ALLOW must be 0 or 1 (default 0)"
#endif
#if CONFIG_LOCK_PARK_SELFHEAL != 0 && CONFIG_LOCK_PARK_SELFHEAL != 1
#error "CONFIG_LOCK_PARK_SELFHEAL must be 0 or 1 (default 1)"
#endif
#if CONFIG_IPC_WAKE_SWEEP_ENABLE != 0 && CONFIG_IPC_WAKE_SWEEP_ENABLE != 1
#error "CONFIG_IPC_WAKE_SWEEP_ENABLE must be 0 or 1 (default 1)"
#endif
#if CONFIG_IRQ_CONTRACT_ASSERT < 0 || CONFIG_IRQ_CONTRACT_ASSERT > 2
#error "CONFIG_IRQ_CONTRACT_ASSERT must be in [0..2] (default 1)"
#endif
#if CONFIG_TICK_WATCHDOG_ENABLE != 0 && CONFIG_TICK_WATCHDOG_ENABLE != 1
#error "CONFIG_TICK_WATCHDOG_ENABLE must be 0 or 1 (default 1)"
#endif
#if CONFIG_TICK_WATCHDOG_GRACE_TICKS < 1
#error "CONFIG_TICK_WATCHDOG_GRACE_TICKS must be >= 1 (default 500)"
#endif
#if CONFIG_TICK_WATCHDOG_ACTION < 0 || CONFIG_TICK_WATCHDOG_ACTION > 2
#error "CONFIG_TICK_WATCHDOG_ACTION must be in [0..2] (default 0)"
#endif
#if CONFIG_LIVENESS_ACTION < 0 || CONFIG_LIVENESS_ACTION > 2
#error "CONFIG_LIVENESS_ACTION must be in [0..2] (default 1)"
#endif
#if CONFIG_OOM_POLICY != 0 && CONFIG_OOM_POLICY != 1
#error "CONFIG_OOM_POLICY must be 0 or 1 (default 0)"
#endif
#if CONFIG_MEMORY_BUDGET != 0 && CONFIG_MEMORY_BUDGET != 1
#error "CONFIG_MEMORY_BUDGET must be 0 or 1 (default 1)"
#endif
#if CONFIG_STATIC_POOLS_ONLY != 0 && CONFIG_STATIC_POOLS_ONLY != 1
#error "CONFIG_STATIC_POOLS_ONLY must be 0 or 1 (default 0)"
#endif
#if CONFIG_PCID != 0 && CONFIG_PCID != 1
#error "CONFIG_PCID must be 0 or 1 (default: x86_64 1, else 0)"
#endif
#if CONFIG_PAN != 0 && CONFIG_PAN != 1
#error "CONFIG_PAN must be 0 or 1 (default: aarch64 1, else 0)"
#endif
#if CONFIG_ADMISSION_SELFTEST != 0 && CONFIG_ADMISSION_SELFTEST != 1
#error "CONFIG_ADMISSION_SELFTEST must be 0 or 1 (default 1)"
#endif

// --- Idle monitors (no validator rule) ---
#if CONFIG_IDLE_MONITOR_ENABLED != 0 && CONFIG_IDLE_MONITOR_ENABLED != 1
#error "CONFIG_IDLE_MONITOR_ENABLED must be 0 or 1"
#endif
#if CONFIG_IDLE_MONITOR_STACK_CHECK != 0 && CONFIG_IDLE_MONITOR_STACK_CHECK != 1
#error "CONFIG_IDLE_MONITOR_STACK_CHECK must be 0 or 1 (default 1)"
#endif
#if CONFIG_IDLE_MONITOR_UTIL != 0 && CONFIG_IDLE_MONITOR_UTIL != 1
#error "CONFIG_IDLE_MONITOR_UTIL must be 0 or 1 (default 1)"
#endif
#if CONFIG_IDLE_MONITOR_STALL != 0 && CONFIG_IDLE_MONITOR_STALL != 1
#error "CONFIG_IDLE_MONITOR_STALL must be 0 or 1 (default 1)"
#endif
#if CONFIG_IDLE_MONITOR_MEM != 0 && CONFIG_IDLE_MONITOR_MEM != 1
#error "CONFIG_IDLE_MONITOR_MEM must be 0 or 1 (default 1)"
#endif
#if CONFIG_IDLE_MONITOR_CHUNK < 1
#error "CONFIG_IDLE_MONITOR_CHUNK must be >= 1 (default 4)"
#endif
#if CONFIG_IDLE_MONITOR_STALL_THRESHOLD_TICKS < 1
#error "CONFIG_IDLE_MONITOR_STALL_THRESHOLD_TICKS must be >= 1 (default 5000)"
#endif
#if CONFIG_IDLE_MONITOR_ALU_TEST_PERIOD_MS < 1
#error "CONFIG_IDLE_MONITOR_ALU_TEST_PERIOD_MS must be >= 1 (default 1000)"
#endif
#if CONFIG_IDLE_MONITOR_MEM_PASSES < 1
#error "CONFIG_IDLE_MONITOR_MEM_PASSES must be >= 1 (default 3)"
#endif
#if CONFIG_IDLE_MONITOR_MEM_MIN_OPS < 0
#error "CONFIG_IDLE_MONITOR_MEM_MIN_OPS must be >= 0 (default 1)"
#endif

// --- Deadline / DM band (no validator rule) ---
#if CONFIG_DM_PRIO_MIN < 2
#error "CONFIG_DM_PRIO_MIN must be >= 2 (0-1 reserved, default 2)"
#endif
#if CONFIG_DM_PRIO_MAX > 120
#error "CONFIG_DM_PRIO_MAX must be <= 120 (121-127 system, default 120)"
#endif
#if CONFIG_DM_PRIO_MIN > CONFIG_DM_PRIO_MAX
#error "CONFIG_DM_PRIO_MIN must be <= CONFIG_DM_PRIO_MAX"
#endif
#if CONFIG_DM_PRIO_MAX > CONFIG_PRIORITY_CEILING
#error "CONFIG_DM_PRIO_MAX must fit the bitmap (<= CONFIG_PRIORITY_CEILING)"
#endif

// --- Canary (no validator rule) ---
#if (CONFIG_CANARY_SAMPLE_TICKS & (CONFIG_CANARY_SAMPLE_TICKS - 1)) != 0 || \
    CONFIG_CANARY_SAMPLE_TICKS <= 1
#error "CONFIG_CANARY_SAMPLE_TICKS must be a power of two >= 2 (default 64)"
#endif

// --- Boot / HRT (no validator rule) ---
#if CONFIG_BOOT_BUDGET_MS < 0
#error "CONFIG_BOOT_BUDGET_MS must be >= 0 (default 30000)"
#endif
#if CONFIG_HRT_NS_WIDTH != 64
#error "CONFIG_HRT_NS_WIDTH must be 64 (default 64)"
#endif
#if CONFIG_HRT_CALIBRATION_RETRIES < 1 || CONFIG_HRT_CALIBRATION_RETRIES > 32
#error "CONFIG_HRT_CALIBRATION_RETRIES must be in [1..32] (default 12)"
#endif
#if CONFIG_HRT_CALIBRATION_TIMEOUT_MS < 0
#error "CONFIG_HRT_CALIBRATION_TIMEOUT_MS must be >= 0 (default 500)"
#endif
#if CONFIG_HRT_SOURCE_PREFERENCE < 0 || CONFIG_HRT_SOURCE_PREFERENCE > 2
#error "CONFIG_HRT_SOURCE_PREFERENCE must be 0, 1, or 2 (default 1)"
#endif

// --- Zombie / kernel stacks (no validator rule) ---
#if CONFIG_ZOMBIE_STARVATION_LIMIT < 0
#error "CONFIG_ZOMBIE_STARVATION_LIMIT must be >= 0 (default 32)"
#endif
#if (CONFIG_KSTACK_WINDOW_BASE & 0xFFF) != 0
#error "CONFIG_KSTACK_WINDOW_BASE must be 4 KiB page-aligned"
#endif
#if (CONFIG_KSTACK_WINDOW_SIZE % 4096) != 0 || \
    CONFIG_KSTACK_WINDOW_SIZE < 4096 || CONFIG_KSTACK_WINDOW_SIZE > 16777216
#error "CONFIG_KSTACK_WINDOW_SIZE must be a multiple of 4096, <= 16 MiB"
#endif
#if (CONFIG_KERNEL_PRIV_DATA_BASE & 0xFFF) != 0
#error "CONFIG_KERNEL_PRIV_DATA_BASE must be 4 KiB page-aligned"
#endif

// --- Deliberately excluded (no guard) ---

#endif // JARVIS_CONFIG_H
