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
/// @file watchdog_path.hpp
/// @brief Partition/watchdog recovery step registry (issue #770).
/// Steps: Checkpoint, BudgetExpired -> Fire (tick/deadline), Fire ->
/// QuarantineEscalate (watchdog KILL), RecoveryAck (successful kick).
/// Observe-only; folds into PathChannel::Watchdog.
#pragma once
#include <types.hpp>
#include <kernel/core/path_tracer.hpp>
namespace kernel {
enum class WatchdogRecoverySteps : uint64_t {
    Checkpoint         = 1ULL << 0, ///< live checkpoint observed
    BudgetExpired      = 1ULL << 1, ///< grace/budget expiry detected
    Fire               = 1ULL << 2, ///< watchdog fire evidence committed
    QuarantineEscalate = 1ULL << 3, ///< quarantine/escalation action applied
    RecoveryAck        = 1ULL << 4, ///< supervisor kick/ack accepted
};
inline constexpr uint64_t k_watchdog_checkpoint_expected =
    path_expected(WatchdogRecoverySteps::Checkpoint);
inline constexpr uint64_t k_watchdog_tick_fire_expected = path_expected(
    WatchdogRecoverySteps::BudgetExpired, WatchdogRecoverySteps::Fire);
inline constexpr uint64_t k_watchdog_fire_expected =
    path_expected(WatchdogRecoverySteps::Fire);
inline constexpr uint64_t k_watchdog_kill_expected = path_expected(
    WatchdogRecoverySteps::Fire, WatchdogRecoverySteps::QuarantineEscalate);
inline constexpr uint64_t k_watchdog_kill_recovery_expected = path_expected(
    WatchdogRecoverySteps::Fire, WatchdogRecoverySteps::QuarantineEscalate,
    WatchdogRecoverySteps::RecoveryAck);
inline constexpr uint64_t k_watchdog_recovery_ack_expected =
    path_expected(WatchdogRecoverySteps::RecoveryAck);
static_assert(k_watchdog_checkpoint_expected != 0);
static_assert(k_watchdog_checkpoint_expected != k_watchdog_fire_expected);
static_assert(k_watchdog_tick_fire_expected != k_watchdog_fire_expected);
static_assert(k_watchdog_kill_expected != k_watchdog_fire_expected);
static_assert(k_watchdog_kill_recovery_expected != k_watchdog_kill_expected);
static_assert(k_watchdog_recovery_ack_expected != k_watchdog_checkpoint_expected);
static_assert((static_cast<uint64_t>(to_underlying(WatchdogRecoverySteps::Checkpoint)) |
               static_cast<uint64_t>(to_underlying(WatchdogRecoverySteps::BudgetExpired)) |
               static_cast<uint64_t>(to_underlying(WatchdogRecoverySteps::Fire)) |
               static_cast<uint64_t>(to_underlying(WatchdogRecoverySteps::QuarantineEscalate)) |
               static_cast<uint64_t>(to_underlying(WatchdogRecoverySteps::RecoveryAck))) ==
              0x1FULL);
#if defined(CONFIG_DEBUG)
extern uint64_t g_test_skip_watchdog_step;
#endif
inline void watchdog_step(uint64_t step_bit) noexcept {
#if defined(CONFIG_DEBUG)
    if ((g_test_skip_watchdog_step & step_bit) != 0) return;
#endif
    path_step(step_bit, PathChannel::Watchdog);
}
inline void watchdog_step(WatchdogRecoverySteps step_value) noexcept {
    watchdog_step(static_cast<uint64_t>(to_underlying(step_value)));
}
} // namespace kernel
