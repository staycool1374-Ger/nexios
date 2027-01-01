# QE handoff — #811 Stage B closing increments (B3 death donation + B4 dry pulse)

DEV tree: `main` `45738834e` (merged `origin/testbed` `04c7d0f31`, QE B2 pins `b8d1832c3`).
B3/B4 production is complete under the approved staged plan
`audits/plan-811-wp2-stage-bc.md` (steps 15–21, plan r6 APPROVED
`audits/report-20270101T123501Z-plan-811-wp2-stage-bc-r6.md`).

## What is landed

- **B3 (death donation arm, steps 15–19):** `Scheduler::latch_task_death` is the
  single donation site (`scheduler_terminate.cpp:170`), unconditional w.r.t.
  `note_death_cause` CAS, covering fused and split removal paths including
  pre-recorded-cause watchdog/deferred kills. `mem_mgr_return::donate_on_death`
  self-claims per `(TCB*, generation)` in a bounded 16-entry ring, validates
  handover-origin provenance, installs into one of `CONFIG_MEM_MGR_RETURN_SLOTS`
  slots with `origin=1` and a strong `cap::UntypedMem` ref, publishes a 24-B
  `MemGiftDesc` into the read-only `MemMapPage` v2 tail, and raises the
  `Notify` doorbell. Full-slot retains frames with `MEM_RETURN_SLOT_FULL`,
  latches the dry report, PMM delta 0, doorbell-driven retry.
  `snapshot_reset()` drains the ring and releases strong refs
  (`test_isolate.cpp:2468`).
- **B4 (supervisor dry pulse, steps 20–21):** `userspace/mem-mgr-pd.c`
  `dry_pulse()` emits `kMemPressurePulseBase | 8` (`MEM_MGR_DRY`) once per fold
  generation via `SYS_NOTIFY` to composed `MEM_PRESSURE_EP` badge `0x4D02u`;
  `syscall_handlers_sync.cpp:51-70` authenticates the live mem-mgr PD and
  routes to `pd_registry::role_pid(PdRole::SUPERVISOR)`'s Notify — no hardcoded
  PID, no IPC-queue item. Dry points: quarantine full, hole-fragmented,
  unclaimed overflow (B2) **plus** B4 step 20 completion on `MEM_ERR_BUDGET`,
  `MEM_ERR_GRANTS_FULL`, `MEM_ERR_EXHAUSTED` in `MEM_OP_ALLOC`
  (`userspace/mem-mgr-pd.c:615-624, 648-651`). `g_dry_latched` clears on a
  successful fold. `memory/mem_pressure_notify.cpp` untouched (step 21).

## QE-owned items for the C1 cycle

1. **Stage B dry-pulse pin:** add/test the `mm_usermgr_dry_pulse` leg from the
   plan's test strategy (four dry points emit `kMemPressurePulseBase | reason`,
   at most once per fold generation). B4 step 20 now also pulses on budget
   deny, grants-full and region-exhaustion in `MEM_OP_ALLOC`.
2. **Ring-epoch resync (non-blocking B3 follow-up):** `drain_gifts()` detects
   kernel `snapshot_reset()` rewind only via `cur > tail`. If a reset rewinds
   `gift_tail` to 0 and exactly one new gift is published before the next RPC,
   `cur == tail` and that descriptor is ignored. Stronger fix needs a kernel
   ring epoch/generation (or monotonic `gift_tail` across resets), which would
   change QE pins at `test_mm_usermgr.cpp:802-804` (`gift_head == 0`,
   `gift_tail == 0`, `gift_count == 0`) and `test_mem_mgr_wire_parity.py:225`.
   QE to choose the epoch contract before DEV implements it in the C1 cycle.
3. **FREE-twice precedence (audit N1):** current §3.3 order checks the live
   grant before the receipt, so FREE twice returns `MEM_ERR_NOT_YOURS`, while
   §3.3/§10 prose says `MEM_ERR_STALE_RECEIPT`. QE to pin the agreed precedence
   or DEV will align when C1 touches `MEM_OP_FREE`.
4. **Receipt-slot / ring-head lifetime (audit F-note 5, before C2):** kernel
   `g_slots[4]` and `gift_tail`/`gift_count` advance only on install and are
   cleared only by `snapshot_reset()`; there is no production release/head-advance
   path (plan r4 step 5a expects PD to release `gift_head` after drain). After 4
   installs per boot the donation path yields `MEM_RETURN_SLOT_FULL` regardless
   of manager drain — affects INV-811-10 retry and the `mm_usermgr_death_reclaim`
   full-slot leg. QE/owner disposition needed before C2.
5. **Dry-pulse pin scope (audit F-note 5):** pin the delivered PD dry points
   (quarantine full, hole-fragmented, unclaimed overflow, budget deny, grants
   full, region exhausted); there is no kernel-side `MEM_RETURN_SLOT_FULL` pulse.
6. **C1 test-side pins** (plan steps 22–29): `mm_usermgr_retype_only`,
   `mem_mgr_static_pools_leg`, `mm_usermgr_app_reachability`, plus ABI golden
   `slot 63 == sys_unimplemented`, `CAP_RETYPE` arg3 child handle, `BUDGET_SET`
   policy pin; then C2 profile flips (steps 30–34) and the certified 2×3 gate.

## Verification gate (QE station `nexios-qe`)

- Host gates: `validate_style.py --severity error --quiet`,
  `check_footprint.py --root . --manifest tools/meson/footprint-manifest.txt`,
  `test_footprint_gate.py`, `test_mem_mgr_wire_parity.py`, `check-config.py`.
- 2×3 OFF `mm_usermgr` (22/0 after QE B2 pins) + ON builddir `mm_usermgr`
  22/0 on x86_64/aarch64/riscv64.
- ABI golden + regression classes: `core_syscall`, `capability`,
  `elf_loader`, `selftest`, `servers`; then `./scripts/wait_station.sh 811 qe-station`
  before handing #811 back to DEV for C1/C2.

**Station result (`nexios-qe`, tree `45738834e`):**
`MAX_WAIT=0 ./scripts/wait_station.sh 811 qe-station` →
`[P811]DONE a=3 b=19 c=0 d=0 t=19` — **19/19 PASS, 0 failures**
(5/5 host gates, 2×3 OFF `mm_usermgr` 22/0, ON `mm_usermgr` 22/0 on all
3 arches, `core_syscall` 91/0, `capability` 215/0, `elf_loader` 29/0,
`selftest` 151/0, `servers` 93/0). Logs:
`/tmp/jarvis-meson-nexios/dev811-b34-station.log` and
`dev811-b34-hostgates.log` on `qe-station`.
