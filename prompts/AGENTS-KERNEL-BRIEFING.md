# Jarvis RTOS — Kernel Architecture Briefing

## Overall Target
A rock-steady freestanding C++20 RTOS. User loads ELF via `runelf` as a strictly
periodic user task under full OS control, with access to all resources (vfat, net,
IPC). Every new task is checked against the Liu-Leyland bound *before* activation
to guarantee schedulability and time constraints. The idle task additionally
verifies OS and user ELF authenticity and runs diagnostic time measurements.

---

## 1. Scheduler — O(1) Bitmap + RMS
- 128-level ReadyQueueManager (`PriorityMap` hi/lo bitmaps + `TaskQueue[]` per level)
- O(1) enqueue/dequeue via bitmap scan (`find_highest_bit`)
- `effective_priority()`: uses `sporadic_server->current_priority()` if server exists, else raw TCB priority
- Task states: IDLE → READY → RUNNING → BLOCKED → TERMINATED
- RUNNING tasks are NOT in the ready queue (`next_task()` only picks READY; RUNNING is skipped)
- `current_task_ptr_` points to the currently dispatched task (updated by ISR epilogue via `scheduler_on_context_switch`)
- Task registry: `AllTasksRegistry` with per-priority intrusive linked lists (`pri_next_`/`pri_prev_`, buckets indexed by `all_bucket_`)

