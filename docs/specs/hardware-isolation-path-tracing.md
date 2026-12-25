# Hardware-isolation path tracing (SIL 3 securement, issue #770)

The order-sensitive `kernel::path_step()` / `path_validate()` primitive
(`src/kernel/core/path_tracer.hpp`) is extended from scheduler/task/VMM
dispatch into the v0.6.5 Hardware Isolation hotspots.  Each segment is a
separate step registry in a dedicated `*_path.hpp` header:

| Registry | Header | Steps (ordered) |
|---|---|---|
| `IommuLifecycleSteps` | `iommu/iommu_path.hpp` | Create, Map, Invalidate, Attach, Invalidate, Unmap, Invalidate, Detach, Invalidate, Destroy |
| `DmaCapSteps` | `cap/dma_cap_path.hpp` | CreateForTask, BindOwner, Validate, Revoke, Dispose |
| `AffinitySteps` | `task/affinity_path.hpp` | Validate, QuiesceEnter, MaskClamp, DequeueOld, ReenqueueTarget, PinUpdate, QuiesceExit, Refuse |
| `WatchdogRecoverySteps` | `task/watchdog_path.hpp` | Checkpoint, BudgetExpired, Fire, QuarantineEscalate, RecoveryAck |
| `PmmOwnerSteps` | `memory/pmm_path.hpp` | Validate, OwnerStamp, MapBind, Unmap, OwnerClear, Free, Reject |

`path_tracer.hpp`/`.cpp` carry independent per-CPU chain slots per segment
(`PathChannel::Shared` defaults keep dispatch/task/VMM chains byte-identical
to before #770; `Iommu`, `DmaCap`, `Affinity`, `Watchdog`, `Pmm` each have
their own channel).  Each header provides `path_expected(...)` constants,
bit-distinctness `static_assert`s, and a debug-only `g_test_skip_*` mask
(compiled out in release); tests use `path_reset(PathChannel::X)` /
`path_validate(expected, PathChannel::X)` (or `path_checkpoint` /
`path_resume_validate` with the same channel).  Every `*_step()` helper is a
single lock-free fold into the own-CPU channel slot: no allocation, no locks,
no unbounded spin, no production reset or validation.  Steps are recorded
once per call/transaction, never per tick or per page (per-page loops fold
into one step, following `vmm_path.hpp`).  All step sites hold IrqGuard or a
spinlock/IRQ-off context; no step runs in the per-tick RMS bitmap scan.

## Safety contracts secured

1. **IOMMU/DMA domain lifecycle** (`iommu.cpp`): `Attach` is recorded only
   after the second-level tables and context entry are published; `Map` /
   `Unmap` precede their `Invalidate` (a FAILED invalidation leaves the chain
   without the trailing `Invalidate`, fail-closed); `Destroy` follows
   quiesced mappings/attachments.  No DMA frame is released before an
   invalidation step; no domain is destroyed before its attachments quiesce.
2. **DMA capability ownership** (`cap/iommu.cpp`, `syscall_handlers_iommu.cpp`):
   `CreateForTask` precedes `BindOwner`; every state-changing mapping op
   records `Validate` after owner/domain/slot/generation checks; `Revoke`
   (domain removed first, then authority revoked) precedes `Dispose`.
3. **CPU pinning / core isolation** (`scheduler_registry.cpp`):
   `set_affinity_err()` records `Validate → QuiesceEnter → MaskClamp` before
   any queue mutation; refusal legs record `Refuse → QuiesceExit`; successful
   moves record `DequeueOld → ReenqueueTarget → PinUpdate → QuiesceExit`, so a
   missing quiesce/dequeue/re-enqueue is order-detectable; `scheduler_lock_`
   is never held across quiesce.
4. **Partition / watchdog recovery** (`tick_watchdog.cpp`,
   `scheduler_watchdog.cpp`, `syscall_handlers_watchdog.cpp`): a healthy
   checkpoint records `Checkpoint`; tick/deadline grace expiry records
   `BudgetExpired` before `Fire` (`k_watchdog_tick_fire_expected`); the
   watchdog expiry handler records `Fire` after its dmesg record and before
   the response action, and the default KILL arm records `QuarantineEscalate`
   after `defer_kill` (`k_watchdog_kill_expected`); a successful
   `sys_watchdog_kick` records `RecoveryAck` (`k_watchdog_recovery_ack_expected`;
   expiry followed by a kick yields `k_watchdog_kill_recovery_expected`).
   The #764 breaker shield is unchanged and intentionally not traced (no step
   in the per-tick RMS bitmap scan; a breaker may not force-dispatch a victim
   strictly below a runnable harness).
5. **PMM owner-bit / frame-cap transitions** (`pmm.cpp`, `vmm_cap.cpp`):
   allocation records `Validate → OwnerStamp` (or terminal `Reject`); frame
   cap map/unmap record `Validate` then `MapBind`/`Unmap` on success; free
   records `Validate → OwnerClear → Free` (refused/already-free pages
   `Validate → Reject`; out-of-window free returns with no step).  DMA-cap
   create allocation failure rolls back with `CreateForTask` only (no
   `BindOwner`).  Owner stamping/mapping happens only after validation; unmap
   precedes owner clear and free.

## Non-goals (bounded hot path)

No steps in per-tick RMS bitmap scans, per-page map loops, `IrqGuard`/
`scheduler_lock_` fast paths, or asm ISR epilogues; no production
`path_reset()`/`path_validate()`; no locks or allocation in any `*_step()`
helper.  The benchmark gate keeps `bench_path_tracer` < 100 cycles/step on
all three architectures.

## Test contract (QE lane)

Tests in `path_tracer` / `core_tracing` cover full ordered paths,
missing/duplicate/reordered steps, terminal/refusal legs and each
`g_test_skip_*` mask; expected test counts are updated in
`test_expected_counts.hpp`.  Debug-only mask symbols are
`g_test_skip_iommu_step`, `g_test_skip_dma_cap_step`,
`g_test_skip_affinity_step`, `g_test_skip_watchdog_step`,
`g_test_skip_pmm_step`.
