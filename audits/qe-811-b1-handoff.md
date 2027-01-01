# QE Handoff — #811 staged increment B1 (kernel reclaim transport, Q-4=B)

**DEV lane status:** B1 production implementation on `main` (commit follows SIL 3
code audit). Approved plan: `audits/plan-811-wp2-stage-bc.md` r5, plan audit
APPROVED `audits/report-20270101T123501Z-plan-811-wp2-stage-bc-r6.md`. Owner
decisions: Q-4=Option B (`MemMapPage` v2 tail descriptor ring + zero-payload
doorbell pulse), Q-5=Option B (staged audited increments B1→C2 inside #811),
#811 comment `8280913177`.

**Test sanctity:** DEV did not edit `src/kernel/test/**` or `tools/meson/tests/**`.
All items below are QE-owned on `testbed`.

## Mandatory test-side updates (same increment, unblocks ISO link + host gates)

1. `src/kernel/test/test_syscall.cpp:1188-1201` — ABI golden (#746):
   - header comment `Recorded … with NEXIOS_ABI 1.1 (MAX_SYSCALL = 112)`;
   - `k_recorded_abi_surface_checksum = 0xabf76eebd7bc90f5ULL`
     (QE-computed FNV-1a value for the final `k_abi_surface` array with
     `UNTYPED_RETURN=111`, `MAX_SYSCALL=112`, landed in `5e2c3f15f`;
     supersedes the earlier DEV estimate `0x28dca208ec1388daULL`);
   - `k_abi_minor_mirror = 1`, `k_abi_version_mirror = 0x10001`;
   - update the `0x10000` expectation in the ABI_VERSION test body and add the
     #746 changelog row. Without this, all 3 debug builds fail to compile
     (`static assertion failed: user ABI surface changed`).
2. `tools/meson/tests/test_mem_mgr_wire_parity.py:168-170` — Q-4=B v2 wire pin:
   - `kMemMapMagic 0x4D454D52u` (`src/kernel/task/boot_sdf.hpp:285`) and
     `MEM_MAP_MAGIC 0x4D454D52UL` (`userspace/mem-mgr-pd.c:30`; both literal
     suffixes);
   - `sizeof(MemGiftDesc) == 24`, `offsetof(MemMapPage, gift_head) == 2104`,
     `gift_tail == 2108`, `gift_count == 2112`, `gifts == 2120`,
     `sizeof(MemMapPage) == 2408 <= 4096`.
3. `tools/meson/tests/test_footprint_gate.py:205-207` — footprint pins updated
   for B1 named deltas (+525): `sum(EXPECTED_DELTAS.values()) == 9225`,
   `9225 + 650 == ALLOWANCE_LINES == 9875`,
   `145731 + 9875 == TOTAL_CEILING == 155606`.

## B1 test legs (stub-first, `src/kernel/test/test_mm_usermgr.cpp`, class `mm_usermgr`)

- `mm_usermgr_untyped_return_install` — syscall 111 with a handover-origin
  Untyped: packed receipt (`slot:8|seq:40|gen:16`), `gift_count <= 12`,
  descriptor fields (`origin=0`, caller `client_id`), doorbell pulsed once.
- `mm_usermgr_untyped_return_deny` — bad handle → `MEM_RETURN_BAD_HANDLE`;
  foreign/descendant → `MEM_RETURN_NOT_OWNED`; caller's cap intact.
- `mm_usermgr_return_slot_full` — 5th concurrent gift →
  `MEM_RETURN_SLOT_FULL`, donor cap intact, no frame movement.
- `mm_usermgr_snapshot_quiesce` — wire
  `kernel::mem_mgr_return::snapshot_reset()` into
  `src/kernel/test/test_isolate.cpp::snapshot_restore()` (mandatory QE wiring)
  so `snapshot_restore()` after a gift leaves the ring drained, strong refs
  released and claim cells cleared, `ResourceTracker` delta 0.
- `mm_usermgr_abi_surface` — `MAX_SYSCALL == 112`, slot 63 ==
  `sys_frame_create` (retires to `sys_unimplemented` at C1), slot 111 ==
  `sys_untyped_return`, ABI handler == `0x10001`.
- `mm_usermgr_arch_parity` — identical assertions on x86_64/aarch64/riscv64.

Note: the single self-claiming `donate_on_death` hook in `latch_task_death`
(`scheduler_terminate.cpp:166`) is already wired in B1 with strong refs,
per-TCB-generation self-claim and handle dedupe. `userspace/mem-mgr-pd.c`
currently only mirrors the v2 struct/magic; its gift drain, `FREE` enable,
holes, quarantine and receipt folding are **B2** work (plan steps 11-21).
B1 does not enable FREE.

## Verification gate (before handing B1 back to DEV / starting B2)

Full 2×3 matrix (`bash scripts/run_all_classes.sh {x86_64,aarch64,riscv64}
{debug,release}`) or the B1-scoped classes `mm_usermgr`, `core_syscall`,
`capability`, `selftest`, plus host gates `test_mem_mgr_wire_parity.py`,
`test_footprint_gate.py`, `check-config.py`; 0 failures, ResourceTracker delta 0,
one `test_history.py` row per class run. Station probe on `nexios-qe` via
`./scripts/wait_station.sh 811 qe-station` with `[P811]DONE`.
