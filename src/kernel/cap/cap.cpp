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

/// @file cap.cpp
/// @brief CSpace core engine implementation: CNode lifecycle, slot install/
///        remove, handle lookup, cascade revoke.

#include <kernel/cap/cap.hpp>
#include <kernel/cap/cap_types.hpp>
#include <kernel/cap/derivation.hpp>
#include <kernel/memory/kernel_object.hpp>
#include <kernel/memory/mempool.hpp>
#include <kernel/sync/spinlock_guard.hpp>
#include <kernel/sync/irq_spinlock_guard.hpp>
#include <kernel/test/resource_tracker.hpp>
#include <kernel/cap/fd_table.hpp>
#include <kernel/cap/cwd.hpp>
#include <kernel/time/timerfd.hpp>
#include <kernel/ipc/vfs_types.hpp>
#include <kernel/ipc/vfs_channel_client.hpp>
#include <kernel/ipc/serial_client.hpp>
#include <kernel/log/console_client.hpp>
#include <kernel/input/input_clients.hpp>
#include <kernel/random.hpp>
#include <kernel/sync/mutex.hpp>
#include <kernel/sync/semaphore.hpp>
#include <kernel/arch/hal/irq_guard.hpp>
#include <kernel/arch/io.hpp>
#include <kernel/task/scheduler.hpp>
#include <kernel/task/sched_context.hpp>
#include <kernel/task/task.hpp>
#include <kernel/task/tick_watchdog.hpp>
#include <kernel/memory/vmm.hpp>
#include <kernel/memory/pmm.hpp>
#include <kernel/cap/vspace_map.hpp>
#include <kernel/cap/carve_binding.hpp>
#include <kernel/arch/page_table.hpp>
#include <constants.hpp>

// Placement new (defined in lib/new.cpp, no <new> header in freestanding)
inline void *operator new(unsigned long, void *placement) noexcept {
    return placement;
}

