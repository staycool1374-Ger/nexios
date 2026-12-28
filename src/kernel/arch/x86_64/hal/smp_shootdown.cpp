/*
 * NexIOS RTOS — Cross-CPU TLB Shootdown (SMP)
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

/// @file smp_shootdown.cpp
/// @brief x86_64 strong shootdown hook (#389/#791): async fan-out via
///        ShootdownBatch; acknowledged leg in proc_svc.cpp (#791 gate).

#include <kernel/memory/vmm.hpp>
#include <kernel/arch/x86_64/hal/shootdown_ipi.hpp>
#include <kernel/arch/x86_64/hal/smp.hpp>
#include <kernel/arch/x86_64/hal/percpu.hpp>

namespace kernel {

bool VMM::smp_tlb_shootdown_hook(uint64_t va, uint16_t context_id, bool all,
                                 bool acknowledged) noexcept {
    if (acknowledged) {
        return smp_shootdown_ack_impl(va, context_id, all);
    }
    // Pre-gate the parked APs cannot drain (IF=0 until scheduler start).
    if (!kernel::smp::scheduler_started()) {
        return true;
    }
    const uint64_t self_cpu = arch::cpu_index() % CONFIG_MAX_CPUS;
    const uint64_t up_count =
        static_cast<uint64_t>(kernel::smp::ap_count());
    for (uint64_t cpu = 0; cpu <= up_count; ++cpu) {
        if (cpu >= CONFIG_MAX_CPUS)
            break;
        if (cpu == self_cpu)
            continue;
        if (!arch::ShootdownBatch::queue_remote(cpu, va, context_id, all)) {
            arch::ShootdownBatch::flush_target(cpu);
            if (!arch::ShootdownBatch::queue_remote(cpu, va, context_id,
                                                    all)) {
                arch::ShootdownBatch::note_queue_drop();
            }
        }
        arch::ShootdownBatch::flush_target(cpu);
    }
    return true;
}

} // namespace kernel
