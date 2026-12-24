# AUDIT REPORT 20261224T223500Z
PATCH: audits/pending_patch.diff
PLAN: audits/plan-476-pd-idle-block.md r5 (plan audit APPROVED audits/report-20261224T221500Z-plan-pd-idle-block.md); issue #750/#476 S5-B/C; main tip 69d02a92f + worktree
FILES: docs/specs/configuration.md, docs/specs/console-pd.md, docs/specs/driver-pds.md, docs/specs/microkernel-transition.md, docs/specs/shm.md, src/kernel/input/serial_input.cpp, src/kernel/ipc/driver_client.hpp, src/kernel/ipc/ipc.cpp, src/kernel/ipc/net_client.hpp, src/kernel/ipc/pd_registry.cpp, src/kernel/ipc/serial_client.hpp, src/kernel/ipc/shm_ring.hpp, src/kernel/log/console_client.hpp, src/kernel/log/console_tx.cpp, userspace/console.c, userspace/driver_pd.h, userspace/kbd-pd.c, userspace/net-pd.c, userspace/serial-pd.c

## FINDINGS
No S1 production-code defects. The patch is unchanged from the 20261224T222000Z
audit (production code sound, all code notes S3). Prior rejection findings S2-1
(evidence) and S2-2 (red-class triage/tracking) are largely closed; rejection is
now scoped to the plan §3 verification legs that remain unexecuted/unlogged
(check 11 process S2). No production code change is required.

- [S2] Verification evidence (plan §3 lines 188-215; check 11 + check 8 process) — **Remaining approved-plan §3 verification legs still unrun/unlogged.**
  WHY (artifacts verified on disk; prior report items not yet closed):
  (a) **Release ON runtime TF_RELEASE subset not executed on any arch** (plan
  lines 210-212: `selftest`, `ipc`, `drivers`, `storage`, `servers_daemon_restart`,
  `vfsd_live`). `build/meson-x86_64-release-on-s5bc` compiled/linked at 22:24
  (`/tmp/x86-release-on-build.log`, postlink OK, no-FP PASS) but there is no
  runtime log or testhistory row for any release build (all 22:04-22:34 rows are
  debug OFF/ON; `/tmp` has no release runtime log) — the new `__atomic_*` wake
  path is unexercised under release optimisation + ON config.
  (b) **aarch64/riscv64 `build/meson-<arch>-release-on-s5bc` builddirs missing**
  (plan lines 190-192 require both `-debug-on-s5bc` and `-release-on-s5bc` per
  arch); only `build/meson-x86_64-release-on-s5bc` exists (aarch64/riscv64 have
  debug ON + OFF release only).
  (c) **Host suite not run** (plan line 213: `meson test -C <builddir> --suite
  host`, 21 tests): `build/meson-x86_64/meson-logs/testlog.txt` is dated 21 Dec
  01:16 (pre-patch); no host-suite log exists anywhere in `/tmp`; the build logs
  evidence only the other three host gates (style Errors 0, footprint OK,
  sched-lock gate silent pass).
  (d) **ON x86_64 debug plan classes `testrunner` and `block_srv_live` unrun**
  (plan lines 202-207 list 23 classes; 21 have 22:04-22:14 rows/logs; the only
  `block_srv_live` row 22:29:39 and `testrunner` row 22:33:05 are OFF-batch runs).
  (e) **Off-x86 ON debug runtime classes beyond `servers_daemon_restart` unrun**
  (plan lines 208-210 list `servers_daemon_restart`, `drivers`, `ipc`, `hal`,
  `network_core`, `ui`, `vfsd_live`, `arch_aarch64`/`arch_riscv64`, `arch_cross`
  "as policy allows"; all are `arch_scope any` in `tools/test-policy.tsv`).
  Only `servers_daemon_restart` ran (aarch64 21/21 22:23:17, riscv64 21/21
  22:23:36); `arch_aarch64`/`arch_riscv64`/`arch_cross` history rows are still
  21 Dec (pre-patch).

- [S3] src/kernel/log/console_tx.cpp:537-538 — stale comment on `try_tx_putc` still says "PD polls 1-tick latency backstop"; bounded idle backstop is now 9 ticks (`DRV_RECV_IDLE_WAIT_TICKS`). (carried from prior report; accepted S3)
  WHY: Comment-only doc drift; no code edits made to keep the audited patch identical.

- [S3] userspace/driver_pd.h:143-171 — mirrored `drv_ring_header` comment block does not mention `wake_flag` at offset 40 and no userspace `offsetof` assert pins `wake_flag`/`head` (only `sizeof == 256`). (carried; accepted S3)
  WHY: Kernel side pins `offsetof(wake_flag)==40` (`shm_ring.hpp:158-160`); userspace ABI drift would only be caught by the size check.

