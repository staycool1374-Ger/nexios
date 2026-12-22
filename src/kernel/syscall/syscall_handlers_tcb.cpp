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

/// @file syscall_handlers_tcb.cpp
/// @brief F4 TCB control syscalls (issue #557): TCB_CONFIGURE (99),
///        TCB_SUSPEND (100), TCB_RESUME (101).  Four-arg form only.
///        Every path is resolve -> authorize -> mechanism, every return
///        is a typed code (TCBCTL_* via the 1000-block, affinity denials
///        via the existing 800 block); no raw -1.  N1 calls
///        set_priority / set_affinity_err OUTSIDE the scheduler lock
///        (each takes it itself — INV-ADM-8).

#include <kernel/syscall/syscall.hpp>
#include <kernel/syscall/syscall_errors.hpp>
#include <kernel/syscall/syscall_helpers.hpp>
#include <kernel/task/scheduler.hpp>
#include <kernel/task/task.hpp>
#include <kernel/task/tcb_control.hpp>
#include <kernel/task/tcb_control_errors.hpp>
#include <kernel/task/sched_context.hpp>
#include <kernel/cap/cap.hpp>
#include <kernel/cap/endpoint.hpp>
#include <kernel/cap/carved_object.hpp>
#include <constants.hpp>

namespace kernel {

namespace {

/// @brief Field-mask bits for TCB_CONFIGURE (N1).
inline constexpr uint64_t kTcbCfgPriority = 1ULL << 0;
inline constexpr uint64_t kTcbCfgAffinity = 1ULL << 1;
inline constexpr uint64_t kTcbCfgSchedCtx = 1ULL << 2;
inline constexpr uint64_t kTcbCfgFaultEp = 1ULL << 3;
inline constexpr uint64_t kTcbCfgKnownMask = 0xFULL;

/// @brief Map a TcbCtlError to the syscall return encoding (0 or
///        -(1000-block)).  Zero side effects.
uint64_t tcb_ctl_return(errors::TcbCtlError err) noexcept {
    if (err == errors::TCBCTL_ERR_OK) {
        return static_cast<uint64_t>(errors::SYS_ERR_OK);
    }
    return static_cast<uint64_t>(-errors::from_tcb_control_error(
        static_cast<uint64_t>(err)));
}

/// @brief Shared resolve + authorize prologue.  Returns the resolved
///        target (or nullptr with @p out set to the typed refusal).
/// @param handle TcbCap handle (arg0).
/// @param out Receives the typed outcome.
/// @return Live authorized target, or nullptr on any refusal.
TaskControlBlock *tcb_prologue(uint64_t handle,
                               errors::TcbCtlError &out) noexcept {
    TaskControlBlock *caller = syscall_task();
    if (caller == nullptr) {
        out = errors::TCBCTL_ERR_INVALID_ARGS;
        return nullptr;
    }
    tcb_control::TcbControlResolved resolved =
        tcb_control::tcb_control_resolve(*caller, handle);
    if (resolved.err != errors::TCBCTL_ERR_OK ||
        resolved.target == nullptr) {
        out = resolved.err;
        return nullptr;
    }
    out = tcb_control::tcb_control_authorize(*caller, *resolved.target,
                                            resolved.cap);
    if (out != errors::TCBCTL_ERR_OK) {
        return nullptr;
    }
    return resolved.target;
}

uint64_t sc_error_return(task::SchedContextError err) noexcept {
    if (err == task::SchedContextError::OK) {
        return static_cast<uint64_t>(errors::SYS_ERR_OK);
    }
    return static_cast<uint64_t>(
        -errors::from_sched_context_error(static_cast<uint64_t>(err)));
}

bool tcb_mask_allowed(uint64_t mask) noexcept {
    // Exactly {0},{1},{2},{3},{0,1},{0,3},{1,2},{2,3}.
    return mask == 0x1ULL || mask == 0x2ULL || mask == 0x4ULL ||
           mask == 0x8ULL || mask == 0x3ULL || mask == 0x9ULL ||
           mask == 0x6ULL || mask == 0xCULL;
}

} // namespace

uint64_t Syscall::sys_tcb_configure(uint64_t arg0, uint64_t arg1,
                                    uint64_t arg2, uint64_t arg3,
                                    uint64_t *) {
    const uint64_t mask = arg1;
    if (mask == 0 || (mask & ~kTcbCfgKnownMask) != 0 ||
        !tcb_mask_allowed(mask)) {
        return tcb_ctl_return(errors::TCBCTL_ERR_INVALID_ARGS);
    }
    errors::TcbCtlError auth = errors::TCBCTL_ERR_OK;
    TaskControlBlock *target = tcb_prologue(arg0, auth);
    if (target == nullptr) {
        return tcb_ctl_return(auth);
    }
    auto *caller = syscall_task();
    if ((mask & kTcbCfgPriority) != 0 &&
        arg2 > CONFIG_PRIORITY_CEILING) {
        return tcb_ctl_return(errors::TCBCTL_ERR_INVALID_ARGS);
    }
    // Two-phase validation: all handles/ops before any mutation.
    KernelObject *sc_obj = nullptr;
    if ((mask & kTcbCfgSchedCtx) != 0) {
        if (caller == nullptr) {
            return sc_error_return(task::SchedContextError::OPERATION_FORBIDDEN);
        }
        caller->ensure_cspace();
        cap::CNode *cs = caller->get_cspace();
        if (cs == nullptr) {
            return sc_error_return(task::SchedContextError::BAD_HANDLE);
        }
        sc_obj = cap::lookup(cs, arg2, cap::CapType::SchedContext,
                             cap::CapRights::WRITE);
        if (sc_obj == nullptr) {
            return sc_error_return(task::SchedContextError::BAD_HANDLE);
        }
        auto *carved = static_cast<cap::CarvedObjectCap *>(sc_obj);
        if (carved->tag != cap::CarvedObjectCap::kCarvedObjectTag ||
            carved->kind != cap::CapType::SchedContext ||
            carved->phys == 0 ||
            !sched_context_page_valid(carved->phys)) {
            const task::SchedContextError err =
                carved->revoked() ? task::SchedContextError::SC_REVOKED
                                  : task::SchedContextError::BAD_OBJECT;
            sc_obj->release();
            return sc_error_return(err);
        }
        if (carved->revoked()) {
            sc_obj->release();
            return sc_error_return(task::SchedContextError::SC_REVOKED);
        }
        // bit2 binds a preconfigured UNBOUND SchedContext.
        const uint64_t state_phys = carved->phys;
        const task::SchedContext *payload_sc =
            reinterpret_cast<const task::SchedContext *>(
                arch::HHDM_OFFSET + state_phys);
        const uint8_t state = payload_sc->state;
        task::SchedContextError pre = task::SchedContextError::OK;
        if (state == static_cast<uint8_t>(
                         task::SchedContextState::UNCONFIGURED)) {
            pre = task::SchedContextError::SC_UNCONFIGURED;
        } else if (state ==
                   static_cast<uint8_t>(task::SchedContextState::BOUND)) {
            pre = task::SchedContextError::ALREADY_BOUND;
        } else if (state ==
                       static_cast<uint8_t>(
                           task::SchedContextState::DONATED) ||
                   state == static_cast<uint8_t>(
                                task::SchedContextState::LOANED)) {
            pre = task::SchedContextError::DONATED;
        } else if (state ==
                   static_cast<uint8_t>(task::SchedContextState::DEAD)) {
            pre = task::SchedContextError::SC_REVOKED;
        } else if (state !=
                   static_cast<uint8_t>(task::SchedContextState::UNBOUND)) {
            pre = task::SchedContextError::SC_UNCONFIGURED;
        }
        if (pre != task::SchedContextError::OK) {
            sc_obj->release();
            return sc_error_return(pre);
        }
    }
    KernelObject *ep_obj = nullptr;
    cap::Endpoint *ep_ptr = nullptr;
    if ((mask & kTcbCfgFaultEp) != 0 && arg3 != 0) {
        if (caller == nullptr) {
            if (sc_obj != nullptr) {
                sc_obj->release();
            }
            return sc_error_return(task::SchedContextError::OPERATION_FORBIDDEN);
        }
        caller->ensure_cspace();
        cap::CNode *cs = caller->get_cspace();
        if (cs == nullptr) {
            if (sc_obj != nullptr) {
                sc_obj->release();
            }
            return sc_error_return(task::SchedContextError::ENDPOINT_INVALID);
        }
        ep_obj = cap::lookup(cs, arg3, cap::CapType::Endpoint,
                             cap::CapRights::WRITE);
        if (ep_obj == nullptr) {
            if (sc_obj != nullptr) {
                sc_obj->release();
            }
            return sc_error_return(task::SchedContextError::ENDPOINT_INVALID);
        }
        ep_ptr = static_cast<cap::Endpoint *>(ep_obj);
        const task::SchedContextError ep_err =
            sched_context_validate_fault_endpoint(ep_ptr);
        if (ep_err != task::SchedContextError::OK) {
            ep_obj->release();
            if (sc_obj != nullptr) {
                sc_obj->release();
            }
            return sc_error_return(ep_err);
        }
    }
    if ((mask & kTcbCfgPriority) != 0) {
        Scheduler::set_priority(*target, arg2);
        sched_context_update_priority(*target);
    }
    if ((mask & kTcbCfgAffinity) != 0) {
        const errors::SchedulerError adm =
            Scheduler::set_affinity_err(*target, arg3);
        if (adm != errors::SCHED_ERR_OK) {
            if (ep_obj != nullptr) {
                ep_obj->release();
            }
            if (sc_obj != nullptr) {
                sc_obj->release();
            }
            return static_cast<uint64_t>(-errors::from_sched_error(
                static_cast<uint64_t>(adm)));
        }
    }
    if ((mask & kTcbCfgSchedCtx) != 0) {
        auto *carved = static_cast<cap::CarvedObjectCap *>(sc_obj);
        const task::SchedContextError err =
            sched_context_bind_err(*target, carved, false, 0, 0);
        if (err != task::SchedContextError::OK) {
            if (ep_obj != nullptr) {
                ep_obj->release();
            }
            sc_obj->release();
            return sc_error_return(err);
        }
    }
    if ((mask & kTcbCfgFaultEp) != 0) {
        const task::SchedContextError err =
            sched_context_attach_fault_endpoint(*target, ep_ptr);
        if (err != task::SchedContextError::OK) {
            if (ep_obj != nullptr) {
                ep_obj->release();
            }
            if (sc_obj != nullptr) {
                sc_obj->release();
            }
            return sc_error_return(err);
        }
    }
    if (ep_obj != nullptr) {
        ep_obj->release();
    }
    if (sc_obj != nullptr) {
        sc_obj->release();
    }
    return static_cast<uint64_t>(errors::SYS_ERR_OK);
}

uint64_t Syscall::sys_tcb_suspend(uint64_t arg0, uint64_t arg1,
                                  uint64_t arg2, uint64_t arg3, uint64_t *) {
    if ((arg1 | arg2 | arg3) != 0) {
        return tcb_ctl_return(errors::TCBCTL_ERR_INVALID_ARGS);
    }
    errors::TcbCtlError auth = errors::TCBCTL_ERR_OK;
    TaskControlBlock *target = tcb_prologue(arg0, auth);
    if (target == nullptr) {
        return tcb_ctl_return(auth);
    }
    return tcb_ctl_return(Scheduler::admin_suspend_err(*target));
}

uint64_t Syscall::sys_tcb_resume(uint64_t arg0, uint64_t arg1,
                                 uint64_t arg2, uint64_t arg3, uint64_t *) {
    if ((arg1 | arg2 | arg3) != 0) {
        return tcb_ctl_return(errors::TCBCTL_ERR_INVALID_ARGS);
    }
    errors::TcbCtlError auth = errors::TCBCTL_ERR_OK;
    TaskControlBlock *target = tcb_prologue(arg0, auth);
    if (target == nullptr) {
        return tcb_ctl_return(auth);
    }
    return tcb_ctl_return(Scheduler::admin_resume_err(*target));
}

} // namespace kernel
