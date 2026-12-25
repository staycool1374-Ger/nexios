# PLAN: #770 — SIL 3 path-tracer securement for v0.6.5 Hardware Isolation

## Retrieval artifacts
- `graphify query "path tracer order-sensitive path_step path_validate hardware isolation iommu watchdog pmm owner"`
  -> `path_tracer.hpp`, `path_step()/path_validate()`, `iommu.cpp`, `PMM`,
  `pmm.cpp`, `VMM`, `free_page`, `snapshot_restore`. **Used** to locate the
  tracer primitive and the five hardware-isolation production files; unrelated
  node hits (statemachine/current_task) ignored.
- `obsidian_search_vault("jarvis", ...)`: `path_tracer` / `path_step` matches
  `audits/plan-573-residuals.md`, `audits/report-2026-10-16T13-16-14Z.md`
  (prior Slice A-E path-tracer audit evidence: per-CPU fold, skip masks,
  `bench_path_tracer` < 100 cyc/step), `hardware isolation` matches
  `prompts/ROADMAP.md` milestone v0.6.5, `IOMMU domain` matches
  `audits/plan-562.md` / `specs/microkernel-transition.md`. **Used** for
  tracer contract, skip-mask discipline and v0.6.5 scope; unrelated matches
  ignored.

## Scope (observe-only, never gates production)
Extend `kernel::path_step`/`path_validate` with five bounded per-transaction
step registries (pattern: `scheduler_path.hpp`, `task_path.hpp`,
`vmm_path.hpp`): unique bits, `path_expected(...)` constants,
`static_assert` bit-distinctness/expected distinctness, debug-only
`g_test_skip_*` masks (compiled out in release), no locks/allocation/unbounded
spin, no per-tick/per-page steps.

