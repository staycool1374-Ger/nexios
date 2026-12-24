# AUDIT REPORT 20261224T224500Z
PATCH: audits/pending_patch.diff
PLAN: audits/plan-476-pd-idle-block.md r5 (plan audit APPROVED audits/report-20261224T221500Z-plan-pd-idle-block.md); issue #750/#476 S5-B/C; main tip 69d02a92f + worktree
FILES: docs/specs/configuration.md, docs/specs/console-pd.md, docs/specs/driver-pds.md, docs/specs/microkernel-transition.md, docs/specs/shm.md, src/kernel/input/serial_input.cpp, src/kernel/ipc/driver_client.hpp, src/kernel/ipc/ipc.cpp, src/kernel/ipc/net_client.hpp, src/kernel/ipc/pd_registry.cpp, src/kernel/ipc/serial_client.hpp, src/kernel/ipc/shm_ring.hpp, src/kernel/log/console_client.hpp, src/kernel/log/console_tx.cpp, userspace/console.c, userspace/driver_pd.h, userspace/kbd-pd.c, userspace/net-pd.c, userspace/serial-pd.c

## FINDINGS
No S1 production-code defect (patch byte-identical to the two prior code audits;
static code notes unchanged, all S3, carried below). The prior rejection leg list
(a)-(e) is now mostly executed and logged, but two S2 evidence/reliability defects
remain and are new in this round: the off-x86 ON sweep was not isolated (one
mandatory testhistory row is corrupt and contradicts its raw log), and the
off-x86 ON failures in patched-path-adjacent classes are not root-caused despite
the claim "none in the patched wake/message paths".

- [S2] Evidence integrity — off-x86 ON debug sweep ran **concurrently** despite the
  "local TCG runs sequential" claim; shared harness state corrupted a mandatory
  history row. (check 11 process)
  WHY: `[HOST] start=` epochs overlap across the two arch sweeps: aarch64
  drivers start=1798148612 end=1798148614 vs riscv64 drivers start=1798148613
  end=1798148621; aarch64 ipc start=1798148615 end=1798148857 vs the whole
  riscv64 sweep start=1798148622..end=1798148679 (`/tmp/a64on-drivers.log`,
  `/tmp/a64on-ipc.log`, `/tmp/rv64on-drivers.log`, `/tmp/rv64on-ipc.log`,
  `/tmp/rv64on-hal.log` .. `/tmp/rv64on-arch_cross.log`). `tools/meson/qemu_test.py`
  uses one shared path set per checkout tag (`/tmp/jarvis-meson-jarvis/{serial.log,
  com1.log,verdict.log,start.timestamp,end.timestamp}` and the shared class log
  `logdir/<cls>.log`, qemu_test.py:913-929,477-499,932-937) and
  `tools/qemu-file-log.sh:32` does `rm -f "$SERIAL" "$COM1"`; two overlapping
  same-class runs race on those paths. Concrete corruption: the mandatory
  per-prefix row in `src/kernel/test/drivers-testhistory.txt` reads
  `2026-12-24 22:43:34 drivers PASSED: 0 FAILED: 0 TIME: 0ms STATUS: TIMEOUT`
  while the raw aarch64 log `/tmp/a64on-drivers.log` records
  `RESULT: PASS (31 tests, test=1295 ms, failed=0)` (the riscv64 drivers class
  log overwrote the shared class log before `classify_verdict`). The aarch64
  PASS history row was never recorded; the evidence for the claimed "aarch64 ON
  drivers 31/31 PASS" is therefore internally contradictory (log PASS vs official
  row TIMEOUT), and the risk of the same race silently mis-verdicting the other
  overlapping classes is real. Corrective action: rerun the off-x86 ON debug
  classes one QEMU at a time (no concurrent qemu_test invocations on the same
  checkout tag) and attach clean logs + history rows; re-record the aarch64
  drivers row.

