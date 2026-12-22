/*
 * NexIOS RTOS — Scheduling contexts (M13, issue #190)
 * Copyright (C) 2026 Arnold Hasshold
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 */

/// @file syscall_handlers_schedctx.cpp
/// @brief M13 (#190) N7-N9 SchedContext syscalls: SC_BIND (108),
///        SC_UNBIND (109), SC_DONATE (110).  Four-arg form; typed
///        SchedContext errors map to the 1301-1320 block.

#include <kernel/syscall/syscall.hpp>
#include <kernel/syscall/syscall_errors.hpp>
#include <kernel/syscall/syscall_helpers.hpp>
#include <kernel/task/sched_context.hpp>
#include <kernel/task/scheduler.hpp>
#include <kernel/task/tcb_control.hpp>
#include <kernel/task/tcb_control_errors.hpp>
#include <kernel/cap/cap.hpp>
#include <kernel/cap/carved_object.hpp>
#include <lib/scope_guard.hpp>

namespace kernel {

namespace {

cap::CNode *sc_current_cspace() {
    auto *task = Scheduler::current_task();
    if (task == nullptr) {
        return nullptr;
    }
    task->ensure_cspace();
    return task->get_cspace();
}

uint64_t sc_return(task::SchedContextError err) noexcept {
    if (err == task::SchedContextError::OK) {
        return static_cast<uint64_t>(errors::SYS_ERR_OK);
    }
    return static_cast<uint64_t>(
        -errors::from_sched_context_error(static_cast<uint64_t>(err)));
}

uint64_t tcb_ctl_return(errors::TcbCtlError err) noexcept {
    if (err == errors::TCBCTL_ERR_OK) {
        return static_cast<uint64_t>(errors::SYS_ERR_OK);
    }
    return static_cast<uint64_t>(
        -errors::from_tcb_control_error(static_cast<uint64_t>(err)));
}

TaskControlBlock *resolve_authorized_target(TaskControlBlock &caller,
                                            uint64_t tcb_handle,
                                            errors::TcbCtlError &out_err)
    noexcept {
    const tcb_control::TcbControlResolved resolved =
        tcb_control::tcb_control_resolve(caller, tcb_handle);
    if (resolved.err != errors::TCBCTL_ERR_OK || resolved.target == nullptr) {
        out_err = resolved.err;
        return nullptr;
    }
    out_err = tcb_control::tcb_control_authorize(caller, *resolved.target,
                                                 resolved.cap);
    if (out_err != errors::TCBCTL_ERR_OK) {
        return nullptr;
    }
    return resolved.target;
}

task::SchedContextError resolve_sc_object(uint64_t sc_handle,
                                          KernelObject *&out_obj) noexcept {
    out_obj = nullptr;
    if (sc_handle == 0) {
        return task::SchedContextError::BAD_HANDLE;
    }
    cap::CNode *cs = sc_current_cspace();
    if (cs == nullptr) {
        return task::SchedContextError::BAD_HANDLE;
    }
    KernelObject *obj = cap::lookup(cs, sc_handle,
                                    cap::CapType::SchedContext,
                                    cap::CapRights::WRITE);
    if (obj == nullptr) {
        return task::SchedContextError::BAD_HANDLE;
    }
    auto *carved = static_cast<cap::CarvedObjectCap *>(obj);
    if (carved->tag != cap::CarvedObjectCap::kCarvedObjectTag ||
        carved->kind != cap::CapType::SchedContext ||
        carved->phys == 0 || !sched_context_page_valid(carved->phys)) {
        if (carved->revoked()) {
            obj->release();
            return task::SchedContextError::SC_REVOKED;
        }
        obj->release();
        return task::SchedContextError::BAD_OBJECT;
    }
    out_obj = obj;
    return task::SchedContextError::OK;
}

} // namespace

uint64_t Syscall::sys_sc_bind(uint64_t arg0, uint64_t arg1, uint64_t arg2,
                              uint64_t arg3, uint64_t *) {
    // Is the SC_BIND call malformed: (arg2 == 0) != (arg3 == 0) is mixed
    // configure/bind-only and is rejected as INVALID_ARGS.
    if ((arg2 == 0) != (arg3 == 0)) {
        return sc_return(task::SchedContextError::INVALID_ARGS);
    }
    const bool configure = (arg2 != 0);
    if (configure && (arg2 == 0 || arg3 < arg2)) {
        return sc_return(task::SchedContextError::INVALID_ARGS);
    }
    auto *caller = syscall_task();
    if (caller == nullptr) {
        return sc_return(task::SchedContextError::OPERATION_FORBIDDEN);
    }
    sched_context_service_pending();
    errors::TcbCtlError auth = errors::TCBCTL_ERR_OK;
    TaskControlBlock *target =
        resolve_authorized_target(*caller, arg0, auth);
    if (target == nullptr) {
        return tcb_ctl_return(auth);
    }
    KernelObject *sc_obj = nullptr;
    const task::SchedContextError resolve_err =
        resolve_sc_object(arg1, sc_obj);
    if (resolve_err != task::SchedContextError::OK) {
        return sc_return(resolve_err);
    }
    auto *carved = static_cast<cap::CarvedObjectCap *>(sc_obj);
    const task::SchedContextError err = sched_context_bind_err(
        *target, carved, configure, arg2, arg3);
    sc_obj->release();
    return sc_return(err);
}

uint64_t Syscall::sys_sc_unbind(uint64_t arg0, uint64_t arg1, uint64_t arg2,
                                uint64_t arg3, uint64_t *) {
    if ((arg2 | arg3) != 0) {
        return sc_return(task::SchedContextError::INVALID_ARGS);
    }
    auto *caller = syscall_task();
    if (caller == nullptr) {
        return sc_return(task::SchedContextError::OPERATION_FORBIDDEN);
    }
    sched_context_service_pending();
    errors::TcbCtlError auth = errors::TCBCTL_ERR_OK;
    TaskControlBlock *target =
        resolve_authorized_target(*caller, arg0, auth);
    if (target == nullptr) {
        return tcb_ctl_return(auth);
    }
    KernelObject *sc_obj = nullptr;
    const task::SchedContextError resolve_err =
        resolve_sc_object(arg1, sc_obj);
    if (resolve_err != task::SchedContextError::OK) {
        return sc_return(resolve_err);
    }
    auto *carved = static_cast<cap::CarvedObjectCap *>(sc_obj);
    const task::SchedContextError err =
        sched_context_unbind_err(*target, carved);
    sc_obj->release();
    return sc_return(err);
}

uint64_t Syscall::sys_sc_donate(uint64_t arg0, uint64_t arg1, uint64_t arg2,
                                uint64_t arg3, uint64_t *) {
    if ((arg2 | arg3) != 0) {
        return sc_return(task::SchedContextError::INVALID_ARGS);
    }
    auto *caller = syscall_task();
    if (caller == nullptr) {
        return sc_return(task::SchedContextError::OPERATION_FORBIDDEN);
    }
    sched_context_service_pending();
    errors::TcbCtlError auth = errors::TCBCTL_ERR_OK;
    TaskControlBlock *target =
        resolve_authorized_target(*caller, arg1, auth);
    if (target == nullptr) {
        return tcb_ctl_return(auth);
    }
    KernelObject *sc_obj = nullptr;
    const task::SchedContextError resolve_err =
        resolve_sc_object(arg0, sc_obj);
    if (resolve_err != task::SchedContextError::OK) {
        return sc_return(resolve_err);
    }
    auto *carved = static_cast<cap::CarvedObjectCap *>(sc_obj);
    const task::SchedContextError err =
        sched_context_donate_explicit_err(*caller, carved, *target);
    sc_obj->release();
    return sc_return(err);
}

} // namespace kernel
