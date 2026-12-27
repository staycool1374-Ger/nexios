# PLAN: #785 — Off-x86 test-mode console wire must not wake drv-serial (stray READY/queued prio-20 daemon breaks core_sched)

Scope: DEV lane, production only (src/kernel/log/console_tx.cpp). Branches: all three arches
(the test-active wire fast path is generalized from x86_64 to aarch64/riscv64). Fixes:
test 6 scheduler_preemptive_priority (test_scheduler.cpp:320 next == high) and test 20
scheduler_evict_queued_current_drops_safely (:819 !victim->in_ready_queue_) — both caused by
drv-serial (id 7, prio 20) being woken into READY/queued by Logger test output; and test 30
sched_term_publish_irq_masked (its switch_away_from_terminating publishes next_task_id, which
is stolen by the same stray READY drv-serial). No test edits (QE-owned).

Retrieval artifacts (audit check 7):
- graphify query "ProgramRegistry register_program Shell cmd_set cmd_shift SYS_FRAME_MAP Slot":
  used — while tracing console_tx notify chain, cross-confirmed wire_putc/wire_puts sink is the
  only Logger wire path and no other daemon notify originates there; ignored for the fix.
- graphify query "FrameUserMap preallocate_user_window ..." and "ResourceTracker track_fd_add
  ..." (used: confirmed drv-serial SDF role/taskdefs and console_tx symbols; ignored the rest).
- obsidian search_vault(vault=jarvis, "serial wire test active notify drv-serial"): 0 matches;
  source read as authoritative.
- Direct source evidence: src/kernel/log/console_tx.cpp:74-99 (wire_putc), 101-131 (wire_puts):
  x86_64-only `#if defined(CONFIG_ARCH_X86_64) #if CONFIG_DEADLINE_MONITOR_TASK if
  (Scheduler::is_test_active()) arch::QemuDebugcon::putc/putc/write; return;` fast path; off-x86
  falls through to `serial_client::tx_write()` (line 92/126) → serial_tx_push_bytes(..., true)
  (515-570) → serial_tx_notify_pd() (502-513: `srv->notify.notify(kSerialTxNotify)` +
  `driver_client::pd_wake(SERIAL)`) → drv-serial READY→enqueued at prio 20 during test bodies.
- Local evidence (ONLY valid pre-fix evidence): /tmp/785-aarch64-core_sched2.log — lines
  144-148 (stranded READY rescued #0x1 id=0x7 eff=0x14 + test 6 FAIL :320), 205-209 (test 18
  rescue), 218/223 (test 20 FAIL :819), 406 (test 30 FAIL), 552/627 (re-run shows same pattern).
  EVIDENCE WARNING: /tmp/783-x86-storage.log is NOT valid x86_64 core_sched evidence — it was
  captured while a concurrent local aarch64 core_sched run shared
  /tmp/jarvis-meson-jarvis/serial.log, so any core_sched lines in it (including 1951/2022) are
  cross-run contamination. No pre-fix x86_64 core_sched claim is made; x86_64 core_sched is a
  post-fix control run only (see TEST STRATEGY).

## AFFECTED FILES
- src/kernel/log/console_tx.cpp — wire_putc() (lines 74-99) and wire_puts() (101-131): replace
  the x86_64-only test-active QemuDebugcon branch with an all-arch test-active branch that
  routes to a raw-UART sink (x86_64: arch::QemuDebugcon::putc/write; aarch64/riscv64:
  arch::Serial::putchar/puts), never through serial_client::tx_write(), so no
  serial_tx_notify_pd() / Notify / pd_wake occurs in test mode.
- (verify only, no edit) src/kernel/log/console_tx.cpp serial_tx_push_bytes()/serial_tx_notify_pd()
  (502-570), try_tx_putc() (615-625, allow_notify=false already), flush_before_exit() (1873-1886),
  tx_flush_ack() (751); src/kernel/log/console_tx.cpp:1411-1445 (ALT log wire) — check whether
  that TU section has the same split (it already routes Arch::Serial for non-x86);
  src/kernel/ipc/pd_registry.cpp:708 serial_tx_test_phys() (unchanged);
  src/kernel/task/taskdefs.cpp:416-417 drv-serial taskdef (prio 20, period 10).
- No change to drv-serial, serial-pd, scheduler, or the rescue sweep.

## INVARIANTS & CONCURRENCY BOUNDARIES
- INV-WIRE-1 (single wire, no daemon side effect in test mode): while
  Scheduler::is_test_active(), wire_putc/wire_puts MUST NOT call serial_client::tx_write(), so
  neither `srv->notify.notify(kSerialTxNotify)` nor `driver_client::pd_wake(PdRole::SERIAL)`
  can run from a Logger/console emit inside a test. No scheduler queue mutation from the wire
  path (no READY/enqueue of drv-serial) — this is what makes tests see only their fixtures.
