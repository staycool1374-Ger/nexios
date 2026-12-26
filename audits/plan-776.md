# PLAN: #776 — IPC/VFS wait loops restore the caller's pre-existing IF (syscall_path_open unmasks IRQs under IrqGuard; proc_elf 116/117 + STALL)

## Retrieval artifacts
- `graphify query_graph("vfs_channel_client open wait_for_cpl syscall_path_open IRQ guard", bfs, depth=3)`
  — **used**: call-graph neighbourhood of `syscall_path_open()`, `vfs_route_open()`,
  `wait_for_cpl()`, `vfs_chan_bind_remote`/`vfs_chan_mint_remote`, `rpc_once()`,
  `vfs_srv_channel_bind()`, `Notify` wait; **ignored** unrelated VMM/cap/checked_ptr nodes.
- `graphify query_graph("IrqGuard arch::sti interrupt unmask wait loop", bfs, depth=3)`
  — **used**: `irq_guard.hpp` / `IrqGuard` / `irq_was_`, per-arch interrupt controllers, park lock;
  **ignored** `statemachine/*` and test-only nodes.
- `graphify shortest_path("syscall_path_open", "vfs_channel_client::open", max_hops=6)`
  — **no path** (graph labels the client as `open()` at ipc.cpp:7881); **disposition**: fell back to
  direct source read of `syscall.cpp:139-145` → `ipc.cpp:7881-7883` → `vfs_route_open` (ipc.cpp:5411).