- [S2] Off-x86 ON runtime failures in patched-path-adjacent classes are not
  root-caused; the claim "none in the patched wake/message paths ... tracked in
  #763" is unsupported. (checks 8, 9, 11)
  WHY: the isolated aarch64 ON `ipc` rerun (`/tmp/a64on-ipc2.log`, 22:48:28-22:52:30,
  no concurrent run) still ends `RESULT: TIMEOUT` 2x120s, last started test
  `recv_timeout_stale_fire_noop`, and every test restores a non-empty wake inbox
  `[SNAP:IPC:RESTORE] inbox id=7 count=1 test=<name>` (inbox 7 = drv-serial at PID 7
  per boot log; the latched message is the new `MSG_TYPE_PD_WAKE` 0x40000010 posted
  by this patch's task-context `pd_wake()`); riscv64 ON `drivers`
  (`/tmp/rv64on-drivers.log`) exits `QEMU_EXIT` (guest reset/shutdown, no summary,
  twice) immediately after `serial_putchar_bounded_ok` output
  (`test-driver`/`ABCabc0129`/`X`, `src/kernel/test/test_driver.cpp:55-69`) — the
  ON serial TX path modified by this patch (`serial_tx_push_bytes` wake arm +
  `pd_wake(SERIAL)`); riscv64 ON `ipc` (`/tmp/rv64on-ipc.log`) exits `QEMU_EXIT`
  twice with output truncated mid-line; x86_64 ON `testrunner` TIMEOUT is at
  `[SNAP:IPC] non-empty inbox at snapshot id=7 count=1` (same wake-message state).
  Plan r5 lines 176-186 places the pre-snapshot flush + `test_isolate` snapshot_reset
  calls on the QE handoff (not in tree per #763), so the ON matrix cannot be claimed
  clean until that handoff lands or the off-x86 hangs are root-caused away from
  the wake/snapshot path (GDB/static evidence, not a pointer to the QE triage
  comment). Issue #763's latest comment only asks QE to "add these off-x86 ON
  reds/timeouts to the QE off-x86 ON migration/hang triage under #750" with no
  root cause or confidence that the riscv64 drivers crash / a64 ipc hang is not
  the patched wake path. Cross-arch parity (check 8) and crash/hang evidence
  (check 11) therefore remain open for the aarch64/riscv64 ON configuration.

- [S3] `src/kernel/log/console_tx.cpp:537-538` — stale comment on `try_tx_putc`
  still cites the 1-tick poll backstop (bounded idle backstop is 9/10 ticks).
  (carried; patch unchanged)

- [S3] `userspace/driver_pd.h:143-171` — mirrored `drv_ring_header` lacks the
  `wake_flag` offset-40 comment/`offsetof` pin (only `sizeof == 256`).
  (carried)

- [S3] `src/kernel/ipc/ipc.cpp:61-65`, `userspace/driver_pd.h:181-185` —
  `shm_ring_wake_is_set()` / `drv_ring_wake_arm()` have no in-tree callers.
  (carried)

- [S3] `src/kernel/log/console_tx.cpp:331-333,587-608` — `request_rx_poll()`
  throttle state non-atomic; `s_rx_wake_tick != 0` skips suppression at tick 0.
  (carried)

- [S3] `src/kernel/log/console_tx.cpp:610-644,1695-1719`; `src/kernel/ipc/ipc.cpp:2628-2648`
  — three near-duplicated `snapshot_reset()` lambdas; IF=0/quiescence
  precondition stated only in headers. (carried)

- [S3] `src/kernel/ipc/pd_registry.cpp:438-470` — `pd_wake()` has no
  task-generation token. (carried)

- [S3] `src/kernel/ipc/pd_registry.cpp:418-436` — `wake_allowed()` is a fifth
  copy of the valid-task-context predicate. (carried)

- [S3] Host gate state at submission tip: `/tmp/host-suite2.log` is 21/21 OK at
  22:37 after syncing the legacy `debug/nexios-rtos.iso` to the builddir ISO,
  but the later 22:38 `build/meson-x86_64-on750` debug build overwrote
  `debug/nexios-rtos.iso` (md5 `ba9d7096...` == on750 ISO) so the current tree
  fails `tools/meson/tests/test_stage_paths.py build/meson-x86_64 x86_64` against
  `build/meson-x86_64/src/nexios-rtos.iso` (md5 `db07f75c...`). No code defect;
  re-stage/re-run the host gate after the last debug builddir so the final tree
  state is green.

## VERIFIED / PRIOR S2-1 ITEM STATUS
- Patch identity: `audits/pending_patch.diff` byte-identical to worktree
  `git diff -- docs src userspace` (19 files; md5 `18a97f6d...`; no
  `src/kernel/test/**` edit). Prior static verdicts stand.
- (a) Release ON x86_64 runtime TF_RELEASE: `/tmp/relon-selftest.log` 39/39 PASS
  (row 22:42:36); `ipc`/`drivers`/`storage`/`servers_daemon_restart`/`vfsd_live`
  0-test PASS rows 22:42-22:43 (`debug`-only classes under release policy, expected).
  ACCEPTED.
- (b) `build/meson-{aarch64,riscv64}-release-on-s5bc`: configured with exact plan
  ON `config_defs` (x86_64 adds `-DCONFIG_DRIVER_PD_KBD=1`, off-x86 omit), ELFs
  22:37, logs `/tmp/{a64,rv64}-release-on-{setup,build}.log` show `Errors: 0`,
  `postlink OK`, `check_no_kernel_fp: PASS`. ACCEPTED.
- (c) Host suite 21/21 OK `/tmp/host-suite2.log` 22:37 (see S3 tip-state caveat).
  ACCEPTED at run time.
- (d) ON x86_64 debug `block_srv_live` 8/8 PASS (row 22:38:04); `testrunner`
  TIMEOUT 2x120s (row 22:42:12) with `[SNAP:IPC] non-empty inbox at snapshot
  id=7 count=1`, tracked in open #763 comment as plan P4/QE ON handoff. ACCEPTED
  as QE handoff (root-cause note present in #763).
- (e) Off-x86 ON debug classes ran: aarch64 `arch_aarch64` 39/39, `arch_cross`
  20/20, `hal` 84/84, `network_core` 18/18, `servers_daemon_restart` 21/21 (rows
  22:23:17/22:47-48), reds `ui` 82/83, `vfsd_live` 45/46, `ipc` TIMEOUT; riscv64
  `network_core` 18/18, `arch_cross` 20/20, `servers_daemon_restart` 21/21 (rows
  22:23:36/22:44), reds `hal` 82/86, `ui` 82/83, `vfsd_live` 45/46,
  `arch_riscv64` 31/32, `drivers`/`ipc` QEMU_EXIT/TIMEOUT. EXECUTED but see S2-1
  (non-isolated) and S2-2 (unrooted).
- (f) OFF x86_64 32 classes: unchanged from prior audit (green except documented
  default-OFF VFS/tmpfs fixture reds `servers` 70/93, `ui` 77/83, `storage` 92/93,
  `proc_elf` 85/148 per #476 QE gate note (matches #476 QE gate note). ACCEPTED.
- Issue #763 state verified via `gh`: OPEN, labels `bug,severity:S2,testing`,
  latest comment lists x86 ON reds + testrunner + off-x86 ON reds/timeouts and
  asks QE triage under #750 (does not root-cause the new off-x86 failures).

## LIMITATIONS
Static audit; no QEMU/test/host-suite execution by the auditor (only read
inspection of the worktree, testhistory rows, `/tmp` logs, builddirs, and `gh
issue view 763`; one read-only host script `test_stage_paths.py` was executed to
confirm the current tip-state host-gate status). Overlap times are derived from
`[HOST] start=/end=` epoch fields in the logs and the row timestamps; no claim
about how the developer's runner script was invoked beyond what the artifacts
show.

## PATCH
Rejection is evidence/reliability only: no production code change is required.
`audits/rejected_patch.diff` was NOT rewritten (the existing 599-byte file is
from an earlier unrelated audit — do not apply it). Corrective action:
(1) rerun the off-x86 ON debug sweep sequentially (one QEMU at a time, clean
shared paths per run) and re-record clean rows/logs including the aarch64
`drivers` row; (2) root-cause or isolate the aarch64 `ipc` TIMEOUT, riscv64
`drivers`/`ipc` QEMU_EXIT, and snapshot non-empty-inbox state with evidence
(GDB/static) proving they are not in this patch's `pd_wake`/wake_flag/snapshot
path — or fix them / land the plan P4 QE handoff; (3) re-run the host gate after
the last debug builddir so `test_stage_paths` is green at the submitted state.

DECISION: REJECTED