- INV-WIRE-2 (capture preserved): the raw sink still writes the identical bytes to the same
  UART/QEMU serial line the harness log captures; s_wire and serial_client::note_wire_bytes()
  are incremented exactly as before (both branches keep the accounting calls), so
  wire-byte/gate tests keep observing counts.
- INV-WIRE-3 (test-verdict + #777 flush contract): verdict output goes through the same wire
  (inflight flush contract unchanged: flush_before_exit()/tx_flush_ack() still drains anything
  in the TX ring). In test mode the ring is not appended to by the wire, so tx_flush_ack sees
  an empty/quiet ring and returns promptly; the #777 timer-disarm fail-closed behaviour
  (system_tick_armed() gate in tx_flush_ack/ensure_bound) is untouched. Any ring entries pushed
  before the test (boot/daemon) are still drained by the existing flush.
- INV-WIRE-4 (no lock/re-entrancy change): the new branch is the same lock-free, allocation-free
  shape as the x86 one (arch::Serial::putchar/puts uses the arch UART MMIO/port; no Logger
  re-entry, no spinlock, safe from the same contexts the fast path already covers).
- INV-WIRE-5 (build parity): guarded by the SAME `#if CONFIG_DEADLINE_MONITOR_TASK` that
  guards the existing x86 fast path (matching it exactly; the knob is arch-neutral and defaults
  to 1 in src/kernel/nexios_config.h:1419-1420 `#ifndef CONFIG_DEADLINE_MONITOR_TASK / #define
  CONFIG_DEADLINE_MONITOR_TASK 1`), with the arch sink chosen by `#if defined(CONFIG_ARCH_X86_64)`
  vs `#else` (aarch64/riscv64); Scheduler::is_test_active() is available on all arches/builds
  (debug + release). Verification step: after the edit run `grep -n
  CONFIG_DEADLINE_MONITOR_TASK build/meson-aarch64/...` / the build's generated config (and
  the release config) to confirm the knob is 1 in both aarch64 and riscv64 debug+release builds,
  so the fix is ACTIVE on every tested build; if any off-x86 config overrides it to 0, stop and
  report to the auditor instead of silently shipping an inert fix (same for x86). Behaviour
  change is limited to test-active console output; production (non-test) output path is
  unchanged on all arches.
- Scope guard: direct-call users of the ring stay as-is — test_driver / test_shell_interaction
  use serial_client::tx_test_phys()/direct serial_tx_write (not wire_putc), so their ring
  assertions are unaffected by this change.
- ResourceTracker: no allocation change; zero delta expected (the fix REMOVES a stray task
  dispatch that also polluted oracle counters).

## STEP-BY-STEP CHANGES
1. src/kernel/log/console_tx.cpp wire_putc() (74-99): replace the block
   `#if defined(CONFIG_ARCH_X86_64) / #if CONFIG_DEADLINE_MONITOR_TASK / if
   (Scheduler::is_test_active()) { arch::QemuDebugcon::putc(c); ... return; } / #endif / #endif`
   with:
     #if CONFIG_DEADLINE_MONITOR_TASK
     if (Scheduler::is_test_active()) {
     #if defined(CONFIG_ARCH_X86_64)
         arch::QemuDebugcon::putc(c);
     #else
         arch::Serial::putchar(c);
     #endif
         __atomic_fetch_add(&s_wire, 1ULL, __ATOMIC_RELAXED);
         serial_client::note_wire_bytes(1);
         return;
     }
     #endif
   (keep the exact accounting statements and the include set: arch::Serial is already included
   for the non-x86 builds; verify aarch64/riscv64 include of arch serial header.)
2. src/kernel/log/console_tx.cpp wire_puts() (101-131): same transformation with
   arch::QemuDebugcon::write(s) on x86_64 and arch::Serial::puts(s) on the other arches; keep
   the `len` accounting (`__atomic_fetch_add(&s_wire, len, ...)`, note_wire_bytes(len)).
3. src/kernel/log/console_tx.cpp (verify-only, no code change unless step 4 demands): confirm
   the second wire section near lines 1411-1445 has no equivalent daemon-notify path in test
   mode (it already uses arch::Serial for non-x86); if a parallel test-active quick path is
   needed for symmetry only add the same guard there — do not alter accounting.
4. Test-30 investigation/fix (sched_term_publish_irq_masked, test_scheduler.cpp:1543): the test
   asserts `next_task_id == next->id` after `switch_away_from_terminating(*exiting)`, which
   publishes the highest READY task — a woken drv-serial (prio 20) is selected instead of the
   test's `next` (prio 15). Run the local repro with Step 1/2 applied and confirm the FAIL
   disappears; if it persists, capture with GDB batch breakpoint at the test's assertion site
   (tools/meson/gdb_run.py debug-test --arch aarch64 --build debug --class core_sched
   --gdb-script tools/gdb/test-batch.gdb) and dump the queue head + SwSlots next_task_id; only
   then open a follow-up finding (do NOT edit the test in DEV lane).
