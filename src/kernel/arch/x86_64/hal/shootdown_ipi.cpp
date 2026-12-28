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

/// @file shootdown_ipi.cpp
/// @brief x86_64 TLB-shootdown transport state + test accessors (#159/#791).
///        Method bodies live in the pinned-growth proc_svc.cpp TU.

#include <kernel/arch/x86_64/hal/shootdown_ipi.hpp>

namespace arch {

ShootdownBatch::CpuSlot ShootdownBatch::slots_[CONFIG_MAX_CPUS] = {};
kernel::sync::SpinLock ShootdownBatch::slot_locks_[CONFIG_MAX_CPUS] = {};
uint64_t ShootdownBatch::sends_ = 0;
uint64_t ShootdownBatch::applied_ = 0;
uint64_t ShootdownBatch::send_failures_ = 0;
uint64_t ShootdownBatch::queue_drops_ = 0;
uint64_t ShootdownBatch::drain_timeouts_ = 0;
uint64_t ShootdownBatch::applied_log_[ShootdownBatch::APPLIED_LOG] = {};
uint64_t ShootdownBatch::applied_log_count_ = 0;

uint64_t ShootdownBatch::sends_for_test() {
    return __atomic_load_n(&sends_, __ATOMIC_RELAXED);
}

uint64_t ShootdownBatch::applied_for_test() {
    return __atomic_load_n(&applied_, __ATOMIC_RELAXED);
}

void ShootdownBatch::note_queue_drop() {
    __atomic_fetch_add(&queue_drops_, 1ULL, __ATOMIC_RELAXED);
}

uint64_t ShootdownBatch::send_failures_for_test() {
    return __atomic_load_n(&send_failures_, __ATOMIC_RELAXED);
}

uint64_t ShootdownBatch::queue_drops_for_test() {
    return __atomic_load_n(&queue_drops_, __ATOMIC_RELAXED);
}

uint64_t ShootdownBatch::drain_timeouts_for_test() {
    return __atomic_load_n(&drain_timeouts_, __ATOMIC_RELAXED);
}

uint64_t ShootdownBatch::applied_va_for_test(uint64_t idx) {
    if (idx >= APPLIED_LOG)
        return 0;
    return __atomic_load_n(&applied_log_[idx], __ATOMIC_RELAXED);
}

void ShootdownBatch::reset_for_test() {
    for (uint64_t c = 0; c < CONFIG_MAX_CPUS; ++c) {
        slots_[c].count = 0;
        slots_[c].issued = 0;
        slots_[c].applied = 0;
        for (size_t i = 0; i < BATCH_SLOTS; ++i) {
            slots_[c].entries[i].va = 0;
            slots_[c].entries[i].pcid = 0;
            slots_[c].entries[i].all = false;
        }
    }
    sends_ = 0;
    applied_ = 0;
    send_failures_ = 0;
    queue_drops_ = 0;
    drain_timeouts_ = 0;
    applied_log_count_ = 0;
    for (size_t i = 0; i < APPLIED_LOG; ++i)
        applied_log_[i] = 0;
}

} // namespace arch
