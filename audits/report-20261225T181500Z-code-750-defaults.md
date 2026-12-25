# CODE AUDIT — #750 S5-C default flips + test-registry config guards (nexios-audit)

Verdict: **APPROVED** (plan + code; all S2 findings across review rounds
resolved; remaining S3 notes addressed post-approval; read-only auditor).

## Scope
- `src/kernel/nexios_config.h`: S5-C final defaults ON matching QE-validated
  11-def recipe (`VFS_SRV/BLOCK_SRV=1`, `DRIVER_PD_SERIAL/RTC/FB/NET=1`,
  `KBD=1` x86_64 / 0 off-x86, `SERIAL_TX_SHM=1`,
  `CAP_MAX_FRAME_MAPS=64`, `SHM_MGR_MAX_RINGS` derived 64,
  `USER_THREAD_STACK_BASE=0x6C000000`; `DRIVER_PD_MAX_CAPS` stays 8 pending
  QE `test_sdf_bounds` migration); comments/error text updated.
- `tools/gen_test_registry.py` + `src/meson.build` +
  `tools/meson/tests/test_gen_registry.py`: config-guard evaluator with
  header defaults + Meson `--config-def=` overrides, backslash-continuation
  join, `defined()` fallback for non-CONFIG macros, `#elif/#else` taken
  latch, `#undef` handling, header input dependency; parity test forwards
  builddir config_defs.
- `tools/sched_lock_scan.py`: reviewed bounded annotations for the five
  #770 path-tracer step helpers.
- Docs: `configuration.md`, `microkernel-transition.md`, `block-srv.md`,
  `driver-pds.md`, `shm.md`, `threads.md` (vfs-srv default note in prior
  commit); no test-file edits.

## Findings resolved
- S2 fault-inject / AHCI-MSI cross-guards evaluated before server default:
  moved after default definitions (verified `clang -E -dM`: fault-inject
  alone, AHCI-MSI alone rc 0; `VFS_SRV=0 + FAULT_INJECT=1` still rejected).
- S2 `#elif`/`#else` re-enabling dead branches in exact evaluator: stack now
  `(mode, active, taken)`; only first true branch emitted.
- S2 `--config-def` followed by `-DCONFIG...` token rejected by argparse:
  both call sites use `--config-def=<token>`; override builddirs
  `meson-x86_64-on750` and `meson-x86_64-offoff` compile rc 0 and
  `test_gen_registry.py` parity PASS (byte-identical 257 files / 692988 B);
  default `build/meson-x86_64` parity PASS.
- S2 non-CONFIG `defined()` macros silently false: exact evaluator returns
  unknown → legacy conservative fallback (`defined(__has_include)` /
  `defined(__x86_64__)` = (False,False)).
- S2 backslash-continued `#if` lines: `_logical_directive_lines` joins them
  (verified all-false multiline excluded, one-true included; test_cap_broker/
  test_driver continuations evaluate).
- S3: `#undef` in header parser (riscv64 `CONFIG_KERNEL_PRIV_DATA_BASE`
  matches clang `0xffffffd000000000`); `#ifdef` trailing comments stripped;
  stale default-0 docs/comments corrected; direct-call `("arch", val, val)`
  3-tuple; header parser uses logical directive lines.
- Config-vs-clang validation: all numeric CONFIG symbols used in test guards
  match `clang -E -dM` on x86_64 debug/release, aarch64 debug, riscv64 debug.

## Gates
- All-arch default debug+release builds green (x86_64/aarch64/riscv64;
  `build.sh` incl style Errors 0, footprint PASS, sched-lock 0 new);
  override ON/OFF builddirs compile green.
- Host suite 21/21 on `build/meson-x86_64` (incl test_footprint_gate,
  test_gen_registry); override dirs' test_gen_registry parity PASS
  (test_stage_paths ISO staging copy is a pre-existing local prerequisite).
- Local default x86_64 debug TCG: selftest 151/151, core_sched 172/172,
  deadline 152/152, core_memory 163/163, core_tracing 25/25, bench 39/39,
  vfsd_live 46/46, servers_vfsd_auth 27/27, libc_verify 8/8, libc_stdio 5/5,
  cross_boundary 2/2, storage 93/93, ui 83/83, capability 209/209,
  core_syscall 91/91, core_sync 121/121, servers 93/93, shell_commands
  35/35, drivers 43/43, ahci_live 3/3, iommu_live 6/6, proc_elf 147/147.
- Station KVM default x86_64: selftest 151/151, libc_verify 8/8 (50808 B
  image), libc_stdio 5/5, cross_boundary 2/2 rerun, proc_elf 147/147,
  elf_loader 29/29, elf_shared 9/9, vfsd_live 46/46, servers_vfsd_auth
  27/27, storage 93/93; riscv64 ipc_core 41/41 rerun.