5. Note in the issue: pre-fix evidence is the off-x86 core_sched log only
   (/tmp/785-aarch64-core_sched2.log). Do NOT cite /tmp/783-x86-storage.log core_sched lines
   (cross-run contamination from the shared serial.log); x86_64 core_sched is run as a post-fix
   control (see TEST STRATEGY) to confirm the x86 QemuDebugcon fast path remains byte-identical
   in effect.
6. Run graphify update . after the edit.

## TEST STRATEGY
- New tests (stub-first, QE-owned files; dev proposes names only):
  - wire_test_active_no_pd_wake: while is_test_active() set, call the Logger wire (putc/puts) and
    assert drv-serial task state stays BLOCKED and its in_ready_queue_ == 0 and
    read_sched_oracles().stuck_rescue == 0 after a tick.
- Existing classes to run (must be run on off-x86 explicitly):
  - python3 tools/meson/qemu_test.py --arch aarch64 --build debug --class core_sched
    (expect 171/171; pre-fix :320/:819/:1543-FAIL).
  - python3 tools/meson/qemu_test.py --arch riscv64 --build debug --class core_sched (3-arch parity).
  - python3 tools/meson/qemu_test.py --arch x86_64 --build debug --class core_sched (POST-FIX
    CONTROL ONLY: no pre-fix x86_64 core_sched evidence exists — the earlier x86 core_sched
    lines in /tmp/783-x86-storage.log were contaminated by a concurrent shared serial.log).
    Assert the x86 QemuDebugcon fast path is byte-identical in effect.
  - python3 tools/meson/qemu_test.py --arch aarch64 --build debug --class ui
    and --class storage and --class driver (console/wire/ring accounting regressions, test_driver
    serial ring tests, test_shell_interaction tx_test_phys direct-call tests).
  - Release legs: python3 tools/meson/qemu_test.py --arch aarch64 --build release --class core_sched
    (CONFIG_DEBUG off → is_test_active()/CONFIG_DEADLINE_MONITOR_TASK guard behaviour must stay
    valid; verify output capture and verdict lines still present in the serial log).
  - Full gate: bash scripts/run_all_classes.sh {x86_64,aarch64,riscv64} debug and release legs for
    the release gate; KVM station dispatch + scripts/wait_station.sh 785. Harness appends
    test_history rows for every class.
- Cross-arch parity: fix is explicitly three-arch (x86 sink QemuDebugcon, aarch64/riscv64 sink
  arch::Serial raw UART); all three arches build and run core_sched.
- Expected counts: core_sched 171/171 all arches; ui 83/83 after #783/#782; storage 93/93 after
  #784; capability 208/209 (QE item); proc_elf 147/147 after #781/#782.

## SIL 3 / SAFETY RISKS
- [S1] Test verdict/output regression: if raw UART in test mode were not the same captured
  stream, the harness would lose PASS/FAIL lines. Mitigation: QEMU serial log IS the UART; both
  x86 and off-x86 sinks write the same wire bytes; verify the serial log in the release leg
  (grep for class summary lines) and that note_wire_bytes accounting is unchanged.
- [S1] Raw UART write while drv-serial owns the UART: in test mode the kernel writes directly
  to the UART registers while drv-serial is idle (no ring push → no notify/wake). Any pre-test
  ring content is drained by the existing flush_before_exit()/tx_flush_ack() before the snapshot
  boundary; document as the single-writer handoff (snapshot quiesce). This mirrors the existing
  x86 QemuDebugcon/test-mode separation and the raw-UART fallback already used on the PD-dead
  path (line 96/129).
- [S2] CONFIG_DEADLINE_MONITOR_TASK gating: if a build disables that knob, the fast path is
  compiled out and the old wake behaviour returns on all arches (same as x86 today). Keep the
  guard identical to the existing x86 fast path; the knob is arch-neutral and defaults to 1 in
  src/kernel/nexios_config.h:1419-1420. Verification: confirm the knob resolves to 1 in the
  generated config for aarch64 and riscv64 debug AND release builds before claiming the fix
  active (see INV-WIRE-5); if an off-x86 release config forces it to 0, that is an auditor
  escalation, not a silent no-op.
- [S2] Wire-count/regression tests that assert on the TX ring after console output: none found —
  serial ring assertions use direct serial_tx_write/tx_test_phys; verify class driver and
  debug_console tests locally.
- [S3] Residual risk: drv-serial can still wake on its own bounded recv timeout if configured
  without a blocking recv; the probe (test 18 rescue counter) will show whether any non-wire
  wake remains; if one remains after this fix it is a separate daemon-liveness finding.
- Rollback: revert the single console_tx.cpp commit; production (non-test) wire path and all
  daemon notify behaviour are untouched by the change.

## OPEN QUESTIONS
- none blocking. Probe-gated sub-item: test 30 (sched_term_publish_irq_masked) is expected to
  pass once the stray READY is gone; the plan specifies the exact debug capture if it does not.
