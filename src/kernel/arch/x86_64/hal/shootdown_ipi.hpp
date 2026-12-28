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

/// @file shootdown_ipi.hpp
/// @brief Batched TLB-shootdown IPI transport (issue #159; #791 tickets).
///        Per-target slots carry (va, pcid, all) entries; a per-slot
///        hook-free lock + monotonic issued/applied tickets give
///        multi-producer safety and per-call acknowledged completion.

#pragma once

#include <types.hpp>
#include <kernel/nexios_config.h>
#include <kernel/sync/spinlock.hpp>

namespace arch {

class ShootdownBatch {
  public:
    static constexpr size_t BATCH_SLOTS = 16;
    static constexpr size_t APPLIED_LOG = 64;

    struct BatchEntry {
        uint64_t va;
        uint16_t pcid;
        bool all;
    };

    static bool queue_remote(uint64_t cpu, uint64_t va, uint16_t pcid);
    static bool queue_remote(uint64_t cpu, uint64_t va, uint16_t pcid,
                             bool all);
    /// @brief Queue one entry and return its monotonic ticket (#791).
    static bool queue_remote_ticket(uint64_t cpu, uint64_t va, uint16_t pcid,
                                    bool all, uint64_t *ticket_out) noexcept;
    static uint64_t flush_target(uint64_t cpu) noexcept;
    static bool flush_target_ack(uint64_t cpu, uint64_t ticket) noexcept;
    static void handle_cpu(uint64_t cpu) noexcept;
    static uint64_t sends_for_test();
    static uint64_t applied_for_test();
    static uint64_t applied_va_for_test(uint64_t idx);
    static uint64_t send_failures_for_test();
    static uint64_t queue_drops_for_test();
    static uint64_t drain_timeouts_for_test();
    static void note_queue_drop();
    static void reset_for_test();

  private:
    struct CpuSlot {
        BatchEntry entries[BATCH_SLOTS];
        uint64_t count;
        uint64_t issued;
        uint64_t applied;
    };
    static CpuSlot slots_[CONFIG_MAX_CPUS];
    static kernel::sync::SpinLock slot_locks_[CONFIG_MAX_CPUS];
    static uint64_t sends_, applied_, send_failures_, queue_drops_,
        drain_timeouts_, applied_log_count_;
    static uint64_t applied_log_[APPLIED_LOG];
};

} // namespace arch
