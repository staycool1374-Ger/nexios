/*
 * NexIOS RTOS — Development Roadmap / Kernel Core
 * Copyright (C) 2026 Arnold Hasshold
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <https://www.gnu.org/licenses/>.
 */

/// @file test_path_tracer.cpp
/// @brief PathTracer core-primer tests (issue #347 Slice A): chain math,
///        missing/duplicate detection, checkpoint/resume, scoped-enum
///        steps. Purely computational — no kernel state touched beyond the
///        tracer's own per-CPU slot, reset before and after every test.

#include <test.hpp>
#include <kernel/arch/hal/irq_guard.hpp>
#include <kernel/core/path_tracer.hpp>
#include <kernel/iommu/iommu_path.hpp>
#include <kernel/cap/dma_cap_path.hpp>
#include <kernel/task/affinity_path.hpp>
#include <kernel/task/watchdog_path.hpp>
#include <kernel/memory/pmm_path.hpp>

using namespace kernel;

namespace {

/// @brief Scoped-enum step registry (the #348-D1 pattern Slice B–D copy).
enum class TracerTestSteps : uint64_t {
    Enter   = 1ULL << 0,
    Validate = 1ULL << 1,
    Commit  = 1ULL << 2,
    Publish = 1ULL << 3,
    Arm     = 1ULL << 4,
    Retire  = 1ULL << 5,
};

constexpr uint64_t k_full_test_path =
    path_expected(TracerTestSteps::Enter, TracerTestSteps::Validate,
                  TracerTestSteps::Commit, TracerTestSteps::Publish,
                  TracerTestSteps::Arm, TracerTestSteps::Retire);
constexpr uint64_t k_first_three =
    path_expected(TracerTestSteps::Enter, TracerTestSteps::Validate,
                  TracerTestSteps::Commit);

// Background ISR/dispatch steps share PathChannel::Shared; holding IRQs
// off for the purely computational chain assertions keeps the shared
// slot free of concurrent folds.
struct SharedPathGuard {
    arch::IrqGuard irq_guard{};
    SharedPathGuard() noexcept { path_reset(PathChannel::Shared); }
    ~SharedPathGuard() noexcept { path_reset(PathChannel::Shared); }
};

static void test_path_tracer_chain_math() {
    SharedPathGuard shared_guard;
    path_reset();
    path_step(TracerTestSteps::Enter);
    path_step(TracerTestSteps::Validate);
    path_step(TracerTestSteps::Commit);
    JARVIS_ASSERT(path_validate(k_first_three));
    JARVIS_ASSERT(!path_validate(
        path_expected(TracerTestSteps::Enter, TracerTestSteps::Validate)));
    path_reset();
}

static void test_path_tracer_missing_step_detected() {
    SharedPathGuard shared_guard;
    // The missing-e() shape: all steps except Commit are recorded.
    path_reset();
    path_step(TracerTestSteps::Enter);
    path_step(TracerTestSteps::Validate);
    // Commit skipped.
    path_step(TracerTestSteps::Publish);
    path_step(TracerTestSteps::Arm);
    path_step(TracerTestSteps::Retire);
    JARVIS_ASSERT(!path_validate(k_full_test_path));
    const uint64_t without_commit =
        path_expected(TracerTestSteps::Enter, TracerTestSteps::Validate,
                      TracerTestSteps::Publish, TracerTestSteps::Arm,
                      TracerTestSteps::Retire);
    JARVIS_ASSERT(path_validate(without_commit));
    path_reset();
}

static void test_path_tracer_duplicate_step_detected() {
    SharedPathGuard shared_guard;
    path_reset();
    path_step(TracerTestSteps::Enter);
    path_step(TracerTestSteps::Enter);
    // Two steps do not fold to the single-step value, and not to zero.
    JARVIS_ASSERT(!path_validate(path_expected(TracerTestSteps::Enter)));
    JARVIS_ASSERT(!path_validate(0));
    path_reset();
}

static void test_path_tracer_reorder_detected() {
    SharedPathGuard shared_guard;
    // The order-sensitivity contract (#362): a permutation of two distinct
    // steps must NOT validate against the in-order value. Under the old
    // XOR fold these were equal (a^b == b^a).
    const uint64_t in_order =
        path_expected(TracerTestSteps::Enter, TracerTestSteps::Validate);
    const uint64_t swapped =
        path_expected(TracerTestSteps::Validate, TracerTestSteps::Enter);
    JARVIS_ASSERT(in_order != swapped);

    path_reset();
    path_step(TracerTestSteps::Enter);
    path_step(TracerTestSteps::Validate);
    JARVIS_ASSERT(path_validate(in_order));
    JARVIS_ASSERT(!path_validate(swapped));
    path_reset();

    // Reordered full path: same step SET, different order → mismatch.
    path_reset();
    path_step(TracerTestSteps::Validate);
    path_step(TracerTestSteps::Enter);
    path_step(TracerTestSteps::Commit);
    path_step(TracerTestSteps::Publish);
    path_step(TracerTestSteps::Arm);
    path_step(TracerTestSteps::Retire);
    JARVIS_ASSERT(!path_validate(k_full_test_path));
    path_reset();
}

static void test_path_tracer_checkpoint_resume() {
    SharedPathGuard shared_guard;
    path_reset();
    path_step(TracerTestSteps::Enter);
    path_step(TracerTestSteps::Validate);
    const uint64_t handoff = path_checkpoint();
    // === <Break>: preemptible window, chain untouched ===
    JARVIS_ASSERT(path_resume_validate(handoff));
    path_step(TracerTestSteps::Commit);
    path_step(TracerTestSteps::Publish);
    // After stepping, the chain no longer equals the handoff.
    JARVIS_ASSERT(!path_resume_validate(handoff));
    JARVIS_ASSERT(path_validate(
        path_expected(TracerTestSteps::Enter, TracerTestSteps::Validate,
                      TracerTestSteps::Commit, TracerTestSteps::Publish)));
    path_reset();
}

static void test_path_tracer_scoped_enum_full_path() {
    SharedPathGuard shared_guard;
    path_reset();
    path_step(TracerTestSteps::Enter);
    path_step(TracerTestSteps::Validate);
    path_step(TracerTestSteps::Commit);
    path_step(TracerTestSteps::Publish);
    path_step(TracerTestSteps::Arm);
    path_step(TracerTestSteps::Retire);
    JARVIS_ASSERT(path_validate(k_full_test_path));
    path_reset();
}

static void test_path_tracer_reset_clears_chain() {
    SharedPathGuard shared_guard;
    path_step(TracerTestSteps::Enter);
    path_step(TracerTestSteps::Arm);
    path_reset();
    JARVIS_ASSERT(path_validate(0));
    JARVIS_ASSERT(!path_validate(k_full_test_path));
}

/// @brief Reset all channels before and after a hardware-isolation segment
///        test so no guest kernel activity leaks into the assertions.
static void reset_all_path_channels() {
    path_reset(PathChannel::Iommu);
    path_reset(PathChannel::DmaCap);
    path_reset(PathChannel::Affinity);
    path_reset(PathChannel::Watchdog);
    path_reset(PathChannel::Pmm);
}

static void test_path_tracer_channels_isolated() {
    reset_all_path_channels();
    iommu_step(IommuLifecycleSteps::Create);
    dma_cap_step(DmaCapSteps::BindOwner);
    affinity_step(AffinitySteps::MaskClamp);
    watchdog_step(WatchdogRecoverySteps::RecoveryAck);
    pmm_owner_step(PmmOwnerSteps::OwnerStamp);

    JARVIS_ASSERT(path_validate(
        path_expected(IommuLifecycleSteps::Create), PathChannel::Iommu));
    JARVIS_ASSERT(path_validate(
        path_expected(DmaCapSteps::BindOwner), PathChannel::DmaCap));
    JARVIS_ASSERT(path_validate(
        path_expected(AffinitySteps::MaskClamp), PathChannel::Affinity));
    JARVIS_ASSERT(path_validate(k_watchdog_recovery_ack_expected,
                                PathChannel::Watchdog));
    JARVIS_ASSERT(path_validate(
        path_expected(PmmOwnerSteps::OwnerStamp), PathChannel::Pmm));

    // One channel's step must never fold into another channel's chain.
    JARVIS_ASSERT(!path_validate(0, PathChannel::Iommu));
    JARVIS_ASSERT(!path_validate(
        path_expected(IommuLifecycleSteps::Attach), PathChannel::DmaCap));
    JARVIS_ASSERT(!path_validate(
        path_expected(PmmOwnerSteps::OwnerClear), PathChannel::Affinity));
    reset_all_path_channels();
}

static void test_path_tracer_iommu_domain_bind_path() {
    reset_all_path_channels();
    iommu_step(IommuLifecycleSteps::Create);
    iommu_step(IommuLifecycleSteps::Map);
    iommu_step(IommuLifecycleSteps::Invalidate);
    iommu_step(IommuLifecycleSteps::Attach);
    // Missing final invalidation: domain not yet safely bound.
    JARVIS_ASSERT(!path_validate(k_iommu_domain_bind_expected,
                                 PathChannel::Iommu));
    iommu_step(IommuLifecycleSteps::Invalidate);
    JARVIS_ASSERT(path_validate(k_iommu_domain_bind_expected,
                                PathChannel::Iommu));
    JARVIS_ASSERT(!path_validate(k_iommu_attach_expected,
                                 PathChannel::Iommu));
    reset_all_path_channels();
}

static void test_path_tracer_iommu_teardown_path() {
    reset_all_path_channels();
    iommu_step(IommuLifecycleSteps::Unmap);
    JARVIS_ASSERT(!path_validate(k_iommu_unmap_expected, PathChannel::Iommu));
    iommu_step(IommuLifecycleSteps::Invalidate);
    JARVIS_ASSERT(path_validate(k_iommu_unmap_expected, PathChannel::Iommu));
    iommu_step(IommuLifecycleSteps::Detach);
    iommu_step(IommuLifecycleSteps::Invalidate);
    JARVIS_ASSERT(path_validate(
        path_expected(IommuLifecycleSteps::Unmap,
                      IommuLifecycleSteps::Invalidate,
                      IommuLifecycleSteps::Detach,
                      IommuLifecycleSteps::Invalidate),
        PathChannel::Iommu));
    JARVIS_ASSERT(!path_validate(k_iommu_teardown_expected,
                                 PathChannel::Iommu));
    iommu_step(IommuLifecycleSteps::Destroy);
    JARVIS_ASSERT(path_validate(k_iommu_teardown_expected,
                                PathChannel::Iommu));

    // Standalone detach leg.
    reset_all_path_channels();
    iommu_step(IommuLifecycleSteps::Detach);
    iommu_step(IommuLifecycleSteps::Invalidate);
    JARVIS_ASSERT(path_validate(k_iommu_detach_expected, PathChannel::Iommu));

    // Order sensitivity: invalidation before unmap/detach must not validate.
    reset_all_path_channels();
    iommu_step(IommuLifecycleSteps::Invalidate);
    iommu_step(IommuLifecycleSteps::Unmap);
    iommu_step(IommuLifecycleSteps::Detach);
    iommu_step(IommuLifecycleSteps::Invalidate);
    iommu_step(IommuLifecycleSteps::Destroy);
    JARVIS_ASSERT(!path_validate(k_iommu_teardown_expected,
                                 PathChannel::Iommu));
    reset_all_path_channels();
}

static void test_path_tracer_iommu_skip_mask() {
    reset_all_path_channels();
#if defined(CONFIG_DEBUG)
    g_test_skip_iommu_step =
        static_cast<uint64_t>(to_underlying(IommuLifecycleSteps::Invalidate));
#endif
    iommu_step(IommuLifecycleSteps::Create);
    iommu_step(IommuLifecycleSteps::Map);
    iommu_step(IommuLifecycleSteps::Invalidate);
    iommu_step(IommuLifecycleSteps::Attach);
    iommu_step(IommuLifecycleSteps::Invalidate);
    JARVIS_ASSERT(!path_validate(k_iommu_domain_bind_expected,
                                 PathChannel::Iommu));
    JARVIS_ASSERT(path_validate(path_expected(IommuLifecycleSteps::Create,
                                              IommuLifecycleSteps::Map,
                                              IommuLifecycleSteps::Attach),
                                PathChannel::Iommu));
#if defined(CONFIG_DEBUG)
    g_test_skip_iommu_step = 0;
#endif
    // Clean teardown chain with masks restored.
    reset_all_path_channels();
    iommu_step(IommuLifecycleSteps::Unmap);
    iommu_step(IommuLifecycleSteps::Invalidate);
    iommu_step(IommuLifecycleSteps::Detach);
    iommu_step(IommuLifecycleSteps::Invalidate);
    iommu_step(IommuLifecycleSteps::Destroy);
    JARVIS_ASSERT(path_validate(k_iommu_teardown_expected,
                                PathChannel::Iommu));
    reset_all_path_channels();
}

static void test_path_tracer_dma_cap_lifecycle_path() {
    reset_all_path_channels();
    dma_cap_step(DmaCapSteps::CreateForTask);
    dma_cap_step(DmaCapSteps::BindOwner);
    JARVIS_ASSERT(path_validate(k_dma_cap_create_expected,
                                PathChannel::DmaCap));
    JARVIS_ASSERT(!path_validate(k_dma_cap_lifecycle_expected,
                                 PathChannel::DmaCap));
    dma_cap_step(DmaCapSteps::Revoke);
    dma_cap_step(DmaCapSteps::Dispose);
    JARVIS_ASSERT(path_validate(k_dma_cap_lifecycle_expected,
                                PathChannel::DmaCap));

    // Standalone revoke/dispose leg.
    reset_all_path_channels();
    dma_cap_step(DmaCapSteps::Revoke);
    dma_cap_step(DmaCapSteps::Dispose);
    JARVIS_ASSERT(path_validate(k_dma_cap_revoke_dispose_expected,
                                PathChannel::DmaCap));

    // Allocation-failure rollback: CreateForTask only, no BindOwner.
    reset_all_path_channels();
    dma_cap_step(DmaCapSteps::CreateForTask);
    JARVIS_ASSERT(path_validate(path_expected(DmaCapSteps::CreateForTask),
                                PathChannel::DmaCap));
    JARVIS_ASSERT(!path_validate(k_dma_cap_create_expected,
                                 PathChannel::DmaCap));
    JARVIS_ASSERT(!path_validate(k_dma_cap_lifecycle_expected,
                                 PathChannel::DmaCap));

    // Validation leg and reversed revoke/dispose order.
    reset_all_path_channels();
    dma_cap_step(DmaCapSteps::Validate);
    JARVIS_ASSERT(path_validate(k_dma_cap_validate_expected,
                                PathChannel::DmaCap));
    reset_all_path_channels();
    dma_cap_step(DmaCapSteps::Dispose);
    dma_cap_step(DmaCapSteps::Revoke);
    dma_cap_step(DmaCapSteps::CreateForTask);
    dma_cap_step(DmaCapSteps::BindOwner);
    JARVIS_ASSERT(!path_validate(k_dma_cap_lifecycle_expected,
                                 PathChannel::DmaCap));
    reset_all_path_channels();
}

static void test_path_tracer_dma_cap_skip_mask() {
    reset_all_path_channels();
#if defined(CONFIG_DEBUG)
    g_test_skip_dma_cap_step =
        static_cast<uint64_t>(to_underlying(DmaCapSteps::BindOwner));
#endif
    dma_cap_step(DmaCapSteps::CreateForTask);
    dma_cap_step(DmaCapSteps::BindOwner);
    dma_cap_step(DmaCapSteps::Revoke);
    dma_cap_step(DmaCapSteps::Dispose);
    JARVIS_ASSERT(!path_validate(k_dma_cap_lifecycle_expected,
                                 PathChannel::DmaCap));
    JARVIS_ASSERT(path_validate(path_expected(DmaCapSteps::CreateForTask,
                                              DmaCapSteps::Revoke,
                                              DmaCapSteps::Dispose),
                                PathChannel::DmaCap));
#if defined(CONFIG_DEBUG)
    g_test_skip_dma_cap_step = 0;
#endif
    reset_all_path_channels();
}

static void test_path_tracer_affinity_legs() {
    reset_all_path_channels();
    affinity_step(AffinitySteps::Validate);
    affinity_step(AffinitySteps::QuiesceEnter);
    affinity_step(AffinitySteps::MaskClamp);
    affinity_step(AffinitySteps::DequeueOld);
    affinity_step(AffinitySteps::ReenqueueTarget);
    affinity_step(AffinitySteps::PinUpdate);
    JARVIS_ASSERT(!path_validate(k_affinity_move_expected,
                                 PathChannel::Affinity));
    affinity_step(AffinitySteps::QuiesceExit);
    JARVIS_ASSERT(path_validate(k_affinity_move_expected,
                                PathChannel::Affinity));

    // No-op leg (same target mask).
    reset_all_path_channels();
    affinity_step(AffinitySteps::Validate);
    affinity_step(AffinitySteps::QuiesceEnter);
    affinity_step(AffinitySteps::MaskClamp);
    affinity_step(AffinitySteps::QuiesceExit);
    JARVIS_ASSERT(path_validate(k_affinity_noop_expected,
                                PathChannel::Affinity));
    JARVIS_ASSERT(!path_validate(k_affinity_move_expected,
                                 PathChannel::Affinity));

    // Refusal leg (remote-current / admission refusal).
    reset_all_path_channels();
    affinity_step(AffinitySteps::Validate);
    affinity_step(AffinitySteps::QuiesceEnter);
    affinity_step(AffinitySteps::MaskClamp);
    affinity_step(AffinitySteps::Refuse);
    affinity_step(AffinitySteps::QuiesceExit);
    JARVIS_ASSERT(path_validate(k_affinity_refuse_expected,
                                PathChannel::Affinity));

    // Reordering: dequeue before mask clamp must not validate.
    reset_all_path_channels();
    affinity_step(AffinitySteps::Validate);
    affinity_step(AffinitySteps::QuiesceEnter);
    affinity_step(AffinitySteps::DequeueOld);
    affinity_step(AffinitySteps::MaskClamp);
    affinity_step(AffinitySteps::ReenqueueTarget);
    affinity_step(AffinitySteps::PinUpdate);
    affinity_step(AffinitySteps::QuiesceExit);
    JARVIS_ASSERT(!path_validate(k_affinity_move_expected,
                                 PathChannel::Affinity));
    reset_all_path_channels();
}

static void test_path_tracer_affinity_skip_mask() {
    reset_all_path_channels();
#if defined(CONFIG_DEBUG)
    g_test_skip_affinity_step =
        static_cast<uint64_t>(to_underlying(AffinitySteps::QuiesceExit));
#endif
    affinity_step(AffinitySteps::Validate);
    affinity_step(AffinitySteps::QuiesceEnter);
    affinity_step(AffinitySteps::MaskClamp);
    affinity_step(AffinitySteps::DequeueOld);
    affinity_step(AffinitySteps::ReenqueueTarget);
    affinity_step(AffinitySteps::PinUpdate);
    affinity_step(AffinitySteps::QuiesceExit);
    JARVIS_ASSERT(!path_validate(k_affinity_move_expected,
                                 PathChannel::Affinity));
    JARVIS_ASSERT(path_validate(path_expected(AffinitySteps::Validate,
                                              AffinitySteps::QuiesceEnter,
                                              AffinitySteps::MaskClamp,
                                              AffinitySteps::DequeueOld,
                                              AffinitySteps::ReenqueueTarget,
                                              AffinitySteps::PinUpdate),
                                PathChannel::Affinity));
#if defined(CONFIG_DEBUG)
    g_test_skip_affinity_step = 0;
#endif
    reset_all_path_channels();
}

static void test_path_tracer_watchdog_sequences() {
    reset_all_path_channels();
    watchdog_step(WatchdogRecoverySteps::Checkpoint);
    JARVIS_ASSERT(path_validate(k_watchdog_checkpoint_expected,
                                PathChannel::Watchdog));

    // Tick/deadline grace expiry: BudgetExpired -> Fire.
    reset_all_path_channels();
    watchdog_step(WatchdogRecoverySteps::BudgetExpired);
    JARVIS_ASSERT(!path_validate(k_watchdog_tick_fire_expected,
                                 PathChannel::Watchdog));
    watchdog_step(WatchdogRecoverySteps::Fire);
    JARVIS_ASSERT(path_validate(k_watchdog_tick_fire_expected,
                                PathChannel::Watchdog));

    // Watchdog expiry default KILL arm and supervisor recovery.
    reset_all_path_channels();
    watchdog_step(WatchdogRecoverySteps::Fire);
    JARVIS_ASSERT(path_validate(k_watchdog_fire_expected,
                                PathChannel::Watchdog));
    JARVIS_ASSERT(!path_validate(k_watchdog_kill_expected,
                                 PathChannel::Watchdog));
    watchdog_step(WatchdogRecoverySteps::QuarantineEscalate);
    JARVIS_ASSERT(path_validate(k_watchdog_kill_expected,
                                PathChannel::Watchdog));
    JARVIS_ASSERT(!path_validate(k_watchdog_kill_recovery_expected,
                                 PathChannel::Watchdog));
    watchdog_step(WatchdogRecoverySteps::RecoveryAck);
    JARVIS_ASSERT(path_validate(k_watchdog_kill_recovery_expected,
                                PathChannel::Watchdog));

    // Standalone recovery ack leg.
    reset_all_path_channels();
    watchdog_step(WatchdogRecoverySteps::RecoveryAck);
    JARVIS_ASSERT(path_validate(k_watchdog_recovery_ack_expected,
                                PathChannel::Watchdog));
    JARVIS_ASSERT(!path_validate(k_watchdog_checkpoint_expected,
                                 PathChannel::Watchdog));
    reset_all_path_channels();
}

static void test_path_tracer_watchdog_skip_mask() {
    reset_all_path_channels();
#if defined(CONFIG_DEBUG)
    g_test_skip_watchdog_step =
        static_cast<uint64_t>(to_underlying(WatchdogRecoverySteps::Fire));
#endif
    watchdog_step(WatchdogRecoverySteps::Fire);
    watchdog_step(WatchdogRecoverySteps::QuarantineEscalate);
    JARVIS_ASSERT(!path_validate(k_watchdog_kill_expected,
                                 PathChannel::Watchdog));
    JARVIS_ASSERT(path_validate(
        path_expected(WatchdogRecoverySteps::QuarantineEscalate),
        PathChannel::Watchdog));
#if defined(CONFIG_DEBUG)
    g_test_skip_watchdog_step = 0;
#endif
    reset_all_path_channels();
}

static void test_path_tracer_pmm_owner_transitions() {
    // One chain per call: each leg resets before its expected validation.
    reset_all_path_channels();
    pmm_owner_step(PmmOwnerSteps::Validate);
    JARVIS_ASSERT(!path_validate(k_pmm_alloc_expected, PathChannel::Pmm));
    pmm_owner_step(PmmOwnerSteps::OwnerStamp);
    JARVIS_ASSERT(path_validate(k_pmm_alloc_expected, PathChannel::Pmm));

    reset_all_path_channels();
    pmm_owner_step(PmmOwnerSteps::Validate);
    pmm_owner_step(PmmOwnerSteps::MapBind);
    JARVIS_ASSERT(path_validate(k_pmm_map_expected, PathChannel::Pmm));

    reset_all_path_channels();
    pmm_owner_step(PmmOwnerSteps::Validate);
    pmm_owner_step(PmmOwnerSteps::Unmap);
    JARVIS_ASSERT(path_validate(k_pmm_unmap_expected, PathChannel::Pmm));

    reset_all_path_channels();
    pmm_owner_step(PmmOwnerSteps::Validate);
    pmm_owner_step(PmmOwnerSteps::OwnerClear);
    JARVIS_ASSERT(!path_validate(k_pmm_free_expected, PathChannel::Pmm));
    pmm_owner_step(PmmOwnerSteps::Free);
    JARVIS_ASSERT(path_validate(k_pmm_free_expected, PathChannel::Pmm));

    // Full owner lifecycle: alloc -> map -> unmap -> free on one chain.
    reset_all_path_channels();
    pmm_owner_step(PmmOwnerSteps::Validate);
    pmm_owner_step(PmmOwnerSteps::OwnerStamp);
    pmm_owner_step(PmmOwnerSteps::Validate);
    pmm_owner_step(PmmOwnerSteps::MapBind);
    pmm_owner_step(PmmOwnerSteps::Validate);
    pmm_owner_step(PmmOwnerSteps::Unmap);
    pmm_owner_step(PmmOwnerSteps::Validate);
    pmm_owner_step(PmmOwnerSteps::OwnerClear);
    pmm_owner_step(PmmOwnerSteps::Free);
    JARVIS_ASSERT(path_validate(k_pmm_owner_lifecycle_expected,
                                PathChannel::Pmm));

    // Terminal rejection leg.
    reset_all_path_channels();
    pmm_owner_step(PmmOwnerSteps::Validate);
    pmm_owner_step(PmmOwnerSteps::Reject);
    JARVIS_ASSERT(!path_validate(k_pmm_alloc_expected, PathChannel::Pmm));
    JARVIS_ASSERT(!path_validate(k_pmm_free_expected, PathChannel::Pmm));
    JARVIS_ASSERT(path_validate(path_expected(PmmOwnerSteps::Validate,
                                              PmmOwnerSteps::Reject),
                                PathChannel::Pmm));

    // Owner stamp before validation must not validate the alloc contract.
    reset_all_path_channels();
    pmm_owner_step(PmmOwnerSteps::OwnerStamp);
    pmm_owner_step(PmmOwnerSteps::Validate);
    JARVIS_ASSERT(!path_validate(k_pmm_alloc_expected, PathChannel::Pmm));
    reset_all_path_channels();
}

static void test_path_tracer_pmm_skip_mask() {
    reset_all_path_channels();
#if defined(CONFIG_DEBUG)
    g_test_skip_pmm_step =
        static_cast<uint64_t>(to_underlying(PmmOwnerSteps::OwnerClear));
#endif
    pmm_owner_step(PmmOwnerSteps::Validate);
    pmm_owner_step(PmmOwnerSteps::OwnerClear);
    pmm_owner_step(PmmOwnerSteps::Free);
    JARVIS_ASSERT(!path_validate(k_pmm_free_expected, PathChannel::Pmm));
    JARVIS_ASSERT(path_validate(path_expected(PmmOwnerSteps::Validate,
                                              PmmOwnerSteps::Free),
                                PathChannel::Pmm));
#if defined(CONFIG_DEBUG)
    g_test_skip_pmm_step = 0;
#endif
    reset_all_path_channels();
}

static void test_path_tracer_hw_checkpoint_resume() {
    reset_all_path_channels();
    iommu_step(IommuLifecycleSteps::Create);
    iommu_step(IommuLifecycleSteps::Map);
    const uint64_t iommu_handoff = path_checkpoint(PathChannel::Iommu);
    // Activity on another channel must not perturb the Iommu handoff.
    dma_cap_step(DmaCapSteps::Validate);
    affinity_step(AffinitySteps::Validate);
    watchdog_step(WatchdogRecoverySteps::Checkpoint);
    pmm_owner_step(PmmOwnerSteps::Validate);
    JARVIS_ASSERT(path_resume_validate(iommu_handoff, PathChannel::Iommu));
    iommu_step(IommuLifecycleSteps::Invalidate);
    JARVIS_ASSERT(!path_resume_validate(iommu_handoff, PathChannel::Iommu));
    JARVIS_ASSERT(path_validate(path_expected(IommuLifecycleSteps::Create,
                                              IommuLifecycleSteps::Map,
                                              IommuLifecycleSteps::Invalidate),
                                PathChannel::Iommu));
    reset_all_path_channels();
}

} // namespace

