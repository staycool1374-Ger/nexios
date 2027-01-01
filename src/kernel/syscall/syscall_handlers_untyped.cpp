/*
 * NexIOS RTOS — Capability-Based Access Control (CSpace)
 * Copyright (C) 2026 Arnold Hasshold
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it is useful but WITHOUT
 * ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or
 * FITNESS FOR A PARTICULAR PURPOSE.  See the GNU General Public License
 * for more details.
 */

/// @file syscall_handlers_untyped.cpp
/// @brief SYS_UNTYPED_RETURN (111, #811 Stage B): caller-owned
///        handover-origin Untyped → static return slot + Q-4=B v2
///        descriptor-ring gift + doorbell, packed receipt returned.

#include <kernel/syscall/syscall.hpp>
#include <kernel/syscall/syscall_errors.hpp>
#include <kernel/task/scheduler.hpp>
#include <kernel/task/task.hpp>
#include <kernel/cap/cap.hpp>
#include <kernel/cap/cap_types.hpp>
#include <kernel/cap/untyped.hpp>
#include <kernel/memory/mem_mgr_return.hpp>

namespace kernel {

cap::CNode *current_cspace();

uint64_t Syscall::sys_untyped_return(uint64_t handle, uint64_t flags,
                                     uint64_t, uint64_t, uint64_t *) {
    if (flags != 0) {
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    }
    auto *cur = Scheduler::current_task();
    cap::CNode *cspace = current_cspace();
    if (cur == nullptr || cspace == nullptr) {
        return cap::MEM_RETURN_BAD_HANDLE;
    }
    KernelObject *obj = cap::lookup(cspace, handle, cap::CapType::Untyped,
                                    cap::CapRights::WRITE);
    if (obj == nullptr) {
        return cap::MEM_RETURN_BAD_HANDLE;
    }
    auto *ut = static_cast<cap::UntypedMem *>(obj);
    uint64_t receipt = 0;
    const auto status = mem_mgr_return::install_gift(
        *cspace, handle, *ut, 0U, cur->id, receipt);
    switch (status) {
    case mem_mgr_return::Status::OK:
        mem_mgr_return::flush_doorbell();
        return receipt;
    case mem_mgr_return::Status::BAD_HANDLE:
        return cap::MEM_RETURN_BAD_HANDLE;
    case mem_mgr_return::Status::NOT_OWNED:
        return cap::MEM_RETURN_NOT_OWNED;
    case mem_mgr_return::Status::SLOT_FULL:
    case mem_mgr_return::Status::STALE:
        return cap::MEM_RETURN_SLOT_FULL;
    }
    return cap::MEM_RETURN_BAD_HANDLE;
}

} // namespace kernel
