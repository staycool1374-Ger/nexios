# Configuration Matrix & `nexios_config.h` Specification

**Semantics:** binding contract for the kernel's compile-time configuration
surface — the `src/kernel/nexios_config.h` tunables, their categories,
valid ranges and cross-dependencies — and for the two config-matrix runners
(`scripts/run_config_matrix.sh`, `tools/deadline_matrix.sh`) that sweep the
deadline/WCET feature set, plus the `tools/check-config.py` validator.

```
 src/kernel/nexios_config.h   (single source of truth for CONFIG_*)
        │  #define CONFIG_<TUNER> <value>  (arch-gated #if blocks)
        ▼
 tools/check-config.py  ── validates range / cross-dependency / arch per tuner
        ▼
  tools/meson/build.sh (NO_LTO / debug / release) ── the chosen matrix row is baked in
        ▼
 matrix runners (scripts/run_config_matrix.sh / tools/deadline_matrix.sh)
        │  set CONFIG_DEADLINE_* + CONFIG_SPORADIC_*  → meson compile → qemu_test.py
        ▼
 verdict: PASS / FAIL / HANG([HOST-WATCHDOG]) / expected-PANIC(PASS)
        ▼
 failures appended to BUGS.md  ("## Config-Matrix Bugs – <date>")
```

## 1. `nexios_config.h` — Configuration Surface

The header is organized in arch-gated `#if` blocks (x86_64 / aarch64 / riscv64),
each defining the shared tunables plus arch-specific ones.  Categories:

### 1.1 Build & Version
| Tuner | Default | Notes |
|---|---|---|
| `CONFIG_VERSION` | `"0.3.8-dev"` | version string |
| `CONFIG_VERSION_MAJOR/MINOR/PATCH/NUM` | 0/3/8/… | numeric for `CONFIG_SYSCALL_COUNT` versioning |