void register_path_tracer_tests() {
    JARVIS_REGISTER_TEST(path_tracer_chain_math);
    JARVIS_REGISTER_TEST(path_tracer_missing_step_detected);
    JARVIS_REGISTER_TEST(path_tracer_duplicate_step_detected);
    JARVIS_REGISTER_TEST(path_tracer_reorder_detected);
    JARVIS_REGISTER_TEST(path_tracer_checkpoint_resume);
    JARVIS_REGISTER_TEST(path_tracer_scoped_enum_full_path);
    JARVIS_REGISTER_TEST(path_tracer_reset_clears_chain);
    JARVIS_REGISTER_TEST(path_tracer_channels_isolated);
    JARVIS_REGISTER_TEST(path_tracer_iommu_domain_bind_path);
    JARVIS_REGISTER_TEST(path_tracer_iommu_teardown_path);
    JARVIS_REGISTER_TEST(path_tracer_iommu_skip_mask);
    JARVIS_REGISTER_TEST(path_tracer_dma_cap_lifecycle_path);
    JARVIS_REGISTER_TEST(path_tracer_dma_cap_skip_mask);
    JARVIS_REGISTER_TEST(path_tracer_affinity_legs);
    JARVIS_REGISTER_TEST(path_tracer_affinity_skip_mask);
    JARVIS_REGISTER_TEST(path_tracer_watchdog_sequences);
    JARVIS_REGISTER_TEST(path_tracer_watchdog_skip_mask);
    JARVIS_REGISTER_TEST(path_tracer_pmm_owner_transitions);
    JARVIS_REGISTER_TEST(path_tracer_pmm_skip_mask);
    JARVIS_REGISTER_TEST(path_tracer_hw_checkpoint_resume);
}