- [S3] src/kernel/ipc/ipc.cpp:61-65, userspace/driver_pd.h:181-185 — `shm_ring_wake_is_set()` and `drv_ring_wake_arm()` have no in-tree callers. (carried; accepted S3)
  WHY: Unused API surface beyond the live producer/consumer contract.

- [S3] src/kernel/log/console_tx.cpp:331-333,587-608 — `request_rx_poll()` throttle state updated without atomics; `s_rx_wake_tick != 0` guard skips suppression at tick 0. (carried; accepted S3)
  WHY: Worst case bounded duplicate wake message under tick 0/SMP contention; benign.

- [S3] src/kernel/log/console_tx.cpp:610-644,1695-1719; src/kernel/ipc/ipc.cpp:2628-2648 — three near-duplicated `snapshot_reset()` lambdas zero shared ring state via cached phys after only `shm_ring_valid`; IF=0/quiescence precondition documented in headers only. (carried; accepted S3)
  WHY: Contract correct and stated in headers; helper/precondition comment at write site would harden.

- [S3] src/kernel/ipc/pd_registry.cpp:438-470 — `pd_wake()` validates pid/role_alive/task magic/state but no task-generation token (plan wording "magic/state/generation"). (carried; accepted S3)
  WHY: PID re-resolved fresh from role registry and `IPC::send` re-resolves/fails closed.

- [S3] src/kernel/ipc/pd_registry.cpp:418-436 — `wake_allowed()` is a fifth copy of the valid-task-context predicate duplicated at `console_tx.cpp:335-352,783-800`, `ipc.cpp:2315-2332`. (carried; accepted S3)
  WHY: Manual parity risk across four context gates.