### 1.2 Architecture Capability Flags
| Tuner | x86_64 | aarch64 | riscv64 |
|---|---|---|---|
| `CONFIG_PAGE_SIZE` | 4096 | 4096 | 4096 |
| `CONFIG_HHDM_OFFSET` | `0xFFFF800000000000` | same | `0xFFFFFFC000000000` |
| `CONFIG_USER_SPACE_LIMIT` | `0x00007FFFFFFFFFFF` | `0x0000FFFFFFFFFFFF` | `0x000000FFFFFFFFFF` |
| `CONFIG_HAS_FPU` | 1 | 1 | 1 |
| `CONFIG_HAS_*` | RDRAND, APIC | GIC | PLIC, SBI |
| `CONFIG_HAS_MPU` / `CONFIG_HAS_HPET` | 0 | 0 | 0 |
| `CONFIG_TCG_BARRIERS` (issue #309b) | n/a | 1 = TCG-safe dmb sy (default); 0 = silicon dsb sy, flip gated on #397 | n/a |

**Rule (check-config enforces):** exactly one `CONFIG_ARCH_*` is active per
build; `CONFIG_PAGE_SIZE`/`CONFIG_HHDM_OFFSET`/`CONFIG_USER_SPACE_LIMIT` must
match the active arch block.

### 1.3 Scheduler & Tasks
| Tuner | Default | Range/Notes |
|---|---|---|
| `CONFIG_MAX_TASKS` | 64 | hard cap on live tasks |
| `CONFIG_TICK_HZ` | 1000 | timer ISR rate |
| `CONFIG_PRIORITY_CEILING` | 127 | highest legal priority |
| `CONFIG_MAX_PRIORITY` | 128 | == CEILING+1 (bitmap words) |
| `CONFIG_PREEMPTION` | 1 | 0 = cooperative-only |
| `CONFIG_TIME_SLICING` | 1 | round-robin at equal priority |
| `CONFIG_IDLE_YIELD` | 0 | |
| `CONFIG_SPORADIC_SERVER_MAX_TASKS` | 8 | |
| `CONFIG_SPORADIC_SERVER_BUDGET_GRANULARITY` | 1 | |

### 1.4 Memory / Address Space
`CONFIG_PML4_USER_COUNT` (256) · `CONFIG_STACK_SIZE` (65536) ·
`CONFIG_MIN_STACK_SIZE` (4096) · `CONFIG_HEAP_SIZE` (16 MiB) ·
`CONFIG_MAX_FDS` (32) · `CONFIG_MAX_MOUNTS` (32) · `CONFIG_MAX_DRIVERS` (16) ·
`CONFIG_MAX_DAEMONS` (16) · `CONFIG_MAX_PROGRAMS` (32) ·
`CONFIG_BUFFER_POOL_PAGES` (128) · `CONFIG_MAX_PROCESS_PAGES` (512) ·
`CONFIG_PAGE_TABLE_POOL_SIZE` (4096) · `CONFIG_VFS_MAX_PATH` (256) ·
`CONFIG_TASK_NAME_LEN` (16).
MemPool classes are hard-coded in `mempool.cpp` (F21: the
`CONFIG_MEMPOOL_*` macros were dead and are deleted; resurrection is a
hard error (`tools/check-config.py`), covered by
`host/test_check_config_dead`; the pool table's top class and every
block count are pinned by `static_assert` in `mempool.cpp`).
M4 handover: `CONFIG_MEM_MGR_BOOTSTRAP` (0) ·
`CONFIG_MEM_HANDOVER_MAX_RUNS` (64) ·
`CONFIG_MEM_HANDOVER_KERNEL_RESERVE_PAGES` (512, Q-M4-3) ·
`CONFIG_MEM_PRESSURE_THRESHOLD_PCT` (90, M5 policy input).
WP2 Stage A mem-mgr PD: `CONFIG_MEM_MGR_SRV` (0, PENDING:WP2; requires
`CONFIG_MEM_MGR_BOOTSTRAP=1`) · `CONFIG_MEM_MGR_MAX_CLIENTS` (16) ·
`CONFIG_MEM_MGR_MAX_CLIENT_CNODES` (16) · `CONFIG_MEM_MGR_MAX_RUNS` (32) ·
`CONFIG_MEM_MGR_MAX_REGIONS` (48) · `CONFIG_MEM_MGR_MAX_GRANTS` (64).
Per-row TCB object budget (F10, #563): `CONFIG_MAX_PER_TASK_OBJECTS` (32,
row default) · `CONFIG_MAX_PER_TASK_OBJECTS_INFRA` (256, read by the
SUPERVISOR row and, under `CONFIG_MEM_MGR_SRV=1`, the MEM_MGR row).

### 1.5 IPC & Sync
`CONFIG_IPC_MAX_MSG_SIZE` (64 — fixed; the vfsd `Msg` is exactly this) ·
`CONFIG_IPC_MAX_QUEUE_MSG` (16) · `CONFIG_IPC_PRIORITY_LEVELS` (32) ·
`CONFIG_IPC_SHMEM_MAX_PAGES` (64) · `CONFIG_SYNC_MAX_WAITERS` (32) ·
`CONFIG_PRIORITY_CEILING_PROTOCOL` (1) · `CONFIG_MAX_HELD_CEILINGS` (16) ·
`CONFIG_MUTEX_PIP` / `CONFIG_SEMAPHORE_PIP` / `CONFIG_QUEUE_PIP` (1).

### 1.6 Syscall Inclusion (`CONFIG_INCLUDE_SYS_*`)
One tuner per syscall (YIELD, EXIT, FORK, CLONE, EXECVE, WAITPID, NANOSLEEP,
GETPID/GETPPID, SETPRIO/GETPRIO, SENDSYNC, RECV, REPLY, NOTIFY[_WAIT],
EVENT_POST/WAIT, BRK, MMAP/MUNMAP, OPEN..RMDIR, RENAME, MOUNT/UMOUNT, REBOOT,
HALT).  `CONFIG_SYSCALL_COUNT` aggregates them — **changing any `INCLUDE_SYS`
tuner changes the syscall table size, so all numbers `CONFIG_SYSCALL_COUNT`
feeds must be re-validated** (check-config cross-check).

### 1.7 Kernel Stacks & Guards
`CONFIG_KSTACK_WINDOW_BASE` (`0xFFFF900000000000`) ·
`CONFIG_KSTACK_WINDOW_SIZE` (16 MiB) · `CONFIG_STACK_SIZE_TABLE`
(8 size tiers) · `CONFIG_STACK_OVERFLOW_HOOK` (0).

### 1.8 Interrupts
`CONFIG_USE_APIC_TIMER` (1) · `CONFIG_THREADED_IRQS` (1) ·
`CONFIG_MAX_THREADED_IRQS` (16) · `CONFIG_IRQ_LATENCY_HISTOGRAM` (1) ·
`CONFIG_IRQ_LATENCY_MAX_NS` (0) · `CONFIG_PREEMPTION_LATENCY_MAX_CYCLES` (0).

### 1.9 Hooks & Policies
`CONFIG_IDLE_HOOK` / `CONFIG_TICK_HOOK` / `CONFIG_INIT_HOOK` (0) ·
`CONFIG_OOM_HOOK` (0) · `CONFIG_OOM_POLICY` (0) ·
`CONFIG_STATIC_POOLS_ONLY` (0) · `CONFIG_MEMORY_BUDGET` (1, issue #20) ·
`CONFIG_ZOMBIE_STARVATION_LIMIT` (32).

### 1.10 Deadline / WCET Feature Set (the matrix dimensions)
| Tuner | Default | Meaning |
|---|---|---|
| `CONFIG_SPORADIC_SERVER_DEADLINE_HOOK` | 1 | SS budget exhaustion feeds the deadline hook |
| `CONFIG_DEADLINE_MISS_DETECTION` | 1 | enable `scan_deadlines`/detection |
| `CONFIG_WCET_OVERRUN_DETECTION` | 1 | enable WCET overrun handler |
| `CONFIG_SPORADIC_SERVER_EXHAUSTION_IS_DEADLINE` | 0 | treat SS exhaustion as a deadline miss |
| `CONFIG_DEADLINE_MONITOR_TASK` | 1 | spawn the prio-127 monitor task |
| `CONFIG_DEADLINE_ACTION` | 0 | miss action (compile-time dispatch) |
| `CONFIG_DEADLINE_MONITOR_PID` | 0 | NOTIFY_MONITOR target |

**`CONFIG_DEADLINE_ACTION` — compile-time dispatch (see `specs/deadline.md` §3):**
```
0 LOG_ONLY (default)   1 PANIC   2 DEMOTE (prio>>=1+move_priority)
3 KILL (defer_kill)    4 NOTIFY_MONITOR (SIGUSR1)
```

### 1.11 Capabilities (CSpace) — v0.4.1
| Tuner | Default | Meaning |
|---|---|---|
| `CONFIG_CSLOT_COUNT` | 64 | slots per CNode (the task's root CNode is its CSpace); power of two preferred — slot-index bits are carved from the capability handle |
| `CONFIG_CAP_MAX_DEPTH` | 8 | cascade-revoke depth bound; the revoke walk is iterative (explicit work list), never unbounded recursion |
| `CONFIG_CAP_MAX_UNTYPED` | 64 | live Untyped memory objects — raised for the M4 handover (each free run mints one; TU-local counter in untyped.cpp) |
| `CONFIG_CAP_MAX_MMIO` | 16 | live MmioCap objects (TU-local counter in mmio.cpp; issue #3) |
| `CONFIG_CAP_MAX_IRQ` | 16 | live IrqCap objects + IRQ delivery-table slots (TU-local counter in irq.cpp; static table in irq_delivery.cpp, no RT-path allocation; issue #2) |
| `CONFIG_CAP_MAX_MSIX` | 8 | live MsixCap objects (TU-local counter in cap/msix.cpp; per-(BDF,entry) single-owner claim registry; shares the IRQ delivery table, issue #10) |
| `CONFIG_IOPB_MAX_TASKS` | 8 | per-task TSS I/O-bitmap pool slots (x86_64 sys_ioport_grant; static 8 KiB×N .bss, no RT-path allocation; issue #3) |
| `CONFIG_CAP_MAX_IOMMU` | 16 | live IoMmuDmaCap objects (TU-local counter in cap/iommu.cpp; issue #4) |
| `CONFIG_IOMMU_MAX_DOMAINS` | 8 | concurrent IOMMU DMA domains (static table in iommu.cpp; each domain owns one zeroed PMM SL-root page; issue #4) |
| `CONFIG_IOMMU_MAX_MAPPINGS` | 128 | outstanding DMA mappings per domain (bounded record table; exhausting fails closed; issue #4) |
| `CONFIG_IOMMU_MAX_BUSES` | 8 | PCI buses with a static IOMMU context table (256×16 B .bss each; issue #4) |

### 1.12c Release profile matrix (WP1)

`tools/meson/release-profile.tsv` is the machine-checked authority for
the shipped release profile; this table mirrors it (§2.1 of
`docs/specs/microkernel-transition.md` is the normative twin). Statuses:
`ENFORCED`, `PENDING:WPn`, `TEST_ONLY`, `HARD_ERROR`; `SPEC` rows cover
WP6 IRQ mux, WP7 syscall surface, WP8 donation/bounds, WP9 final audit.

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

Header-driven master-switch discovery excludes the two documented debug
kill-switches `CONFIG_LOCK_PARK_ENABLE` and `CONFIG_IDLE_MONITOR_ENABLED`
(tracked in `EXCLUDED_HEADER_MASTER_SWITCHES` in `tools/check-config.py`).

---
## 2. The Matrix Runners

### 2.1 `scripts/run_config_matrix.sh` — 48 meaningful deadline/WCET combos

The 5-dimensional sweep: `MONITOR × MISS × WCET × SPORADIC × ACTION` where
`ACTION` is only meaningful when `MISS==1`:

```
per (MONITOR, WCET, SPORADIC):          # 2 × 2 × 2 = 8 families
    MISS=0, ACTION=0                    #  1 combo (action irrelevant)
    MISS=1, ACTION ∈ {0,1,2,3,4}        #  5 combos
                                        # = 6 per family → 8 × 6 = 48 total
```

Per combo (`run_one`):
1. `meson configure build/meson-x86_64-matrix "-Dconfig_defs=-DCONFIG_...=..."` —
   the five tunables are `#ifndef`-guarded, so per-combo overrides win without
   touching the tracked header. The shared no-LTO builddir persists.
2. `meson compile -C build/meson-x86_64-matrix` (reconfigure dirties the
   tree; ninja rebuilds what the defines affect).
3. `python3 tools/meson/qemu_test.py --arch x86_64 --build debug --class all --builddir build/meson-x86_64-matrix`, then snapshot the shared serial log into the combo log (`cp` before the next run overwrites it).
4. **Verdict:** exit≠0 AND `HOST-WATCHDOG` in log → **HANG** (stall monitor
   appends `[HOST-WATCHDOG]` to serial.log); exit≠0 → **FAIL**;
   else **PASS**.
5. Success logs purged; failures appended to `BUGS.md`
   (`## Config-Matrix Bugs – <date>`).

**RESOLVED:** the script no longer `sed`-edits the tracked header — the five
tunables are `#ifndef`-guarded, so per-combo `meson configure
-Dconfig_defs="..."` overrides win without touching the tree (fixes the old
`jarvis_config.h` path issue; see `scripts/run_config_matrix.sh`).

### 2.2 `tools/deadline_matrix.sh` — CONFIG_DEADLINE_ACTION sweep

Iterates `ACTION ∈ {0..4}` via `meson configure build/meson-x86_64-matrix "-Dconfig_defs=-DCONFIG_DEADLINE_ACTION=$action"` + `meson compile`
and runs the `deadline_action` class.  **PANIC (action=1) is an expected-fail**:
the kernel must halt and print `action=PANIC`; its presence is the PASS signal.
Other actions must pass the class normally.  Kills leftover QEMU between runs.

### 2.3 Mem-mgr bootstrap flag legs (F10, #563 — QE-owned, documented build rot)

Both flags default to 0 and no gate builds them today (the M4 dev built
`meson-x86_64-pools1` by hand) — that is build rot, so the legs are
enumerated here for QE.  Do NOT flip the defaults: flipping either changes
all-gates behavior and belongs to M12/certification, not F10.

per arch (`<arch>` ∈ `x86_64|aarch64|riscv64`):
```
meson setup build/meson-<arch>-pools1 --cross-file cross/<arch>-elf.txt \
  -Darch=<arch> -Dconfig_defs=-DCONFIG_STATIC_POOLS_ONLY=1
meson setup build/meson-<arch>-bootstrap1 --cross-file cross/<arch>-elf.txt \
  -Darch=<arch> -Dconfig_defs=-DCONFIG_MEM_MGR_BOOTSTRAP=1
python3 tools/meson/qemu_test.py --arch <arch> --build debug \
  --class <class> --builddir build/meson-<arch>-pools1      # then -bootstrap1
```
Each leg's first in-guest assert must be `CONFIG_* == 1`, so a mis-built leg
fails loudly instead of passing vacuously.  Gate set: the M4 classes
(`core_memory`, `capability`) plus the freeze-denies sweep on the pools1 leg
and the handover-caps-cover-free-pool asserts on the bootstrap1 leg
(see the QE sketch on #563). Post-freeze the pools1 leg refuses
page-table draws too (F21, #573), so it cannot create tasks after
freeze — it already refused earlier at `alloc_contiguous`. Post-freeze
daemon restarts terminate in a single `DAEMON+7` give-up row per entry
(F21 close-out, #573): systematic `elf::load` denial counts a
consecutive-failure budget and then goes silent instead of logging
per-cadence warn/`+8` spam, so the pools1 verdict block stays contiguous.
Post-freeze denial spam can no longer corrupt the verdict either: the
harness recovers a digit-free-suffixed summary block (F21 residuals,
#573), with the atomic single-write summary as the QE-owned root fix.

## 3. `tools/check-config.py` — Configuration Validation

- Parses `nexios_config.h` (crude `#if/#elif/#else/#endif` preprocessor +
  `defined()`/integer expression evaluator); seeds arch flags from `--arch` /
  `ARCH` env / host detection. `--build release|debug` (default `release`)
  seeds `CONFIG_DEBUG=1` for debug-profile evaluation of header defaults.
- Validates per tuner: documented range, cross-dependencies, arch constraints.
- Frozen release-profile gate: `--release-profile PATH` (default
  `tools/meson/release-profile.tsv`) loads the 12-field manifest
  (`subsystem|knob|arch|debug_default|release_default|target|status|owner_wp|pd_role|pd_elf|kernel_mechanism|fallback`)
  and checks all three arches × {release, debug}. `arch` is `any` or the three
  explicit arch rows (exclusive). Statuses:
  - `ENFORCED`: release effective == release_default == target (`target` may
    be 0, e.g. off-x86 KBD) and debug effective == debug_default.
  - `PENDING:WPn`: release/debug effective == declared defaults,
    target != release_default, `owner_wp == WPn`.
  - `TEST_ONLY`: release effective == release_default == target == 0.
  - `HARD_ERROR`: effective 0 (knob absent from preprocess map allowed),
    header token `<knob>` exists in non-comment source, and an active
    non-comment `#error` directive line matches `#\s*error\b.*\b<knob>\b`.
  - `DELETED`: no active `#define <knob>` line; effective 0.
  - `SPEC` rows use knob `-` (schema/spec-only WP6–WP9 markers).
  Coverage is header-driven: `discover_master_switches()` finds every
  `Master switch` / `externalization master` label minus the documented
  `EXCLUDED_HEADER_MASTER_SWITCHES` (`CONFIG_LOCK_PARK_ENABLE`,
  `CONFIG_IDLE_MONITOR_ENABLED`); a new unmanifested master switch or stale
  exclusion fails the gate.
- **Scope:** header defaults only, never `-Dconfig_defs` overrides. Explicit
  OFF override builddirs (`CONFIG_VFS_SRV=0`, `CONFIG_BLOCK_SRV=0`,
  `CONFIG_DRIVER_PD_*=0`, `CONFIG_SERIAL_TX_SHM=0`) are QE-only /
  non-certified legs recorded `fallback=pending:WP9`; they do not satisfy the
  frozen profile.
- Exit codes: **0** pass, **1** errors, **2** warnings. Wired into
  `meson compile check-config -C <builddir>` / the build gate and host fixture
  `tools/meson/tests/test_release_profile_gate.py`.

**Validation rules that must hold for any matrix row:**
1. Exactly one `CONFIG_ARCH_*` active; `PAGE_SIZE`/`HHDM_OFFSET`/
   `USER_SPACE_LIMIT` match it.
2. `CONFIG_DEADLINE_ACTION` in [0,4]; it is only meaningful when
   `CONFIG_DEADLINE_MISS_DETECTION==1`.
3. `CONFIG_PRIORITY_CEILING` ≤ 127; `CONFIG_MAX_PRIORITY` == CEILING+1.
4. `CONFIG_BUFFER_POOL_PAGES` == `BufferPool::POOL_PAGES` (specs/memory.md §5).
5. `CONFIG_IPC_MAX_MSG_SIZE` ≥ `sizeof(vfsd::Msg)` (64, fixed).
6. `CONFIG_SYSCALL_COUNT` consistent with the enabled `CONFIG_INCLUDE_SYS_*`.
7. `CONFIG_THREADED_IRQS` ⇒ `CONFIG_MAX_THREADED_IRQS` ≥ active vectors.
8. `CONFIG_TCG_BARRIERS` ∈ {0,1} (only aarch64 consumes it; the value is
   inert elsewhere).

## 4. Matrix Semantics (what each dimension changes at runtime)

| Dimension | Runtime effect |
|---|---|
| `CONFIG_DEADLINE_MONITOR_TASK=0` | no monitor task; `on_tick` runs the inline `deadline_list_.pop_earliest_if_expired()` loop |
| `CONFIG_DEADLINE_MISS_DETECTION=0` | `scan_deadlines` compiled out; no miss handler |
| `CONFIG_WCET_OVERRUN_DETECTION=0` | WCET overrun handler compiled out |
| `CONFIG_SPORADIC_SERVER_DEADLINE_HOOK=0` | SS budget exhaustion no longer feeds the deadline path |
| `CONFIG_DEADLINE_ACTION` | selects the miss action at compile time (§1.10) |

## 5. Open Items

- **Fix `scripts/run_config_matrix.sh` path** (`jarvis_config.h` → `nexios_config.h` /
  `CONFIG_DEFS`).
- **A release-gate constraint applies to every row:** `CONFIG_DEBUG_IPC_SCHED`
  must stay **undefined** for release gates (see `specs/deadline.md` §7); the
  matrix runs `debug` with the trace OFF.
- **`CONFIG_DEADLINE_ACTION=1 (PANIC)` is the only expected-fail row** — the
  other 47 must pass.
- **Compile-time guard block** (`nexios_config.h`, issue #407 item 5):
  `#if`/`#error` guards for knobs with no validator rule and no use-site
   assert; `meson compile check-config` is unchanged and still not part of `tools/meson/build.sh`.

### 1.12 Server PD externalization (issues #47, #48, #241, strangler step a)
Defaults since #750 S5-C (timer-srv flipped in #194 M6):
`CONFIG_TIMER_SRV` (1; 0 retired `#error`) · `CONFIG_VFS_SRV` (1) ·
`CONFIG_BLOCK_SRV` (1) · `CONFIG_DRIVER_PD_{SERIAL,KBD,RTC,FB,NET}` (1;
`KBD` x86_64 only, 0 off-x86; retired `BLOCK` 0) ·
`CONFIG_*_FAULT_INJECT` (0 each) · `CONFIG_DRIVER_PD_MAX_CAPS` (8).
Explicit 0 overrides keep the legacy in-kernel behavior — EXCEPT
`CONFIG_TIMER_SRV` whose 0 is retired by `#error` (single time path, M6).
Rules enforced by
`#error` guards in `nexios_config.h`: every knob is 0|1; fault-inject
requires its server knob; `CONFIG_DRIVER_PD_BLOCK` is retired (#476 — the
sole block owner is `CONFIG_BLOCK_SRV`, and enabling the retired knob
build-errors directing there); `CONFIG_DRIVER_PD_FB` and
`CONFIG_DRIVER_PD_NET` now have real SDF rows (S2/S3) and are supported
configurations (default ON since #750 S5-C). See
`docs/specs/driver-pds.md`, `docs/specs/timer-srv.md`,
`docs/specs/vfs-srv.md`, `docs/specs/block-srv.md`.

### 1.12.1 Serial TX via SHM ring (issue #51, step-c-prime)
`CONFIG_SERIAL_TX_SHM` (1) · 0|1 `#error`-guarded.
1 = kernel console TX pushes into the SDF-composed SHM SPSC ring and
drv-serial drains to UART (bounded, drop-on-full with counter,
empty-to-nonempty NOTIFY; default since #750 S5-C); 0 = 51c behavior
(per-char WRITE RPC when `CONFIG_DRIVER_PD_SERIAL`, else raw UART).
Reversibility knob: the ring path needs re-audit (rescope per operator
DECISION A). Wire contract: `docs/specs/driver-pds.md` §Wire/Serial TX ring.

`boot_sdf.cpp`'s row metadata and compose refusal contract are compiled in
every configuration (issue #655): `taskdefs.cpp` runs the INV-MK-2
composition check unconditionally at boot and the SDF helpers it calls
must link in every build. Only the mint tail is gated by the 17 PD/server
knobs (`NEXIOS_SDF_COMPOSE_ENABLED`); a knob-off build reports refusals
exactly as a knob-on build and can never install a cap.

### 1.13 Server PD externalization — term/log (issue #51, step a)
`CONFIG_TERM_SRV` and `CONFIG_TERM_SRV_FAULT_INJECT` are retired/absent since
#476 S5-A (`CONFIG_TERM_SRV` is a `#error` on definition; no header knob).
`CONFIG_LOG_SRV` (debug 0 / release 0, target 1 = WP5) ·
`CONFIG_LOG_SRV_FAULT_INJECT` (0, test-only). Same discipline as §1.12
(fault-inject requires its server knob).

### 1.13a #476 S2 config gate (FB flipped; MAX_CAPS pending)
`CONFIG_DRIVER_PD_FB` is 1 by default since #750 S5-C; `CONFIG_DRIVER_PD_MAX_CAPS`
remains 8 pending the QE `test_sdf_bounds` migration (8→16); `CONFIG_TERM_SRV`
spawning/TaskDef/hooks are retired (legacy artifacts pending S5 deletion).

### 1.13b #476 S3 NET row / DMA-owner config policy
`CONFIG_DRIVER_PD_NET` is 1 by default since #750 S5-C (explicit 0 override
keeps the legacy in-kernel probe); the S3 NET SDF row,
`capture_net_topology()` HAL discovery, `net_client` ring consumer and
`userspace/net-pd.c` are compiled and verified on all three arches; QE owns
the post-flip `net_pd_caps`/`net_degraded_no_device`/
`net_aarch64_riscv_fail_closed_no_iommu` matrix rows.
`CONFIG_DRIVER_PD_BLOCK` is retired (enabling it build-errors and directs to
`CONFIG_BLOCK_SRV`). DMA-owner policy: only x86_64 has a probed IOMMU gate
(VT-d, #4/#9); aarch64 SMMU (#168) and riscv64 IOMMU (#577) are pending, so
DMA-owning PD net-pd gets no DMA/IRQ/MMIO device caps on those arches and
runs degraded/fail-closed (the NET row composes zero caps via the explicit
allowlist) until those land.  Documented exceptions: block-srv emits its
captured virtio-blk MMIO+IRQ pair (#773 BLOCK_SRV-only trusted-QEMU
exception), and the FB display row is discovery-gated off-x86 (#774
owner-approved display-DMA exception: VIRTIO_MMIO 0x200 page-granular
covering co-located virtio-mmio slots + DMA_REGION, polled, no VIRTIO_IRQ);
#168/#577 remain tracked.

### 1.14 #476 full-microkernel closure plan (S0 changes no defaults)

Approved `audits/plan-476.md` (r8) leaves all current defaults unchanged in S0.
Planned by slice: S1 enables `CONFIG_DRIVER_PD_SERIAL=1`/`CONFIG_DRIVER_PD_RTC=1`
debug all arches and `CONFIG_DRIVER_PD_KBD=1` debug x86_64 only (off-x86 compile
guard; requires `CONFIG_SERIAL_TX_SHM=1`); S2 raises
`CONFIG_DRIVER_PD_MAX_CAPS` 8→16 with `test_sdf_bounds` migration and flips
`CONFIG_DRIVER_PD_FB`; S3 removes NET placeholder errors (NET row/PD lands;
default stays 0 pending QE) and retires `CONFIG_DRIVER_PD_BLOCK` (directs to
`CONFIG_BLOCK_SRV`); S4 flips
`CONFIG_CAP_MAX_FRAME_MAPS` 8→64, `CONFIG_SHM_MGR_MAX_RINGS` 8→64,
`CONFIG_USER_THREAD_STACK_BASE` 0x64000000→0x6C000000, adds
`CONFIG_VFS_INITRD_MAX_BYTES=0x600000` (`CONFIG_VFS_INITRD_MAX_CHUNKS=3`)/`CONFIG_VFS_MAX_CHANNELS=16`, sets
`CONFIG_VFS_SRV`/`CONFIG_BLOCK_SRV` defaults after gates (legacy vfsd config
retired); S5 removes `CONFIG_TERM_SRV` and lands final release defaults
(`CONFIG_VFS_SRV=1`, `CONFIG_BLOCK_SRV=1`, `CONFIG_DRIVER_PD_SERIAL/RTC/FB/NET=1`,
`CONFIG_DRIVER_PD_KBD=1` x86-only/0 off-x86, `CONFIG_SERIAL_TX_SHM=1`;
`CONFIG_DRIVER_PD_BLOCK` removed/error; `CONFIG_DRIVER_PD_MAX_CAPS=16`, frame
maps 64, SHM rings 64, VFS channels 16, initrd max 6 MiB). Each flip lands with
its test migration and 2×3 + style/sched-lock gates.


### 1.14a #476 S4 VFSD/block/mapping-budget code (landed; defaults pending QE gate)

S4 adds the VFSD budget knobs with target values active in code:
`CONFIG_VFS_INITRD_MAX_BYTES=0x600000` (must equal
`CONFIG_VFS_INITRD_MAX_CHUNKS * CONFIG_USER_SHM_REGION_SIZE`),
`CONFIG_VFS_INITRD_MAX_CHUNKS=3`, `CONFIG_VFS_MAX_CHANNELS=16`
(`#error`-guarded to 1..16 for the 4-bit wake-tag slot field).
`CONFIG_VFS_SRV=1` now requires
`13 + 2*CONFIG_VFS_MAX_CHANNELS (45) <= CONFIG_CAP_MAX_FRAME_MAPS <= 64`
and the SHM VA window end ≤ `CONFIG_USER_THREAD_STACK_BASE`.
Mapping/SHM code and static asserts support 64 FrameUserMap slots /
64 SHM rings / 128 foreign slots / SHM VA `0x62000000..0x6A000000` /
thread base `0x6C000000`.

**Applied (#750 S5-C default flip):**
- `CONFIG_CAP_MAX_FRAME_MAPS` `8 → 64`; `CONFIG_SHM_MGR_MAX_RINGS`
  follows it (64); `CONFIG_USER_THREAD_STACK_BASE`
  `0x64000000ULL → 0x6C000000ULL`.
- `CONFIG_VFS_SRV 1` and `CONFIG_BLOCK_SRV 1`; driver-PD knobs
  `SERIAL/RTC/FB/NET=1`, `KBD=1` x86_64 / `0` off-x86,
  `CONFIG_SERIAL_TX_SHM=1`.  `CONFIG_DRIVER_PD_MAX_CAPS` stays 8 until the
  `test_sdf_bounds` migration (row-width fixtures assume 8).
- QE test migrations: `test_shm_mgr_live` derives pairs from
  `CONFIG_SHM_MGR_MAX_RINGS+1`; capacity/config-aware tests and the
  un-gated `#763` ring3 tests run on the default build; ON and OFF
  override builds remain available via `-Dconfig_defs=...`.

## #476 S5-A configuration boundary (landed; S5-C flipped defaults)

S5-A removed `CONFIG_TERM_SRV`/`CONFIG_TERM_SRV_FAULT_INJECT` and kept the
S4 defaults (`VFS_SRV/BLOCK_SRV/driver PDs/SERIAL_TX_SHM=0`, frame maps 8,
SHM rings 8, thread base `0x64000000`, `DRIVER_PD_MAX_CAPS=8`).
**#750 S5-C lands the final defaults ON**: `CONFIG_VFS_SRV=1`,
`CONFIG_BLOCK_SRV=1`, `CONFIG_DRIVER_PD_SERIAL/RTC/FB/NET=1`,
`CONFIG_DRIVER_PD_KBD=1` on x86_64 only (off-x86 0 via the compile
guard), `CONFIG_SERIAL_TX_SHM=1`, `CONFIG_CAP_MAX_FRAME_MAPS=64`,
`CONFIG_SHM_MGR_MAX_RINGS` 64 (derived),
`CONFIG_USER_THREAD_STACK_BASE=0x6C000000`; `CONFIG_VFS_MAX_CHANNELS=16`,
`CONFIG_VFS_INITRD_MAX_BYTES=0x600000`/`MAX_CHUNKS=3` unchanged;
`CONFIG_DRIVER_PD_MAX_CAPS` stays 8 pending the `test_sdf_bounds`
migration (row-width fixtures assume 8).
Legacy behavior remains reachable with explicit `-Dconfig_defs=...`
overrides; QE owns the post-flip 2x3 verification matrix.