namespace kernel::cap {

CNode *CNode::create(uint32_t cspace_id) {
    auto *node = static_cast<CNode *>(MemPool::alloc(sizeof(CNode)));
    if (!node)
        return nullptr;
    new (node) CNode;
    node->mark_pool_backed();
    node->cspace_id = cspace_id;
    kernel::test::ResourceTracker::instance().track_cap_object_add();
    return node;
}

void CNode::dispose() noexcept {
    // Drop every slot reference.  Runs outside any cap spinlock: it may
    // MemPool::free() targets whose last slot reference this is.
    DerivationTable::instance().forget_node(*this);
    for (uint32_t i = 0; i < static_cast<uint32_t>(CONFIG_CSLOT_COUNT); ++i) {
        KernelObject *target = slots[i].obj;
        if (slots[i].occupied && target) {
            slots[i].occupied = false;
            slots[i].obj = nullptr;
            kernel::test::ResourceTracker::instance().track_cap_slot_remove();
            target->release();
        }
    }
    if (is_pool_backed()) {
        kernel::test::ResourceTracker::instance().track_cap_object_remove();
        MemPool::free(this);
    }
}

void CNode::revoke() noexcept {
    KernelObject::revoke();
    // Iterative cascade with an explicit work list (never unbounded
    // recursion).  Bound the walk by CONFIG_CAP_MAX_DEPTH and the slot
    // count.  Children are marked revoked; their refcounts are dropped by
    // the caller of revoke() (remove()) or by dispose() at teardown.
    CNode *todo[CONFIG_CAP_MAX_DEPTH];
    size_t todo_count = 0;
    todo[todo_count++] = this;
    while (todo_count > 0) {
        CNode *node = todo[--todo_count];
        for (uint32_t i = 0; i < static_cast<uint32_t>(CONFIG_CSLOT_COUNT);
             ++i) {
            CSlot &slot = node->slots[i];
            if (!slot.occupied || !slot.obj)
                continue;
            slot.obj->revoke();
            if (slot.type == CapType::CNode &&
                node->depth_ < CONFIG_CAP_MAX_DEPTH &&
                todo_count < CONFIG_CAP_MAX_DEPTH) {
                auto *child = static_cast<CNode *>(slot.obj);
                child->depth_ = node->depth_ + 1;
                todo[todo_count++] = child;
            }
        }
    }
}

int CNode::install(KernelObject *obj, CapType type, CapRights rights,
                    uint32_t *gen_out) noexcept {
    if (!obj || type == CapType::Null)
        return -1;
    if (!obj->acquire())
        return -1; // revoked target: refuse to install
    SpinLockGuard<sync::SpinLock> guard(lock_);
    for (uint32_t i = 0; i < static_cast<uint32_t>(CONFIG_CSLOT_COUNT); ++i) {
        if (!slots[i].occupied) {
            slots[i].obj = obj;
            slots[i].type = type;
            slots[i].rights = rights;
            slots[i].occupied = true;
            if (gen_out != nullptr)
                *gen_out = slots[i].gen;
            kernel::test::ResourceTracker::instance().track_cap_slot_add();
            return static_cast<int>(i);
        }
    }
    // Table full: roll back the acquire taken above.
    obj->release();
    return -1;
}

void CNode::remove(uint32_t idx) noexcept {
    KernelObject *target = nullptr;
    {
        SpinLockGuard<sync::SpinLock> guard(lock_);
        if (idx >= static_cast<uint32_t>(CONFIG_CSLOT_COUNT) ||
            !slots[idx].occupied)
            return;
        target = slots[idx].obj;
        slots[idx].obj = nullptr;
        slots[idx].type = CapType::Null;
        slots[idx].rights = CapRights::NONE;
        ++slots[idx].gen; // invalidate stale handles for a recycled slot
        slots[idx].occupied = false;
        kernel::test::ResourceTracker::instance().track_cap_slot_remove();
    }
    // INV-DERIV-9 corollary: only already-consumed edges can match this
    // prune during a post-order revoke walk; outside a walk it closes the
    // table entry for a deleted slot (leak-closer for delete/dispose).
    DerivationTable::instance().forget_slot(*this, idx);
    // Release the slot's reference OUTSIDE the lock: the last release may
    // run dispose() -> MemPool::free, which must never run under a cap
    // spinlock (lock ordering).
    if (target)
        target->release();
}

bool CNode::remove_if(uint32_t idx, uint32_t gen) noexcept {
    KernelObject *target = nullptr;
    {
        SpinLockGuard<sync::SpinLock> guard(lock_);
        if (idx >= static_cast<uint32_t>(CONFIG_CSLOT_COUNT) ||
            !slots[idx].occupied || slots[idx].gen != gen)
            return false;
        target = slots[idx].obj;
        slots[idx].obj = nullptr;
        slots[idx].type = CapType::Null;
        slots[idx].rights = CapRights::NONE;
        ++slots[idx].gen; // invalidate stale handles for a recycled slot
        slots[idx].occupied = false;
        kernel::test::ResourceTracker::instance().track_cap_slot_remove();
    }
    // Same INV-DERIV-9 prune placement as remove().
    DerivationTable::instance().forget_slot(*this, idx);
    // Release OUTSIDE the lock (dispose() lock ordering, as in remove()).
    if (target)
        target->release();
    return true;
}

uint32_t CNode::serial() noexcept {
    return DerivationTable::instance().node_serial(*this);
}

KernelObject *CNode::peek(uint32_t idx, CapType want) const noexcept {
    if (idx >= static_cast<uint32_t>(CONFIG_CSLOT_COUNT))
        return nullptr;
    const CSlot &slot = slots[idx];
    if (!slot.occupied || slot.type != want)
        return nullptr;
    return slot.obj;
}

uint32_t CNode::slot_gen(uint32_t idx) const noexcept {
    if (idx >= static_cast<uint32_t>(CONFIG_CSLOT_COUNT))
        return 0;
    return slots[idx].gen;
}

uint32_t CNode::free_slot_count() const noexcept {
    if (revoked()) {
        return 0;
    }
    SpinLockGuard<sync::SpinLock> guard(lock_);
    uint32_t free = 0;
    for (uint32_t i = 0; i < static_cast<uint32_t>(CONFIG_CSLOT_COUNT);
         ++i) {
        if (!slots[i].occupied) {
            ++free;
        }
    }
    return free;
}

void CNode::clear_grant(uint32_t idx) noexcept {
    SpinLockGuard<sync::SpinLock> guard(lock_);
    if (idx >= static_cast<uint32_t>(CONFIG_CSLOT_COUNT) ||
        !slots[idx].occupied)
        return;
    slots[idx].rights &= ~CapRights::GRANT;
}

void CNode::set_policy_word(uint32_t word) noexcept {
    SpinLockGuard<sync::SpinLock> guard(lock_);
    policy_word_ = word;
    ++policy_gen_; // atomic with the store under the same lock (S3 note)
}

bool cnode_holds_type(CNode *cs, CapType want) noexcept {
    if (cs == nullptr) {
        return false;
    }
    SpinLockGuard<sync::SpinLock> guard(cs->lock_);
    for (uint32_t idx = 0;
         idx < static_cast<uint32_t>(CONFIG_CSLOT_COUNT); ++idx) {
        if (cs->peek(idx, want) != nullptr) {
            return true;
        }
    }
    return false;
}

KernelObject *lookup(CNode *cspace, uint64_t handle, CapType want,
                     CapRights need_rights) noexcept {
    if (!cspace)
        return nullptr;
    const uint32_t idx = handle_slot(handle);
    if (!slot_index_valid(idx))
        return nullptr;
    KernelObject *target = nullptr;
    {
        SpinLockGuard<sync::SpinLock> guard(cspace->lock_);
        if (handle_cspace(handle) != cspace->cspace_id)
            return nullptr;
        const CSlot &slot = cspace->slots[idx];
        if (!slot.occupied)
            return nullptr;
        if (handle_gen(handle) != slot.gen)
            return nullptr; // stale handle
        if (want != CapType::Null && slot.type != want)
            return nullptr;
        if ((slot.rights & need_rights) != need_rights)
            return nullptr;
        if (!slot.obj->acquire())
            return nullptr; // revoked meanwhile
        target = slot.obj;
    }
    return target;
}

bool revoke(CNode *cspace, uint64_t handle) noexcept {
    if (!cspace)
        return false;
    const uint32_t idx = handle_slot(handle);
    if (!slot_index_valid(idx))
        return false;
    if (handle_cspace(handle) != cspace->cspace_id)
        return false;
    // Occupy-claim the slot under the lock; collect the target for deferred
    // release (the last release may MemPool::free the target).
    KernelObject *target = nullptr;
    bool found = false;
    {
        SpinLockGuard<sync::SpinLock> guard(cspace->lock_);
        CSlot &slot = cspace->slots[idx];
        if (!slot.occupied)
            return false; // idempotent: already revoked/free
        if (handle_gen(handle) != slot.gen)
            return false;
        target = slot.obj;
        slot.obj = nullptr;
        slot.type = CapType::Null;
        slot.rights = CapRights::NONE;
        ++slot.gen;
        slot.occupied = false;
        kernel::test::ResourceTracker::instance().track_cap_slot_remove();
        found = true;
    }
    if (!found)
        return false;
    // INV-DERIV-9 corollary (see CNode::remove): prune placement is
    // behaviour-neutral during a post-order walk and closes the entry for
    // teardown-driven revokes.  Behaviour below is otherwise byte-identical
    // (object-wide cascade) for the ramdiskd + test call sites.
    DerivationTable::instance().forget_slot(*cspace, idx);
    // Outside the lock: mark the target revoked (future acquire() refused),
    // cascading if it is a CNode, then drop the slot reference.
    if (target)
        target->revoke();
    if (target)
        target->release();
    return true;
}

bool remove(CNode *cspace, uint64_t handle) noexcept {
    if (!cspace)
        return false;
    const uint32_t idx = handle_slot(handle);
    if (!slot_index_valid(idx))
        return false;
    if (handle_cspace(handle) != cspace->cspace_id)
        return false;
    // Occupy-claim the slot under the lock (same three fail-closed checks
    // as revoke()); collect the target for deferred release.
    KernelObject *target = nullptr;
    {
        SpinLockGuard<sync::SpinLock> guard(cspace->lock_);
        CSlot &slot = cspace->slots[idx];
        if (!slot.occupied)
            return false; // idempotent: already deleted
        if (handle_gen(handle) != slot.gen)
            return false;
        target = slot.obj;
        slot.obj = nullptr;
        slot.type = CapType::Null;
        slot.rights = CapRights::NONE;
        ++slot.gen; // invalidate stale handles for a recycled slot
        slot.occupied = false;
        kernel::test::ResourceTracker::instance().track_cap_slot_remove();
    }
    // INV-DERIV-9 corollary (see CNode::remove): prune placement.
    DerivationTable::instance().forget_slot(*cspace, idx);
    // N6 deletes only the caller's slot: no target->revoke() (INV-DERIV-5)
    // — other holders' lookups keep succeeding.  The last release destroys
    // the target via dispose().
    if (target)
        target->release();
    return true;
}

int revoke_derivations(CNode *cspace, uint64_t handle,
                       errors::CapError *err_out) noexcept {
    if (cspace == nullptr) {
        if (err_out != nullptr)
            *err_out = errors::CAP_ERR_BAD_HANDLE;
        return -1;
    }
    const uint32_t named_slot = handle_slot(handle);
    if (!slot_index_valid(named_slot) ||
        handle_cspace(handle) != cspace->cspace_id) {
        if (err_out != nullptr)
            *err_out = errors::CAP_ERR_BAD_HANDLE;
        return -1;
    }
    // Validate + pin under cspace->lock_ (mirrors lookup(); INV-DERIV-10):
    // the walk then uses only the captured (serial, slot, gen) triple.
    KernelObject *named_target = nullptr;
    uint32_t named_gen = 0;
    {
        SpinLockGuard<sync::SpinLock> guard(cspace->lock_);
        CSlot &named = cspace->slots[named_slot];
        if (!named.occupied || handle_gen(handle) != named.gen ||
            !named.obj->acquire()) {
            if (err_out != nullptr)
                *err_out = errors::CAP_ERR_BAD_HANDLE;
            return -1;
        }
        named_target = named.obj;
        named_gen = named.gen;
    }
    // Pin the cspace itself so the walk is independent of the caller's
    // argument (INV-DERIV-2: no raw CNode* is stored, pins are released on
    // every exit path through the single epilogue below).
    if (!cspace->acquire()) {
        named_target->release();
        if (err_out != nullptr)
            *err_out = errors::CAP_ERR_BAD_HANDLE;
        return -1;
    }
    uint32_t budget = kRevokeEdgeBudget;
    uint32_t destroyed = 0;
    struct WorkItem {
        CNode *node = nullptr;
        uint32_t slot = 0;
        uint32_t gen = 0;
        bool owns_pin = false;
        bool is_named_root = false;
    };
    WorkItem item_stack[CONFIG_CAP_MAX_DEPTH + 1];
    static_assert(CONFIG_CAP_MAX_DEPTH + 1 <= kCapMaxDerivations,
                  "revoke stack must fit the derivation budget");
    uint32_t stack_size = 0;
    item_stack[stack_size++] =
        WorkItem{cspace, named_slot, named_gen, false, true};
    bool aborted = false;
    errors::CapError abort_err = errors::CAP_ERR_OK;
    for (uint32_t steps = 0; steps < kRevokeMaxSteps; ++steps) {
        if (stack_size == 0)
            break;
        WorkItem &top = item_stack[stack_size - 1];
        // Budget check runs before the take: every not-yet-taken edge
        // survives the abort, so re-invocation converges (INV-DERIV-11).
        if (budget == 0 && DerivationTable::instance().has_child(
                               *top.node, top.slot, top.gen)) {
            aborted = true;
            abort_err = errors::CAP_ERR_REVOKE_INCOMPLETE;
            break;
        }
        DerivationEdge edge{};
        if (!DerivationTable::instance().take_child(*top.node, top.slot,
                                                    top.gen, edge)) {
            // Fully drained: post-order destroy (INV-DERIV-9), never the
            // named root (root exemption, spec 4.3).  remove_if is
            // gen-checked, so a slot recycled between take and destroy is
            // never deleted (INV-DERIV-10).
            if (!top.is_named_root) {
                if (top.node->remove_if(top.slot, top.gen))
                    ++destroyed;
            }
            if (top.owns_pin)
                top.node->release();
            --stack_size;
            continue;
        }
        // S3-O1: a concurrent record may have landed between has_child
        // and take_child; the take already made monotone progress, so
        // saturate instead of wrapping and let the budget check above
        // report INCOMPLETE on the next iteration.
        if (budget > 0)
            --budget;
        CNode *child_node = nullptr;
        bool owns_pin = false;
        if (edge.child_node_slot == kDerivSelfNode) {
            // Retype self edge: the item/root pins cover this CNode.
            child_node = top.node;
        } else {
            KernelObject *obj = lookup(
                top.node,
                encode_handle(top.node->cspace_id, edge.child_node_slot,
                              edge.child_node_gen),
                CapType::CNode, CapRights::NONE);
            if (obj == nullptr)
                continue; // stale naming slot: edge consumed = progress
            child_node = static_cast<CNode *>(obj);
            owns_pin = true;
        }
        if (stack_size >= CONFIG_CAP_MAX_DEPTH + 1) {
            // Unreachable by construction (INV-DERIV-3 caps creation at
            // depth 8 and the stack holds 9): fail closed.  Restore the
            // taken edge so a retry can still converge (INV-DERIV-11).
            DerivationTable::instance().record(
                *top.node, top.slot, top.gen, *child_node,
                edge.child_node_slot, edge.child_node_gen, edge.child_slot,
                edge.child_gen, edge.depth);
            if (owns_pin)
                child_node->release();
            aborted = true;
            abort_err = errors::CAP_ERR_DEPTH_EXCEEDED;
            break;
        }
        item_stack[stack_size++] = WorkItem{child_node, edge.child_slot,
                                            edge.child_gen, owns_pin, false};
    }
    const bool finished = !aborted && (stack_size == 0);
    errors::CapError result_err = errors::CAP_ERR_OK;
    int result_count = 0;
    bool failed = false;
    if (aborted) {
        result_err = abort_err;
        failed = true;
    } else if (!finished) {
        // Step bound hit without draining: corrupt table (unreachable —
        // iterations are bounded by takes + pops, 2B+2 < kRevokeMaxSteps).
        result_err = errors::CAP_ERR_DERIVATION_CYCLE;
        failed = true;
    } else {
        // Re-verify the named slot under the lock (INV-DERIV-10): a
        // mid-walk delete/recycle denies (BAD_HANDLE) instead of
        // wrong-success.
        bool still = false;
        {
            SpinLockGuard<sync::SpinLock> guard(cspace->lock_);
            const CSlot &named = cspace->slots[named_slot];
            still = named.occupied && named.gen == named_gen &&
                    named.obj == named_target;
        }
        if (!still) {
            result_err = errors::CAP_ERR_BAD_HANDLE;
            failed = true;
        } else {
            result_count = static_cast<int>(destroyed);
        }
    }
    // Single epilogue: release every pin on every exit path.
    while (stack_size > 0) {
        WorkItem &item = item_stack[--stack_size];
        if (item.owns_pin)
            item.node->release();
    }
    cspace->release();
    named_target->release();
    if (failed) {
        if (err_out != nullptr)
            *err_out = result_err;
        return -1;
    }
    return result_count;
}

static_assert(sizeof(CNode) <= kMemPoolMaxBlockSize,
              "CNode growth (serial_) must fit a MemPool block class");

size_t occupied_count(const CNode *cspace) noexcept {
    if (!cspace)
        return 0;
    size_t n = 0;
    for (uint32_t i = 0; i < static_cast<uint32_t>(CONFIG_CSLOT_COUNT); ++i)
        if (cspace->slots[i].occupied)
            ++n;
    return n;
}

/// @brief Records the derivation edge for a successful copy-family install
///        (F2, issue #555).  Resolves the destination's CNode-cap slot in
///        @p src with a bounded scan inside one slot-table critical section
///        (no new lock, no nesting), then records with no CNode lock held
///        (INV-DERIV-1).  A raw in-kernel @p dst (no CNode cap of @p src)
///        records nothing — the derivation graph is the capability graph.
/// @return true when no edge was needed or the edge was recorded; false
///         with @p err_out set (DEPTH_EXCEEDED / DERIVATION_FULL) when the
///         caller must roll its install back (fail closed, never a silent
///         untracked derivation).
bool record_copy_edge(CNode &src, uint32_t src_slot, uint32_t src_gen,
                      CNode &dst, uint32_t installed_idx,
                      uint32_t installed_gen,
                      errors::CapError *err_out) noexcept {
    uint32_t dst_node_slot = static_cast<uint32_t>(CONFIG_CSLOT_COUNT);
    uint32_t dst_node_gen = 0;
    {
        SpinLockGuard<sync::SpinLock> guard(src.lock_);
        for (uint32_t i = 0; i < static_cast<uint32_t>(CONFIG_CSLOT_COUNT);
             ++i) {
            if (src.slots[i].occupied &&
                src.slots[i].type == CapType::CNode &&
                src.slots[i].obj == &dst) {
                dst_node_slot = i;
                dst_node_gen = src.slots[i].gen;
                break;
            }
        }
    }
    if (dst_node_slot >= static_cast<uint32_t>(CONFIG_CSLOT_COUNT))
        return true;
    const uint32_t parent_depth =
        static_cast<uint32_t>(DerivationTable::instance().child_depth(
            src, src_slot, src_gen));
    if (parent_depth + 1 > static_cast<uint32_t>(CONFIG_CAP_MAX_DEPTH)) {
        if (err_out != nullptr)
            *err_out = errors::CAP_ERR_DEPTH_EXCEEDED;
        return false;
    }
    const uint8_t depth = static_cast<uint8_t>(parent_depth + 1);
    if (!DerivationTable::instance().record(src, src_slot, src_gen, dst,
                                            dst_node_slot, dst_node_gen,
                                            installed_idx, installed_gen,
                                            depth)) {
        if (err_out != nullptr)
            *err_out = errors::CAP_ERR_DERIVATION_FULL;
        return false;
    }
    return true;
}

/// @brief Core of copy/grant: pins the source slot target, then installs it
///        into @p dst with @p rights.  The install takes its own acquire();
///        the pin taken here is released on both success and failure.
///        Forwards an optional generation out-slot to the dst install
///        (issue #266: lets syscall returns encode with no TOCTOU).
///        Issue #240 step-a: reads the cached policy word under the existing
///        src lock snapshot (one load, zero new locks); all-allow at step-a
///        so the check always passes (zero delta). Step-b adds default-deny
///        + gen-compare fail-closed.
///        F2 (issue #555): records the derivation edge after a successful
///        install; on record failure the install is rolled back and -1
///        returned with @p err_out set (fail closed).
int do_copy_pinned(CNode *src, uint64_t src_handle, CNode *dst,
                   CapRights rights, uint32_t *gen_out,
                   uint32_t op_mask, errors::CapError *err_out) noexcept {
    if (!src || !dst || src == dst)
        return -1;
    // lookup() returns the target with acquire() already taken.
    KernelObject *target = lookup(src, src_handle, CapType::Null,
                                    CapRights::NONE);
    if (!target)
        return -1;
    CapType type = CapType::Null;
    CapRights src_rights = CapRights::NONE;
    uint32_t src_gen = 0;
    {
        SpinLockGuard<sync::SpinLock> guard(src->lock_);
        const uint32_t idx = handle_slot(src_handle);
        if (idx >= static_cast<uint32_t>(CONFIG_CSLOT_COUNT) ||
            !src->slots[idx].occupied) {
            target->release();
            return -1;
        }
        if (!CNode::policy_allows(src->policy_word_, op_mask)) {
            target->release();
            return -1;
        }
        type = src->slots[idx].type;
        src_rights = src->slots[idx].rights;
        src_gen = src->slots[idx].gen;
    }
    if (src_gen != handle_gen(src_handle)) {
        target->release();
        return -1;
    }
    // Reduce the granted rights by the requested mask AND the source rights
    // (a copy can never widen rights).
    const CapRights effective = rights & src_rights;
    uint32_t installed_gen = 0;
    int installed = dst->install(target, type, effective, &installed_gen);
    if (installed < 0) {
        target->release();
        return -1;
    }
    if (gen_out != nullptr)
        *gen_out = installed_gen;
    // F2 (#555): record the derivation edge; on failure roll the install
    // back (fail closed — never a silent untracked derivation).
    if (!record_copy_edge(*src, handle_slot(src_handle),
                          handle_gen(src_handle), *dst,
                          static_cast<uint32_t>(installed), installed_gen,
                          err_out)) {
        dst->remove(static_cast<uint32_t>(installed));
        target->release();
        return -1;
    }
    target->release();
    return installed;
}

int copy(CNode *src, uint64_t src_handle, CNode *dst, uint32_t *gen_out,
         errors::CapError *err_out) noexcept {
    return do_copy_pinned(src, src_handle, dst,
                          CapRights::READ | CapRights::WRITE | CapRights::COPY |
                              CapRights::GRANT,
                          gen_out, kCapBrokerAllowCopy, err_out);
}

int grant(CNode *src, uint64_t src_handle, CNode *dst, uint32_t *gen_out,
          errors::CapError *err_out) noexcept {
    // Requires CapRights::GRANT on the source slot.
    KernelObject *target =
        lookup(src, src_handle, CapType::Null, CapRights::GRANT);
    if (!target)
        return -1;
    // Capture the type/rights under the lock, then clear GRANT (mint-once).
    // Issue #240 step-a: policy-word read under the existing lock (one
    // load, zero new locks); all-allow so always passes (zero delta).
    CapType type = CapType::Null;
    CapRights rights = CapRights::NONE;
    uint32_t src_gen = 0;
    {
        SpinLockGuard<sync::SpinLock> guard(src->lock_);
        const uint32_t idx = handle_slot(src_handle);
        if (idx >= static_cast<uint32_t>(CONFIG_CSLOT_COUNT) ||
            !src->slots[idx].occupied) {
            target->release();
            return -1;
        }
        if (!CNode::policy_allows(src->policy_word_,
                                   kCapBrokerAllowGrant)) {
            target->release();
            return -1;
        }
        type = src->slots[idx].type;
        rights = src->slots[idx].rights;
        src_gen = src->slots[idx].gen;
    }
    if (src_gen != handle_gen(src_handle)) {
        target->release();
        return -1;
    }
    uint32_t installed_gen = 0;
    int installed = dst->install(target, type, rights, &installed_gen);
    if (installed < 0) {
        target->release();
        return -1;
    }
    if (gen_out != nullptr)
        *gen_out = installed_gen;
    // F2 (#555): record the edge BEFORE consuming the mint-once GRANT
    // right, so a record failure leaves the source authority intact.
    // S3-O3: the pin release stays visible on the failure path below.
    if (!record_copy_edge(*src, handle_slot(src_handle),
                          handle_gen(src_handle), *dst,
                          static_cast<uint32_t>(installed), installed_gen,
                          err_out)) {
        dst->remove(static_cast<uint32_t>(installed));
        target->release();
        return -1;
    }
    src->clear_grant(handle_slot(src_handle));
    target->release();
    return installed;
}

int mint(CNode *src, uint64_t src_handle, CNode *dst, CapRights rights_mask,
         uint32_t badge, uint32_t *gen_out,
         errors::CapError *err_out) noexcept {
    (void)badge; // badge re-branding lands with endpoint integration (Phase 4)
    return do_copy_pinned(src, src_handle, dst, rights_mask, gen_out,
                          kCapBrokerAllowMint, err_out);
}

} // namespace kernel::cap

