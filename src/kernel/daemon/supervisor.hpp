#pragma once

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

/// @file supervisor.hpp
/// @brief In-kernel M5 supervisor skeleton (issue #191): watches all PDs,
///        interim restart (dispose own slots + sdf_rebind, epoch publish),
///        R-MEM observation sink. The task is spawned from the boot table
///        (priority 30, aperiodic); the PD form lands at M12. Header exposes
///        no-op inlines when CONFIG_SUPERVISOR is 0 so no call site needs
///        an #if.

#include <types.hpp>
#include <kernel/nexios_config.h>
#include <kernel/task/boot_sdf.hpp>

namespace kernel {
namespace supervisor {

#if CONFIG_SUPERVISOR

/// @brief Supervisor task priority (issue #191, M5 declaration): highest
/// SDF priority (max existing row 20, harness 10, ceiling 127).
inline constexpr uint64_t kSupervisorPriority = 30;

/// @brief Per-role observation record (test-readable via record()).
struct ServerRecord {
    uint64_t pid = 0;          ///< Live daemon/PD pid (0 = not running)
    uint32_t generation = 0;   ///< TCB generation at last observation
    uint32_t epoch = 0;        ///< server_epoch(role) at last restart
    uint32_t restarts = 0;     ///< Restarts driven for this role
    uint32_t denied = 0;       ///< Denied/no-op cycles for this role
    uint64_t last_death_tick = 0;   ///< Death-record die_tick, if any
    uint64_t last_observed_tick = 0;///< Last tick this role was observed live
    uint64_t pressure_count = 0;    ///< R-MEM pulses observed (INV-S11)
    uint8_t watched = 0;       ///< 1 = death watch installed
    uint8_t restart_class = 0; ///< sdf::RestartClass value (M5: 0/1)
};

/// @brief Supervisor task entry (kernel task, never returns).
void main();

/// @brief True when the supervisor drives restarts (INV-S1): CONFIG on,
/// ready published, slot live (atomic, generation-checked). While true
/// the tick tail must NOT call daemon::restart_stale_daemons().
bool owns_restart() noexcept;

/// @brief Tick-tail poke (INV-S8: no locks, allocation-free, idempotent):
/// re-resolve the slot and Notify-poke the supervisor when a daemon
/// entry looks stale. Mirrors mem_pressure::service_pending().
void service_pending() noexcept;

/// @brief Monotonic restart epoch (starts 1, never rewinds).
uint32_t epoch() noexcept;

/// @brief Per-role epoch (bumped on that role's restart).
uint32_t server_epoch(sdf::PdRole role) noexcept;

/// @brief Observation record for @p role (copy, lock-free read).
ServerRecord record(sdf::PdRole role) noexcept;

/// @brief Observation record for daemon-table entry @p index.
ServerRecord record_at(uint64_t index) noexcept;

/// @brief Number of watched daemon entries.
uint64_t watched_count() noexcept;

/// @brief True when the supervisor slot resolves to a live task.
bool alive() noexcept;

/// @brief Test-isolation reset: clears readiness (keeps epoch monotonic,
/// like the mem_pressure slot — documented).
void snapshot_reset() noexcept;

#else // !CONFIG_SUPERVISOR

inline constexpr uint64_t kSupervisorPriority = 30;
struct ServerRecord {
    uint64_t pid = 0;
    uint32_t generation = 0;
    uint32_t epoch = 0;
    uint32_t restarts = 0;
    uint32_t denied = 0;
    uint64_t last_death_tick = 0;
    uint64_t last_observed_tick = 0;
    uint64_t pressure_count = 0;
    uint8_t watched = 0;
    uint8_t restart_class = 0;
};
inline void main() {}
inline bool owns_restart() noexcept { return false; }
inline void service_pending() noexcept {}
inline uint32_t epoch() noexcept { return 0; }
inline uint32_t server_epoch(sdf::PdRole) noexcept { return 0; }
inline ServerRecord record(sdf::PdRole) noexcept { return ServerRecord{}; }
inline ServerRecord record_at(uint64_t) noexcept { return ServerRecord{}; }
inline uint64_t watched_count() noexcept { return 0; }
inline bool alive() noexcept { return false; }
inline void snapshot_reset() noexcept {}

#endif // CONFIG_SUPERVISOR

} // namespace supervisor
} // namespace kernel
