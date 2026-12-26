# PLAN: #772 — aarch64 release console/verdict drain order in run_filtered (flush per test, teardown after summary)

## Retrieval artifacts
- `graphify query "test_verdict flush_before_exit serial-pd console TX ring test_cleanup_all run_filtered"`
  -> `run_filtered()`, `test_verdict::flush_before_exit()`, `test_cleanup_all()`,
  `console_tx.cpp`, `pd_registry.cpp`, `test_isolate.cpp`. **Used** to confirm the
  call path `run_filtered -> test_verdict::flush_before_exit -> console_flush_safe_point
  -> serial_client::tx_flush_ack -> pd_registry::pd_rpc` and the teardown path
  `test_cleanup_all -> reload_daemon_tasks / pd_registry::reset_for_test`.
  Ignored unrelated display/resource-tracker leaves.
- Obsidian vault search `"serial-pd"` ->
  `audits/plan-476-pd-idle-block.md`, `audits/plan-476.md`, `audits/plan-476-S5-A.md`.
  **Used** for the verdict-sink contract (x86 sync debugcon / off-x86 serial-PD
  ring + bounded pre-exit flush), the 99-tick idle backstop, and snapshot flush
  ordering. Vault search `"park"` matched only unrelated memory-park notes -> ignored.

## AFFECTED FILES
- `src/lib/test.cpp` — `run_filtered()` only (test-only scope; no production kernel file, no `src/kernel/test/**`, no docs/tools):
  1. Per-test loop non-isolated `else` branch (after `run_one()`, `watchdog_disarm()`, `watchdog_check_inline()`): call `kernel::log::test_verdict::flush_before_exit()` so every non-isolated test's deferred console/verdict bytes and serial-PD TX ring are drained while daemons and the `pd_registry` epoch are live (mirrors the isolated per-test flush before `snapshot_restore()`).
  2. End of `run_filtered()`: keep `print_report()`, `Scheduler::set_test_active(false)`, `test_verdict::write("\n\r", 2)`, `test_verdict::flush_before_exit()` in order, then run `if (!snapshot_ok) kernel::test::test_cleanup_all();` as the final statement instead of before `print_report()`.

## INVARIANTS & CONCURRENCY BOUNDARIES
- Scope: single file `src/lib/test.cpp`; `test_cleanup_all()`/`reload_daemon_tasks()` are called through existing includes. No new API, no dynamic allocation, no production code edit.
- Context: both new `flush_before_exit()` calls execute in init-task context (PID 1, prio 10) with IF=1, no IRQ guard, no spinlock/scheduler lock held; never inside `run_one()` or under an `IrqGuard`. `flush_before_exit()` retains the #766 `!Scheduler::is_preemptible()` RPC skip and `serial_isr_or_invalid_context()` fail-closed guards; bounded by `kRpcGuardTicks=5000` via `send_sync_bounded`.
- Epoch/binding order: on aarch64/riscv64 the verdict sink rides the serial-PD TX ring bound to `pd_registry::epoch()`. `test_cleanup_all()` terminates/restarts daemons and calls `pd_registry::reset_for_test()` (epoch reset), after which `serial_client::tx_flush_ack` early-outs and summary bytes are stranded in an orphaned ring. Therefore every verdict/console drain (`per-test` and final `write + flush_before_exit`) MUST happen before `test_cleanup_all()`; `test_cleanup_all()` is moved to be the last `run_filtered()` statement.
- Per-test ordering: flush after `run_one()` and watchdog handling, so the `S:` row and `ResourceTracker` window are complete before the bounded RPC; on x86_64 the verdict sink itself is synchronous debugcon while `flush_before_exit()` still issues the bounded serial-PD FLUSH RPC when `CONFIG_DRIVER_PD_SERIAL` is compiled ON (and early-outs when PD/role is dead or disabled), mirroring the existing isolated per-test flush.
- Preserved edges: `n == 0` early return unchanged; `snapshot_ok == true` isolated path (debug) does not call `test_cleanup_all()` and keeps its existing flush/restore order; `snapshot_create()` failure (`use_isolation=true`, `snapshot_ok=false`) gets the same non-isolated per-test flush and cleanup-after-summary; `run_count == 0` warning drains while daemons are live. `run_filtered()` callers are unchanged (`run_release`, debug wrappers, `run_registered`).
- `is_test_active()` gate parity (F1): cleanup has always run with `is_test_active()==true` (it previously ran before the old `set_test_active(false)`). Keep that true: for `!snapshot_ok`, leave test-active set through `print_report()`, final `test_verdict::write` + `flush_before_exit()`, and `test_cleanup_all()`, then call `Scheduler::set_test_active(false)` only after cleanup. For `snapshot_ok == true`, keep the existing sequence exactly (`print_report()` then `set_test_active(false)` then final write/flush). Do not run teardown with `is_test_active()==false` (it would flip `in_test_harness()` stack paths and x86 `wire_putc`/`debug_putc` debugcon→UART sink routing).
- Flush scope (F2): do not assume x86_64 is a no-op — `CONFIG_DRIVER_PD_SERIAL` is compiled ON on x86_64 and `pd_owns_device(SERIAL)` is compile-time `CONFIG_DRIVER_PD_SERIAL != 0`; `flush_before_exit()` calls the bounded serial-PD FLUSH RPC on x86_64 too whenever the PD is alive (and early-outs when role dead). `test_verdict::putc` itself is x86 synchronous debugcon independent of PD; `console_flush_safe_point()` drains the deferred console ring to the active wire sink. The per-test and final flush are therefore bounded RPCs on x86 release as well as aarch64/riscv64; this mirrors the existing isolated per-test flush at `test.cpp:643`.
- Arch neutrality: no arch-specific code; x86_64 sync debugcon/serial-PD RPC, aarch64/riscv64 serial-PD ring + bounded flush are all covered. Output strings/summary format unchanged.