namespace kernel {
namespace cap {

int FdTable::alloc() {
    for (size_t i = 0; i < kMaxFds; ++i) {
        if (!fds[i].used) {
            fds[i].used = true;
            fds[i].object_id = 0;
            fds[i].offset = 0;
            fds[i].flags = 0;
            fds[i].kind = 0;
#if CONFIG_VFS_SRV
            fds[i].open_id = 0;
#endif
            kernel::test::ResourceTracker::instance().track_fd_add();
            return static_cast<int>(i);
        }
    }
    return static_cast<int>(vfs::VFS_INVALID);
}

errors::VfsError FdTable::alloc_err(int &out_fd) {
    for (size_t i = 0; i < kMaxFds; ++i) {
        if (!fds[i].used) {
            fds[i].used = true;
            fds[i].object_id = 0;
            fds[i].offset = 0;
            fds[i].flags = 0;
            fds[i].kind = 0;
#if CONFIG_VFS_SRV
            fds[i].open_id = 0;
#endif
            kernel::test::ResourceTracker::instance().track_fd_add();
            out_fd = static_cast<int>(i);
            return errors::VFS_ERR_OK;
        }
    }
    return errors::VFS_ERR_FD_TABLE_FULL;
}

void FdTable::free(int file_descriptor) {
    if (file_descriptor < 0 ||
        static_cast<size_t>(file_descriptor) >= kMaxFds)
        return;
    fd_release(*this, file_descriptor, true);
}

errors::VfsError FdTable::free_err(int file_descriptor) {
    if (file_descriptor < 0 ||
        static_cast<size_t>(file_descriptor) >= kMaxFds)
        return errors::VFS_ERR_INVALID_FD;
    fd_release(*this, file_descriptor, true);
    return errors::VFS_ERR_OK;
}

FileDescription *FdTable::get(int file_descriptor) {
    if (file_descriptor < 0 ||
        static_cast<size_t>(file_descriptor) >= kMaxFds)
        return nullptr;
    if (!fds[file_descriptor].used)
        return nullptr;
    return &fds[file_descriptor];
}

errors::VfsError FdTable::get_err(int file_descriptor,
                                  FileDescription *&out_fd) {
    if (file_descriptor < 0 ||
        static_cast<size_t>(file_descriptor) >= kMaxFds)
        return errors::VFS_ERR_INVALID_FD;
    if (!fds[file_descriptor].used)
        return errors::VFS_ERR_INVALID_FD;
    out_fd = &fds[file_descriptor];
    return errors::VFS_ERR_OK;
}

// open-desc pool follows
} // namespace cap
} // namespace kernel

