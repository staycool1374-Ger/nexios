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

#include <kernel/syscall/syscall.hpp>
#include <kernel/syscall/syscall_errors.hpp>
#include <kernel/syscall/syscall_helpers.hpp>
#include <kernel/task/scheduler.hpp>
#include <kernel/task/task.hpp>
#include <kernel/sync/notify.hpp>
#include <kernel/sync/eventgroup.hpp>
#include <kernel/sync/sync_srv.hpp>
#include <kernel/arch/timer.hpp>
#include <kernel/memory/checked_ptr.hpp>
#include <kernel/memory/mem_pressure_notify.hpp>
#include <kernel/memory/mem_mgr_return.hpp>
#include <kernel/ipc/pd_registry.hpp>
#include <kernel/ipc/vfs_channel_client.hpp>
#include <kernel/task/boot_sdf.hpp>

namespace kernel {

uint64_t Syscall::sys_notify(uint64_t arg0, uint64_t arg1, uint64_t, uint64_t,
                             uint64_t *) {
    uint64_t target_id = arg0;
    uint64_t value = arg1;
#if CONFIG_VFS_SRV
    // Issue #517: channel wake pulses carry the magic tag; authenticate the
    // caller (recorded vfs-srv PD id+gen) + waiter tuple in vfs_chan and
    // notify the channel waiter's Notify outside locks. Rejected pulses are
    // diagnostic-only (forged_pulses_dropped++), never a generic wake.
    if (auto *caller = syscall_task();
        caller != nullptr && vfs_srv::vfs_wake_is_chan(value)) {
        vfs_channel_client::notify_pulse(*caller, target_id, value);
        return static_cast<uint64_t>(errors::SYS_ERR_OK);
    }
#endif
    // #811 B2 / C1 item 2 (R-MEM dry pulse + drain ack): the mem-mgr PD
    // addresses its composed MEM_PRESSURE_EP badge with a
    // kMemPressurePulseBase pulse: low byte reason (8 = dry report, 9 =
    // drained-up-to-tail cursor in bits 8..31).  Both routes are fail-closed
    // on live mem-mgr identity and create no IPC-queue item.
    if (target_id == sdf::kMemMgrPressureBadge) {
        TaskControlBlock *caller = syscall_task();
        if (caller == nullptr || !sdf::mem_mgr_srv::alive() ||
            caller->id != sdf::mem_mgr_srv::get_pid() ||
            (value >> 32) != (mem_pressure::kMemPressurePulseBase >> 32)) {
            return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
        }
        const uint64_t reason = value & 0xFFULL;
        if (reason == 9ULL) {
            mem_mgr_return::release_through(
                static_cast<uint32_t>((value >> 8) & 0xFFFFFFU));
            return static_cast<uint64_t>(errors::SYS_ERR_OK);
        }
        if (reason != 8ULL) {
            return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
        }
        const uint64_t sup_id =
            pd_registry::role_pid(sdf::PdRole::SUPERVISOR);
        TaskControlBlock *sup = sup_id != 0 ? Scheduler::find_task(sup_id)
                                           : nullptr;
        if (sup == nullptr ||
            sup->magic != TaskControlBlock::TCB_MAGIC) {
            return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
        }
        sup->notify.notify(value);
        return static_cast<uint64_t>(errors::SYS_ERR_OK);
    }
    // Issue #374: fail fast on never-issued IDs without probing.
    if (!Scheduler::validate_id(target_id))
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    auto *t = Scheduler::find_task(target_id);
    if (!t)
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    t->notify.notify(value);
    return static_cast<uint64_t>(errors::SYS_ERR_OK);
}

uint64_t Syscall::sys_notify_wait(uint64_t arg0, uint64_t, uint64_t, uint64_t,
                                  uint64_t *) {
    auto *cur = syscall_task();
    if (!cur)
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    uint64_t value = cur->notify.wait();
    if (syscall_is_user_task()) {
        // NOLINTNEXTLINE(performance-no-int-to-ptr)
        auto val_ptr = checked(reinterpret_cast<uint64_t *>(arg0));
        if (!val_ptr.valid())
            return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
        val_ptr.write(value);
    } else if (arg0 != 0) {
        // Kernel caller (e.g. a test driver task): CheckedPtr::write is
        // fail-closed for non-user addresses, so a kernel out-pointer must
        // be stored directly (issue #148: the old Notify::wait +
        // try_wait-fixup masked this — the syscall never delivered).
        // NOLINTNEXTLINE(performance-no-int-to-ptr)
        *reinterpret_cast<uint64_t *>(arg0) = value;
    }
    return static_cast<uint64_t>(errors::SYS_ERR_OK);
}

uint64_t Syscall::sys_event_set(uint64_t arg0, uint64_t arg1, uint64_t,
                                uint64_t, uint64_t *) {
#if CONFIG_SYNC_SRV
    // F12 (#565): behavior moves to the sync-srv PD; the kernel keeps
    // the mechanism (Notify wake, death/restart machinery) only.
    return sync::sync_srv::sys_event_set_srv(arg0, arg1);
#else
    uint64_t target_id = arg0;
    uint64_t bits = arg1;
    auto *t = Scheduler::find_task(target_id);
    if (!t)
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    t->event_group.set_bits(bits);
    return static_cast<uint64_t>(errors::SYS_ERR_OK);
#endif
}

uint64_t Syscall::sys_event_wait(uint64_t arg0, uint64_t arg1, uint64_t,
                                 uint64_t, uint64_t *) {
#if CONFIG_SYNC_SRV
    // F12 (#565): behavior moves to the sync-srv PD (tagged-notify park
    // with reply_wait death cover); OFF leg below stays the comparator.
    return sync::sync_srv::sys_event_wait_srv(arg0, arg1);
#else
    uint64_t wanted = arg0;
    uint64_t clear_on_exit = arg1;
    auto *cur = syscall_task();
    if (!cur)
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    cur->event_group.wait_bits(wanted, clear_on_exit != 0);
    return static_cast<uint64_t>(errors::SYS_ERR_OK);
#endif
}

uint64_t Syscall::sys_alarm(uint64_t arg0, uint64_t arg1, uint64_t, uint64_t,
                            uint64_t *) {
    auto *cur = syscall_task();
    if (!cur)
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);

    uint64_t seconds = arg0;
    uint64_t microseconds = arg1;

    if (seconds == 0 && microseconds == 0) {
        cur->alarm_armed = false;
        return static_cast<uint64_t>(errors::SYS_ERR_OK);
    }

    uint64_t ticks = seconds * 1000 + (microseconds + 999) / 1000;
    cur->alarm_ticks = ticks;
    cur->alarm_armed = true;
    return static_cast<uint64_t>(errors::SYS_ERR_OK);
}

} // namespace kernel
