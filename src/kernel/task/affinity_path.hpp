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
/// @file affinity_path.hpp
/// @brief CPU pinning / core-isolation step registry (issue #770).
/// One chain per Scheduler::set_affinity_err() call: Validate -> QuiesceEnter
/// -> MaskClamp -> Refuse | (DequeueOld -> ReenqueueTarget -> PinUpdate) ->
/// QuiesceExit.  Observe-only.  Contract: no task runnable on two CPUs, no
/// lost READY, scheduler_lock_ never held across quiesce.
#pragma once
#include <types.hpp>
#include <kernel/core/path_tracer.hpp>
namespace kernel {
enum class AffinitySteps : uint64_t {
    Validate        = 1ULL << 0, ///< task pointer/state validated
    QuiesceEnter    = 1ULL << 1, ///< quiesce window entered
    MaskClamp       = 1ULL << 2, ///< allowed/user mask finalized
    DequeueOld      = 1ULL << 3, ///< old placement removed/checked
    ReenqueueTarget = 1ULL << 4, ///< destination placement decided
    PinUpdate       = 1ULL << 5, ///< cpu_affinity publication completed
    QuiesceExit     = 1ULL << 6, ///< quiesce window exited
    Refuse          = 1ULL << 7, ///< remote-current/admission refusal
};
inline constexpr uint64_t k_affinity_move_expected = path_expected(
    AffinitySteps::Validate, AffinitySteps::QuiesceEnter,
    AffinitySteps::MaskClamp, AffinitySteps::DequeueOld,
    AffinitySteps::ReenqueueTarget, AffinitySteps::PinUpdate,
    AffinitySteps::QuiesceExit);
inline constexpr uint64_t k_affinity_noop_expected = path_expected(
    AffinitySteps::Validate, AffinitySteps::QuiesceEnter,
    AffinitySteps::MaskClamp, AffinitySteps::QuiesceExit);
inline constexpr uint64_t k_affinity_refuse_expected = path_expected(
    AffinitySteps::Validate, AffinitySteps::QuiesceEnter,
    AffinitySteps::MaskClamp, AffinitySteps::Refuse,
    AffinitySteps::QuiesceExit);
static_assert(k_affinity_move_expected != 0);
static_assert(k_affinity_move_expected != k_affinity_noop_expected);
static_assert(k_affinity_noop_expected != k_affinity_refuse_expected);
static_assert((static_cast<uint64_t>(to_underlying(AffinitySteps::Validate)) |
               static_cast<uint64_t>(to_underlying(AffinitySteps::QuiesceEnter)) |
               static_cast<uint64_t>(to_underlying(AffinitySteps::MaskClamp)) |
               static_cast<uint64_t>(to_underlying(AffinitySteps::DequeueOld)) |
               static_cast<uint64_t>(to_underlying(AffinitySteps::ReenqueueTarget)) |
               static_cast<uint64_t>(to_underlying(AffinitySteps::PinUpdate)) |
               static_cast<uint64_t>(to_underlying(AffinitySteps::QuiesceExit)) |
               static_cast<uint64_t>(to_underlying(AffinitySteps::Refuse))) ==
              0xFFULL);
#if defined(CONFIG_DEBUG)
extern uint64_t g_test_skip_affinity_step;
#endif
inline void affinity_step(uint64_t step_bit) noexcept {
#if defined(CONFIG_DEBUG)
    if ((g_test_skip_affinity_step & step_bit) != 0) return;
#endif
    path_step(step_bit, PathChannel::Affinity);
}
inline void affinity_step(AffinitySteps step_value) noexcept {
    affinity_step(static_cast<uint64_t>(to_underlying(step_value)));
}
} // namespace kernel