#if CONFIG_VFS_SRV
// S4 re-home: #517 open-description pool implementation (namespace vfs
// for the retained kernel route symbols until S5 deletion).
namespace kernel {
namespace vfs {

// ---------------------------------------------------------------------------


namespace {

sync::SpinLock g_open_desc_lock{};
OpenDescription g_open_descs[OPEN_DESC_MAX] = {};
size_t g_open_desc_live = 0;

void desc_capture(const OpenDescription &d, OpenDescRelease &out) {
    out.last = true;
    out.kind = d.kind;
    out.backend = d.backend;
    out.chan_slot = d.chan_slot;
    out.chan_gen = d.chan_gen;
    out.pd_handle = d.pd_handle;
    out.offset = d.offset;
    out.file_size = d.file_size;
    out.object_ino = d.object_ino;
    out.mode = d.mode;
    for (size_t i = 0; i < sizeof(out.path); ++i) {
        out.path[i] = d.path[i];
    }
}

void desc_zero(OpenDescription &d) {
    __builtin_memset(&d, 0, sizeof(d));
}

} // namespace

void open_desc_add_ref(uint32_t open_id) {
    if (open_id == 0 || open_id > OPEN_DESC_MAX) {
        return;
    }
    sync::IrqSpinLockGuard guard(g_open_desc_lock);
    OpenDescription &d = g_open_descs[open_id - 1];
    if (d.live) {
        d.refcount++;
    }
}

OpenDescription *open_desc_get(uint32_t open_id) {
    if (open_id == 0 || open_id > OPEN_DESC_MAX) {
        return nullptr;
    }
    OpenDescription *d = &g_open_descs[open_id - 1];
    if (!d->live) {
        return nullptr;
    }
    return d;
}

uint32_t open_desc_alloc(uint8_t kind, uint8_t backend, uint32_t object_ino,
                         uint64_t file_size, uint32_t mode, uint64_t flags,
                         uint64_t pd_handle, uint32_t chan_slot,
                         uint32_t chan_gen, const char *path) {
    sync::IrqSpinLockGuard guard(g_open_desc_lock);
    for (size_t i = 0; i < OPEN_DESC_MAX; ++i) {
        OpenDescription &d = g_open_descs[i];
        if (d.live) {
            continue;
        }
        desc_zero(d);
        d.refcount = 1;
        d.op_pin = 0;
        d.io_busy = 0;
        d.owner_id = 0;
        d.owner_gen = 0;
        d.object_ino = object_ino;
        d.mode = mode;
        d.chan_slot = chan_slot;
        d.chan_gen = chan_gen;
        d.pd_ino = 0;
        d.file_size = file_size;
        d.pd_handle = pd_handle;
        d.offset = 0;
        d.flags = flags;
        d.backend = backend;
        d.kind = kind;
        d.live = 1;
        if (path != nullptr) {
            size_t n = 0;
            while (n + 1 < sizeof(d.path) && path[n] != '\0') {
                d.path[n] = path[n];
                ++n;
            }
            d.path[n] = '\0';
        }
        g_open_desc_live++;
        return static_cast<uint32_t>(i + 1);
    }
    return 0;
}

bool open_desc_op_enter(uint32_t open_id, uint64_t id, uint32_t gen) {
    if (open_id == 0 || open_id > OPEN_DESC_MAX) {
        return false;
    }
    sync::IrqSpinLockGuard guard(g_open_desc_lock);
    OpenDescription &d = g_open_descs[open_id - 1];
    if (!d.live || d.io_busy != 0) {
        return false;
    }
    d.io_busy = 1;
    d.owner_id = static_cast<uint32_t>(id);
    d.owner_gen = gen;
    d.op_pin++;
    d.refcount++;
    return true;
}

OpenDescRelease open_desc_op_exit(uint32_t open_id, uint64_t id,
                                  uint32_t gen) {
    OpenDescRelease out{};
    if (open_id == 0 || open_id > OPEN_DESC_MAX) {
        return out;
    }
    sync::IrqSpinLockGuard guard(g_open_desc_lock);
    OpenDescription &d = g_open_descs[open_id - 1];
    if (!d.live) {
        return out;
    }
    if (d.io_busy != 0 && d.owner_id == static_cast<uint32_t>(id) &&
        d.owner_gen == gen) {
        d.io_busy = 0;
        d.owner_id = 0;
        d.owner_gen = 0;
        if (d.op_pin > 0) {
            d.op_pin--;
        }
        if (d.refcount > 0) {
            d.refcount--;
        }
    }
    if (d.refcount == 0) {
        desc_capture(d, out);
        desc_zero(d);
        if (g_open_desc_live > 0) {
            g_open_desc_live--;
        }
    }
    return out;
}

bool open_desc_task_died(uint64_t id, uint32_t gen, OpenDescRelease &out) {
    out = OpenDescRelease{};
    out.last = false;
    sync::IrqSpinLockGuard guard(g_open_desc_lock);
    for (size_t i = 0; i < OPEN_DESC_MAX; ++i) {
        OpenDescription &d = g_open_descs[i];
        if (!d.live || d.io_busy == 0 ||
            d.owner_id != static_cast<uint32_t>(id) ||
            d.owner_gen != gen) {
            continue;
        }
        d.io_busy = 0;
        d.owner_id = 0;
        d.owner_gen = 0;
        if (d.op_pin > 0) {
            d.op_pin--;
        }
        if (d.refcount > 0) {
            d.refcount--;
        }
        if (d.refcount == 0) {
            desc_capture(d, out);
            desc_zero(d);
            if (g_open_desc_live > 0) {
                g_open_desc_live--;
            }
            out.last = true;
        }
        return true;
    }
    return false;
}

OpenDescRelease open_desc_fd_unref(uint32_t open_id) {
    OpenDescRelease out{};
    if (open_id == 0 || open_id > OPEN_DESC_MAX) {
        return out;
    }
    sync::IrqSpinLockGuard guard(g_open_desc_lock);
    OpenDescription &d = g_open_descs[open_id - 1];
    if (!d.live) {
        return out;
    }
    if (d.refcount > 0) {
        d.refcount--;
    }
    if (d.refcount == 0) {
        desc_capture(d, out);
        desc_zero(d);
        if (g_open_desc_live > 0) {
            g_open_desc_live--;
        }
    }
    return out;
}

bool open_desc_has_ref(uint32_t open_id) {
    if (open_id == 0 || open_id > OPEN_DESC_MAX) {
        return false;
    }
    sync::IrqSpinLockGuard guard(g_open_desc_lock);
    const OpenDescription &d = g_open_descs[open_id - 1];
    return d.live && d.refcount > 0;
}

size_t open_desc_live_count() {
    sync::IrqSpinLockGuard guard(g_open_desc_lock);
    return g_open_desc_live;
}

void open_desc_snapshot_reset() {
    sync::IrqSpinLockGuard guard(g_open_desc_lock);
    __builtin_memset(g_open_descs, 0, sizeof(g_open_descs));
    g_open_desc_live = 0;
}

} // namespace vfs
} // namespace kernel

