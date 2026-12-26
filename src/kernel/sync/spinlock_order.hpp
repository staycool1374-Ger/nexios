#pragma once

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

/// @file spinlock_order.hpp
/// @brief Lock-rank table + global owner-keyed held-lock bookkeeping (M2).
/// Lightweight on purpose: includable from spinlock.hpp with no scheduler
/// or task dependency (owner resolution lives in spinlock_order.cpp).

#include <types.hpp>
#include <kernel/nexios_config.h>

namespace kernel {
namespace sync {

/// @brief Lock rank, outer → inner.  Unranked locks are invisible to the
///        order check (documented per site; M8 re-audits the set).
enum class LockRank : uint8_t {
    Unranked = 0,
    Sched = 1, // scheduler_lock_ (outermost)
    Queue = 2, // MessageQueue / sync::Queue (endpoint/queue lock)
    Leaf = 3,  // DeathNotify::s_lock_, g_iopb_lock, ... (innermost)
};

// #476 S0 contract: the PD/SDF role-state lock (g_pd_state_lock, introduced
// in S1) uses LockRank::Leaf.  Its critical section is bounded field/table
// publication only: never PMM/cap allocation, IPC, find_task, or reschedule.
// Lock order remains Sched -> Queue -> Leaf; never take Sched/Queue while
// holding Leaf.

/// @brief Always-on global owner-keyed held-lock table (both builds).
///        Release SpinLock note paths bump/drop owner counts defined in
///        spinlock_order.cpp; balanced pairs only (unpaired release no-op).
///        spinlock_held_depth_own() is the global diagnostic held total.
///        spinlock_held_by_current_count() is the owner-matched predicate.
uint64_t spinlock_held_depth_own() noexcept;
void spinlock_held_bump() noexcept;
void spinlock_held_drop() noexcept;

#if defined(CONFIG_DEBUG)

/// @brief One held-lock record (own CPU slot only; ISR-serialized).
///        site/cpu/take_if (#545 wedge hunt): identify the take that must
///        release the lock without GDB.  String literals only (no alloc).
///        #716: every read/write of the stack is local-CPU interrupt-atomic
///        (a short save/cli/restore scope in the TU); take_if records the
///        caller's IF sampled before that mask, not the masked window.
struct HeldLock {
    const void *addr = nullptr;
    uint64_t owner_id = 0;
    uint8_t rank = 0;
    const char *site = nullptr;
    uint8_t cpu = 0;
    uint8_t take_if = 0;
};

inline constexpr size_t kMaxHeldLocks = 8;

/// @brief Record a successful take (push).  Report-only order check:
///        taking rank R while a higher-or-equal rank is held logs once
///        per (outer, inner) pair; never panics, never blocks.
///        #716: the push is local-CPU interrupt-atomic (maskable IRQs
///        masked for the update, exact entry IF restored).
void spinlock_note_acquire(const void *addr, uint8_t rank) noexcept;

/// @brief Record a release (pop by address from the top).  An unpaired
///        release (e.g. init-time unlock of a never-locked lock) is a
///        silent no-op plus a one-shot DEBUG note — it must not corrupt
///        the stack or the always-on depth counter.
///        #716: local-CPU interrupt-atomic like the push; the one-shot
///        note is emitted after the masked scope.
void spinlock_note_release(const void *addr) noexcept;

/// @brief INV-C1 entry check for reschedule()/BLOCKED transitions:
///        true iff the calling context holds no spinlock (owner-id
///        matched, not per-CPU counted — a preempted holder on the same
///        CPU is legal and must not fire).
bool spinlock_contract_check_clean(const char *where) noexcept;

/// @brief Test-only reset (quiescent boundary: single-CPU isolation or
///        other CPUs stopped/idle; never concurrent with lock ops).  Both
///        builds clear global owner table + overflow/unpaired counters;
///        DEBUG also clears stacks, lock-last, violations.
void spinlock_order_reset_for_test() noexcept;

/// @brief Held-lock census for INV-L1 / INV-C1 predicates + diagnostics.
uint64_t spinlock_held_by_current_count() noexcept;

/// @brief Find a live order-stack entry by lock address (diagnostic only).
///        Returns true with the recorded owner task id and rank when a
///        matching take has no paired release — i.e. the holder that must
///        release it.  Used by the park watchdog path to name an abandoned
///        holder without GDB.  False when no entry matches (balanced or
///        never-taken): the caller must not infer abandonment from false.
bool spinlock_find_holder(const void *addr, uint64_t *owner_out,
                          uint64_t *rank_out) noexcept;

/// @brief Label the live order-stack entry for @p addr (diagnostic only).
///        Called by ParkLockGuard right after a successful take: all takes
///        share the guard's PC as holder, so the PC cannot name the critical
///        section — this per-take label can.  No depth change, no release
///        interaction; a preemption between push and annotate leaves a null
///        site (prints as unknown, still convictable via cpu/take_if).
void spinlock_annotate_site(const void *addr, const char *site) noexcept;

/// @brief Snapshot the own-CPU held-lock stack (diagnostic only, const
///        read: never mutates, never allocates).  Writes up to @p max
///        entries into the parallel @p *_out arrays (any may be null to
///        skip) and returns the number written.  Callers may hold IF=0 (park
///        exhaustion path) or IF=1: the read takes its own short
///        save/cli/restore scope (#716), so the snapshot is stable either
///        way and the caller's IF is restored before the out-arrays are
///        published.
uint64_t spinlock_dump_held(uint64_t *addr_out, const char **site_out,
                            uint64_t *owner_out, uint8_t *rank_out,
                            uint8_t *cpu_out, uint8_t *take_if_out,
                            size_t max) noexcept;

/// @brief Copy the last take and the last release recorded for @p addr.
///        take_*_out describe the most recent take (take_ord==0 = none
///        recorded); rel_*_out the most recent release.  If take_ord >
///        rel_ord, a take is outstanding with no later release — the lock
///        is held by take_owner and nobody unlocked it since.  Addr-tagged:
///        foreign-slot records can never match.  Any out-pointer may be
///        null.  Returns true when any slot holds this address at all.
///        evictor_out (may be null) receives the hashed slot's current
///        occupant, or 0 when empty or still this address — distinguishes
///        "evicted by a colliding lock" from "never taken".
bool spinlock_lock_last(const void *addr, uint64_t *take_ord_out,
                        uint64_t *take_owner_out, uint8_t *take_rank_out,
                        uint8_t *take_cpu_out, uint8_t *take_if_out,
                        uint64_t *take_tick_out,
                        uint64_t *rel_ord_out, uint64_t *rel_owner_out,
                        uint8_t *rel_rank_out, uint8_t *rel_cpu_out,
                        uint8_t *rel_if_out, uint64_t *rel_tick_out,
                        uint64_t *evictor_out) noexcept;

/// @brief Diagnostics accessors (per (outer,inner) pair, overflow,
///        unpaired-release, park/switch counters live in park_lock).
uint64_t spinlock_violation_count(uint8_t outer_rank,
                                  uint8_t inner_rank) noexcept;
uint64_t spinlock_overflow_count() noexcept;
uint64_t spinlock_unpaired_release_count() noexcept;

#else // !CONFIG_DEBUG

inline void spinlock_note_acquire(const void *addr,
                                  uint8_t rank) noexcept {
    (void)addr;
    (void)rank;
    spinlock_held_bump();
}

inline void spinlock_note_release(const void *addr) noexcept {
    (void)addr;
    spinlock_held_drop();
}

/// @brief Held-lock census (owner-matched global table, both builds;
///        nonzero on owner-table overflow — fail-closed; issue #778 r6).
uint64_t spinlock_held_by_current_count() noexcept;

inline bool spinlock_contract_check_clean(const char *where) noexcept {
    (void)where;
    return spinlock_held_by_current_count() == 0;
}

void spinlock_order_reset_for_test() noexcept;
inline bool spinlock_find_holder(const void *addr, uint64_t *owner_out,
                                 uint64_t *rank_out) noexcept {
    (void)addr;
    if (owner_out)
        *owner_out = 0;
    if (rank_out)
        *rank_out = 0;
    return false;
}
inline void spinlock_annotate_site(const void *addr,
                                   const char *site) noexcept {
    (void)addr;
    (void)site;
}
inline uint64_t spinlock_dump_held(uint64_t *addr_out, const char **site_out,
                                   uint64_t *owner_out, uint8_t *rank_out,
                                   uint8_t *cpu_out, uint8_t *take_if_out,
                                   size_t max) noexcept {
    (void)addr_out;
    (void)site_out;
    (void)owner_out;
    (void)rank_out;
    (void)cpu_out;
    (void)take_if_out;
    (void)max;
    return 0;
}
inline bool spinlock_lock_last(const void *addr, uint64_t *take_ord_out,
                                 uint64_t *take_owner_out,
                                 uint8_t *take_rank_out,
                                 uint8_t *take_cpu_out,
                                 uint8_t *take_if_out,
                                 uint64_t *take_tick_out,
                                 uint64_t *rel_ord_out,
                                 uint64_t *rel_owner_out,
                                 uint8_t *rel_rank_out,
                                 uint8_t *rel_cpu_out,
                                 uint8_t *rel_if_out,
                                 uint64_t *rel_tick_out,
                                 uint64_t *evictor_out) noexcept {
    (void)addr;
    (void)take_ord_out;
    (void)take_owner_out;
    (void)take_rank_out;
    (void)take_cpu_out;
    (void)take_if_out;
    (void)take_tick_out;
    (void)rel_ord_out;
    (void)rel_owner_out;
    (void)rel_rank_out;
    (void)rel_cpu_out;
    (void)rel_if_out;
    (void)rel_tick_out;
    (void)evictor_out;
    return false;
}
inline uint64_t spinlock_violation_count(uint8_t outer_rank,
                                         uint8_t inner_rank) noexcept {
    (void)outer_rank;
    (void)inner_rank;
    return 0;
}
uint64_t spinlock_overflow_count() noexcept;
uint64_t spinlock_unpaired_release_count() noexcept;

#endif // CONFIG_DEBUG

} // namespace sync
} // namespace kernel
