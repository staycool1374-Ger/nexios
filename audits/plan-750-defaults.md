# PLAN: #750 S5-C / #476 — final config defaults ON (after #764/#766/#767/#768/#769/#765)

## Retrieval artifacts
- `graphify query "console_tx drain owner wedge terminal task"` — located
  console_tx/scheduler/test_isolate (used for #768 drain owner fix); graph
  nodes for config/defaults are documentation/reference only.
- `obsidian_search_vault("jarvis", ...)`: `476 S5`, `VFS_TMPFS`,
  `console_tx` matches `audits/plan-476-S5-A.md`,
  `audits/plan-476-pd-idle-block.md`, `audits/plan-717..718`; **used** as
  approved S5 flip scope (VFS_SRV/BLOCK_SRV/driver PDs/mapping budgets) and
  legacy VFS auth policy precaution; unrelated notes ignored.

## Root cause / need
QE #476/#750 acceptance verdict (2026-12-25): default-OFF matrix cannot satisfy
G1 (no /tmp write path, no PCI/AHCI/VFSD PDs: `proc_elf` 85/148, `servers`
70/93, `ui` 77/83, `core_syscall` 90/91, `core_sync` 120/121, `ahci_live`
0/3).  QE verdict names "DEV must flip defaults ON or restore the OFF write
path" and keeps config defaults as the remaining blocker after #768/#769/#767/
#765 fixes.

## Changes
- `src/kernel/nexios_config.h` defaults (= QE-validated 11-def ON recipe):
  `CONFIG_VFS_SRV=1`, `CONFIG_BLOCK_SRV=1`, `CONFIG_DRIVER_PD_SERIAL=1`,
  `RTC=1`, `FB=1`, `NET=1`, `KBD=1` on x86_64 / `0` off-x86 (compile guard),
  `CONFIG_SERIAL_TX_SHM=1`, `CONFIG_CAP_MAX_FRAME_MAPS=64` (derived
  `CONFIG_SHM_MGR_MAX_RINGS=64`), `CONFIG_USER_THREAD_STACK_BASE=0x6C000000`.
  `CONFIG_DRIVER_PD_MAX_CAPS` stays 8 (QE `test_sdf_bounds` row-width
  fixtures assume 8; row migrated separately when QE updates it).
- Docs updated: `configuration.md`, `microkernel-transition.md`,
  `block-srv.md`, `driver-pds.md`, `shm.md`, `threads.md` (`vfs-srv.md`
  default-on note landed in the #768/#769/#767 commit)
  mark S5-C final defaults and retained explicit overrides.
- `tools/gen_test_registry.py` + `src/meson.build` + `tools/meson/tests/test_gen_registry.py`: evaluate config-guarded
  `JARVIS_TEST` registration blocks exactly from `nexios_config.h` defaults
  plus Meson `config_defs` (`--config-def`), adding the header as a
  custom-target input.  Fixes non-LTO release link failure when default-ON
  makes QE's `#if !(CONFIG_DRIVER_PD_SERIAL || CONFIG_DRIVER_PD_KBD)` blocks
  compile out tests that the generator still registered; preserves host
  `test_gen_registry` parity for default builds.
- `tools/sched_lock_scan.py`: reviewed `bounded` annotations for the five
  #770 path-tracer step helpers (lock-free fold leaves) so the gate stays 0
  new violations.
- No production logic changes beyond tooling/config; override builddirs
  (`-Dconfig_defs=...`) still exercise OFF/non-default configurations.

## Verification
- Local default x86_64 debug TCG: `selftest` 151/151, `vfsd_live` 46/46,
  `libc_verify` 8/8, `storage` 93/93, `ui` 83/83.
- Station KVM x86_64 default debug: `selftest`, `core_sched`, `libc_verify`,
  `libc_stdio`, `cross_boundary`, `proc_elf`, `vfsd_live`, `servers_vfsd_auth`.
- All-arch default debug+release builds (x86_64/aarch64/riscv64) green
  (release NOLTO link after generator fix); style Errors 0; footprint gate
  PASS; sched-lock gate 0 new; host suite 21/21.