#endif // CONFIG_VFS_SRV

namespace kernel {
namespace cap {

namespace {

constexpr size_t kPipeCount = 16;
constexpr size_t kPipeBufSize = 4096;
constexpr uint64_t kPipeWriteBit = 1ULL << 32;

struct PipeSlot {
    bool used;
    uint8_t data[kPipeBufSize];
    uint32_t read_pos;
    uint32_t write_pos;
    uint32_t count;
    uint32_t read_refs;
    uint32_t write_refs;
    bool read_closed;
    bool write_closed;
    bool read_nonblock;
    bool write_nonblock;
    sync::Mutex lock;
    sync::Semaphore data_avail;
};

PipeSlot g_pipes[kPipeCount];
sync::SpinLock g_pipe_table_lock{};

int pipe_slot_index(uint64_t object_id) noexcept {
    const uint64_t idx = object_id & 0xFFFFFFFFULL;
    if (idx == 0 || idx > kPipeCount) {
        return -1;
    }
    return static_cast<int>(idx - 1);
}

bool pipe_is_write_end(uint64_t object_id) noexcept {
    return (object_id & kPipeWriteBit) != 0;
}

PipeSlot *pipe_slot_for(uint64_t object_id) noexcept {
    const int idx = pipe_slot_index(object_id);
    if (idx < 0 || !g_pipes[idx].used) {
        return nullptr;
    }
    return &g_pipes[idx];
}

void pipe_add_end_ref(uint64_t object_id) noexcept {
    PipeSlot *pb = pipe_slot_for(object_id);
    if (pb == nullptr) {
        return;
    }
    pb->lock.lock();
    if (pipe_is_write_end(object_id)) {
        pb->write_refs++;
    } else {
        pb->read_refs++;
    }
    pb->lock.unlock();
}

void pipe_close_end(uint64_t object_id) noexcept {
    PipeSlot *pb = pipe_slot_for(object_id);
    if (pb == nullptr) {
        return;
    }
    bool post = false;
    bool free_slot = false;
    pb->lock.lock();
    if (pipe_is_write_end(object_id)) {
        if (pb->write_refs > 0) {
            --pb->write_refs;
        }
        if (pb->write_refs == 0) {
            pb->write_closed = true;
            post = true;
        }
    } else {
        if (pb->read_refs > 0) {
            --pb->read_refs;
        }
        if (pb->read_refs == 0) {
            pb->read_closed = true;
        }
    }
    if (pb->read_refs == 0 && pb->write_refs == 0) {
        pb->used = false;
        free_slot = true;
    }
    pb->lock.unlock();
    if (post) {
        pb->data_avail.post();
    }
    if (free_slot) {
        kernel::test::ResourceTracker::instance()
            .track_pipe_buffer_remove();
    }
}

int64_t pipe_read_end(const FileDescription &desc, uint8_t *buffer,
                      uint64_t count) noexcept {
    if (count == 0) {
        return 0;
    }
    if (pipe_is_write_end(desc.object_id)) {
        return vfs::VFS_INVALID;
    }
    PipeSlot *pb = pipe_slot_for(desc.object_id);
    if (pb == nullptr || pb->read_closed) {
        return vfs::VFS_INVALID;
    }
    pb->lock.lock();
    while (pb->count == 0) {
        if (pb->write_closed) {
            pb->lock.unlock();
            return 0;
        }
        if (pb->read_closed) {
            pb->lock.unlock();
            return vfs::VFS_INVALID;
        }
        if (__atomic_load_n(&pb->read_nonblock, __ATOMIC_ACQUIRE)) {
            pb->lock.unlock();
            return -11; // -EAGAIN
        }
        pb->lock.unlock();
        pb->data_avail.wait();
        pb->lock.lock();
    }
    uint64_t total = 0;
    while (total < count && pb->count > 0) {
        buffer[total++] = pb->data[pb->read_pos];
        pb->read_pos = (pb->read_pos + 1) % kPipeBufSize;
        --pb->count;
    }
    pb->lock.unlock();
    return static_cast<int64_t>(total);
}

int64_t pipe_write_end(const FileDescription &desc, const uint8_t *buf,
                       uint64_t count) noexcept {
    if (pipe_is_write_end(desc.object_id) == false) {
        return vfs::VFS_INVALID;
    }
    PipeSlot *pb = pipe_slot_for(desc.object_id);
    if (pb == nullptr || pb->read_closed || pb->write_closed) {
        return vfs::VFS_INVALID;
    }
    pb->lock.lock();
    if (pb->read_closed || pb->write_closed) {
        pb->lock.unlock();
        return vfs::VFS_INVALID;
    }
    if (pb->count >= kPipeBufSize &&
        __atomic_load_n(&pb->write_nonblock, __ATOMIC_ACQUIRE)) {
        pb->lock.unlock();
        return -11; // -EAGAIN
    }
    uint64_t total = 0;
    while (total < count && pb->count < kPipeBufSize) {
        pb->data[pb->write_pos] = buf[total++];
        pb->write_pos = (pb->write_pos + 1) % kPipeBufSize;
        ++pb->count;
    }
    pb->lock.unlock();
    if (total > 0) {
        pb->data_avail.post();
    }
    return static_cast<int64_t>(total);
}

} // namespace

void fd_install_special(FileDescription &desc, FdKind kind,
                        uint64_t flags) {
    desc.object_id = 0;
    desc.offset = 0;
    desc.flags = flags;
    desc.used = true;
    desc.kind = static_cast<uint8_t>(kind);
#if CONFIG_VFS_SRV
    desc.open_id = 0;
#endif
}

int fd_pipe_create(FdTable &table, int fds[2]) {
    fds[0] = -1;
    fds[1] = -1;
    int slot_idx = -1;
    {
        sync::IrqSpinLockGuard guard(g_pipe_table_lock);
        for (size_t i = 0; i < kPipeCount; ++i) {
            if (g_pipes[i].used) {
                continue;
            }
            new (&g_pipes[i]) PipeSlot();
            g_pipes[i].used = true;
            g_pipes[i].read_refs = 1;
            g_pipes[i].write_refs = 1;
            slot_idx = static_cast<int>(i);
            break;
        }
    }
    if (slot_idx < 0) {
        return -1;
    }
    const int rfd = table.alloc();
    if (rfd < 0) {
        g_pipes[slot_idx].used = false;
        return -1;
    }
    const int wfd = table.alloc();
    if (wfd < 0) {
        table.free(rfd);
        g_pipes[slot_idx].used = false;
        return -1;
    }
    const uint64_t base = static_cast<uint64_t>(slot_idx) + 1ULL;
    fd_install_special(table.fds[rfd], FdKind::PIPE_CHANNEL, 0);
    table.fds[rfd].object_id = base;
    fd_install_special(table.fds[wfd], FdKind::PIPE_CHANNEL, 0);
    table.fds[wfd].object_id = base | kPipeWriteBit;
    kernel::test::ResourceTracker::instance().track_pipe_buffer_add();
    fds[0] = rfd;
    fds[1] = wfd;
    return 0;
}

void fd_share(const FileDescription &src, FileDescription &dst) {
    const bool dst_was_used = dst.used;
    dst = src;
    if (!dst_was_used) {
        dst.used = true;
        kernel::test::ResourceTracker::instance().track_fd_add();
    }
    if (dst.kind == static_cast<uint8_t>(FdKind::PIPE_CHANNEL)) {
        pipe_add_end_ref(dst.object_id);
    }
    if (dst.kind == static_cast<uint8_t>(FdKind::TIMERFD)) {
        time::timerfd::retain_tag(dst.offset);
    }
#if CONFIG_VFS_SRV
    if (dst.open_id != 0) {
        vfs::open_desc_add_ref(dst.open_id);
    }
#endif
}

void fd_release(FdTable &table, int fd, bool allow_ipc) {
    if (fd < 0 || static_cast<size_t>(fd) >= kMaxFds) {
        return;
    }
    FileDescription &d = table.fds[fd];
    if (!d.used) {
        return;
    }
#if CONFIG_VFS_SRV
    const uint32_t open_id = d.open_id;
#else
    const uint32_t open_id = 0;
    (void)open_id;
#endif
    const uint8_t kind = d.kind;
    const uint64_t object_id = d.object_id;
    const uint64_t tag = d.offset;
    d.used = false;
    d.object_id = 0;
    d.offset = 0;
    d.flags = 0;
    d.kind = 0;
#if CONFIG_VFS_SRV
    d.open_id = 0;
#endif
    kernel::test::ResourceTracker::instance().track_fd_remove();
    if (kind == static_cast<uint8_t>(FdKind::TIMERFD)) {
        auto *cur = Scheduler::current_task();
        const uint64_t owner_id = cur ? cur->id : 0;
        const uint32_t owner_gen = cur ? cur->generation : 0;
        time::timerfd::close_tag(tag, owner_id, owner_gen);
        return;
    }
    if (kind == static_cast<uint8_t>(FdKind::PIPE_CHANNEL)) {
        pipe_close_end(object_id);
        return;
    }
#if CONFIG_VFS_SRV
    if (open_id != 0) {
        vfs_srv::OpenDescRelease rel = vfs::open_desc_fd_unref(open_id);
        if (rel.last) {
            vfs_channel_client::finish_close(rel, allow_ipc);
        }
        return;
    }
#else
    (void)allow_ipc;
#endif
}

void fd_release_noref(FdTable &table, int fd) {
    if (fd < 0 || static_cast<size_t>(fd) >= kMaxFds) {
        return;
    }
    FileDescription &d = table.fds[fd];
    if (!d.used) {
        return;
    }
    const uint8_t kind = d.kind;
    const uint64_t object_id = d.object_id;
    kernel::test::ResourceTracker::instance().track_fd_remove();
    d.used = false;
    d.object_id = 0;
    d.offset = 0;
    d.flags = 0;
    d.kind = 0;
#if CONFIG_VFS_SRV
    d.open_id = 0;
#endif
    if (kind == static_cast<uint8_t>(FdKind::PIPE_CHANNEL)) {
        pipe_close_end(object_id);
    }
}

void fd_fork_copy(const FdTable &parent, FdTable &child) {
    for (size_t i = 0; i < kMaxFds; ++i) {
        if (!parent.fds[i].used) {
            continue;
        }
        // fd_share accounts the new child slot (unused->used transition).
        fd_share(parent.fds[i], child.fds[i]);
        child.fds[i].used = true;
    }
}

int64_t fd_local_lseek(FdTable &table, int fd, int64_t offset, int whence) {
    FileDescription *d = table.get(fd);
    if (d == nullptr) {
        return -9; // -EBADF
    }
    int64_t base = 0;
    switch (whence) {
    case 0: // SEEK_SET
        base = 0;
        break;
    case 1: // SEEK_CUR
        base = static_cast<int64_t>(d->offset);
        break;
    case 2: { // SEEK_END
        base = 0;
#if CONFIG_VFS_SRV
        if (d->open_id != 0) {
            vfs::OpenDescription *od = vfs::open_desc_get(d->open_id);
            if (od != nullptr) {
                base = static_cast<int64_t>(od->file_size);
            }
        }
#endif
        break;
    }
    default:
        return -22; // -EINVAL
    }
    int64_t next = base + offset;
    if (next < 0) {
        return -22;
    }
    d->offset = static_cast<uint64_t>(next);
    return next;
}

bool fd_local_fstat(const FdTable &table, int fd, vfs::VfsStat &out) {
    if (fd < 0 || static_cast<size_t>(fd) >= kMaxFds ||
        !table.fds[fd].used) {
        return false;
    }
    const FileDescription &d = table.fds[fd];
    out.st_size = 0;
    switch (static_cast<FdKind>(d.kind)) {
    case FdKind::DEV_NULL:
    case FdKind::DEV_TTY:
    case FdKind::DEV_CONSOLE:
    case FdKind::DEV_KBD:
    case FdKind::DEV_RANDOM:
    case FdKind::PIPE_CHANNEL:
    case FdKind::TIMERFD:
        out.st_mode = vfs::S_IFCHR;
        return true;
    case FdKind::CHANNEL:
        out.st_mode = vfs::S_IFREG;
        return true;
    default:
        return false;
    }
}

int64_t fd_local_fcntl(FdTable &table, int fd, uint64_t cmd, uint64_t arg) {
    FileDescription *d = table.get(fd);
    if (d == nullptr) {
        return -9; // -EBADF
    }
    if (cmd == 1) { // F_GETFD/F_GETFL-style read (low bits = flags)
        return static_cast<int64_t>(d->flags & 0xFFFFU);
    }
    if (cmd == 2) { // write update
        d->flags = (arg & 0xFFFFU);
        if (d->kind == static_cast<uint8_t>(FdKind::PIPE_CHANNEL)) {
            PipeSlot *pb = pipe_slot_for(d->object_id);
            if (pb != nullptr) {
                const bool nonblock = (d->flags & vfs::O_NONBLOCK) != 0;
                if (pipe_is_write_end(d->object_id)) {
                    __atomic_store_n(&pb->write_nonblock, nonblock,
                                     __ATOMIC_RELEASE);
                } else {
                    __atomic_store_n(&pb->read_nonblock, nonblock,
                                     __ATOMIC_RELEASE);
                }
            }
        }
        return 0;
    }
    return -22; // -EINVAL
}

int fd_local_dup(FdTable &table, int old_fd) {
    FileDescription *src = table.get(old_fd);
    if (src == nullptr) {
        return -9;
    }
    int nfd = table.alloc();
    if (nfd < 0) {
        return -23; // -ENFILE
    }
    fd_share(*src, table.fds[nfd]);
    table.fds[nfd].used = true;
    return nfd;
}

int fd_local_dup2(FdTable &table, int old_fd, int new_fd) {
    if (new_fd < 0 || static_cast<size_t>(new_fd) >= kMaxFds) {
        return -9;
    }
    FileDescription *src = table.get(old_fd);
    if (src == nullptr) {
        return -9;
    }
    if (old_fd == new_fd) {
        return new_fd;
    }
    if (table.fds[new_fd].used) {
        table.free(new_fd);
    }
    if (table.fds[new_fd].used) {
        return -9;
    }
    fd_share(*src, table.fds[new_fd]);
    table.fds[new_fd].used = true;
    return new_fd;
}

int64_t fd_special_read(const FileDescription &desc, uint8_t *buf,
                        uint64_t count) {
    switch (static_cast<FdKind>(desc.kind)) {
    case FdKind::DEV_NULL:
        return 0;
    case FdKind::DEV_TTY: {
        if (count == 0) {
            return 0;
        }
        const bool raw = (desc.flags & vfs::O_RAWTTY) != 0;
        char character = 0;
        (void)character;
#if CONFIG_DRIVER_PD_SERIAL
        if (serial_client::rx_poll_byte(character)) {
            buf[0] = static_cast<uint8_t>(
                raw ? character : (character == '\r' ? '\n' : character));
            return 1;
        }
#else
#if defined(CONFIG_ARCH_X86_64)
        if ((arch::inb(arch::COM1_LSR) & 1U) != 0) {
            character = static_cast<char>(arch::inb(arch::COM1));
            buf[0] = static_cast<uint8_t>(
                raw ? character : (character == '\r' ? '\n' : character));
            return 1;
        }
#endif
#endif
        char key_char = 0;
        if (!raw && input_clients::kbd_pop(key_char)) {
            buf[0] = static_cast<uint8_t>(key_char);
            return 1;
        }
        return vfs::VFS_INVALID;
    }
    case FdKind::DEV_CONSOLE:
        return vfs::VFS_INVALID;
    case FdKind::DEV_KBD: {
        if (count == 0) {
            return 0;
        }
        char key_char = 0;
        while (true) {
            tick_watchdog::checkpoint("special:kbd_wait");
            if (input_clients::kbd_pop(key_char)) {
                buf[0] = static_cast<uint8_t>(key_char);
                return 1;
            }
            if ((desc.flags & vfs::O_NONBLOCK) != 0) {
                return vfs::VFS_INVALID;
            }
            auto *cur = Scheduler::current_task();
            if (!cur || sched_context_forbids_blocking_wait(cur)) {
                return vfs::VFS_INVALID;
            }
            cur->state = TaskState::BLOCKED;
            Scheduler::note_block_transition("special_kbd_wait", cur);
            Scheduler::reschedule();
            if (cur->is_user_) {
                arch::sti();
                arch::hlt();
                arch::cli();
            }
        }
    }
    case FdKind::DEV_RANDOM:
        random_fill(buf, count);
        return static_cast<int64_t>(count);
    case FdKind::PIPE_CHANNEL:
        return pipe_read_end(desc, buf, count);
    default:
        return vfs::VFS_INVALID;
    }
}

int64_t fd_special_write(const FileDescription &desc, const uint8_t *buf,
                         uint64_t count) {
    switch (static_cast<FdKind>(desc.kind)) {
    case FdKind::DEV_NULL:
    case FdKind::DEV_RANDOM:
        return static_cast<int64_t>(count);
    case FdKind::DEV_TTY:
    case FdKind::DEV_CONSOLE:
        (void)console_client::write(reinterpret_cast<const char *>(buf),
                                    count);
        return static_cast<int64_t>(count);
    case FdKind::DEV_KBD:
        return vfs::VFS_INVALID;
    case FdKind::PIPE_CHANNEL:
        return pipe_write_end(desc, buf, count);
    default:
        return vfs::VFS_INVALID;
    }
}

void fd_open_std_tty(FdTable &table) {
    for (int std_fd = 0; std_fd < 3; ++std_fd) {
        int fd = table.alloc();
        if (fd == std_fd) {
            fd_install_special(table.fds[fd], FdKind::DEV_TTY, 0);
        }
    }
}

void fd_prepare_exec_std_tty(FdTable &table) {
    FileDescription *fd0 = table.get(0);
    if (fd0 != nullptr &&
        fd0->kind == static_cast<uint8_t>(FdKind::DEV_TTY)) {
        return;
    }
    for (int std_fd = 0; std_fd < 3; ++std_fd) {
        if (table.get(std_fd) != nullptr) {
            table.free(std_fd);
        }
    }
    fd_open_std_tty(table);
}

void cwd_init(CwdState &state) noexcept {
    __builtin_memset(state.path, 0, sizeof(state.path));
    state.path[0] = '/';
    state.path[1] = '\0';
    cwd_pack_handle(state, 0, 1);
}

void cwd_copy(const CwdState &src, CwdState &dst) noexcept {
    __builtin_memcpy(dst.path, src.path, sizeof(dst.path));
    dst.handle = src.handle;
}

void cwd_clear(CwdState &state) noexcept {
    state.handle = 0;
    state.path[0] = '\0';
}

void cwd_set_handle(CwdState &state, const char *path,
                    uint64_t ino, uint32_t epoch) noexcept {
    size_t i = 0;
    if (path) {
        while (path[i] != '\0' && i + 1 < sizeof(state.path)) {
            state.path[i] = path[i];
            ++i;
        }
    }
    if (!path || path[0] == '\0') {
        state.path[0] = '/';
        state.path[1] = '\0';
    } else {
        state.path[i] = '\0';
    }
    cwd_pack_handle(state, ino, epoch == 0 ? 1 : epoch);
}


} // namespace cap

// ---------------------------------------------------------------------------
// Issue #789 (INV-RECLAIM-1): user-half empty page-table reclaim on unmap.
// Implemented in this pinned-growth TU (cap.cpp) so the footprint manifest
// per-file ceilings hold; VSpaceMap/carved-cap coupling lives in this
// subsystem.  VMM::reclaim_empty_user_tables is a VMM member declared in vmm.hpp.
// ---------------------------------------------------------------------------
namespace {

/// @brief Preallocated user windows exempt from empty-table reclaim
///        (INV-RECLAIM-1(f); same-pml4/same-base merged to widest range;
///        overflow latches a fail-closed no-reclaim flag).
struct PreallocWin { uint64_t pml4; uint64_t base; uint64_t end; };
constexpr size_t kPreallocWinMax = 32;
PreallocWin g_prealloc_wins[kPreallocWinMax] = {};
size_t g_prealloc_win_count = 0;
bool g_prealloc_win_overflow = false;

bool prealloc_window_hit(uint64_t pml4_phys, uint64_t va) {
    for (size_t i = 0; i < g_prealloc_win_count; ++i) {
        if (g_prealloc_wins[i].pml4 == pml4_phys &&
            va >= g_prealloc_wins[i].base && va < g_prealloc_wins[i].end) {
            return true;
        }
    }
    return false;
}

} // namespace

void VMM::note_prealloc_window(uint64_t pml4_phys, uint64_t base_va,
                               uint64_t end_va) {
    for (size_t i = 0; i < g_prealloc_win_count; ++i) {
        if (g_prealloc_wins[i].pml4 == pml4_phys &&
            g_prealloc_wins[i].base == base_va) {
            if (end_va > g_prealloc_wins[i].end) g_prealloc_wins[i].end = end_va;
            return;
        }
    }
    if (g_prealloc_win_count >= kPreallocWinMax) {
        g_prealloc_win_overflow = true; // fail closed: no reclaim at all
        return;
    }
    g_prealloc_wins[g_prealloc_win_count++] =
        PreallocWin{pml4_phys, base_va, end_va};
}

void VMM::reclaim_empty_user_tables(uint64_t virt_addr, uint64_t pml4_phys) {
    // Guards (a)-(k), stop at first refusal (leak-safe, never panics).
    if (pml4_phys == 0 || pml4_phys == get_kernel_pml4()) return; // (a)
    if (cap::carve_root_is_activated(pml4_phys)) return;         // (k)
    if (g_prealloc_win_overflow ||
        prealloc_window_hit(pml4_phys, virt_addr)) return;       // (f)
    size_t idx[4] = {0, 0, 0, 0};
    vmm_arch_walk_indices(virt_addr, idx);
    if (idx[0] >= arch::PML4_USER_COUNT) return;                 // (b)
    const unsigned levels = vmm_arch_walk_levels();
    if (levels < 2u || levels > 4u) return;
    uint64_t *entry_ptr[4] = {nullptr, nullptr, nullptr, nullptr};
    uint64_t *table_ptr[4] = {nullptr, nullptr, nullptr, nullptr};
    // NOLINTNEXTLINE(performance-no-int-to-ptr)
    table_ptr[0] = reinterpret_cast<uint64_t *>(
        arch::HHDM_OFFSET + (pml4_phys & PAGE_TABLE_ADDR_MASK));
    for (unsigned level = 0; level + 1 < levels; ++level) {      // (c)/(g)
        const uint64_t entry = table_ptr[level][idx[level]];
        if ((entry & PAGE_PRESENT) == 0 || !is_table_entry(entry, level))
            return;
        const uint64_t child = vmm_arch_table_child(entry);
        if (child == 0 || !PMM::is_managed_page(child) ||
            !PMM::is_allocated(child))
            return;
        entry_ptr[level] = &table_ptr[level][idx[level]];
        // NOLINTNEXTLINE(performance-no-int-to-ptr)
        table_ptr[level + 1] =
            reinterpret_cast<uint64_t *>(arch::HHDM_OFFSET + child);
    }
    if (!cross_cpu_user_roots_live()) {
        for (int lvl = static_cast<int>(levels) - 1; lvl >= 1; --lvl) {
            bool empty = true;
            for (size_t i = 0; i < PAGE_TABLE_ENTRIES; ++i) {
                if (table_ptr[lvl][i] != 0) { empty = false; break; }
            }
            if (!empty) return;                                  // (c)
            const uint64_t tp =
                vmm_arch_table_child(*entry_ptr[lvl - 1]);
            if (!PMM::is_managed_page(tp) || !PMM::is_user_page(tp))
                return;                                         // (d)
            if (cap::VSpaceMap::is_linked(tp)) return;           // (e)
            *entry_ptr[lvl - 1] = 0;                             // (h)
            PMM::free_page(tp);
        }
        return;
    }
    // #791 gated branch: collect empty suffix, zero parents, ack, then free.
    uint64_t rec_tp[3] = {0, 0, 0};
    uint64_t *rec_entry[3] = {nullptr, nullptr, nullptr};
    unsigned free_count = 0;
    for (int lvl = static_cast<int>(levels) - 1; lvl >= 1; --lvl) {
        bool only_child = true;
        for (size_t i = 0; i < PAGE_TABLE_ENTRIES; ++i) {
            if (i == idx[lvl]) continue;
            if (table_ptr[lvl][i] != 0) { only_child = false; break; }
        }
        if (!only_child) break;                                  // (c) stop
        const uint64_t tp = vmm_arch_table_child(*entry_ptr[lvl - 1]);
        if (!PMM::is_managed_page(tp) || !PMM::is_user_page(tp))
            return;                                             // (d) abort
        if (cap::VSpaceMap::is_linked(tp)) return;               // (e) abort
        if (free_count >= 3u) return;
        rec_tp[free_count] = tp;
        rec_entry[free_count] = entry_ptr[lvl - 1];
        ++free_count;
    }
    if (free_count == 0) return;
    for (unsigned i = 0; i < free_count; ++i) *rec_entry[i] = 0; // (h)
    (void)tlb_shootdown_acknowledged(0, 0, true);
    for (unsigned i = 0; i < free_count; ++i) PMM::free_page(rec_tp[i]);
}

} // namespace kernel
