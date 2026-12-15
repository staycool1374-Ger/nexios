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

/// @file syscall_handlers_health.cpp
/// @brief SYS_HEALTH_STATUS (107) handler: health metrics snapshot into a
///        caller-provided HealthMetrics buffer (issue #712).
/// @details Copy discipline: safe_copy_to_user is NOT used in v1 because it
///          validates with is_user_range (user half only) and every user
///          task is denied with EACCES before any buffer access.  The same
///          discipline is applied to the privileged kernel-half buffer:
///          range/overflow/kernel-half validation, a present-page probe of
///          both endpoint pages on the live root, then an in-frame
///          fault-armed store.  ANY future widening that admits a user
///          caller MUST route through checked<T>(ptr) + safe_copy_to_user
///          and return -EFAULT on copy failure (mirror sys_uname).
///          Privilege predicate: health::task_is_privileged (single source
///          of truth, shared with /proc/health).  No locks, no allocation,
///          never blocks.

#include <kernel/syscall/syscall.hpp>
#include <kernel/syscall/syscall_errors.hpp>
#include <kernel/syscall/syscall_helpers.hpp>
#include <kernel/health/health_status.hpp>
#include <kernel/task/scheduler.hpp>
#include <kernel/task/task.hpp>
#include <kernel/memory/vmm.hpp>
#include <kernel/memory/checked_ptr.hpp>
#include <kernel/core/global_state.hpp>
#include <kernel/arch/io.hpp>
#include <constants.hpp>

namespace kernel {

uint64_t Syscall::sys_health_status(uint64_t arg0, uint64_t arg1, uint64_t arg2,
                                    uint64_t arg3, uint64_t *regs) {
    (void)regs;
    // 1. Current task must resolve to a live TCB.
    TaskControlBlock *caller = syscall_task();
    if (caller == nullptr || caller->magic != TaskControlBlock::TCB_MAGIC)
        return static_cast<uint64_t>(-errors::SYS_ERR_SCHED_NO_CURRENT);
    // 2. Privilege gate BEFORE any argument inspection: an unprivileged
    //    caller must not be able to use the syscall as an argument oracle.
    if (!health::task_is_privileged(*caller))
        return static_cast<uint64_t>(-errors::SYS_ERR_EACCES);
    // 3. Reserved words must be zero.
    if (arg2 != 0 || arg3 != 0)
        return static_cast<uint64_t>(-errors::SYS_ERR_EINVAL);
    // 4. The caller's struct size must match this ABI exactly.
    if (arg1 != sizeof(health::HealthMetrics))
        return static_cast<uint64_t>(-errors::SYS_ERR_EINVAL);
    // 5-7. Null, user-half and wrap rejection on the destination range.
    if (arg0 == 0)
        return static_cast<uint64_t>(-errors::SYS_ERR_EFAULT);
    if (arg0 < USER_SPACE_LIMIT)
        return static_cast<uint64_t>(-errors::SYS_ERR_EFAULT);
    const uint64_t end = arg0 + sizeof(health::HealthMetrics) - 1;
    if (end < arg0)
        return static_cast<uint64_t>(-errors::SYS_ERR_EFAULT);
    // 8. Live-root present-page probe of both endpoint pages (48 B spans
    //    at most two pages).  current_root_phys untags the aarch64 TTBR0
    //    ASID (#171 P6); never pass read_cr3() straight into the walk.
    const uint64_t root = VMM::current_root_phys();
    if (VMM::virt_to_phys_in_pml4(arg0, root) == 0)
        return static_cast<uint64_t>(-errors::SYS_ERR_EFAULT);
    if (VMM::virt_to_phys_in_pml4(end, root) == 0)
        return static_cast<uint64_t>(-errors::SYS_ERR_EFAULT);
    // 9. Snapshot the health record.
    const health::HealthMetrics metrics = health::snapshot();
    // 10. Pack all six output words BEFORE arming the recovery latch
    //     (issue #149: no non-vacuous initialization between the latch set
    //     and the recovery label).  Layout matches C1 on little-endian
    //     (all supported arches): [version:32|struct_size:32] then the
    //     five 64-bit fields.
    uint64_t words[6] = {0, 0, 0, 0, 0, 0};
    words[0] = (static_cast<uint64_t>(metrics.struct_size) << 32) |
               static_cast<uint64_t>(metrics.version);
    words[1] = metrics.deadlock_count;
    words[2] = metrics.recovered_count;
    words[3] = metrics.watchdog_firings;
    words[4] = metrics.reserved0;
    words[5] = metrics.reserved1;
    // Destination is proven kernel-half above, so SMAP (U/S=0) / PAN
    // (AP[1]=0) cannot fault the supervisor store: no stac/clac needed.
    // NOLINTNEXTLINE(performance-no-int-to-ptr)
    volatile uint64_t *const dest = reinterpret_cast<volatile uint64_t *>(arg0);
    // Sanctioned accessor (global_state consolidation) for the fault-atomic
    // SMAP latch; same extern "C" symbol the #PF handler consumes.
    gs::user_access_recover_ip() = reinterpret_cast<uint64_t>(&&recover_health);
    NEXIOS_FAULT_RECOVERY_KEEP(recover_health);
    // volatile 0..5 store loop kept in this frame: no memcpy callee (a fault
    // inside a callee frame could not resume, issue #177).
    for (uint64_t word_idx = 0; word_idx < 6; ++word_idx)
        dest[word_idx] = words[word_idx];
    gs::user_access_recover_ip() = 0;
    return static_cast<uint64_t>(errors::SYS_ERR_OK);

recover_health:
    gs::user_access_recover_ip() = 0;
    // RO/unmapped race on the store; buffer content is unspecified on
    // EFAULT (all-or-nothing status).
    return static_cast<uint64_t>(-errors::SYS_ERR_EFAULT);
}

} // namespace kernel