## STEP-BY-STEP CHANGES
1. `src/lib/test.cpp` `run_filtered()` — in the per-test `if (snapshot_ok) { ... } else { ... }` tail, add exactly `kernel::log::test_verdict::flush_before_exit();` to the `else` branch (after `watchdog_disarm()` / `watchdog_check_inline()`), with a short comment that non-isolated tests drain deferred console + serial-PD TX bytes per test before the next test.
2. `src/lib/test.cpp` `run_filtered()` — remove the `else { kernel::test::test_cleanup_all(); }` immediately after the test loop / snapshot teardown block. Rework the tail to preserve `is_test_active()` semantics:
   - `print_report(start_ns, end_ns);`
   - `if (snapshot_ok) { Scheduler::set_test_active(false); }`
   - `kernel::log::test_verdict::write("\n\r", 2);`
   - `kernel::log::test_verdict::flush_before_exit();`
   - `if (!snapshot_ok) { kernel::test::test_cleanup_all(); Scheduler::set_test_active(false); }`
   with comments: non-isolated teardown runs after the verdict sink is drained while the test-active/daemon epoch state is still live, preserving the original cleanup gate state; then deactivate. `snapshot_ok == true` keeps the exact original order (`print_report()`, `set_test_active(false)`, final write/flush).
3. Verify `git diff main -- src/lib/test.cpp` contains exactly these two hunks and `git diff main --stat` lists only `src/lib/test.cpp`.

## TEST STRATEGY
- New tests: none (harness-only test-scope change; no test-file edits).
- Primary local repro on aarch64 release: `python3 tools/meson/qemu_test.py --arch aarch64 --build release --class core_basic` — repeated (≥20 consecutive runs) complete with all 17 `S: core_basic` rows, `TEST SUMMARY` (`PLANNED == EXECUTED`, `FAILED: 0`), no mid-line cut / daemon flood.
- Mid-run stall falsification fallback (F3): per-test `flush_before_exit()` addresses the mid-run cut by issuing a bounded serial-PD FLUSH RPC after every non-isolated test, waking/forcing the PD to drain the TX ring instead of relying on its 99-tick idle timeout while a <99-tick release suite runs; the cleanup move addresses summary loss by keeping the daemon/epoch alive through the final flush. If any of the 20 aarch64 release runs (or the station run) still shows a mid-line cut or daemon flood, do NOT close or relax bounds: capture the full serial log and `serial_client` counters, check whether flush skipped (`!is_preemptible`, `serial_isr_or_invalid_context`), whether `pd_registry::role_alive(SERIAL)` was false, and whether `tx_flush_ack` timed out; classify as an independent production serial-PD/wedge defect and re-plan without masking.
- Station KVM notification: `bash scripts/run_all_classes.sh aarch64 release` (via `./scripts/wait_station.sh`) must reach `17/17` `core_basic` and full aarch64 release matrix green; cross-arch parity evidence also `x86_64 release`, `riscv64 release`, and debug legs in QE full matrix.
- Targeted classes: `core_basic`, `core_sync`, `core_sched` on aarch64 release; `x86_64 debug`/`aarch64 debug` unchanged isolated path.
- Harness/host: `make check-style` / style Errors 0; host suite 21/21.

## SIL 3 / SAFETY RISKS
- [S1] Flush from non-preemptible/IRQ-off/locked context could deadlock (#764/#766) — mitigation: calls only from init task at loop/function tail with IF=1 and no lock; existing #766 `!is_preemptible()` skip and `serial_isr_or_invalid_context()` guards stay; bounded `send_sync_bounded` timeout.
- [S2] Ordering regression: if `test_cleanup_all()` stayed before summary/flush, `pd_registry::reset_for_test()` would orphan the serial-PD ring and lose the summary — mitigation: cleanup runs after final flush but still with `is_test_active()==true` (F1 parity); verified by diff inspection.
- [S2] Per-test bounded flush adds one FLUSH RPC per non-isolated test; it runs after `watchdog_disarm()` so the 30 s per-test watchdog does not cover the bounded RPC (N×5 s worst case; host timeout remains backstop) — mitigation: `send_sync_bounded` is bounded (5000 ticks) and role-dead/disabled early-outs; monitor class TIME rows. In the non-isolated fallback `ResourceTracker` capture for the next test folds in any RPC allocation, same as existing harness behavior; no test file changes.
- [S2] A future non-isolated test leaving preemption disabled would skip flush RPC (fail-safe, no bytes) — mitigation: #766 guard prevents hang; current release tests restore preemption.
- [S3] Output after `test_cleanup_all()` (daemon restart notices) may hit stale epoch/dead-PD path — outside verdict contract; summary already drained.
- [S3] `console_flush_safe_point()` drains at most 512 bytes/pass; current summary fits; future enlargement must keep pass size.

## OPEN QUESTIONS
- none