- Obsidian `obsidian_search_vault("IrqGuard" | "wait sti restore" | "vfs channel" | "wait loop interrupts sti restore")`
  — **used**: `audits/audit-task-sync-v0.4.2.md` (L-3: IrqGuard restore-if-enabled),
  `audits/design-review-583-code-r1.md` item 6 (all `arch::sti()` sites are "syscall/IPC wait-loops, park
  bodies, guard/IrqGuard restore, task entry, or tests"),
  `audits/design-review-582-r6.md` (trap-row restoration guaranteed by IrqGuard RAII),
  `audits/design-review-194-code-r1.md` (new waits "mirror validated `send_sync_err` discipline");
  **no vault note** covers per-wait entry-IF restoration for the VFS-channel RPC wait.
  **ignored**: 600+ unrelated design-review hits.
- Direct source reads (authoritative for current text): `src/kernel/ipc/ipc.cpp`,
  `src/kernel/elf/elf_loader.cpp`, `src/kernel/test/test_elf_loader.cpp`, `src/kernel/sync/notify.cpp`,
  `src/kernel/sync/park_lock.cpp`, `src/kernel/task/scheduler_tick.cpp`,
  `src/kernel/task/scheduler_switch.cpp`, `src/kernel/arch/hal/irq_guard.hpp`,
  `src/kernel/sync/irq_contract.{hpp,cpp}`, `src/kernel/test/park_seam.hpp`,
  `src/kernel/syscall/syscall.cpp`, `src/kernel/syscall/syscall_handlers_ipc.cpp`,
  `src/kernel/arch/{x86_64,aarch64,riscv64}/hal/io_impl.hpp`,
  `docs/specs/irq-preemption-contract.md` §1/§7/§9, `docs/irqguard-ledger.md`.

## AFFECTED FILES
- `src/kernel/arch/hal/irq_guard.hpp` — add arch-neutral wait-entry IRQ-restore helpers
  (`arch::restore_irq_to_entry(bool)` free function + `arch::WaitIrqRestore` RAII, non-copyable,
  no `irq_guard_depth`/`irq_guard_owner` writes) next to `IrqGuard` (currently lines 171-230).
  Justification: the wait loops must return with the caller's *sampled* pre-wait IF
  (`interrupts_enabled()/sti()/cli()` already exist per arch: x86_64 `io_impl.hpp:298-312`,
  aarch64:169-183, riscv64:124-138), so one shared helper keeps all three arches identical.
- `src/kernel/ipc/ipc.cpp` — `IPC::send_sync_err()` (lines 1009-1396) and
  `IPC::send_sync_bounded_err()` (lines 1406-1700): capture the caller's IF at function entry and
  restore it on every return (replaces the `was_blocked`-gated and unconditional `arch::sti()` exits at
  1140, 1176, 1198, 1251, 1342, 1359 and 1534, 1554, 1579, 1615, 1674 respectively). This is the exact
  route `syscall_path_open()` → `vfs_route_open()` → `rpc_once()` → `vfs_srv_rpc()` → `IPC::send_sync_bounded()`
  takes (ipc.cpp:3668-3689, 3866-3869, 4937-4975, 5411-5549).
- `src/kernel/ipc/ipc.cpp` — `IPC::reply_recv_err()` (lines 1719-1914): identical defect class in the
  same file (unconditional exit `arch::sti()` at 1819, 1866, 1907 + `was_blocked` loop-local gate);
  apply the same entry-IF restore so the idiom is removed from every IPC wait loop in the file.
- `docs/specs/ipc.md` — one short normative paragraph (near line 266 / §"IRQ" refs) stating the wait
  invariant: an IPC/VFS wait entered with IF=0 (IrqGuard / syscall-trap entry) returns with IF=0; an
  IF=1 caller returns with IF=1; the in-loop `sti/hlt/cli` yield is the only IF widening and it is
  bounded to the wait. (Docs are part of the audit surface; text-only.)
- Explicit non-scope (do NOT touch): `src/kernel/test/**` (QE-owned), `src/kernel/sync/notify.cpp`,
  `src/kernel/sync/park_lock.cpp`, `src/kernel/task/scheduler_tick.cpp`/`scheduler_switch.cpp`
  (verified compliant, see INVARIANTS), `wait_for_cpl()` (ipc.cpp:6706-6806 — already restores
  `irq_on_entry`, see RISKS for the separate IF=0 spin hazard), `syscall_handlers_ipc.cpp`
  sys_receive/sys_recv_fast, `sync_srv.cpp`, `timer_srv.cpp`, `syscall_handlers_posix_time.cpp`,
  `syscall_handlers_thread.cpp`, `proc_svc.cpp`, `cap.cpp` (same idiom, trap-entry callers — see
  RISKS/follow-up), config knobs, ABI, test counts.

## INVARIANTS & CONCURRENCY BOUNDARIES

### Root cause (verified by code reading; corroborates the QE probe)
1. `test_elf_loader.cpp:548` takes `arch::IrqGuard irq_guard{}` (depth 1, IF=0 after `cli()`,
   `irq_guard.hpp:191`) around `ElfLoader::request_load("/tmp/loadmulti.elf")` (line 549).
2. `elf_loader.cpp:170` (`request_load`) runs the existence probe `syscall_path_open(path, vfs::O_RDONLY)`
   **inside** that guard (deliberately, before its own `IrqGuard` at line 189).
3. `syscall.cpp:139-145` → `vfs_channel_client::open()` (ipc.cpp:7881-7883) → `vfs_route_open()`
   (ipc.cpp:5411). For `/tmp/...` `backend_for()` = TMPFS (ipc.cpp:5082-5084); the file is a regular
   file, so `remote == true` (ipc.cpp:5484-5486) and the path performs RPCs through
   `vfs_srv_resolve` (5425), `vfs_srv_open_meta` (5477), `vfs_chan_mint_remote` (5492) and
   `vfs_chan_bind_remote` (5495 → 7085 `vfs_srv_channel_bind` → 4961 `rpc_once`), each via
   `vfs_srv_rpc` (ipc.cpp:3668-3689) → `IPC::send_sync_bounded(pid, msg, raw, kRpcGuardTicks)`
   → `IPC::send_sync_bounded_err()` (ipc.cpp:1406).
4. Inside `send_sync_bounded_err()` the caller publishes `reply_wait`, sets
   `cur->state = BLOCKED` + `dequeue_ready` under `publish_guard` (ipc.cpp:1629-1662), then:
   - `Scheduler::try_direct_switch()` is refused at `scheduler_switch.cpp:1477`
     (`irq_guard_depth_own() != 0`; the DEBUG waiver `direct_switch_ctx_waivable`/
     `park_ctx_waivable` additionally requires the owner-token mismatch and, for park,
     `IF==1` — `park_seam.hpp:29-31` — neither holds under the test's own guard);
   - `Scheduler::reschedule()` (1693) denies the park: `resched_park_gate_base`
     (`scheduler_tick.cpp:1606-1643`) sets bit 2 at line 1627 (`irq_guard_depth_own()!=0 && !waived`),
     so `resched_park_until_dispatched` is skipped (scheduler_tick.cpp:1962-1964) and reschedule
     returns without parking;
   - the wait leg then executes `arch::sti(); arch::hlt(); arch::cli();` **unconditionally**
     (ipc.cpp:1696-1698; same in send_sync_err at 1113-1115 and 1390-1392), and every slow-path
     exit calls `arch::sti()` guarded only by the loop-local `was_blocked` flag (1534, 1554, 1579,
     1615, 1674; send_sync_err 1140, 1176, 1198, 1251, 1342, 1359). `was_blocked` records "the loop
     blocked at least once", **not** the caller's pre-existing IF. On aarch64 `arch::sti()` is
     `msr daifclr, #2` (io_impl.hpp:173-175) — it clears DAIF.I unconditionally.
   Result: `syscall_path_open()` returns fd=0 with IF=1 although the caller held IF=0 — exactly the
   QE probe `[QE-PROBE] open fd=0 if=1 depth=1`.
5. `elf_loader.cpp:189` `arch::IrqGuard irq_guard{}` therefore samples `irq_was_ = true`
   (irq_guard.hpp:177); it sets `state_ = VALIDATING` (214), readies the loader (226,
   `kLoaderPriority = 15` > harness 10 — elf_loader.hpp:76) and its destructor executes
   `if (irq_was_) sti();` (irq_guard.hpp:218-219), re-enabling IRQs inside the guarded scope
   (and again after return). The next timer tick dispatches the prio-15 loader →
   `ElfLoader::task_main` → `run_load()` (elf_loader.cpp:1249/1443) advances `state_`
   VALIDATING→MAPPING; the verify at `test_elf_loader.cpp:552` fails; the abort skips
   `request_cancel()` (554) so the in-flight load never cancels and the following
   `wait_loader_idle()` (557 / `ENSURE` 1205) stalls → the observed STALL.
6. Why x86_64 control passes: `/tmp` resolves without the caller reaching the blocking leg
   (`was_blocked == false` / reply already present), so none of the unconditional `arch::sti()`
   exit sites execute. The defect is timing-conditional on every arch; the off-x86 scheduling
   reaches it deterministically. (No arch-specific route difference was found: `CONFIG_VFS_SRV`
   defaults to 1 for all arches — nexios_config.h:2242-2243 — and `backend_for("/tmp")==TMPFS`
   for all.)
7. Verified-compliant neighbours (do not change):
   - `wait_for_cpl()` (ipc.cpp:6706-6806) snapshots `irq_on_entry = arch::interrupts_enabled()`
     at 6713 and only re-enables when `irq_on_entry` (6738, 6799) — it never unmasks an IF=0
     caller (precedent for this fix, as does `sync_srv.cpp:235-247, 378`).
   - `Notify::wait()` (notify.cpp:146-216): `IrqGuard` at 159 restores entry state; the
     `if (arch::interrupts_enabled())` branch (197-215) rolls back without unmasking for IF=0.
   - `Scheduler::reschedule()` (scheduler_tick.cpp:1783-1965) + `resched_park_until_dispatched()`
     (1699-1756): captures `resched_entry_if` (1840) and restores it at 1752-1755.
   - `ParkLockGuard`/`park_window()` (park_lock.cpp:137-198, 691-789): `take_success`
     repairs IF to `entry_if` (116-127); the park gate denies on a live own guard (221-242).

### Invariants that must hold after the change
- **INV-776-1 (entry-IF restoration):** every task-context IPC/VFS wait in `send_sync_err`,
  `send_sync_bounded_err`, `reply_recv_err` returns with `arch::interrupts_enabled()` equal to its
  value at function entry, on all three arches. In particular a caller holding `arch::IrqGuard`
  (depth ≥ 1, IF=0) observes IF=0 immediately after the wait, so an enclosing `IrqGuard`'s
  `irq_was_` sample stays `false` and no thread can be dispatched inside the guarded scope.
- **INV-776-2 (IF=1 callers unchanged):** a caller entering with IF=1 still leaves with IF=1
  (restore is idempotent `sti()`); normal syscall/scheduler wake paths are byte-equivalent for
  IF=1 callers.
- **INV-776-3 (in-loop widening is bounded to the wait):** the `sti(); hlt(); cli();` yield remains
  unconditional inside the wait leg (single-core: a BLOCKED waiter with IF=0 can never be woken —
  the timer tick is the only wake source, and `Scheduler::reschedule()` does not park when the
  park gate denies under a live guard). The widening ends at `cli()` on every loop iteration; the
  exit restore is owned by the RAII scope, never by the loop-local `was_blocked`.
- **INV-776-4 (no depth/owner perturbation):** `WaitIrqRestore` must NOT increment
  `irq_guard_depth[]`/`irq_guard_owner[]` (park gate `resched_park_gate_base` bit 2/bit 4,
  direct-switch gate scheduler_switch.cpp:1477 and `deny_reason()` park_lock.cpp:221-242 read them
  — a phantom depth would change admission for the whole wait) and must not mask at entry
  (unlike `IrqGuard`). It is an exit-restore primitive only.
- **INV-776-5 (direct-switch trigger sti retained):** the `arch::sti()` immediately before
  `arch::sched_apply_trigger()` (ipc.cpp:1373, 1685, 1879) stays: the trigger (self-IPI/SGI) must
  be deliverable; the RAII scope restores the entry IF on whichever path actually returns.
- **INV-776-6 (no new lock / no lock-order change / no dynamic allocation):** no lock take added,
  no IRQ-off window added, no allocation; wait functions stay `noexcept`; RAII dtor is noexcept.
- **INV-776-7 (cross-arch parity):** only arch-neutral shared C++ (ipc.cpp, irq_guard.hpp);
  `interrupts_enabled()/sti()/cli()` are existing per-arch HAL inline functions on x86_64/aarch64/
  riscv64; no asm or ABI change; all three arches build/link debug+release.

## STEP-BY-STEP CHANGES
1. `src/kernel/arch/hal/irq_guard.hpp` (after the `IrqGuard` class, ~line 230): add
   - `/// @brief Restore a caller-sampled IRQ state after a wait (no guard semantics).`
     `inline void restore_irq_to_entry(bool entry_irq_enabled) noexcept { if (entry_irq_enabled) arch::sti(); else arch::cli(); }`
   - `class [[nodiscard]] WaitIrqRestore`: ctor `noexcept : entry_irq_enabled_(interrupts_enabled()) {}`;
     dtor `noexcept { restore_irq_to_entry(entry_irq_enabled_); }`; copy/move deleted; private
     `bool entry_irq_enabled_;`. Doxygen note: exit-restore only, never masks at entry, never
     touches `irq_guard_depth`/`irq_guard_owner` (INV-776-4); use only in wait functions that
     already own `sti/hlt/cli` (#776). Keep ≤80 columns, clang-format, no new includes.
2. `src/kernel/ipc/ipc.cpp` `IPC::send_sync_err()` (line 1009): insert
   `arch::WaitIrqRestore wait_irq{};` as the first statement of the body (before line 1015
   `bool passive_target`), comment "#776: exit restores the caller's pre-existing IF (IrqGuard /
   trap entry)". Then delete the exit `arch::sti()` calls at lines 1140, 1176, 1198, 1251, 1342,
   1359 — keeping every other statement of those blocks (`cur->state = TaskState::RUNNING;`,
   `cur->remaining_ticks = cur->period_ticks;`, `dequeue_ready` etc.) verbatim; rewrite the
   "# Issue #513: restore IRQ-on" comments to "#776: exit IF restore is owned by wait_irq". Leave
   untouched: the in-loop yields at 1113-1115 and 1390-1392, and the direct-switch `arch::sti();`
   at 1373 (INV-776-5). Keep `was_blocked` for its remaining non-IRQ uses (`remaining_ticks`,
   the generation-gate in `dest_gone`).
3. `src/kernel/ipc/ipc.cpp` `IPC::send_sync_bounded_err()` (line 1406): same treatment — insert
   `arch::WaitIrqRestore wait_irq{};` at line 1410 (first body statement, before `passive_target`),
   delete exit `arch::sti()` at 1534, 1554, 1579, 1615, 1674, keep the in-loop yields at
   1504-1506 and 1696-1698 and the direct-switch `arch::sti()` at 1685, update comments.
4. `src/kernel/ipc/ipc.cpp` `IPC::reply_recv_err()` (line 1719): same treatment — construct
   `arch::WaitIrqRestore wait_irq{};` at the top of the function body (after the `cur` null
   check is fine, but prefer the very first statement so every early return is covered), delete
   the exit `arch::sti()` at 1819, 1866, 1907, keep the yields at 1789-1791, 1798-1800, 1808-1810,
   1856-1858, 1888-1890, 1897-1899 and the direct-switch `arch::sti()` at 1879.
5. Static self-check: `git diff --stat` lists only `src/kernel/arch/hal/irq_guard.hpp`,
   `src/kernel/ipc/ipc.cpp`, `docs/specs/ipc.md`; grep verification:
   - `rg -n "WaitIrqRestore" src/kernel/ipc/ipc.cpp` → exactly 3 constructions;
   - every remaining `arch::sti()` in those three functions is either an in-loop yield or a
     direct-switch trigger line (enumerate them in the audit note; expected: send_sync_err 1113,
     1373, 1390; send_sync_bounded_err 1504, 1685, 1696; reply_recv_err 1789, 1798, 1808, 1856,
     1879, 1888, 1897);
   - `rg -n "was_blocked" src/kernel/ipc/ipc.cpp` → no `if (was_blocked) ... arch::sti()` left;
   - `rg -n "irq_guard_depth|irq_guard_owner" src/kernel/arch/hal/irq_guard.hpp` → WaitIrqRestore
     touches neither.
6. Docs: in `docs/specs/ipc.md` add 3-5 lines under the wait-model section (near the existing
   "Spin-wait: the reply wait is a `hlt()` loop" line 84 and the §"IRQ" cross-refs at 266-282)
   stating INV-776-1/2/3 and referring to `arch::WaitIrqRestore`
   (`src/kernel/arch/hal/irq_guard.hpp`), and update the sentence in
   `docs/specs/irq-preemption-contract.md` §1 rule (b)/§7 if the coder is allowed docs edits —
   **docs only, no normative weakening**: wait loops that unmask must now restore the sampled
   entry IF rather than assume IF=1 on exit. (If the audit lane prefers, keep this to
   `docs/specs/ipc.md` and record `irq-preemption-contract.md` as follow-up.)
7. Build + style gates: `tools/meson/build.sh` for `build/meson-x86_64`, `build/meson-aarch64`,
   `build/meson-riscv64` and the three `-release` dirs (debug+release, all three arches link);
   `python3 tools/validate_style.py` → `Errors: 0`; `make check-style` Passed;
   `python3 tools/sched_lock_scan.py --root . --gate --baseline audits/sched-lock-baseline-722.txt`
   (no new lock); `python3 tools/meson/check_footprint.py --root . --manifest
   tools/meson/footprint-manifest.txt` (code size delta must be tiny / manifest-consistent).
8. Post-edit: `graphify update .`; commit referencing `#776`; produce
   `git diff main -- src/kernel/arch/hal/irq_guard.hpp src/kernel/ipc/ipc.cpp docs/specs/ipc.md > audits/pending_patch.diff`
   and send to the SIL 3 code auditor (production change → mandatory). Apply any
   `audits/rejected_patch.diff` verbatim and re-audit until APPROVED; post the report path +
   `DECISION: APPROVED|REJECTED` as an issue comment.

## TEST STRATEGY
- Primary regression (existing tests; exact commands):
  - `python3 tools/meson/qemu_test.py --arch aarch64 --build debug --class proc_elf`
    → expect `FAILED: 0`, `loader_cancel_mid_load` PASS, **no** `RESULT: TIMEOUT`/STALL,
    `PASSED` count unchanged from the pre-fix run (QE measured 117 tests on aarch64 debug;
    never accept a reduced count). Run ≥3 consecutive times (deterministic-repro + STALL control).
  - `python3 tools/meson/qemu_test.py --arch riscv64 --build debug --class proc_elf`
    → expect `FAILED: 0`, same test count as pre-fix riscv64 run, no STALL (≥2 runs).
  - `python3 tools/meson/qemu_test.py --arch x86_64 --build debug --class proc_elf`
    → expect 117/117 PASS (control; unchanged from QE's 117/117).
  - Adjacent wait/syscall regression classes (x86_64 debug): `ipc`, `core_syscall`, `core_sync`,
    `servers`, `synchronization_irq_guard` (7 tests, IF save/restore incl. nested),
    `testrunner`; aarch64 debug: `ipc`, `core_syscall`, `storage`, `servers`, `core_sync`
    (or the arch list from `python3 tools/meson/list_tests.py aarch64 debug`); riscv64 debug:
    `storage`, `servers`, `arch_riscv64`, `hal`. Every run appends its
    `src/kernel/test/<prefix>-testhistory.txt` row via `test_history.py` (never hand-edit).
- New tests (QE-owned on `testbed`; DEV must not edit `src/kernel/test/**` — specify as QE
  request, stub-first per PROMPT-dev):
  - Stub 1 `irq_guard_vfs_open_preserves_if` — class `proc_elf` (guard: `PRE: vfsd, iocd`,
    debug-only like `loader_cancel_mid_load`): create a small `/tmp/ifprobe.elf` via the existing
    fixture `write_file`; `{ arch::IrqGuard g{}; JARVIS_ASSERT(!arch::interrupts_enabled());
    int fd = kernel::syscall_path_open("/tmp/ifprobe.elf", vfs::O_RDONLY);
    JARVIS_ASSERT(fd >= 0); JARVIS_ASSERT(!arch::interrupts_enabled()); // exit-IF invariant
    /* same check after vfs_channel_client::stat_path(...) */ ...; }
    JARVIS_ASSERT(arch::interrupts_enabled() == if_before_guard);` teardown: close fd,
    `cleanup_file`, ResourceTracker delta 0.
  - Stub 2 `ipc_send_sync_preserves_entry_if` — class `ipc` (or `proc_elf` if ipc needs x86
    paths; state the class choice in the issue): with a peer server task (reuse the vfsd/iocd
    fixture or a minimal reply task), call `IPC::send_sync_bounded` / `IPC::send_sync_err`
    (a) inside `arch::IrqGuard` → assert IF==0 on return while still in the guard, and IF
    restored after the guard exits; (b) control with IF=1 (no guard) → assert IF==1 on return.
    Include a `wait_for_cpl`-route variant (`vfs_channel_client::lseek`/`read` on the channel
    fd) only if QE can make it deterministic; otherwise leave a documented gap note, never a
    weakened assertion.
  - Optional test-side comment refresh: `test_elf_loader.cpp:542-547` currently claims "nothing
    in this scope waits on a tick" — false (the VFSD open/stat RPC blocks with the transient
    in-wait unmask). QE should restate the contract: the RPC preserves the pre-existing IF=0 on
    return (INV-776-1); asserts at 550/552 stay unchanged in strength.
  - Expected-count table: any added test requires the QE-owned
    `src/kernel/test/test_expected_counts.hpp` row update + dump-counts recompute; QE decides
    whether to add the guard test to an existing x86-only class (`synchronization_irq_guard`,
    currently 7/0/0) or to a cross-arch class — do not change counts from DEV.
- Host/build gates: `python3 tools/validate_style.py` Errors 0; 3-arch debug+release builds;
  `meson test -C build/meson-x86_64 --suite host`; `sched_lock_scan.py --gate` 0 new;
  `check_footprint.py` pass. Diff contains no `src/kernel/test/**`, no config/ABI changes.
- Station/local note: local TCG is sufficient for this class (aarch64 debug was deterministic in
  QE's local runs); if a station (KVM) confirmation is requested, run the same three `proc_elf`
  commands there and record the testhistory rows.

## SIL 3 / SAFETY RISKS
- [S1] Wait loops unmask IRQs under a live `arch::IrqGuard` (the defect): any masked critical
  section calling VFS channel IPC silently loses IRQ exclusion, dispatches a higher-priority task
  mid-section (loader advanced VALIDATING→MAPPING) and fails/stalls — mitigation: entry-IF
  restore via `arch::WaitIrqRestore` in all three wait functions; RAII guarantees every return
  path (no `was_blocked` gate); QE stub tests assert IF==0 inside the guard after the RPC and
  `proc_elf` on all three arches.
- [S1] Changing the exit IF for syscall-trap callers from 1 to 0 (trap entry is IF=0 on all three
  arches — `irq-preemption-contract.md` §1) could break a caller that implicitly relied on IF=1
  after a wait — mitigation: enumerated consumers (`sys_send_sync` syscall_handlers_ipc.cpp:324
  does only checked_ptr copies afterwards; `vfs_srv_rpc`/VFS daemons run at IF=1 so restore is
  `sti()` = unchanged; the trap epilogue restores user flags via eret/iretq/sysret). Run the
  `ipc`/`core_syscall`/`servers`/`proc_elf` classes on x86_64+aarch64 and the riscv64 list; if
  any regression appears, do not widen the fix — re-diagnose.
- [S1] `WaitIrqRestore` perturbing guard bookkeeping could flip park/direct-switch admission ->
  new deadlocks — mitigation: INV-776-4 (no depth/owner write, no entry mask); static grep check
  in step 5; park/direct-switch predicates untouched.
- [S2] Transient in-wait unmask still exists (INV-776-3): a blocking VFS RPC under an IrqGuard
  widens the critical section for the duration of the `hlt` sleep. This is inherent on a
  single-core kernel (a BLOCKED waiter with IF=0 can never be woken; the tick is the only wake
  source and the park gate denies under a live guard). Mitigation: invariant is exit state;
  document in `docs/specs/ipc.md`; QE updates the false premise in
  `test_elf_loader.cpp:542-547`. A caller must not treat an IrqGuard around blocking VFS I/O as
  exclusion from preemption — hardening note for the doc.
- [S2] Missed exit site in one of the wait functions (forgetting to delete an `arch::sti()`) —
  mitigation: RAII restore makes leftover `sti()` still re-masked at return when entry IF=0 (the
  dtor runs `cli()`), and step 5 greps enumerate the remaining `sti()` sites explicitly for the
  auditor.
- [S2] `wait_for_cpl()` latent hazard (NOT fixed here): its exit IF handling is compliant
  (ipc.cpp:6713/6738/6799), but if entered with IF=0 its loop calls `Notify::wait()` which takes
  the IF=0 rollback path (`notify.cpp:197-215`) and returns without blocking, while no tick can
  set `recv_timed_out` → unbounded busy spin (loop at ipc.cpp:6745-6778). Not reachable in this
  repro (open/stat use `rpc_once`, not `wait_for_cpl`). Mitigation: record a follow-up issue
  (bounded fail-closed or entry-IF-restoring yield in `wait_for_cpl`); do not silently widen this
  patch.
- [S2] Same `was_blocked`/`sti` idiom exists in other wait loops outside the reachable route:
  `syscall_handlers_ipc.cpp` `sys_receive` (131, 147, 225, 243) and `sys_recv_fast` (426, 441,
  466, 533, 540, 556, 580, 596), `sync_srv.cpp:247`, `timer_srv.cpp:295/316/345/399/406`,
  `syscall_handlers_posix_time.cpp:243/598`, `syscall_handlers_thread.cpp:603`,
  `proc_svc.cpp:437`, `cap.cpp:1559`. Those are trap-entry or user-task-only paths (IF=0 entry,
  eret/iret restores user IF). Mitigation: `reply_recv_err` fixed in this patch (same file/class);
  file a follow-up issue to convert the remaining loop exits to the same entry-IF restore and
  verify on all three arches; do not bundle them here.
- [S2] `irq_contract::check_wait_ctx()` (violation class C2: "sti-owning wait with live depth, no
  DeclaredWaitScope") is defined in `sync/irq_contract.cpp:81` but has **no call site** in the
  tree (grep: only declaration/definition) — the detector that should have flagged this class is
  unwired. Mitigation: record a follow-up issue to wire C2 into the wait loops (with the
  DeclaredWaitScope rows) or retire the dead check; out of scope for #776 (do not add enforcement
  in a bugfix patch without its own audit).
- [S3] Cross-arch drift — only arch-neutral shared C++ (`irq_guard.hpp`, `ipc.cpp`); all three
  arches build debug+release and the arch test classes are exercised.
- [S3] Docs drift — `irq-preemption-contract.md` §1 rule (b) still says a wait loop "owns the IRQ
  state (syscall/trap entry ...)" and re-enables; after #776 a wait loop restores the sampled
  entry IF (like rule (c)). Mitigation: update `docs/specs/ipc.md` in this patch and record the
  `irq-preemption-contract.md` §1/§7 wording update (docs-only) for the same commit or a tracked
  follow-up — never weaken the normative rules.
- [S3] Test-history/count bookkeeping — every run appends a row via `test_history.py`; QE owns
  `test_expected_counts.hpp`; DEV does not edit test trees.

## OPEN QUESTIONS
- Scope of the idiom sweep: include only the three IPC wait functions in `ipc.cpp` (recommended,
  minimal blast radius for a deterministic off-x86 failure), or also convert the syscall-trap wait
  loops (`sys_receive`/`sys_recv_fast`/`join`/`sync_srv`/`timer_srv`/`posix_time`/
  `proc_svc`/`cap`) to entry-IF restore in this cycle? Plan assumes the minimal scope plus a
  tracked follow-up issue.
- Should the two QE stub tests land in `proc_elf` and `ipc` (changing `test_expected_counts.hpp`
  rows), or be folded into the existing x86-only `synchronization_irq_guard` class to avoid
  off-x86 count-table churn? QE decision; no DEV test edits.
- Is a station (KVM) `proc_elf` confirmation required in addition to local TCG for the close
  verdict (QE reported deterministic local aarch64 debug), or do the 3 local runs suffice?
