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

/// @file death_notify.cpp
/// @brief DeathNotify implementation (issue #105 Part B).  Mirrors the
/// FrameUserMap/MmioUserMap discipline: claim/mutate under the registry lock,
/// poke supervisors OUTSIDE it (a Notify poke can reach the scheduler, and the
/// documented order is scheduler_lock_ -> registry locks).  A slot's lifetime
/// is ACTIVE (watch installed) -> PENDING (watched task died, record latched)
/// -> FREE (supervisor consumed it via recv, or drain freed it).

#include <kernel/ipc/death_notify.hpp>
#include <kernel/arch/timer.hpp>
#include <kernel/task/scheduler.hpp>
#include <kernel/task/task.hpp>
#include <kernel/sync/spinlock_guard.hpp>
#include <kernel/sync/irq_spinlock_guard.hpp> // #718 holder-side IRQ safety
#include <kernel/test/resource_tracker.hpp>

namespace kernel::ipc {

DeathNotify::Slot DeathNotify::s_slots_[DeathNotify::kMaxWatches];
sync::SpinLock DeathNotify::s_lock_{sync::LockRank::Leaf};

namespace {

/// @brief Whether @p t is live enough to be watched or to supervise.
///        Lock-free by design: find_task() does an atomic id_table read and
///        the caller re-validates under s_lock_ before installing a slot, so
///        the residual register/death race is recovered by unwatch/drain and
///        documented in docs/specs/death-notify.md.
inline bool task_live(const TaskControlBlock *t) {
    if (!t)
        return false;
    return t->magic == TaskControlBlock::TCB_MAGIC &&
           t->state != TaskState::TERMINATED && t->state != TaskState::REAPED;
}

} // namespace

// Issue #662: three-way staleness classification for the reclaim pass
// (see death_notify.hpp for the Stale/Live/Ambiguous contract).
// Issue #665: the Ambiguous keep is the SECOND line of defence — the
// primary is INV-665-1 (latch precedes id-table removal, so a latch-pending
// pair can never resolve null while ACTIVE).
DeathNotify::SideClass DeathNotify::classify_side(
    const TaskControlBlock *t, uint32_t slot_gen) noexcept {
    if (t == nullptr)
        return SideClass::Stale;
    if (t->magic != TaskControlBlock::TCB_MAGIC)
        return SideClass::Ambiguous;
    if (t->generation != slot_gen)
        return SideClass::Stale;
    if (t->state == TaskState::TERMINATED || t->state == TaskState::REAPED)
        return SideClass::Ambiguous;
    return SideClass::Live;
}

// Issue #662: a slot is reclaimable only when no live party can still use
// it. Ground (a): the supervisor side is provably gone (null or recycled
// generation — the record has no consumer). Ground (b): an ACTIVE slot
// whose supervisor is Live and whose watched side is provably gone.
// PENDING with a live supervisor is never reclaimable (deliverable
// record); any Ambiguous side keeps the slot (conservative default).
bool DeathNotify::slot_reclaimable(const DeathNotify::Slot &sl) {
    if (sl.state == DeathNotify::SlotState::FREE)
        return false;
    const TaskControlBlock *sup =
        Scheduler::find_task(sl.supervisor_id);
    const SideClass sup_class = classify_side(sup, sl.supervisor_gen);
    if (sup_class == SideClass::Stale)
        return true; // ground (a)
    if (sl.state != DeathNotify::SlotState::ACTIVE)
        return false;
    if (sup_class != SideClass::Live)
        return false;
    const TaskControlBlock *watched =
        Scheduler::find_task(sl.watched_id);
    return classify_side(watched, sl.watched_gen) == SideClass::Stale;
}

bool DeathNotify::watch(kernel::TaskControlBlock &actor, uint64_t watched_pid,
                        uint64_t supervisor_pid) {
    // Authority gate: the actor must be either the watched task or the
    // supervisor it designates.  A third party can never install a watch (a
    // spurious wakeup pulse on a victim supervisor is still denied).
    const uint64_t sup = supervisor_pid != 0 ? supervisor_pid : actor.id;
    if (!(actor.id == watched_pid || actor.id == sup))
        return false;
    if (sup == watched_pid)
        return false; // self-watch is meaningless

    // Resolve both tasks lock-free first (cheap reject), then re-validate
    // under s_lock_ at install time.
    TaskControlBlock *watched = Scheduler::find_task(watched_pid);
    TaskControlBlock *supervisor = Scheduler::find_task(sup);
    if (!task_live(watched) || !task_live(supervisor))
        return false;

    sync::IrqSpinLockGuard guard(s_lock_);
    // Re-validate under the lock: the tasks may have died between the
    // lock-free resolution and the slot claim (find_task is lock-free).
    // Both resolutions use the lock-time generations below (never the
    // pre-lock cheap-reject snapshot) — INV-K7.
    watched = Scheduler::find_task(watched_pid);
    supervisor = Scheduler::find_task(sup);
    if (!task_live(watched) || !task_live(supervisor))
        return false;
    const uint32_t watched_gen = watched->generation;
    const uint32_t supervisor_gen = supervisor->generation;
    // Issue #662: idempotent install — an ACTIVE slot with the exact
    // lock-time 4-tuple is the same live supervision; return true with no
    // mutation, no record touch and no track_death_watch_add().
    for (size_t i = 0; i < kMaxWatches; ++i) {
        const auto &sl = s_slots_[i];
        if (sl.state == SlotState::ACTIVE &&
            sl.watched_id == watched_pid && sl.watched_gen == watched_gen &&
            sl.supervisor_id == sup && sl.supervisor_gen == supervisor_gen)
            return true;
    }
    for (size_t i = 0; i < kMaxWatches; ++i) {
        if (s_slots_[i].state == SlotState::FREE) {
            s_slots_[i].state = SlotState::ACTIVE;
            s_slots_[i].watched_id = watched_pid;
            s_slots_[i].watched_gen = watched_gen;
            s_slots_[i].supervisor_id = sup;
            s_slots_[i].supervisor_gen = supervisor_gen;
            s_slots_[i].record = {};
            kernel::test::ResourceTracker::instance().track_death_watch_add();
            return true;
        }
    }
    // No FREE slot: one bounded reclaim pass (each verdict is lock-time —
    // slot_reclaimable re-resolves both ids under this held s_lock_), then
    // a single retry FREE scan reusing the lock-time pointers/generations
    // (still inside the same section). Ambiguity keeps the slot.
    for (size_t i = 0; i < kMaxWatches; ++i) {
        if (slot_reclaimable(s_slots_[i])) {
            s_slots_[i].state = SlotState::FREE;
            s_slots_[i].watched_id = 0;
            s_slots_[i].watched_gen = 0;
            s_slots_[i].supervisor_id = 0;
            s_slots_[i].supervisor_gen = 0;
            s_slots_[i].record = {};
            kernel::test::ResourceTracker::instance().
                track_death_watch_remove();
        }
    }
    for (size_t i = 0; i < kMaxWatches; ++i) {
        if (s_slots_[i].state == SlotState::FREE) {
            s_slots_[i].state = SlotState::ACTIVE;
            s_slots_[i].watched_id = watched_pid;
            s_slots_[i].watched_gen = watched_gen;
            s_slots_[i].supervisor_id = sup;
            s_slots_[i].supervisor_gen = supervisor_gen;
            s_slots_[i].record = {};
            kernel::test::ResourceTracker::instance().track_death_watch_add();
            return true;
        }
    }
    return false; // registry full of live pairs — fail closed
}

void DeathNotify::unwatch(kernel::TaskControlBlock &supervisor,
                          uint64_t watched_pid) {
    sync::IrqSpinLockGuard guard(s_lock_);
    for (size_t i = 0; i < kMaxWatches; ++i) {
        auto &sl = s_slots_[i];
        if (sl.state != SlotState::FREE &&
            sl.supervisor_id == supervisor.id &&
            sl.supervisor_gen == supervisor.generation &&
            sl.watched_id == watched_pid) {
            sl.state = SlotState::FREE;
            kernel::test::ResourceTracker::instance().
                track_death_watch_remove();
        }
    }
}

int DeathNotify::recv(kernel::TaskControlBlock &supervisor, DeathRecord &out) {
    sync::IrqSpinLockGuard guard(s_lock_);
    for (size_t i = 0; i < kMaxWatches; ++i) {
        auto &sl = s_slots_[i];
        if (sl.state == SlotState::PENDING &&
            sl.supervisor_id == supervisor.id &&
            sl.supervisor_gen == supervisor.generation) {
            out = sl.record;
            sl.state = SlotState::FREE;
            kernel::test::ResourceTracker::instance().
                track_death_watch_remove();
            return 1;
        }
    }
    return 0; // none pending — never blocks
}

void DeathNotify::latch_death(kernel::TaskControlBlock &dead,
                              DeathPokes &out) noexcept {
    // Collect the supervisor (id, generation) pairs to poke OUTSIDE the lock.
    // Bounded by kMaxWatches (one slot per watch; a task can be watched by
    // many).  The generation is captured alongside the id so the deliver-time
    // re-resolution revalidates BOTH — a recycled TCB with the same id but a
    // fresh generation is never poked (docs/specs/death-notify.md invariant #4).
    // Issue #665: this is phase 1 of 2 — latch only.  No poke, no readiness
    // change, no reschedule; safe under scheduler_lock_ (leaf-only work).
    out.n = 0;
    {
        sync::IrqSpinLockGuard guard(s_lock_);
        for (size_t i = 0; i < kMaxWatches; ++i) {
            auto &sl = s_slots_[i];
            if (sl.state != SlotState::ACTIVE)
                continue;
            if (sl.watched_id == dead.id && sl.watched_gen == dead.generation) {
                sl.state = SlotState::PENDING;
                sl.record.dead_id = dead.id;
                sl.record.dead_gen = dead.generation;
                sl.record.exit_code = dead.exit_code;
                sl.record.flags =
                    (dead.exit_code & (1ULL << 63)) ? DEATH_FLAG_SIGNAL : 0;
                sl.record.cause = dead.death_cause;
                sl.record.die_tick = arch::Timer::ticks();
                if (sl.supervisor_id != dead.id) {
                    out.v[out.n].id = sl.supervisor_id;
                    out.v[out.n].gen = sl.supervisor_gen;
                    ++out.n;
                }
            }
        }
    }
    // Free the dead task's own slots (incl. any ACTIVE self-watch it held as a
    // supervisor for others) before its Notify is destroyed in cleanup().
    drain_task(dead);
}

void DeathNotify::deliver_death(const DeathPokes &pokes) noexcept {
    // Poke each supervisor outside the lock.  Re-resolve by id + generation
    // and go through Notify::notify(), which guards TERMINATED/REAPED plus the
    // captured generation — a poke to a just-died supervisor is a safe no-op.
    // Issue #665: phase 2 of 2 — wake-only, never latches.  Must run AFTER
    // the id-table removal (INV-593-2) with no scheduler lock held.
    for (uint32_t i = 0; i < pokes.n; ++i) {
        TaskControlBlock *sup = Scheduler::find_task(pokes.v[i].id);
        if (!task_live(sup) || sup->generation != pokes.v[i].gen)
            continue;
        sup->notify.notify(static_cast<uint64_t>(DEATH_WAKE_PULSE));
    }
}

bool DeathNotify::active_watch_on(uint64_t watched_id,
                                   uint32_t watched_gen) noexcept {
    // Diagnostics only (INV-665-1 witness): bounded ACTIVE scan, no mutation.
    sync::IrqSpinLockGuard guard(s_lock_);
    for (size_t i = 0; i < kMaxWatches; ++i) {
        const auto &sl = s_slots_[i];
        if (sl.state == SlotState::ACTIVE &&
            sl.watched_id == watched_id && sl.watched_gen == watched_gen)
            return true;
    }
    return false;
}

void DeathNotify::drain_task(kernel::TaskControlBlock &supervisor) {
    sync::IrqSpinLockGuard guard(s_lock_);
    for (size_t i = 0; i < kMaxWatches; ++i) {
        auto &sl = s_slots_[i];
        if (sl.state != SlotState::FREE &&
            sl.supervisor_id == supervisor.id &&
            sl.supervisor_gen == supervisor.generation) {
            sl.state = SlotState::FREE;
            kernel::test::ResourceTracker::instance().
                track_death_watch_remove();
        }
    }
}

void DeathNotify::snapshot_reset() {
    sync::IrqSpinLockGuard guard(s_lock_);
    for (size_t i = 0; i < kMaxWatches; ++i) {
        s_slots_[i].state = SlotState::FREE;
        s_slots_[i].watched_id = 0;
        s_slots_[i].watched_gen = 0;
        s_slots_[i].supervisor_id = 0;
        s_slots_[i].supervisor_gen = 0;
        s_slots_[i].record = {};
    }
    // The registry holds no owned resources (no cap pins), so no per-slot
    // release is needed — the counter is reset to the pristine 0.
    kernel::test::ResourceTracker::instance().track_death_watch_reset();
}

size_t DeathNotify::live_count() {
    sync::IrqSpinLockGuard guard(s_lock_);
    size_t n = 0;
    for (size_t i = 0; i < kMaxWatches; ++i)
        if (s_slots_[i].state != SlotState::FREE)
            ++n;
    return n;
}

bool DeathNotify::is_watching(kernel::TaskControlBlock &supervisor,
                              uint64_t watched_pid) {
    sync::IrqSpinLockGuard guard(s_lock_);
    for (size_t i = 0; i < kMaxWatches; ++i) {
        auto &sl = s_slots_[i];
        if (sl.state != SlotState::FREE &&
            sl.supervisor_id == supervisor.id &&
            sl.supervisor_gen == supervisor.generation &&
            sl.watched_id == watched_pid)
            return true;
    }
    return false;
}

} // namespace kernel::ipc