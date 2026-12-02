/*
 * NexIOS RTOS — Capability-Based Access Control (CSpace)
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

/// @file syscall_handlers_cap.cpp
/// @brief SYS_CAP_* syscall handlers: grant/copy/revoke/mint against the
///        current task's root CNode (CSpace).  No blocking; all dereferences
///        through capability slots validated by cap::lookup.

#include <kernel/syscall/syscall.hpp>
#include <kernel/syscall/syscall_errors.hpp>
#include <kernel/task/scheduler.hpp>
#include <kernel/task/task.hpp>
#include <kernel/cap/cap.hpp>
#include <kernel/cap/cap_broker.hpp>
#include <kernel/cap/cap_errors.hpp>
#include <kernel/cap/cap_types.hpp>
#include <lib/logger.hpp>

namespace kernel {

/// @brief Resolves the current task's root CNode, creating it lazily on the
///        first capability syscall.  Returns nullptr if the CSpace cannot be
///        allocated (MemPool exhaustion).
cap::CNode *current_cspace() {
    auto *t = Scheduler::current_task();
    if (!t)
        return nullptr;
    t->ensure_cspace();
    return t->get_cspace();
}

#if CONFIG_CAP_BROKER && CONFIG_CAP_BROKER_ENFORCE
/// @brief Issue #515 enforced consult at the syscall face: deny when the
/// broker's cached word refuses. Runs before any cap lookup so no cap
/// lock is held (INV-S8); task context only. Correct namespace is
/// kernel::cap_broker (the step-a block used kernel::cap::cap_broker,
/// which only compiled because the block was compiled out).
/// always_inline: OFF/ENFORCE=0 legs must emit zero code (I1 identity).
[[gnu::always_inline]] static inline bool broker_allows_self(
    uint32_t policy_bit) {
    auto *cur = Scheduler::current_task();
    if (cur == nullptr) {
        return false;
    }
    return cap_broker::policy_gate(static_cast<uint64_t>(cur->id),
                                   cur->generation, policy_bit);
}
#else
[[gnu::always_inline]] static inline bool broker_allows_self(uint32_t) {
    return true;
}
#endif

uint64_t Syscall::sys_cap_grant(uint64_t src_handle, uint64_t dst_handle,
                                uint64_t, uint64_t, uint64_t *) {
    cap::CNode *src = current_cspace();
    if (!src)
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    if (!broker_allows_self(cap::kCapBrokerAllowGrant)) {
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    }
    // Destination CNode is addressed by a CapCNode handle in the caller's
    // own CSpace.  The dest CNode must itself be a capability we hold.
    KernelObject *dst_obj =
        cap::lookup(src, dst_handle, cap::CapType::CNode, cap::CapRights::GRANT);
    if (!dst_obj)
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    auto *dst = static_cast<cap::CNode *>(dst_obj);
    uint32_t gen = 0;
    int idx = cap::grant(src, src_handle, dst, &gen);
    dst_obj->release();
    // Issue #266: user handles are opaque encoded values (spec §:132),
    // directly usable with lookup/revoke — never raw slot indices.
    return cap::encode_user_handle(dst->cspace_id, idx, gen);
}

uint64_t Syscall::sys_cap_copy(uint64_t src_handle, uint64_t dst_handle,
                               uint64_t, uint64_t, uint64_t *) {
    cap::CNode *src = current_cspace();
    if (!src)
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    if (!broker_allows_self(cap::kCapBrokerAllowCopy)) {
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    }
    KernelObject *dst_obj =
        cap::lookup(src, dst_handle, cap::CapType::CNode, cap::CapRights::COPY);
    if (!dst_obj)
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    auto *dst = static_cast<cap::CNode *>(dst_obj);
    uint32_t gen = 0;
    int idx = cap::copy(src, src_handle, dst, &gen);
    dst_obj->release();
    // Issue #266: user handles are opaque encoded values (spec §:132),
    // directly usable with lookup/revoke — never raw slot indices.
    return cap::encode_user_handle(dst->cspace_id, idx, gen);
}

uint64_t Syscall::sys_cap_revoke(uint64_t src_handle, uint64_t, uint64_t,
                                 uint64_t, uint64_t *) {
    cap::CNode *src = current_cspace();
    if (!src)
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    // F2 (issue #555): CAP_REVOKE destroys the derivations of src_handle
    // and leaves src_handle live (revoke_derivations, INV-DERIV-9).  The
    // syscall face stays frozen at SYS_ERR_GENERIC_FAIL (T-1/Q3): a typed
    // CAP_ERR_REVOKE_INCOMPLETE is retryable — call again until it
    // returns 0.
    errors::CapError rev_err = errors::CAP_ERR_OK;
    int destroyed =
        cap::revoke_derivations(src, src_handle, &rev_err);
    if (destroyed < 0) {
#if defined(CONFIG_DEBUG)
        // Diagnostic only: no control-flow divergence (CODING_STYLE §6).
        Logger::error("cap_revoke: %s", errors::error_string(rev_err));
#endif
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    }
    return static_cast<uint64_t>(errors::SYS_ERR_OK);
}

/// @brief CAP_DELETE (N6, F2, issue #555): delete one cap slot.
///        Last-reference delete destroys the target; other holders are
///        unaffected (cap::remove, INV-DERIV-5).  Idempotent: a re-delete
///        of the same handle fails closed.
uint64_t Syscall::sys_cap_delete(uint64_t handle, uint64_t, uint64_t,
                                 uint64_t, uint64_t *) {
    cap::CNode *src = current_cspace();
    if (!src)
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    if (!cap::remove(src, handle))
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    return static_cast<uint64_t>(errors::SYS_ERR_OK);
}

uint64_t Syscall::sys_cap_mint(uint64_t src_handle, uint64_t dst_handle,
                               uint64_t rights_mask, uint64_t badge,
                               uint64_t *) {
    cap::CNode *src = current_cspace();
    if (!src)
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    if (!broker_allows_self(cap::kCapBrokerAllowMint)) {
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    }
    KernelObject *dst_obj =
        cap::lookup(src, dst_handle, cap::CapType::CNode, cap::CapRights::COPY);
    if (!dst_obj)
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    auto *dst = static_cast<cap::CNode *>(dst_obj);
    uint32_t gen = 0;
    // ABI boundary (issue #348-D1): raw u64 mask, legacy ignore-semantics.
    int idx =
        cap::mint(src, src_handle, dst,
                  static_cast<cap::CapRights>(
                      static_cast<uint32_t>(rights_mask)),
                  static_cast<uint32_t>(badge), &gen);
    dst_obj->release();
    // Issue #266: opaque encoded handle, never a raw slot index.
    return cap::encode_user_handle(dst->cspace_id, idx, gen);
}

uint64_t Syscall::sys_cap_retype(uint64_t untyped_handle, uint64_t target_type,
                                 uint64_t size, uint64_t rights, uint64_t *) {
    cap::CNode *src = current_cspace();
    if (!src)
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    if (!broker_allows_self(cap::kCapBrokerAllowRetype)) {
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    }
    // Installs the retyped target (and, on a sub-range carve, the child
    // Untyped) into the caller's own root CNode.  cap::retype validates the
    // type/size (garbage target_type, unsupported kind, oversize/unaligned
    // or short range -> -1, parent kept).  The install lands in the caller's
    // own root CNode, so the handle is encoded with the caller's own
    // cspace id (issue #266).
    uint32_t gen = 0;
    // ABI boundary (issue #348-D1): the syscall takes raw u64 rights and a
    // raw u64 target; unknown rights bits keep legacy ignore-semantics
    // downstream.  The target is range-gated BEFORE the enum cast (F1
    // #554): a truncated out-of-range value (e.g. 0x10B silently becoming
    // TCB) must fail, never build a wrong-type object.
    if (!cap::cap_type_valid(target_type))
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    errors::CapError retype_err = errors::CAP_ERR_OK;
    int idx = cap::retype(src, untyped_handle,
                          static_cast<cap::CapType>(target_type),
                          static_cast<size_t>(size),
                          static_cast<cap::CapRights>(
                              static_cast<uint32_t>(rights)),
                          &gen, &retype_err);
#if defined(CONFIG_DEBUG)
    // Diagnostic only: no control-flow divergence (CODING_STYLE §6).  The
    // frozen -1 face is preserved; the typed reason stays in-kernel.
    if (idx < 0)
        Logger::error("cap_retype: %s", errors::error_string(retype_err));
#endif
    return cap::encode_user_handle(src->cspace_id, idx, gen);
}

} // namespace kernel
