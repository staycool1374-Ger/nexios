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

/// @file death_notify.hpp
/// @brief Asynchronous task-death notification registry (issue #105 Part B).
/// Lets a user-space supervisor register a watch on a task so it is woken up
/// when that task dies (normal exit or crash) and can then drain the death
/// record, reclaim leaked capabilities, and restart the failed server.  Mirrors
/// the FrameUserMap/MmioUserMap static-bounded-registry pattern.

#pragma once

#include <types.hpp>
#include <kernel/sync/spinlock.hpp>
#include <constants.hpp>

namespace kernel {
struct TaskControlBlock;
}

namespace kernel::ipc {

/// @brief A single task-death record delivered to a supervisor.
struct DeathRecord {
    uint64_t dead_id = 0;   ///< id of the task that died
    uint64_t dead_gen = 0;  ///< TCB generation at death (recycled-id guard)
    uint64_t exit_code = 0; ///< exit code / signal delivered at death
    uint64_t flags = 0;     ///< DEATH_FLAG_* bitmask
    uint64_t cause = 0;     ///< DeathCause (M1 record identity)
    uint64_t die_tick = 0;  ///< Timer::ticks() at the latch
};

/// @brief Why a task died (M1 record identity, INV-MK-6 completeness).
///        Stored as uint64_t in the TCB (freestanding POD rule); 0 = None.
enum class DeathCause : uint64_t {
    None = 0,
    Exit = 1,     ///< sys_exit / thread exit / clean self-termination
    Fault = 2,    ///< fault kill (SIGSEGV/SIGBUS/SIGILL/SIGFPE/SIGTRAP class)
    Kill = 3,     ///< signal kill / OOM kill / default terminate funnel / deadline-budget KILL arm (#516)
    Watchdog = 4, ///< watchdog-expiry KILL arm (issue #516 producer)
    Admin = 5,    ///< interim supervisor terminate
    Teardown = 6, ///< deferred complete_teardown backstop
};

/// @brief Death record flag: the death was an abnormal termination (a signal /
///        crash) rather than a clean exit.  Encoded from the high bit of the
///        task's exit code (negative exit codes carry the signal value).
constexpr uint64_t DEATH_FLAG_SIGNAL = 1ULL << 0;

/// @brief The wakeup value pulsed into a supervisor's Notify when one of its
///        watched tasks dies.  The authoritative data lives in the registry
///        (drained via SYS_DEATH_RECV); the pulse is a wakeup only, so a single
///        64-bit slot cannot lose a fan-in of multiple deaths.
constexpr uint64_t DEATH_WAKE_PULSE = 0xDEAD0001;

/// @brief Asynchronous task-death notification registry (issue #105 Part B).
/// A static bounded table pairing watched tasks with supervisors.  When a
/// watched task dies, its record is latched in the registry (exactly once)
/// and the supervisor's Notify is pulsed; the supervisor drains via
/// SYS_DEATH_RECV (never blocks).  No dynamic allocation on RT paths.
/// Lock order: scheduler_lock_ -> death notify lock (never held
/// across a scheduler call or a Notify poke — supervisors are collected
/// under the lock and poked outside it).
///
/// Two-phase publication (issue #665, INV-665-1): the latch (ACTIVE→
/// PENDING) is globally visible BEFORE the dying TCB becomes unresolvable
/// via Scheduler::find_task, so id-table absence can never coincide with
/// a pending latch.  Latch runs under scheduler_lock_ (leaf-only, no
/// readiness change); delivery runs after the id-table removal with no
/// registry lock held (may ready tasks).  The fused on_task_death is
/// deleted — there is no single-call path that both latches and delivers.
class DeathNotify {
  public:
    /// @brief A supervisor (id, generation) pair collected for a wake poke.
    struct DeathPoke {
        uint64_t id = 0;
        uint32_t gen = 0;
    };
    /// @brief Bounded poke list derived inside the latch critical section
    ///        (same s_lock_ section as ACTIVE→PENDING, so a repeat publish
    ///        yields an empty list — exactly-once, no allocation).
    struct DeathPokes {
        DeathPoke v[CONFIG_CAP_MAX_DEATH_WATCHES];
        uint32_t n = 0;
    };
    static_assert(sizeof(DeathPokes) <= 640,
                  "DeathPokes must stay a small fixed stack POD (issue #665)");
    /// @brief Registers a death watch.  Authority: the caller may register
    ///        (a) as the supervisor for @p watched_pid, or (b) as the watched
    ///        task designating @p supervisor_pid.  Fails closed when the
    ///        registry is full of live pairs or the pair is invalid.
    ///        Install is idempotent: an ACTIVE slot with the exact live
    ///        4-tuple returns true with no mutation (issue #662).
    ///        When no FREE slot exists, one bounded reclaim pass frees only
    ///        provably dead pairs (three-way staleness; TERMINATED/REAPED
    ///        with matching generation and unreadable sides keep the slot —
    ///        pre-latch exclusion, INV-K4) before a single retry scan.
    ///        Reclaim runs only at zero FREE slots; the count it frees may
    ///        make a pre-reclaim live_count() snapshot stale by construction
    ///        (issue #662 fix2 — observability discontinuity, not a defect).
    /// @param actor         The calling task.
    /// @param watched_pid   Task to watch.
    /// @param supervisor_pid Task to notify on death; 0 = actor.
    /// @return true when the watch was installed (or already live).
    static bool watch(kernel::TaskControlBlock &actor, uint64_t watched_pid,
                      uint64_t supervisor_pid);