## PRIOR FINDINGS STATUS (20261224T222000Z -> this report)
- DONE (S2-1 items): 3-arch builds with patch — x86_64 debug OFF (`build/meson-x86_64`, ELF 22:33), x86_64 debug ON (`build/meson-x86_64-on750`, ELF 22:33), x86_64 release OFF (`build/meson-x86_64-release`, ELF 22:23), x86_64 release ON (`build/meson-x86_64-release-on-s5bc`, ELF 22:24), aarch64 debug OFF/ON/OFF-release (`build/meson-{aarch64,aarch64-debug-on-s5bc,aarch64-release}`, ELFs 22:11-22:24), riscv64 debug OFF/ON/OFF-release (`build/meson-{riscv64,riscv64-debug-on-s5bc,riscv64-release}`, ELFs 22:11-22:24). Logs `/tmp/{off,a64,rv64,a64-on,rv64-on,on750-build3,x86-release,a64-release,rv64-release,x86-release-on}-build.log` each show style `Errors: 0`, `footprint gate OK: files=501 lines=152378 canonical_cpp=155`, postlink OK, `check_no_kernel_fp: PASS`; `tools/meson/build.sh` runs the sched-lock `--gate` before compile and exits on failure, so the logged compile is a silent gate pass. ON `cmd_line.txt` config_defs match the plan recipe (x86_64 adds `-DCONFIG_DRIVER_PD_KBD=1`; a64/rv64 omit it).
- DONE: OFF x86_64 debug plan classes — all 32 have 22:10-22:33 rows/logs (`/tmp/off-batch-summary.log` + per-class logs). Green: selftest 151/151, core_sched 172/172 (after the 170/2 flaky row; #755/#759 track), core_sync 121/121, core_task 65/65, core_memory 163/163, core_basic 99/99, ipc 114/114, ipc_core 41/41, ipc_blocking 5/5, servers_daemon_restart 21/21, drivers 40/40, hal 135/135, capability 217/217, syscall_core 36/36, logging_debug 50/50, random 30/30, scheduler_core 56/56, sched_model 4/4, scheduler_preemption 18/18, scheduler_starvation 3/3, sched_edf 7/7, sched_admission 12/12, network_core 18/18, vfsd_live 46/46, block_srv_live 8/8, cap_irq 19/19, cap_irq_notify 7/7, smp_multicpu 26/26, tlb_shootdown 3/3, testrunner EXPECTED_PANIC_PASS. Red OFF classes (`servers` 70/93, `ui` 77/83, `storage` 92/93, `proc_elf` 85/148) all fail on default-OFF VFS/tmpfs fixture asserts (`test_vfsd.cpp` bypass open/read/write, `test_textutils.cpp` `write_fixture`/`tmp_touch`, `test_vfsd_live.cpp:1223` procfs read, `test_elf_loader.cpp` `written == sz`/`!= 0`), consistent with the QE #476 gate note ("`storage`/`ui`/`servers` fail in default-OFF config"; #476 comment 2026-12-24) — pre-existing default-OFF fixture limit, not wake-path.
- DONE: ON x86_64 debug — 21/23 plan classes green rows/logs 22:05-22:14: servers_daemon_restart 21/21 (previously hung), vfsd_live 46/46 (previously stalled), shell_commands 35/35, shell_interaction 29/29, shell_redirect 3/3, shell_textutils 1/1, ipc 114/114, network_core 18/18, servers_iocd 7/7, logging_debug 50/50, ui 83/83, drivers 43/43, storage 93/93, servers_vfsd_auth 27/27, core_syscall 91/91.
- DONE (S2-2): red ON classes root-caused and tracked in issue #763 (OPEN, `bug, severity:S2, testing`): hal 121/135 (direct-controller kbd/serial), capability 174/218 (44 IrqDelivery occupied_count/IOPB assertions), cap_irq_notify 1/7, cap_irq 3/19, proc_elf PANIC (16 KiB tmpfs fixture / loader-already-loading dispatch), cross_boundary 1/3 (PD-owned kbd/serial fixture). Issue body matches the static root causes and requests QE migration. Residual core_sched 170/2 failure row tracked by #755/#759 (test_scheduler double_magic truncation).
- DONE: off-x86 ON runtime parity seed — aarch64 debug ON servers_daemon_restart 21/21 PASS (`/tmp/a64-on-sdr.log`, row 22:23:17); riscv64 debug ON 21/21 PASS (`/tmp/rv64-on-sdr.log`, row 22:23:36).
- OPEN: items (a)-(e) in the S2 finding above (release ON runtime subset, a64/rv64 release ON builds, host suite, ON testrunner/block_srv_live, remaining off-x86 ON classes).

## VERIFIED (patch identity + carry-over static checks)
- Patch unchanged: `audits/pending_patch.diff` (36797 B, mtime 22:15:28) equals worktree `git diff -- docs src userspace` (19 files, 393 insertions / 72 deletions); the only extra worktree diff is `src/kernel/test/*-testhistory.txt` rows excluded from the patch. No production source file has mtime newer than the prior report. Patch contains no `src/kernel/test/**` edit.
- Prior static verifications stand (patch identical): wake type `0x40000010` distinct and positive; PD loops `continue` on it before RPC shape check; `wake_allowed()` gate before touching `wake_flag`/`pd_wake` at all four call sites; `pd_wake()` fail-closed, priority clamped `< IPC_PRIORITY_LEVELS`, zero payload, `IPC::send(..., NONBLOCK)`; `wake_flag` offset 40 in v3 padding with kernel `__builtin_offsetof` assert and userspace 256-byte mirror; consumer clear-before-drain, producer arm-after-push; bounded waits 9/10 ticks with pre-bind block-forever; no dynamic allocation, no TCB layout change, no new cap/channel, no lock acquired from ISR/scheduler-lock contexts; docs updated; config defaults remain OFF.
- Check 7: plan r5 carries graphify + vault retrieval artifacts with dispositions (plan lines 63-69).

## LIMITATIONS
Static audit only; no QEMU/test/host-suite execution by the auditor. Evidence read from `audits/pending_patch.diff`, `audits/plan-476-pd-idle-block.md`, the worktree sources and `*-testhistory.txt` rows, `/tmp` build/test logs, builddir `cmd_line.txt`/ELF/log timestamps, and GitHub issues #763/#755/#476/#750 via `gh`. The absence of release-ON runtime, host-suite, and off-x86 extra-class runs is judged from the artifact set above (no logs, no rows, last meson `testlog.txt` 21 Dec); no issue-thread instruction overriding the plan §3 matrix was found.

## PATCH
Rejection is evidence-only: no production code change is required. `audits/rejected_patch.diff` was NOT rewritten (the existing tracked file is from an earlier, unrelated audit — do not apply it). Corrective action: execute and attach the remaining plan §3 legs — (1) ON release `selftest`, `ipc`, `drivers`, `storage`, `servers_daemon_restart`, `vfsd_live` on `build/meson-x86_64-release-on-s5bc`, (2) `build/meson-{aarch64,riscv64}-release-on-s5bc` build/link (config_defs verified), (3) `meson test -C <builddir> --suite host` (21 tests) log, (4) ON x86_64 debug `testrunner` and `block_srv_live` rows, (5) off-x86 ON debug `drivers`, `ipc`, `hal`, `network_core`, `ui`, `vfsd_live`, `arch_aarch64`/`arch_riscv64`/`arch_cross` as policy allows (at minimum `arch_aarch64`/`arch_riscv64` post-patch).

DECISION: REJECTED