## 2. Deferred Context Switch (CRITICAL GOTCHA)
- `switch_to_task()` atomically publishes three globals:
  - `scheduler_save_rsp_to` = &current->context.rsp (address of current's RSP field)
  - `scheduler_load_rsp_from` = next->context.rsp (value of next's RSP)
  - `scheduler_next_task_id` = next->id
  - `scheduler_load_cr3_from` = next->page_table_ (if userspace task)
- Function returns normally — calling task continues on CPU even if state=BLOCKED
- Actual register switch: performed by ISR assembly (`isr_common`) AFTER `handle_interrupt_c` returns
- **Problem:** `rate_monotonic_schedule()` in the timer ISR calls `switch_to_task()` which OVERWRITES the globals, losing the pending switch. The intended target task is left RUNNING but never on CPU.
- **Fix:** RMS must check `__atomic_load_n(&scheduler_save_rsp_to) != 0` → return early

## 3. Voluntary (reschedule) vs Preemptive (RMS)
- `reschedule()`: called from `sys_receive` (queue empty) or any blocking operation.
  Sets deferred globals → returns → caller continues → `hlt()` → next timer ISR performs switch.
  Uses `arch::IrqGuard` (NOT scheduler_lock_) to avoid blocking the timer ISR's `rate_monotonic_schedule()`.
- `rate_monotonic_schedule()`: called from `on_tick()` in timer ISR context.
  Tries `scheduler_lock_.try_lock()` — if lock is held (test task inside a guarded section), returns early.
  On success: clears pending switch, calls `next_task()`, calls `switch_to_task()` if higher-priority task ready.
  **RMS must NOT override pending voluntary switches.** Check `scheduler_save_rsp_to` first.

## 4. Sporadic Server
- vfsd: `init(2, 10, 0)` — budget=2 ticks, period=10 ticks, bg_priority=0
- iocd: `init(3, 10, 0)` — budget=3 ticks, period=10 ticks, bg_priority=0
- `on_completion()`: schedules replenishment at `activation_time + period_t`, state → IDLE
- `process_replenishments()`: on every timer tick, fires due replenishments, restores budget
- **Does NOT call `set_task_ready()`** — only manages budget, never scheduler task state
- `current_priority()` returns bg_priority when EXHAUSTED, base_priority otherwise
- `consume()`: decrements `budget_remaining_`, transitions to EXHAUSTED at 0

## 5. IPC — Producer/Consumer Daemons
- vfsd (PRI 20, SS(2,10,0)): VFS operations. Blocks in `sys_receive` until IPC message arrives.
- iocd (PRI 20, SS(3,10,0)): I/O device handler. Producer — makes VFS syscalls → sends IPC to vfsd.
- `IPC::send(dest_id, msg)`: pushes to dest's msg_queue, calls `set_task_ready(dest)` if BLOCKED
- `IPC::recv(msg)`: pops from own msg_queue. Returns false if empty.
- `IPC::send_sync(dest_id, msg, reply)`: send + block-wait-for-reply (used by VFS syscall handlers)
- `MessageQueue` per task (allocated in `init_task_common`, freed in `cleanup`). Circular buffer, SpinLock-guarded.
- **Each task has its own msg_queue** — vfsd and iocd receive on their own queues.

## 6. Build & Test Target Usage (MANDATORY — re-read this before every test invocation)
| Entry point | Description |
|-------------|-------------|
| `tools/meson/build.sh [--arch <arch>] [--nolto]` | Configure + build; builddir `build/meson-<arch>[-nolto]` (debug: CONFIG_DEBUG, -Og; release: -O2, no CONFIG_DEBUG) |
| `python3 tools/meson/qemu_test.py --arch <arch> --build <build> --class <class>` | Unified test runner (one QEMU boot per class) |
| `python3 tools/meson/gdb_run.py debug-test --arch <arch> --build <build> --class <class> --gdb-script <script>` | GDB batch surveillance with panic capture |
| `bash scripts/run_all_classes.sh [<arch>] [<build>]` | Full suite (26 runs, one reboot each) |
| `meson test -C build/meson-<arch>` | Registered `meson test` entries (host-side parity/policy tests; kernel gates run via qemu_test.py) |

**Parameters:**
- `<arch>` — `x86_64`|`aarch64`|`riscv64` (default: x86_64)
- `<build>` — `debug`|`release`
- `<class>` — `none` (interactive shell) | `selftest` (CI gate) | `all` (full suite) | `<aggregate>` (22 structural classes, issues #173, #364) | `<name>` (specific class)
- Only valid entry points: the four commands above. Do NOT use bare `meson test --suite` for kernel classes, raw QEMU invocations, or any other pattern.

**Key behaviours:**
- Out-of-tree builds: each `<arch>` × `{lto,nolto}` combo gets its own builddir; reconfiguring with a different `-Db_lto` wipes the builddir (fail-closed LTO rule).
- x86_64 ISO (`nexios-rtos.iso`, `iso-image` target in builddir) boots via GRUB; aarch64/riscv64 boot the kernel ELF directly via `qemu-system-<arch> -kernel`.
- Incremental: `build.sh` reconfigures only when `meson.options`/cross files change; no `clean` needed when switching arch (separate builddirs).
- Per-arch gates: `scripts/run_all_classes.sh` consumes the same per-arch class lists (measured-only green lists; release-measured subsets off-x86); `selftest` boots `safe` on x86 and the per-arch entry lists off-x86; release selftest off-x86 fails loud by design (measured empty — use `run_all_classes.sh <arch> release`).
- Quoting: always quote file paths containing spaces.

**Examples:**
```
tools/meson/build.sh                                                        # build x86_64 debug
python3 tools/meson/qemu_test.py --arch x86_64 --build debug --class none   # interactive x86_64 debug shell
bash scripts/run_all_classes.sh x86_64 debug                                # full debug suite (26 runs, one reboot each)
bash scripts/run_all_classes.sh x86_64 release                              # full release suite
python3 tools/meson/qemu_test.py --arch x86_64 --build release --class selftest  # CI gate
```

- CXXFLAGS: `-std=c++20 -ffreestanding -fno-exceptions -fno-rtti -mno-red-zone -mcmodel=large`
- x86_64 GDB commands: `tasks`, `task <n>`, `regs`, `pml4`, `panicinfo`

## 7. Framebuffer / Terminal
- Physical address from multiboot2 framebuffer tag, mapped to HHDM_OFFSET + phys_addr
- Memory type: UC (Uncacheable) — each byte write goes to PCI bus (extremely slow)
- Typical: 1024×768, pitch 4096, bpp 32, fb phys at ~0x80000000 (PCI MMIO hole)
- `Terminal::clear()` → `memset(fb, 0, pitch * text_h)` — ~3MB UC write
- `Terminal::scroll()` → `memmove(fb, fb + row_size, ...)` — ~2.9MB UC read+write
- `Terminal::draw_char()` → pixel-by-pixel via `put_pixel` — 16×8 glyph = 128 pixel writes
- `Terminal::set_fb_enabled(true/false)` gates all framebuffer rendering
- `Terminal::write()` → `serial_putchar()` FIRST, THEN framebuffer rendering
- STATUS_BAR_ROWS=2, `rows_ = (height / FONT_HEIGHT) - 2`
- **Avoid pixel-by-pixel framebuffer loops in performance-critical paths**
- Framebuffer backend contract (issue #394, replaces the #357 gap): `Framebuffer::backend_name()` is runtime-selected — `"multiboot2"` on x86_64, else virtio-gpu → ramfb → `"none"`. `available()==false` + exactly one WARN only when no backend claims the init; 1280×800×32 PMM backing (boot-time, pre-baseline) with dirty-row `present()` flushes. Gap runs (`QEMU_FB_GPU= QEMU_FB_RAMFB=`) keep the #357 contract: tests branch on `available()` and assert the gap — never silently skip.

## 8. Task TCB (TaskControlBlock)
- Fields: id, parent_id, state, priority, base_priority, period_ticks, deadline_ticks, remaining_ticks
- `kernel_stack` / `kernel_stack_top` / `stack_phys_` — kernel-mode stack (via kslot window in production, HHDM under test)
- `kstack_slot_va_` / `kstack_slot_size_` — kslot window slot (guard page at base, kernel stack above)
- `page_table_` — userspace page table (0 = kernel task, runs in kernel PML4)
- `all_bucket_` — AllTasksRegistry priority bucket index (SCHED-005, O(1) removal)
- `generation` — monotonically-increasing counter for stale-TCB detection in waiter arrays (SYNC-03)
- `msg_queue`, `notify`, `event_group`, `sporadic_server` — per-task resources
- `runq_next_` / `runq_prev_` — intrusive linked-list for O(1) ready queue
- `rq_priority_` — priority bucket in ReadyQueueManager
- `in_ready_queue_` — guard against double-enqueue
- `signal_handlers[MAX_SIGNAL_HANDLERS]` — per-task signal dispatch (init to nullptr)
- `debug_switch_ring[4]` — circular buffer of last 4 context switches (CONFIG_DEBUG only)
- `cwd` / `cwd_vnode` / `fd_table` — per-task filesystem state
- `program_break` / `program_break_start` — heap management

## 9. Context Switch Assembly (isr_stubs.asm, x86_64)
- All 256 ISRs push vector (+ dummy error for no-error vectors) → jmp `isr_common`
- `isr_common`: inc `isr_nesting_depth` → push r15–rax → call `handle_interrupt_c`
- After C handler: cli → load `scheduler_save_rsp_to` → if non-null && nesting==1:
  - `mov [save_to], rsp` (save current RSP to current->context.rsp)
  - `mov rsp, [load_from]` (load next task's RSP)
  - clear `scheduler_save_rsp_to`
  - call `scheduler_on_context_switch` → updates `current_index_` via `scheduler_next_task_id`
  - optional CR3 load (userspace task switch)
- `.restore`: pop rax–r15 → `add rsp, 16` (pop vector+error) → dec nesting → `iretq`
- **Issue #718 (INV-CLR-1/2, INV-APPLY-4):** every runtime arm clear goes through
  `sched_switch::clear_pending_switch_atoms(cpu)` (IrqGuard inside, save-first,
  generation release-RMW last); publishers bump the generation by fetch-add and
  store TLS first inside the masked block from a lock-captured value; the target
  is detached from bitmap/EDF queues at arm and re-enqueued (both-flag guarded) on
  abandon; the validator takes the epilogue-captured generation and returns
  0/1/2/3, with post-validation gen/save/RSP rechecks in all three arches
  (aarch64 gained generation parity). rv64 consumes TLS on a no-arm exit only at
  depth 1 with `save==0 && next_id==MAX` (set_tls_base_err's publication), never a
  pending arm's TLS. The legacy no-arg validator wrapper is test-compat only.

## 10. Kernel Boot Sequence
- `arch_init()` → `memory_init()` → `kernel_init()`
- `kernel_init`: `BufferPool::init()` → `daemon::init()` → `Shell::init()`
- → `reboot_from_table()` (spawns init, vfsd, iocd, user-app from `g_task_defs`
  — the single source of truth for priorities/periods) → idle loop
- Boot task set: init (PID 1, prio 0 background / 10 harness-in-testmode, period
  100), vfsd (prio 20, SS(2,10,0)), iocd (prio 20, SS(3,10,0)), user-app
  (prio 2, aperiodic)
- `init_task_main`: mounts fstab → runs /etc/rc (user-elfs @ prio 2, aperiodic)
  → waits for daemon-ready → runs test suite (raises self to prio 10) → creates
  ksh (prio 2, aperiodic) → reap loop (drops self to prio 0)
- Idle task: `sti` → `1: hlt` → `jmp 1b`. Timer ISR wakes it → RMS picks highest-priority READY task.

## 11. Shell Task (ksh, PRI 2, aperiodic)
- `shell_task_main()`: `init()` → write banner → `while(true) { prompt; readline; parse_and_exec; }`
- prompt: `✓ <cwd> $ ` (UTF-8 checkmark, directory, dollar)
- `readline`: polls COM1 LSR for serial input, `Keyboard::getchar` for PS/2, `arch::pause()` yield
- `init()`: registers built-in commands (help, echo, uptime, clear, pwd, etc.)
- `parse_and_exec()`: dispatches command by name. Add `runelf` for ELF loading.

## 12. Key Gotchas
1. **Deferred switch override** → RMS must NOT override pending voluntary switches
2. **O(1) queue only sees READY** → RUNNING tasks are invisible after lost switch
3. **Sporadic server never wakes tasks** → manages budget only, not scheduler state
4. **Framebuffer is UC MMIO** → pixel loops are extremely slow, avoid in hot paths
5. **`serial_putchar()` is busy-wait** → each byte polls UART LSR bit 5
6. **MemPool doesn't zero** → all allocs must be explicitly initialized (memset)
7. **`Logger::raw_write()` bypasses Terminal** → writes directly to serial UART
8. **`Terminal::write()` → serial FIRST, framebuffer second** → serial always gets output
9. **IPC debug prints behind CONFIG_DEBUG** → silent in release builds
10. **SCHED/RSCHED prints behind CONFIG_DEBUG** → silent in release builds
11. **Liu-Leyland bound warnings are informational** → not enforced by scheduler yet
12. **`sti(); hlt(); cli();` in `sys_receive`** → workaround for deferred switch; may be removable after RMS fix
13. **PMM ownership is alloc-time only** — `free_page()` does NOT modify the owner bit (VULN-004). Freed pages retain their USER/KERNEL owner bit. `free_user_pages()` MUST clear parent page-table entries after freeing child pages to prevent re-walk into reused memory.
14. **kslot vs HHDM stacks** — Kernel tasks in test mode use HHDM direct mapping (no guard page). Production kernel tasks and all user tasks use the kslot window (guard page below stack). The dual-path is ASIL-D-certified safe: test isolation provides equivalent fault containment via full memory rewind.
15. **O(1) free list covers HHDM only** — The PMM free list (VULN-003) only includes pages within the 128MB HHDM window. Pages beyond 128MB are inaccessible via the direct map and are never added to the free list. The bitmap scan fallback is also limited to the HHDM window.
16. **RSP-owner resolution in switch_to_task** — The O(n) scan that resolves the physically-running task by kernel-stack ownership is retained in debug builds and for release-build drift detection. It cannot be removed while mixed kslot/HHDM stacks exist (SCHED-008 was reverted for this reason).
17. **riscv64 x2-IS-sp aliasing in trap asm** — every `sp` write is an `x2` write: `la sp` before the OFF_SP save records the frame (not user sp); recomputing the frame base from `sp` after a conditional `x2` load faults (user_sp−296 is unmapped). Save user-sp via a dead scratch *before* reloading sp; never read sp relatively after an x2 load on the U-path (issue #206).
18. **riscv64 SPP is stale for nested traps** — it records trapped-from, so a nested S-tick inside a U-handler takes the U path over the live frame. `csrci sstatus, 2` as the first trap insn (needs no scratch) forbids nesting, making SPP provably fresh; `sret` restores SIE from SPIE so U-ticks survive (issue #206, closes #219 entry aspect; return-window aspect still open).
19. **TCG wall-clock variance is a known limitation, not a kernel bug** — under QEMU TCG the PIT/APIC/bus/TSC virtual clocks diverge from each other and from host wall (ns up to ~4x fast, ticks ~0.8x wall, cal 250–670 MHz across boots; issue #359, decided DOCUMENT): no boot scalar or tick-servo can be wall-true for all regimes (no sub-second in-guest wall reference; workload-dependent TSC rate). Kernel timeouts are self-consistent (single-domain). Accuracy gate is KVM/HW; TCG `hrt_wall_accuracy_bound` warn-skips on hypervisor. `OVERALL_CAP_S` stays 3600 (not re-tightened without proof). Suite summaries carry `TSC_CYCLES` (TSC never rewinds, unlike snapshot-rewound `ticks_`) for host-side analysis. Per-arch (#384, 2026-10-19): aarch64 (cntpct_el0 @ 62.5 MHz) and riscv64 (rdtime @ 10 MHz) show the same TCG unenforceability (wall bound +28%/+27.6% over, strict assert fails where x86 warn-skips — no CPUID hypervisor equivalent off-x86, QE-owned skip design); bare metal is the only quality gate on all arches, no TCG accuracy enforcement anywhere. `timing_core` off-x86 is blocked by the #356 task-spawn fault (ELR/sepc=0 at first test-task spawn, daemons degraded).
20. **Off-x86 IRQ/timer contracts (issue #349)** — PLIC S-mode context is 1 (`0x0C002080` enable / `0x0C201000` threshold; M-context 0 belongs to OpenSBI, never program it); GICv2 SPIs need ITARGETSR=CPU0 (reset targets are not CPU0) and ICFGR edge only for virtio-mmio (48–79); version from GICD_PIDR2, never TYPER[15:11]. Timer `oneshot`/`periodic` args are coarse ticks at `BootParams::timer_hz` (absolute CVAL/SBI deadlines internally); `remaining()` is coarse ceil gated on the enable bit; riscv64 `remaining*` are hard 0 by S-mode hardware constraint.
21. **Console/RTC/input parity (issue #355)** — riscv RTC is goldfish (`google,goldfish-rtc`) when the DTB provides it, mtime uptime fallback (epoch 1970) otherwise — check `RTC::source_name()`; `L0[0]` on riscv is explicit leaves plus one 4 KiB RTC page, **not** a blanket identity map (VA 0 still faults); console input on aarch64/riscv flows decoder-first (`Keyboard::pump_serial` + ring) then raw Serial; PL011 has no loopback mode (riscv MCR bit 4 only, debug-only, restore unconditionally). **No RX reset on the prompt path** (#545 follow-up: the per-prompt `Keyboard::flush()` destroyed coalesced type-ahead — queued bytes vanish with healthy prompts/ticks and silent counters; type-ahead survives the prompt by POSIX line discipline, `flush`/`reset` are boot-time/test hygiene QUIESCENT-ONLY).
22. **aarch64 barriers are build-gated (issue #309b)** — `CONFIG_TCG_BARRIERS=1` (default) makes `arch::system_barrier()` emit `dmb sy` for QEMU; `=0` emits `dsb sy` for silicon (proof: #397). `dsb_sy()` is unconditional `dsb sy` and was never substituted. Never flip the default without #397's RPi4 evidence; the macro is rejected unless 0/1.
23. **Deferred-switch clear/publish is one protocol (#718)** — never write arm atoms ad hoc: every clear goes through `sched_switch::clear_pending_switch_atoms(cpu)` (save-first, generation release-RMW last), every publisher bump is a fetch-add and stores TLS first in the masked block, the armed target is detached from bitmap/EDF before arming, and the apply validator is generation-carrying (`_gen`, return 0/1/2/3) with post-validation rechecks in every arch epilogue. The no-arg validator is a deprecated test-compat wrapper. A "quick" ad-hoc clear re-opens the H2 partial-clear window this protocol exists to close.
24. **Never do wire I/O under a lock (#718)** — `Logger` routes through `kernel::log::defer_required()` (`console_tx`): with `scheduler_lock_` (own or word), any spinlock, an `IrqGuard`, IRQs off or in an ISR, bytes go to a bounded lock-free ring and drain only at safe points (scheduler-lock release at depth 0, dmesg task loop, a safe Logger call). A host-chardev `outb` inside `scheduler_lock_` was captured holding the lock for 3+ ticks until the INV-APPLY-2 gate failed closed. `panic()` latches emergency direct output on the panicking CPU only; APs keep deferring. Do not bypass `Logger` with raw `arch::Serial` in locked contexts.

## 13. Enforcement Rules (MANDATORY — violations halt and require human input)

### Rule A: Hypothesis-First Checkpoint
Before ANY code edit, output `[HYPOTHESIS] <specific root cause>` and `[EVIDENCE] <plan to prove/disprove>`. Wait for user confirmation before touching any file. No exceptions. This applies even to "obvious" one-line fixes.

### Rule B: No "Pre-Existing" Dismissal
Never claim a test failure is "pre-existing" or "not caused by my changes." Every failure must be investigated and fixed. The only exception is a test that was documented as failing in ROADMAP.md or BUGS.md BEFORE the current session started, AND you have run it on the baseline commit and confirmed the same failure signature.

### Rule C: No Push Suggestions
Never suggest, ask about, or initiate pushing commits. Only push when explicitly told to.

### Known Trap (RESOLVED, #718): `restore_task_fields` identity matching

Historical trap: `remove_task` logged `magic=0xDDDDDDDDDDDDDDDD` with
`[CLEANUP] skip poisoned TCB`, because a test had freed a TCB
(`MemPool::free` fills `0xDD`), the snapshot restored the MemPool bitmap
(the block was live again with `0xDD` content), and the old magic check
skipped restoring it.

Two eras followed: a positional fallback (`j == t_idx`) that restored fields
"regardless of magic", and then - since #718 - **proven identity only**:

- `restore_task_fields` accepts a saved entry for a live task only when
  `saved.magic == TCB_MAGIC && t->magic == TCB_MAGIC && saved.id == t->id &&
  saved.generation == t->generation`. A matching index is never an identity.
- A no-write validation pass over the whole task set must succeed before any
  field or `context` copy; `context` is copied only after that proof, and the
  harness live-RSP re-apply is range-validated.
- Any mismatch emits a bounded `[SNAP-MATCH]` dump, latches
  `snapshot_match_failure_count()` and fails closed
  (`snapshot_match_fail_hook()` is the deterministic test seam; otherwise
  `panic("snapshot task-field match failed")`).

The old recovery is now owned by modern invariants: baseline TCBs are pinned
before MemPool capture, the pinned bitmap survives `restore_pool_meta`,
`MemPool::free` refuses pinned blocks, and `all_tasks_`/`id_table_` are
restored from the same snapshot arrays before the field restore. A bad
magic/id/generation at restore is corruption, never a legal legacy state.
**Never reintroduce positional or magic-skipping matching.**

### Rule D: Debugging Escalation
First attempt: analyze source code and inject targeted instrumentation/logging. If the root cause remains unclear after 3 analysis iterations (going in circles), use GDB batch surveillance (`python3 tools/meson/gdb_run.py debug-test ...`) to gather precise evidence — backtrace, register state, memory values. Do NOT switch back to source speculation once GDB is warranted.

### Rule D1: aarch64 GDB surveillance notes (#235/#236)
`aarch64-elf-gdb` is NOT preinstalled (x86_64/riscv64 GDbs are) — `brew install aarch64-elf-gdb`. For targeted (non-panic) surveillance, launch QEMU manually (`-s -S`, serial to file) and drive `aarch64-elf-gdb build/kernel-debug.elf -batch -x <script>`: breakpoint `commands` with `silent` + `printf` + `continue` give live censuses (fault routes, map/unmap pairs, switch-slot snapshots); `monitor info registers` reads TTBR-era state the stub doesn't expose as registers. Schedule multi-minute `sleep`+poll wrappers — class runs under surveillance take 5-15 min. Do NOT use batch-mode hardware watchpoints on QEMU/aarch64 TCG (stalls the target with no output).

## 14. Catching Stray Writes with lldb Hardware Watchpoints

### Problem
Test-isolation canary corruption (`canary_before`/`nu`/`canary_after` mismatch at
`snapshot_restore` entry) indicates a stray write to the snapshot buffer during the
previous test. GDB 17.2 has batch-mode hardware-watchpoint incompatibilities with
QEMU; use lldb instead.

---

## 14. Test Discipline for Kernel Development

### Targeted class verification (MANDATORY)
- Verify kernel code changes using the **smallest applicable test class**, NOT `run_all_classes.sh`.
- Examples: `storage` for VFS/IPC/daemon changes, `data_structures_buffer_pool` for buffer pool changes, `timing_core` for timer changes, etc.
- `bash scripts/run_all_classes.sh` runs 26 classes and takes **tens of minutes** — only use for full release validation.

### Full-suite log capture (MANDATORY)
- When running `run_all_classes.sh`, always capture the full output:
  ```
  bash scripts/run_all_classes.sh x86_64 debug 2>&1 | tee /tmp/jarvis-full-$(date +%Y%m%d-%H%M%S).log
  ```
- This preserves the complete test log for later inspection (failures, warnings, serial output).
- Without a log file, a truncated terminal buffer forces re-runs — wasteful.