Isolation: `path_tracer.hpp`/`.cpp` gain per-channel per-CPU slots
(`PathChannel::Shared` for existing dispatch/task/VMM chains; Iommu, DmaCap,
Affinity, Watchdog, Pmm for #770) so production steps in PMM/IOMMU/... do not
pollute the existing task/VMM shared chains; additions are `path_tracer.hpp`
117→140 (+23) and `path_tracer.cpp` 27→28 (+1).  Tests use
`path_reset(PathChannel::X)` / `path_validate(expected, PathChannel::X)`.

1. `src/kernel/iommu/iommu_path.hpp` — `IommuLifecycleSteps`:
   `Create, Map, Attach, Invalidate, Unmap, Detach, Destroy`.
   Production points (`iommu.cpp`): `domain_create` success (`Create`);
   `map_frame` commit then `iotlb_invalidate` success (`Map`, `Invalidate`);
   `attach_device` root/CTE publish then `ctx_cache_invalidate` success
   (`Attach`, `Invalidate`); `unmap_frame` record clear then invalidate
   (`Unmap`, `Invalidate`); `clear_attachment` clear + ctx invalidate
   (`Detach`, `Invalidate`); `domain_destroy` teardown complete (`Destroy`).
   Contract: attach only after SL tables/CTE publish; no frame released
   before invalidation; destroy after quiesce.
2. `src/kernel/cap/dma_cap_path.hpp` — `DmaCapSteps`:
   `CreateForTask, BindOwner, Validate, Revoke, Dispose`.
   Production points: `IoMmuDmaCap::create_for_task` (`CreateForTask` after
   domain claim, `BindOwner` after owner/target binding), `validate_iommu_pair`
   success (`Validate`), `IoMmuDmaCap::revoke` (`Revoke` after domain removed
   and authority revoked), `IoMmuDmaCap::dispose` (`Dispose`).
   Contract: ownership/generation validated on every state-changing op;
   revoke precedes dispose.
3. `src/kernel/task/affinity_path.hpp` — `AffinitySteps`:
   `Validate, QuiesceEnter, MaskClamp, DequeueOld, ReenqueueTarget, PinUpdate,
   QuiesceExit, Refuse`.
   Production points: `Scheduler::set_affinity_err` only (one chain per call):
   after `validate_task_ptr` (`Validate`), after `quiesce_enter`
   (`QuiesceEnter`), after allowed/user clamp (`MaskClamp`), refusal legs
   (`Refuse`) incl. remote-current and admission denial, move branch
   (`DequeueOld` after old queue detach, `ReenqueueTarget` after target
   enqueue decision, `PinUpdate` after affinity publication), `QuiesceExit`
   after every `quiesce_exit()`.  Contract: never runnable on two CPUs, no
   lost READY, no scheduler_lock_ across quiesce.
4. `src/kernel/task/watchdog_path.hpp` — `WatchdogRecoverySteps`:
   `Checkpoint, BudgetExpired, Fire, QuarantineEscalate, RecoveryAck`.
   Production points: `tick_watchdog::checkpoint` healthy path (`Checkpoint`)
   and grace expiry (`BudgetExpired` before `fire()`); `fire()` (`Fire`);
   `scheduler_watchdog` `deadline_miss_handler` budget-exhausted emits
   `BudgetExpired` then `Fire`; `watchdog_expiry_handler` emits `Fire` after
   its dmesg record and the default KILL arm emits `QuarantineEscalate` after
   `defer_kill`; `sys_watchdog_kick` success inside its IrqGuard emits
   `RecoveryAck`.  Reachable expected constants: `k_watchdog_checkpoint_expected`,
   `k_watchdog_tick_fire_expected` (BudgetExpired,Fire),
   `k_watchdog_fire_expected`, `k_watchdog_kill_expected` (Fire,QuarantineEscalate),
   `k_watchdog_kill_recovery_expected` (Fire,QuarantineEscalate,RecoveryAck),
   `k_watchdog_recovery_ack_expected`.  #764 breaker shield is unchanged and
   not traced (no per-tick RMS step).
5. `src/kernel/memory/pmm_path.hpp` — `PmmOwnerSteps`:
   `Validate, OwnerStamp, MapBind, Unmap, OwnerClear, Free, Reject`.
   Production points: `PMM::alloc_from_window_locked`/colored try-alloc and
   `PMM::free_page` (fold per-page loop to one step per call; `Validate`,
   `OwnerStamp` on success/`Reject` failure; free `Validate`, `OwnerClear`,
   `Free`); `VMM::map_frame_from_cap_err` (`Validate`, `MapBind` on success);
   `VMM::unmap_frame_from_cap_err` (`Validate`, `Unmap` on success).
   Contract: validate before stamp/bind; unmap before clear/free.

## Footprint/manifest update (explicit)
Five new production headers add files under `src/kernel/**`; the #476 S5-A
gate pins file count 501.  Update `tools/meson/footprint-manifest.txt`
(+5 rows: baseline 0, delta = actual lines, ceiling = lines) and
`tools/meson/check_footprint.py` `POST_DELETION_FILES 501 -> 506`; keep
`POST_DELETION_LINES`/`ALLOWANCE_LINES`/`TOTAL_CEILING` unchanged by
reducing non-pinned other-pool file deltas to free exactly the new headers'
lines (pool stays <=650, named `EXPECTED_DELTAS` unchanged).  Update
`docs/specs/microkernel-transition.md` footprint count note.  No new .cpp
(canonical `.cpp` count 155 unchanged); skip masks defined in existing TUs.

## Build/tooling dependency (also required by #750 default flip)
`tools/gen_test_registry.py` must evaluate config-guarded `JARVIS_TEST`
blocks exactly (compound `#if !(A || B)`, `defined()`, comparisons) from
`nexios_config.h` defaults + Meson `config_defs`; otherwise default-ON
release (non-LTO) links reference tests compiled out by QE's #763 gates.
Add `--config-def` from `src/meson.build`, include `nexios_config.h` as a
custom-target input, numeric evaluator + header declaration scanner.  QE
owns new registry generator tests.

## Tests (QE lane; dev read-only on `src/kernel/test/**`)
- Path-tracer/core-tracing: full path, missing/duplicate/reordered step,
  terminal/refuse legs and each `g_test_skip_*` mask for the five registries;
  expected counts (`test_expected_counts.hpp`) updated by QE.
- `bench_path_tracer` < 100 cyc/step on all 3 arches.
- `iommu_live`/`capability` (x86_64 with intel-iommu), `core_sched`
  (`set_affinity_err`), `deadline`/`watchdog` (`arm/kick/expiry`),
  `core_memory`/`core_vmm` (alloc/free/map/unmap owner bits).

## Verification (dev)
- Docs: `docs/specs/hardware-isolation-path-tracing.md` (contracts and safety
  rationale per segment; order sensitivity; non-goals; skip-mask discipline).
- x86_64/aarch64/riscv64 debug+release builds; default-ON config builds
  green; style Errors 0; sched-lock scan 0 new violations; footprint gate
  PASS; host suite 21/21; benchmark gate unchanged.
- SIL 3 plan + code audit APPROVED (nexios-audit).

## Footprint arithmetic (applied)
- New headers (baseline 0, delta=ceiling=lines): `iommu_path.hpp` 78,
  `dma_cap_path.hpp` 64, `affinity_path.hpp` 74, `watchdog_path.hpp` 71,
  `pmm_path.hpp` 75 (total 362).
- Modified existing files in manifest: `path_tracer.hpp` +23,
  `path_tracer.cpp` +1, `iommu.cpp` +28, `pmm.cpp` +23, `vmm_cap.cpp` +16,
  `cap/iommu.cpp` +11, `syscall_handlers_iommu.cpp` +4,
  `scheduler_registry.cpp` +15, `scheduler_watchdog.cpp` +7,
  `tick_watchdog.cpp` +7, `syscall_handlers_watchdog.cpp` +2.
  `scheduler_tick.cpp` is unchanged (ShieldHold removed).
- Non-pinned other-pool deltas rebalanced to actual-line ceilings
  (`syscall_handlers_fs.cpp`, `block_client.hpp`, `vfs_channel_client.hpp`,
  `cwd.hpp`, `vfs_types.hpp`, `fd_table.hpp` trimmed) so the other-file
  delta pool equals exactly 650; `POST_DELETION_FILES` 501→506;
  `EXPECTED_DELTAS`/baseline/allowance/ceiling sums unchanged
  (145731+9350=155081).  Gate result: `files=506 lines=152954
  canonical_cpp=155` (`check_footprint.py` passes).
- `tools/sched_lock_scan.py`: reviewed bounded annotations for the five
  step helpers; gate 0 new (134 baseline, 0 new).
- `tools/meson/check_footprint.py`: explanatory comment for the legacy
  573-73/manifest off-by-one with `POST_DELETION_FILES=506`.
