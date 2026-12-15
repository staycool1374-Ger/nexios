# PLAN: #712 — health test hook: SYS_HEALTH_STATUS syscall (107) + /proc/health node

**REVISION r1** — 2026-12-15. Pipeline: full (plan audit → code audit). Production
changes live in `src/kernel/**` + `src/libc/syscall.h` (public ABI header); the
operator authorized the dev lane to also fill the kernel tests for this effort —
those items are marked `[QE]` in every section and are never smuggled into the
production patch handoff. No new test classes, no test-count changes.

Scope boundary (explicit non-goals): no wait-for-graph deadlock detector (#42 is
unstarted, aspirational Phase 7), no new CapType / CSpace authority object, no
change to the userspace `procfs-srv` PD or vfsd, no dynamic allocation on any
syscall/tick path, no `CONFIG_DEBUG`-conditional behaviour.

---

## RETRIEVAL ARTIFACTS (mandatory, run this session)

| Query | Tool | Disposition |
|---|---|---|
| "SYS_HEALTH_STATUS syscall health metrics deadlock watchdog counters procfs /proc/health" (BFS depth 3) | graphify `query_graph` | **used** — confirms zero `health` node exists; surfaces the real coupling chain: `Syscall`/syscall_table, `syscall_task()`, `procfs.cpp` (`MemInfoVnode`, `PidWatchdogVnode`, `proc_get_root`, `proc_root_readdir/lookup`), `CheckedPtr`, `Dirent`/`VfsStat`, `Watchdog`. Health data must be a shared kernel module both hooks read. |
| `shortest_path("Syscall handlers", "procfs")` | graphify | **used (weak)** — no direct call edge; path runs through `syscall.cpp` imports → `scheduler.md` → `procfs.cpp`. Confirms syscall and procfs share only kernel state, so a single `kernel::health` snapshot function is the only coupling point (no IPC/procfs-srv dependency). |
| "capability check privileged syscall permission denied EACCES" (BFS depth 2) | graphify `query_graph` | **used** — no in-tree capability gate for observability syscalls; surfaced `Syscall`, `CheckedPtr`, `safe_copy_*`. Privilege precedent verified by direct read: `syscall_handlers_fs.cpp:64-66,131-133` ("Kernel tasks (is_user_ == false) are trusted — bypass IPC authorization"). The trust boundary IS the kernel-task/user-task split; no uid/privileged TCB field exists. |
| "health" (audits scope) | obsidian `search_vault` | **used** — all hits are process/healthcheck/audit prose (audits/baseline-v055, render_fence); **no prior health-hook audit or spec** → first landing, no prior finding to reconcile. |
| "deadlock" | obsidian `search_vault` | **used** — audit-task-sync-v0.4.2, design-review-557 (watchdog disarm rules); no wait-for-graph detector anywhere → confirms `deadlock_count` = documented 0, owner #42. |
| "procfs" (audits scope) | obsidian `search_vault` | **used** — `audits/audit-drivers-vfs-net-v0.4.2.md` L-4 (procfs TCB pointer lifetime trap → the new health node stores **no** TCB pointer, so L-4 does not apply); design-review-564 procfs-srv precedent (kernel renders stay in-kernel; procfs-srv stays knob-OFF/untouched). |
| "watchdog" | obsidian `search_vault` | **used** — plan-557 (pid_watchdog_read key=value newline format, read-only, write=VFS_INVALID, disarm/gen-bump handshake) is the format + counters precedent copied. |
| "syscall_abi", "stub test", "procfs" (second pass) | obsidian `search_vault` | **used** — audit precedents plan-569/572/575: MAX_SYSCALL bump requires matching test pins + SYS_MAX sync + gen_syscall_stubs.py byte determinism; plan-575 S3: static_assert table pins make positional misroute impossible. |
| Local direct reads (no vault match needed) | read | **used** — `src/kernel/test/test_health.cpp` (5 stubs + doc-blocks), `syscall.hpp` (enum tail 106 / MAX 107, table, fast-list), `syscall.cpp` (bounds), `syscall_errors.hpp`, `syscall_handlers_misc.cpp` (uname/gettod copy discipline), `syscall_handlers_mem.cpp` (MemPressure record precedent), `syscall_handlers_debug.cpp:50-58` (Linux errno local constants), `procfs.cpp` (full), `vfs_errors.hpp`, `vfs_srv.cpp:829-836`, `scheduler_watchdog.cpp` (fire sites), `scheduler_tick.cpp:640-869`, `scheduler_snapshot.cpp:100-125`, `scheduler.hpp:542-561` (SchedOracles), `docs/specs/schedoracles.md`, `checked_ptr.hpp`, `vmm.cpp:563-595` (current_root_phys), `libc/errno.h`, `libc/syscall.h`, `libc/gen/nexios_syscalls.{h,c}`, `src/meson.build:64-81` (TU auto-glob → no build edit), `test_syscall.cpp:1032-1112`, `test_cap_tcb.cpp:2113-2162`, `test_cap_vspace.cpp:1369-1446`, `test_vfs_procfs.cpp:117-178`, `test_procfs_ops.cpp`, `test_klog.cpp:124-144,220-237`, `test_syscall_fuzz.cpp:58-107,201-266`, `test_registry.cpp` class table, `test_expected_counts.hpp`, `tools/gen_syscall_stubs.py`, `prompts/LEARNINGS.md` (Active cautions + #575/#569/#572 rows), `docs/specs/syscall-abi-picolibc.md`, issue #712 + #42 bodies. |

---

## CONTRACT (normative — coder implements verbatim)

### C1 — ABI struct `kernel::health::HealthMetrics` (versioned, fixed-width, 48 B)

| Offset | Type | Field | Value |
|---|---|---|---|
| 0 | `uint32_t` | `version` | `kHealthMetricsVersion` = 1 |
| 4 | `uint32_t` | `struct_size` | `sizeof(HealthMetrics)` = 48 |
| 8 | `uint64_t` | `deadlock_count` | wait-for-graph detections (v1: always 0, see C2) |
| 16 | `uint64_t` | `recovered_count` | scheduler integrity recoveries |
| 24 | `uint64_t` | `watchdog_firings` | consumed watchdog expiries |
| 32 | `uint64_t` | `reserved0` | 0 (future expansion) |
| 40 | `uint64_t` | `reserved1` | 0 (future expansion) |

Plain aggregate (no default member initialisers, no methods) so it is
`TriviallyCopiable`. `static_assert` on `sizeof == 48` and on every
`__builtin_offsetof` row above.

### C2 — Metric source of truth (no invented numbers)

| Metric | Source of truth | Producer sites (all new/adjacent) | Owning issue |
|---|---|---|---|
| `deadlock_count` | **documented 0** — no deadlock detector exists in tree (`test_spinlock.cpp:239-252` is a stub; #42 is unstarted) | none; `snapshot()` writes literal 0 with a header comment naming #42 | #42 (wait-for-graph detector must add the producer; ABI already has the field) |
| `recovered_count` | **new monotonic latch** `g_recovered_count` (TU-static in `health_status.cpp`), incremented once per existing scheduler rescue | 5 call sites next to the existing oracle increments: `scheduler_tick.cpp:675,714,725,854` and `scheduler_snapshot.cpp:116` | #582/#600/#557 rescue oracles (existing semantics) |
| `watchdog_firings` | **new monotonic latch** `g_watchdog_firings` (TU-static), incremented once per consumed watchdog expiry | 2 call sites in `scheduler_watchdog.cpp`: after disarm + gen clamp in `scan_watchdogs_locked` (~L410-413) and in `fire_stall_watchdog` (~L454-457) | #41/#323 (watchdog engine) |

Both latches are .bss `uint64_t` written only via
`__atomic_fetch_add(&v, 1ULL, __ATOMIC_RELAXED)` and read via
`__atomic_load_n(&v, __ATOMIC_RELAXED)`. **No reset seam, no test seam, not in
SchedPerCpuPod, not in the MemPool/PMM snapshot** → never rewound by
`snapshot_restore`, monotonic for the boot lifetime.

### C3 — SYS_HEALTH_STATUS = syscall number 107

- `SyscallNumber::HEALTH_STATUS = 107`, `MAX_SYSCALL = 108`. **NOT** a member
  of `k_syscall_fast[]` (dereferences a caller buffer + privilege check →
  FULL path, canary walked).
- Args: `arg0` = pointer to caller-provided `HealthMetrics` buffer;
  `arg1` = caller's struct size in bytes (must equal 48); `arg2`, `arg3` =
  reserved, must be 0; `regs` ignored.
- Return: 0 (`SYS_ERR_OK`) on success; negated errno otherwise
  (`static_cast<uint64_t>(-errors::SYS_ERR_*)`):
  - `-SYS_ERR_EACCES` = -13 — unprivileged caller (user task).
  - `-SYS_ERR_EFAULT` = -14 — buffer invalid (null / user-half / wrap /
    unmapped endpoint page / store fault).
  - `-SYS_ERR_EINVAL` = -22 — `arg1 != 48` or `arg2 != 0` or `arg3 != 0`.
  - `-SYS_ERR_SCHED_NO_CURRENT` = -805 — no current task / bad TCB magic
    (same shape as `sys_watchdog_create`, error code `SYS_ERR_SCHED_NO_CURRENT`).
- **Check order (fixed, fail-closed):**
  1. current task via `syscall_task()`; null or `magic != TCB_MAGIC` →
     `-SYS_ERR_SCHED_NO_CURRENT`.
  2. privilege gate `health::task_is_privileged(*caller)` false →
     `-SYS_ERR_EACCES` (**before** any argument inspection: an unprivileged
     caller cannot use the syscall as an argument oracle).
  3. `arg2 != 0 || arg3 != 0` → `-SYS_ERR_EINVAL`.
  4. `arg1 != sizeof(HealthMetrics)` → `-SYS_ERR_EINVAL`.
  5. `arg0 == 0` → `-SYS_ERR_EFAULT`.
  6. `arg0 < USER_SPACE_LIMIT` (user-half address) → `-SYS_ERR_EFAULT`.
  7. `end = arg0 + sizeof(HealthMetrics) - 1`; `end < arg0` (wrap) →
     `-SYS_ERR_EFAULT`.
  8. Live-root mapping probe of **both endpoint pages** (same idiom as
     `is_user_string`, `checked_ptr.hpp:242-248`): `root =
     VMM::current_root_phys()` (wraps `arch::read_cr3()` +
     `vmm_arch_root_phys` — aarch64 TTBR0 ASID is untagged there, issue #171
     P6); `VMM::virt_to_phys_in_pml4(arg0, root) == 0` →
     `-SYS_ERR_EFAULT`; `VMM::virt_to_phys_in_pml4(end, root) == 0` →
     `-SYS_ERR_EFAULT`.
  9. Snapshot: `health::HealthMetrics m = health::snapshot();`.
  10. Pack into six `uint64_t` words in a local array **before** arming the
      recovery latch (issue #149 rule: no non-vacuous init between latch set
      and label). Then arm `g_user_access_recover_ip = &&recover_health`,
      `NEXIOS_FAULT_RECOVERY_KEEP(recover_health)`, store the six words via a
      bounded 0..5 `volatile uint64_t` index loop (same frame, no `memcpy`
      call, no `arch::stac()/clac()` — destination is proven kernel-half so
      SMAP U/S=0 / PAN AP[1]=0 cannot fault), clear
      `g_user_access_recover_ip = 0`, return `SYS_ERR_OK`.
  11. `recover_health:` clear `g_user_access_recover_ip = 0`; return
      `-SYS_ERR_EFAULT` (covers an RO/unmapped race on the store; on EFAULT
      the caller buffer content is unspecified — all-or-nothing status).
- **Copy discipline statement (audit question "why no safe_copy_to_user"):**
  `safe_copy_to_user` validates with `is_user_range` (user-half only) and is
  unreachable in v1 because every user task is denied at step 2 before any
  buffer access. The identical discipline is applied to the privileged
  kernel-half buffer: range/overflow/kernel-half validation + present-page
  probe + in-frame fault-armed store. Any future widening that admits a user
  caller MUST route through `checked<T>(ptr)` + `safe_copy_to_user` returning
  `-SYS_ERR_EFAULT` on copy failure (mirror `sys_uname`,
  `syscall_handlers_misc.cpp:247-275`); this requirement is stated in the
  handler header comment so a widening cannot forget it.

### C4 — Privilege predicate (single source of truth)

`bool kernel::health::task_is_privileged(const TaskControlBlock &task) noexcept`
→ `return !task.is_user_;` (pure; no lock; no Scheduler dependency).
Rationale: the kernel/user (`is_user_`) split is the existing trust boundary
(`syscall_handlers_fs.cpp:64-66,131-133`); no uid/role/capability exists for
observability. Used by **both** the syscall (step 2) and the `/proc/health`
read gate so the two views cannot diverge. A later capability widening is a
tracked follow-up (not this issue).

### C5 — /proc/health (kernel procfs, `src/kernel/vfs/procfs.cpp`)

- New static `HealthVnode` (`Vnode base; char content[192]; uint64_t
  content_len;`) + `health_ops` mirroring the `meminfo` node exactly
  (read, write→VFS_INVALID, open→0, close, lseek via `proc_content_seek`,
  fstat→st_size=content_len + st_mode=S_IFREG, ioctl→VFS_INVALID,
  readdir→VFS_INVALID, lookup→nullptr, rest nullptr). Static vnode — **no
  MemPool::alloc, no ResourceTracker::track_vnode_*** (unlike `PidDirVnode`),
  zero tracker delta, and **no TCB pointer stored** (audit L-4 of
  `audit-drivers-vfs-net-v0.4.2.md` does not apply).
- Content (exact 4 lines, newline-terminated, sorted fixed order):
  `version=1` / `deadlock_count=<dec>` / `recovered_count=<dec>` /
  `watchdog_firings=<dec>`. Max 10+36+37+38 = 121 B < 192 B. Rendered by
  `bool health::format_text(char *out, size_t cap, size_t &len_out)` (bounded
  decimal writer, no printf, no allocation; returns `false` and `len_out = 0`
  if `cap` is insufficient — fail-closed, empty file rather than truncated
  data).
- Refresh: in `proc_get_root()` after the pci refresh block (same cadence as
  meminfo), set `content_len`, `base.ops = &health_ops`, `base.ino = 3`,
  `base.size = content_len`, `base.mode = S_IFREG`,
  `base.private_data = &health_vnode`, `base.parent = &proc_root_vnode`.
- `proc_root_lookup`: add `"health"` → `health_vnode.base` (sets parent),
  placed after the `"pci"` branch.
- `proc_root_readdir`: new static entry at position **3** (`"health"`,
  `d_ino = 3`); PID branch becomes `pid_idx = position - 4`. Positions 0..3
  each return early before the subtraction, so no unsigned underflow is
  reachable.
- **Read gate (sole enforcement point for data):** at the top of
  `health_read`: resolve `TaskControlBlock *cur = Scheduler::current_task()`;
  if `cur == nullptr || cur->magic != TaskControlBlock::TCB_MAGIC ||
  !health::task_is_privileged(*cur)` → return `VFS_INVALID` (fail-closed;
  `sys_read` maps negative to -1). `health_read` then mirrors `meminfo_read`
  (offset>=len → 0, clamp count, memcpy). `lookup`/`fstat` expose only the
  directory name and the size metadata — not gated (no data content); the
  syscall gate and the read gate share the one predicate.

### C6 — Error-code table additions (`syscall_errors.hpp`)

Insert three errno-shaped low-block rows immediately after `X(FAULT, 3, ...)`:
`X(EACCES, 13, "Permission denied")`, `X(EFAULT, 14, "Bad address")`,
`X(EINVAL, 22, "Invalid argument")`. Values 13/14/22 are unused in the table
(checked: 0-3, 101-109, 201-204, 301-304, 401-414, 501-515, 601-609, 701-707,
801-811, 901-907, 1001-1013, 1101-1115, 1201, 1202) and fall inside the §2
errno window (−4095..−1 → libc errno = -ret, so −13/−14/−22 become
EACCES/EFAULT/EINVAL). Existing `INVALID_ARGS = 2` is untouched (no renumber);
`error_string<SyscallError>` extends automatically via the X-macro.

### C7 — libc ABI mirror

`src/libc/syscall.h`: `#define SYS_HEALTH_STATUS 107` next to
`SYS_MEM_PRESSURE_RECV` (line ~317); `SYS_MAX` 107 → **108** and the ABI
comment (lines ~414-421) updated to "certified set 0-107". Generated
`src/libc/gen/nexios_syscalls.{h,c}` regenerated only by
`python3 tools/gen_syscall_stubs.py` (diff adds `nexios_sys_health_status` stub
only), then `--verify` must pass.

---

## AFFECTED FILES

Production:
- `src/kernel/health/health_status.hpp` (new) — `HealthMetrics` ABI struct (C1)
  + static_asserts, `kHealthMetricsVersion = 1`, and the module API:
  `HealthMetrics snapshot() noexcept`, `void note_watchdog_firing() noexcept`,
  `void note_recovery() noexcept`, `bool task_is_privileged(const
  TaskControlBlock &) noexcept`, `bool format_text(char *, size_t, size_t &) noexcept`.
- `src/kernel/health/health_status.cpp` (new) — TU-static latches
  `g_recovered_count` / `g_watchdog_firings` (atomic fetch_add/load relaxed,
  never reset), `snapshot()` (`deadlock_count` literal 0 + #42 comment),
  `note_*`, `task_is_privileged`, `format_text` (bounded decimal writer).
- `src/kernel/syscall/syscall_handlers_health.cpp` (new) — `Syscall::sys_health_status`
  implementing C3 verbatim.
- `src/kernel/syscall/syscall.hpp` — `HEALTH_STATUS = 107`, `MAX_SYSCALL = 108`,
  handler declaration, positional table row after `sys_mem_pressure_recv`,
  `static_assert(syscall_table_[107] == &Syscall::sys_health_status, ...)`;
  `k_syscall_fast[]` unchanged.
- `src/kernel/syscall/syscall_errors.hpp` — C6 rows.
- `src/kernel/task/scheduler_watchdog.cpp` — include health header;
  `health::note_watchdog_firing()` at both consumed-expiry sites.
- `src/kernel/task/scheduler_tick.cpp` — include; `health::note_recovery()`
  at the 4 rescue increments.
- `src/kernel/task/scheduler_snapshot.cpp` — include; `health::note_recovery()`
  at the EDF-orphan restore rescue increment.
- `src/kernel/vfs/procfs.cpp` — `HealthVnode` + ops + static vnode, lookup,
  readdir position 3 + PID offset shift, `proc_get_root` refresh, read gate (C5).
- `src/libc/syscall.h` — C7 define + `SYS_MAX` 108 + comment.
- `src/libc/gen/nexios_syscalls.h`, `src/libc/gen/nexios_syscalls.c` — regenerated.
- Build wiring: **none** — `src/meson.build:64-81` globs
  `src/**/*.cpp` (arch pruned); new TUs auto-discovered.

`[QE]` (operator-authorized for this effort; never in the dev production diff):
- `src/kernel/test/test_health.cpp` — replace the 5 `JARVIS_TEST_PASS()` stubs
  with real bodies + refreshed doc-blocks (Testidea/Input/Expect/Depends),
  registration list unchanged (count stays 5).
- `src/kernel/test/test_syscall.cpp` — `syscall_abi_surface_mirror_and_version`:
  MAX pin at line 1087 107→108, add `HEALTH_STATUS == 107` pin + comment update.
- `src/kernel/test/test_cap_tcb.cpp` — `sys_tcb_surface_and_numbering`:
  lines 2145-2148 past-MAX probe uses `SyscallNumber::MAX_SYSCALL` (not literal
  107), line 2159 MAX pin 107→108, comments updated.
- `src/kernel/test/test_cap_vspace.cpp` — `sys_vspace_map_dispatch_end_to_end`:
  line 1443 MAX pin 107→108, comment line 1372.
- `src/kernel/test/test_vfs_procfs.cpp` — `procfs_readdir_static_entries`
  (4 entries incl. health / d_ino 3) and `procfs_readdir_lists_task_pids`
  (start position 4) + comments.
- `src/kernel/test/test_expected_counts.hpp` — **no row change** (verify only:
  `servers_health` 5/0/0, `syscall_core` 33/30/30, `cap_tcb` 6/0/0,
  `cap_vspace` 16/0/0, `vfs_procfs` 9/0/0 unchanged).

---

## INVARIANTS & CONCURRENCY BOUNDARIES

- **INV-1 — No locks, no allocation, no blocking on any new path.** Latch
  updates are one `__atomic_fetch_add(__ATOMIC_RELAXED)` on a .bss word;
  `snapshot()` is relaxed atomic loads; `sys_health_status` takes no lock, no
  IrqGuard, no PMM/MemPool, no Logger. `format_text` is a bounded stack
  write. Callable from tick/ISR (rescue + watchdog fire sites) and task context.
- **INV-2 — Lock order untouched.** No lock is taken by any added code, so the
  canonical Sched → Queue → Leaf order cannot be inverted. The watchdog
  increments sit in the lock-free tick scan / idle-seam paths (post-disarm,
  after the `wdog_gen != expect_gen` early return) and the rescue increments
  sit beside existing oracle increments inside the existing adopted scopes —
  no new critical section is created or widened.
- **INV-3 — Exactly-one increment per event.** Watchdog: the tick scan
  (`scan_watchdogs_locked`) and the idle seam (`fire_stall_watchdog`) are
  mutually exclusive per arm by the #324 Tick 3 generation handshake (disarm
  bumps `wdog_gen`; the seam re-checks `expect_gen` before disarming). The
  increment goes **after** the disarm + gen clamp and **before** the pinned
  check, so every consumed expiry (including ring-only pinned expiries) counts
  once; a stale arm/skip counts zero. Rescue: one `note_recovery()` per
  existing `++*_rescue_count_` site, none added/removed.
- **INV-4 — Health latches are monotonic and never rewound.** No reset seam, no
  snapshot capture/restore, not part of SchedPerCpuPod/MemPool/PMM snapshot;
  `reset_sched_oracles_for_test()` (`scheduler_registry.cpp:441-452`) zeroes the
  scheduler oracles only, never the health latches (which is why the health
  latch is NOT sourced from `read_sched_oracles()` — oracles are reset by
  tests and documented "test/diagnostic only", `docs/specs/schedoracles.md`).
- **INV-5 — Fail-closed at every boundary.** Unprivileged → EACCES before any
  argument read; bad buffer → EFAULT with no kernel fault; `/proc/health`
  read from a non-privileged or unresolvable current task → VFS_INVALID;
  format overflow → empty content (len 0), never truncated data.
- **INV-6 — Single privilege predicate.** `health::task_is_privileged` is the
  only privilege policy; syscall gate and procfs read gate both call it (no
  second copy of `!is_user_` in a handler).
- **INV-7 — Positional table integrity.** Enum append `HEALTH_STATUS = 107`
  before `MAX_SYSCALL = 108`; table row appended in enum order; compile-time
  static_assert on `syscall_table_[107]`; boundaries `>= MAX_SYSCALL`
  (existing `syscall.cpp:140,200`) now reject 108+.
- **INV-8 — No debug/release divergence.** No `CONFIG_DEBUG`/`CONFIG_ARCH_*`
  branch anywhere in the new or edited production code; the syscall table row
  is unconditional; counters, gates and error codes behave identically in both
  builds. (Existing debug-only debug-syscall band 86–90 is untouched.)
- **INV-9 — Cross-arch parity.** Arch-neutral APIs only
  (`VMM::current_root_phys()` untags aarch64 TTBR0 ASID; `virt_to_phys_in_pml4`
  is per-arch implemented; `g_user_access_recover_ip` redirect exists on all
  three fault paths: x86 #PF vector 14 `kernel.cpp:2617`, aarch64
  `interrupt_controller.cpp:369/537`, riscv64 `interrupt_controller.cpp:347`).
  No arch/ file changes; identical behaviour on x86_64/aarch64/riscv64.
- **INV-10 — ABI stability.** 48-BYTE fixed layout pinned by static_assert
  offsets; `version = 1`, `struct_size = 48`, reserved zeroed; `arg1` size
  check rejects any other size; existing syscall numbers / `INVALID_ARGS = 2`
  never renumbered.
- **INV-11 — ResourceTracker zero delta.** Static procfs node (no MemPool,
  no tracker calls); new module has no allocation; syscall path allocates
  nothing → every test's snapshot-restore leak check stays 0.

---

## STEP-BY-STEP CHANGES

1. `src/kernel/health/health_status.hpp` (new): add `#pragma once`, GPL header,
   `/// @file`/`/// @brief` doxygen, `#include <types.hpp>`; forward-declare
   `struct TaskControlBlock;` in `namespace kernel`. In `namespace kernel::health`:
   `constexpr uint32_t kHealthMetricsVersion = 1u;`; `struct HealthMetrics` with
   the 7 fields in C1 order (plain, no initialisers); static_assert on
   `sizeof == 48` and `__builtin_offsetof` == 0/4/8/16/24/32/40; declare
   `snapshot()`, `note_watchdog_firing()`, `note_recovery()`,
   `task_is_privileged(const TaskControlBlock &)`, `format_text(char *, size_t,
   size_t &)` with doc comments stating C2 sources (including "deadlock_count
   is 0 until #42 lands its producer") and the INV-4 no-reset rule.
2. `src/kernel/health/health_status.cpp` (new): `#include <kernel/health/health_status.hpp>`,
   `<kernel/task/task.hpp>`; anonymous-namespace `uint64_t g_recovered_count = 0;`
   and `uint64_t g_watchdog_firings = 0;` (constinit optional; must be
   zero-initialised, never reset). `note_watchdog_firing()` / `note_recovery()`
   = single `__atomic_fetch_add(&..., 1ULL, __ATOMIC_RELAXED)` with `(void)` cast.
   `snapshot()`: fill local `HealthMetrics m{}`, `m.version =
   kHealthMetricsVersion`, `m.struct_size = sizeof(HealthMetrics)`,
   `m.deadlock_count = 0` (comment: #42 owner), `m.recovered_count =
   __atomic_load_n(&g_recovered_count, __ATOMIC_RELAXED)`, `m.watchdog_firings =
   __atomic_load_n(&g_watchdog_firings, __ATOMIC_RELAXED)`, reserved 0; return
   `m`. `task_is_privileged(t)`: `return !t.is_user_;`. `format_text(out, cap,
   len_out)`: local bounded decimal writer (uint64_t → reversed digits, no
   library calls), append the four C5 lines in order, each `key=value` plus
   newline; if the next write would exceed `cap`, set `len_out = 0` and return
   `false`; on success set `len_out` (no trailing NUL required inside the
   buffer; caller treats len as authoritative) and return `true`.
3. `src/kernel/syscall/syscall_handlers_health.cpp` (new): includes
   `<kernel/syscall/syscall.hpp>`, `<kernel/syscall/syscall_errors.hpp>`,
   `<kernel/syscall/syscall_helpers.hpp>`, `<kernel/health/health_status.hpp>`,
   `<kernel/task/scheduler.hpp>`, `<kernel/task/task.hpp>`,
   `<kernel/memory/vmm.hpp>`, `<kernel/memory/checked_ptr.hpp>`,
   `<constants.hpp>`, `<kernel/arch/io.hpp>`. Implement
   `uint64_t Syscall::sys_health_status(arg0, arg1, arg2, arg3, regs)` with the
   C3 check order exactly (steps 1-11), the pre-armed `uint64_t words[6] = {...}`
   pack, the `volatile uint64_t *` 0..5 store loop in-frame with
   `g_user_access_recover_ip` armed + `NEXIOS_FAULT_RECOVERY_KEEP(recover_health)`
   before the loop and cleared on both paths, `recover_health:` returning
   `static_cast<uint64_t>(-errors::SYS_ERR_EFAULT)`. File-header doc comment
   states: the C3 copy-discipline rationale (why no `safe_copy_to_user` in v1,
   and the mandatory checked()+safe_copy_to_user rule for any future user
   caller), the privilege predicate, and "no locks, no allocation, never
   blocks". Use `static_cast<uint64_t>(-errors::SYS_ERR_*)` returns (never raw
   -1); NOLINT comment only where a style int-to-ptr cast trip requires it.
4. `src/kernel/syscall/syscall.hpp`: in `enum class SyscallNumber` add
   `HEALTH_STATUS = 107, ///< health metrics snapshot (issue #712): arg0=out
   buffer, arg1=sizeof(HealthMetrics), arg2/3=0; EACCES for user tasks; FULL
   path (not in k_syscall_fast)` before `MAX_SYSCALL`, set
   `MAX_SYSCALL = 108`; declare `static uint64_t sys_health_status(uint64_t,
   uint64_t, uint64_t, uint64_t, uint64_t *);` beside `sys_mem_pressure_recv`;
   append `&Syscall::sys_health_status, // 107 HEALTH_STATUS (#712)` to
   `syscall_table_` after the `sys_mem_pressure_recv` row; add
   `static_assert(syscall_table_[107] == &Syscall::sys_health_status, "slot 107
   must serve HEALTH_STATUS (issue #712)");` next to the existing 105/106
   pins. Touch nothing else in the file.
5. `src/kernel/syscall/syscall_errors.hpp`: insert after `X(FAULT, 3, ...)`:
   `X(EACCES, 13, "Permission denied")`, `X(EFAULT, 14, "Bad address")`,
   `X(EINVAL, 22, "Invalid argument")` with a one-line comment that these are
   §2 errno-shaped values (13/14/22) returned negated; leave all existing
   rows untouched.
6. `src/kernel/task/scheduler_watchdog.cpp`: include
   `<kernel/health/health_status.hpp>`. In `scan_watchdogs_locked` insert
   `health::note_watchdog_firing();` immediately after the `wdog_gen` 0→1 clamp
   (currently lines 411-413) and before the `MemPool::is_block_pinned` check;
   in `fire_stall_watchdog` insert the same call after its `wdog_gen` clamp
   (currently lines 455-457) and before its pinned check. Add a one-line
   comment at each site: "INV-3: one increment per consumed expiry; after the
   disarm+gen handshake so scan/seam cannot double-count."
7. `src/kernel/task/scheduler_tick.cpp`: include
   `<kernel/health/health_status.hpp>`; insert `health::note_recovery();`
   immediately after each of the four oracle increments: `++edf_orphan_rescue_count_`
   (line 675), `++orphan_rescue_count_` (line 714), `++stuck_rescue_count_`
   (line 725), `++ipc_wake_rescue_count_` (line 854). No other edit; no
   control-flow change.
8. `src/kernel/task/scheduler_snapshot.cpp`: include
   `<kernel/health/health_status.hpp>`; insert `health::note_recovery();`
   after `++edf_orphan_rescue_count_;` (line 116).
9. `src/kernel/vfs/procfs.cpp`: include
   `<kernel/health/health_status.hpp>`. Add the `HealthVnode` section after
   the `/proc/pci` block: struct `{Vnode base; char content[192]; uint64_t
   content_len;}`; `health_read` (first statements: current task + magic +
   `health::task_is_privileged(*cur)` else return `VFS_INVALID`; then
   meminfo-style bounded copy from `content + offset`); `health_write`,
   `health_ioctl`, `health_readdir` return `VFS_INVALID`; `health_open`
   returns 0; `health_close` empty; `health_lseek` = `proc_content_seek(...)`
   mirroring `meminfo_lseek`; `health_fstat` sets `st.st_size = content_len`,
   `st.st_mode = S_IFREG`, returns 0; `health_lookup` returns nullptr; static
   `const VnodeOps health_ops` in the exact 12-slot order used by
   `meminfo_ops`; static `HealthVnode health_vnode = {};`. In
   `proc_root_lookup` add after the `"pci"` branch: `if (strcmp(name,
   "health") == 0) { health_vnode.base.parent = &self; return
   &health_vnode.base; }`. In `proc_root_readdir` add an entry for
   `position == 3` (`"health"`, `d_ino = 3`, `++pos`, `return 0`) after the
   `pci` branch and change the PID branch to `uint64_t pid_idx = position - 4;`.
   In `proc_get_root()` after the pci refresh block: `size_t hlen = 0; (void)
   health::format_text(health_vnode.content, sizeof(health_vnode.content),
   hlen); health_vnode.content_len = hlen;` then set `base.ops = &health_ops`,
   `base.ino = 3`, `base.size = hlen`, `base.mode = S_IFREG`,
   `base.private_data = &health_vnode`, `base.parent = &proc_root_vnode`.
   Update the file `@brief` (meminfo, pci, self, pid, health).
10. `src/libc/syscall.h`: add `#define SYS_HEALTH_STATUS 107` after
    `SYS_MEM_PRESSURE_RECV 106` with a one-line comment; change `#define
    SYS_MAX 107` → `108` and rewrite the ABI comment block (lines ~414-421) to
    say MAX_SYSCALL 108 / certified set 0-107 incl. 107 HEALTH_STATUS (#712).
11. Regenerate libc stubs: run `python3 tools/gen_syscall_stubs.py`; the diff
    must add only the `nexios_sys_health_status` declaration/definition (+ any
    header comment number) to `src/libc/gen/nexios_syscalls.{h,c}`; then run
    `python3 tools/gen_syscall_stubs.py --verify` (must pass). If the diff
    shows anything else, stop and report (never hand-edit the pair).
12. `[QE]` `src/kernel/test/test_health.cpp`: replace all 5 stub bodies per
    TEST STRATEGY below, update the doc-blocks (Input/Expect/Depends), keep
    the 5 registrations and `register_health_tests()` name unchanged; include
    `<kernel/syscall/syscall.hpp>`, `<kernel/health/health_status.hpp>`,
    `<kernel/task/scheduler.hpp>`, `<kernel/task/task.hpp>`,
    `<kernel/vfs/procfs.hpp>`, `<kernel/vfs/vfs.hpp>`, `<string.hpp>`; add a
    file-local dispatched-kernel-task helper mirroring `run_syscall_task`
    (`test_syscall.cpp:76`: TaskControlBlock::create(entry, 11, 10),
    Scheduler::add_task, Scheduler::reschedule,
    kernel::test::wait_for_termination_safe, release + drain_zombie_list).
13. `[QE]` `src/kernel/test/test_syscall.cpp`:
    `syscall_abi_surface_mirror_and_version` — line 1087 assert 108; add
    `JARVIS_ASSERT_EQ(107ULL, static_cast<uint64_t>(SyscallNumber::HEALTH_STATUS));`
    before it; update the doc comment (lines 1032-1044, 1066-1072).
14. `[QE]` `src/kernel/test/test_cap_tcb.cpp`: `sys_tcb_surface_and_numbering`
    — replace the literal 107 call (line 2148) with
    `static_cast<uint64_t>(SyscallNumber::MAX_SYSCALL)` (expects
    `(uint64_t)-1` from the bounds check) and line 2159 MAX pin with `108ULL`;
    update comments lines 2114-2123.
15. `[QE]` `src/kernel/test/test_cap_vspace.cpp`: `sys_vspace_map_dispatch_end_to_end`
    — line 1443 MAX pin 108, comment line 1372.
16. `[QE]` `src/kernel/test/test_vfs_procfs.cpp`:
    `procfs_readdir_static_entries` — `Dirent dents[4]`, fourth readdir
    asserts name `"health"` and `d_ino == 3`; `procfs_readdir_lists_task_pids`
    — `uint64_t pos = 4;` and update both doc-blocks.
17. `[QE]` verify `src/kernel/test/test_expected_counts.hpp` rows unchanged
    (no edit expected); if any count differs, the test bodies changed test
    count — fix the bodies, not the table.
18. Build/gate: per-arch builds `tools/meson/build.sh --arch x86_64` (also
    aarch64, riscv64; debug + release legs = 6-leg link green),
    `make check-style` Errors 0; run the classes in TEST STRATEGY.

---

## TEST STRATEGY

- `[QE]` New/real bodies in `src/kernel/test/test_health.cpp` (5 existing
  tests, `servers_health` row stays 5/0/0; the stubs already exist, so the
  stub-first rule is satisfied):
  - `health_syscall_returns_metrics` — dispatched kernel task calls
    `Syscall::handle(HEALTH_STATUS, &buf, sizeof(HealthMetrics), 0, 0, nullptr)`
    with a zeroed stack `HealthMetrics buf`: assert ret == 0, `version == 1`,
    `struct_size == 48`; then `arg1 = sizeof - 1` → `(uint64_t)-22`,
    `arg2 = 1` → -22, `arg3 = 1` → -22, `arg0 = 0` → -14.
  - `health_metrics_fields` — compile-time asserts `sizeof == 48` and
    `__builtin_offsetof` 8/16/24/32/40; valid call leaves `reserved0/1 == 0`
    and `deadlock_count == 0` (documented 0 until #42); invalid-buffer probes
    from the privileged task: `0x1000` (user half) → -14,
    `0xFFFF8000DEADB000` (unmapped kernel half) → -14,
    `0xDEADBEEFCAFEBABE` (non-canonical) → -14, no panic.
  - `health_counters_monotonic` — two consecutive valid calls `m1`, `m2`:
    per-field `m2.x >= m1.x` for all three fields; `deadlock_count == 0` both
    times. No trigger-based deadlock/recovery manufacture (no detector; no
    reset seam exists → only >= / delta assertions, never exact equality on
    the two latches).
  - `health_privileged_only` — dispatched task sets `cur->is_user_ = true`
    (synthetic-user idiom, `test_cap_vspace.cpp:1392` /
    `test_klog.cpp:223`): call with valid buffer → `(uint64_t)-13` (EACCES);
    call with `arg0 = 0` → still -13 (gate precedes arg validation);
    restore `cur->is_user_ = false`; valid call now returns 0.
  - `health_proc_filesystem` — kernel context: syscall → `m_before`;
    `root = vfs::proc_fs.get_root()`; `h = root->ops->lookup(*root, "health")`
    non-null; `fstat` → S_IFREG, `st_size > 0`; `read` full → `nread ==
    st_size`; parse the four key=value lines: `version=1` and the three
    counts each satisfy `m_before.field <= parsed <= m_after.field` (bracket
    from a second syscall call after the read — no exact-equality flake);
    `write` → VFS_INVALID; `lseek SEEK_END` == st_size; gate probe: in a
    dispatched task with `is_user_ = true`, `h->ops->read(...)` returns
    VFS_INVALID (restore flag).
- `[QE]` Test-pin updates listed in AFFECTED FILES (`syscall_core`,
  `cap_tcb`, `cap_vspace`, `vfs_procfs`) — count-neutral edits.
- Existing test classes to run (after implementation, smallest set first):
  `servers_health` (5/0/0), `syscall_core` (ABI pins + dispatch),
  `cap_tcb`, `cap_vspace`, `vfs_procfs`, `vfs_procfs_ops` (procfs op
  contracts adjacency), `scheduler_core` (rescue/watchdog oracles untouched —
  the new increments must not perturb the 12-oracle must-zero gates),
  `task_watchdog` and `watchdog_daemon` (watchdog fire-site adjacency),
  `scheduler_idle` (idle-seam fire path adjacency), `syscall_fuzz`
  (`SyscallFuzzBounds` loops only the safe subset; `SyscallFuzzPrivilege`
  must stay green), `selftest` (boot smoke). Off-x86 parity legs:
  `scheduler_core`, `syscall_core` on aarch64 and riscv64 (the three
  x86-only classes `servers_health`/`vfs_procfs`/`cap_tcb` are not in the
  off-x86 lists — verify 3-arch build+link of all new TUs instead).
- Gate commands: `tools/meson/build.sh` per arch (x86_64/aarch64/riscv64,
  debug + release); `make check-style` (Errors 0);
  `python3 tools/meson/qemu_test.py --arch x86_64 --build debug --class
  <class>` per class above (qemu_test.py appends the test-history row
  automatically); release smoke: `--build release --class syscall_core` and
  `--class selftest` (verify identical behaviour, no CONFIG_DEBUG branch).
- Close criteria: every class above 0 failures; 3-arch debug+release link
  green; `--verify` of gen_syscall_stubs passes; `servers_health` 5/5;
  code audit APPROVED.

---

## SIL 3 / SAFETY RISKS

- **[S1] Privilege bypass through /proc/health.** A world-readable procfs
  node would expose exactly the data the syscall gates behind EACCES —
  mitigation: single predicate `health::task_is_privileged()` gates both the
  syscall (step 2) and `health_read` (INV-6); QE tests assert privileged read
  succeeds and a synthetic-user read returns VFS_INVALID; `lookup`/`fstat`
  expose no data content.
- **[S1] Bad caller buffer pointer → kernel #PF / panic on the privileged
  store.** A null, user-half, wrapping, unmapped, or read-only destination
  must never fault the kernel — mitigation: C3 steps 5-8 (null / user-half /
  no-wrap / live-root probe of both endpoint pages via `VMM::current_root_phys()`)
  plus step 10 fault-armed in-frame 6-word volatile store
  (`NEXIOS_FAULT_RECOVERY_KEEP` before the label, no `memcpy` callee frame,
  latch cleared on both paths, no stac/clac because destination is proven
  kernel-half) → -EFAULT; invalid-buffer probes in `health_metrics_fields`.
- **[S2] Positional syscall-table misroute** (enum/table desync would silently
  dispatch a wrong handler) — mitigation: append-in-order rule (INV-7),
  static_assert on `syscall_table_[107]`, not a FAST member (canary FULL
  path), and the `syscall_core` ABI-surface pin.
- **[S2] Non-atomic / locking / allocating work injected into tick/ISR
  contexts** by the new producers — mitigation: each producer is exactly one
  `__atomic_fetch_add(..., __ATOMIC_RELAXED)` on a .bss word; no lock, no
  log, no allocation, no branch (INV-1/INV-2); sites are post-disarm in the
  lock-free watchdog scan/seam and beside the existing oracle increments.
- **[S2] Double-counting a watchdog expiry** between the tick scan and the
  idle seam — mitigation: both increments sit after `wdog_armed = false` +
  `wdog_gen` clamp; the seam's `task.wdog_gen != expect_gen` early return
  (#324 Tick 3 handshake) leaves exactly one consuming path per arm (INV-3).
- **[S2] procfs readdir position shift breaks enumeration** — mitigation:
  QE updates `procfs_readdir_static_entries` (4 entries) and
  `procfs_readdir_lists_task_pids` (pos 4) in the same change; positions 0..3
  return before `position - 4` so the unsigned subtraction cannot underflow;
  `vfs_procfs` + `vfs_procfs_ops` runs are the gate.
- **[S2] "Monotonic" test flake if a counter can decrease** — mitigation:
  health latches have no reset seam, are not captured by `snapshot_restore`
  and are not derived from `read_sched_oracles()` (which
  `reset_sched_oracles_for_test()` zeroes) — INV-4; QE asserts >= / bracket
  only, never exact equality on the two latches.
- **[S3] ABI struct drift / wrong-size callers** — mitigation: `version` /
  `struct_size` self-describing header fields, static_assert size+offsets,
  `arg1 == 48` hard requirement returning -EINVAL; reserved fields zeroed.
- **[S3] deadlock_count reads 0 and could be misread as "no deadlocks
  occurred"** — mitigation: header comment + issue note state "0 = no detector
  in tree; producer owned by #42"; the field is reserved ABI, never fabricated.
- **[S3] Error-code table additions collide or fall outside the errno
  window** — mitigation: 13/14/22 verified unused in `SYSCALL_ERROR_CODES`
  (C6), all inside −4095..−1 so libc maps them to EACCES/EFAULT/EINVAL via the
  §2 rule; `error_string` extends through the X-macro; `INVALID_ARGS = 2`
  untouched.
- **[S3] Debug/release divergence** — mitigation: no CONFIG_DEBUG /
  CONFIG_ARCH_* branch in any new or edited production code; table row and
  gates unconditional (INV-8); release smoke run on `syscall_core`/`selftest`.
- **[S3] Batch-copy fault / issue-#149 keep-alive pitfall** — mitigation:
  the six output words are packed into locals **before** arming
  `g_user_access_recover_ip`; `NEXIOS_FAULT_RECOVERY_KEEP` sits immediately
  after the latch set with only the bounded store loop between it and the
  label; `volatile` prevents the compiler contracting the store loop into a
  `memcpy` call (callee-frame fault could not resume, issue #177).
- **[S3] aarch64 TTBR0 ASID aliasing in the probe root** — mitigation: use
  `VMM::current_root_phys()` (wraps `vmm_arch_root_phys`, untags ASID) — never
  pass `arch::read_cr3()` straight into `virt_to_phys_in_pml4` (issue #171 P6
  lesson).
- **[S3] ResourceTracker delta from a static procfs node** — mitigation:
  health node is a static vnode (no MemPool::alloc, no track_vnode_*); INV-11;
  resource-tracker check in every `servers_health` test stays 0.

---

## OPEN QUESTIONS

- none — no question blocks implementation. (Deferred, non-blocking, tracked on
  the issue: a future capability to let a user-space supervisor PD read health
  data; v1 gates on the kernel/user trust boundary per the existing
  `syscall_handlers_fs.cpp:64-66` precedent and the issue's EACCES
  requirement.)