    /// @brief Removes every watch the supervisor holds on @p watched_pid
    ///        (ACTIVE or PENDING).
    static void unwatch(kernel::TaskControlBlock &supervisor,
                        uint64_t watched_pid);

    /// @brief Drains the next pending death record for @p supervisor (never
    ///        blocks).
    /// @param[out] out Receives the record on success.
    /// @return 1 when a record was copied, 0 when none is pending.
    static int recv(kernel::TaskControlBlock &supervisor, DeathRecord &out);

    /// @brief Latch the death record for @p dead (phase 1 of 2, issue #665).
    ///        Transitions matching ACTIVE slots to PENDING and fills @p out
    ///        with the supervisor poke list; frees the dead task's own
    ///        supervisor slots.  Emits NO readiness change, no Notify::notify,
    ///        no wake, no reschedule — leaf-only work under s_lock_, callable
    ///        while holding scheduler_lock_.  Sole latch door (INV-K1):
    ///        called only by Scheduler::latch_task_death, which latches the
    ///        death cause first (record never carries DeathCause::None).
    static void latch_death(kernel::TaskControlBlock &dead,
                            DeathPokes &out) noexcept;
    /// @brief Deliver the pokes collected by latch_death (phase 2 of 2).
    ///        Re-resolves each supervisor by id + generation and pulses
    ///        Notify.  Takes no registry lock; may ready tasks, so it must
    ///        run AFTER the id-table removal (INV-593-2) with no scheduler
    ///        lock held.  Wake-only: never latches (repeat delivery with an
    ///        empty list is a no-op).
    static void deliver_death(const DeathPokes &pokes) noexcept;
    /// @brief Whether an ACTIVE watch on (@p watched_id, @p watched_gen)
    ///        currently exists (diagnostics only — the INV-665-1 witness in
    ///        id_table_remove).  Bounded scan under s_lock_; never mutates.
    static bool active_watch_on(uint64_t watched_id,
                                uint32_t watched_gen) noexcept;

    /// @brief Frees every slot whose supervisor is @p supervisor (ACTIVE or
    ///        PENDING).  Called from cleanup() so a dying supervisor cannot
    ///        leave stale watches behind.
    static void drain_task(kernel::TaskControlBlock &supervisor);

    /// @brief Clears the whole registry (test isolation snapshot restore).
    static void snapshot_reset();

    /// @brief Number of live (ACTIVE + PENDING) slots (test accessor).
    ///        Observability only: the value may decrease when a later
    ///        watch() reclaims foreign stale slots (issue #662 fix2).
    static size_t live_count();

    /// @brief Whether @p supervisor currently holds a watch on @p watched_pid
    ///        (test accessor).
    static bool is_watching(kernel::TaskControlBlock &supervisor,
                            uint64_t watched_pid);

  private:
    static constexpr size_t kMaxWatches = CONFIG_CAP_MAX_DEATH_WATCHES;
    enum class SlotState : uint8_t { FREE = 0, ACTIVE, PENDING };
    // Issue #662: three-way staleness for the reclaim pass. STALE =
    // provably dead (null resolve or recycled generation); LIVE = magic
    // valid, generation matches, state outside {TERMINATED, REAPED};
    // AMBIGUOUS = unreadable or TERMINATED/REAPED-with-matching-generation
    // (latch may be in flight — keeps the slot, INV-K4).
    enum class SideClass : uint8_t { Stale, Live, Ambiguous };
    struct Slot {
        SlotState state = SlotState::FREE;
        uint64_t watched_id = 0;     ///< watched task id
        uint32_t watched_gen = 0;    ///< TCB generation at watch time
        uint64_t supervisor_id = 0;  ///< supervisor task id
        uint32_t supervisor_gen = 0; ///< TCB generation at watch time
        DeathRecord record = {};     ///< latched record (PENDING only)
    };
    static SideClass classify_side(const TaskControlBlock *t,
                                   uint32_t slot_gen) noexcept;
    static bool slot_reclaimable(const Slot &sl);
    static Slot s_slots_[kMaxWatches];
    static sync::SpinLock s_lock_;
};

} // namespace kernel::ipc