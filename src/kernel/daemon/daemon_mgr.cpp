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

/// @file daemon_mgr.cpp
/// @brief Daemon lifecycle manager implementation.

#include <kernel/daemon/daemon_mgr.hpp>
#include <kernel/daemon/supervisor.hpp>
#include <kernel/ramdisk/ramdiskd.hpp>
#include <kernel/task/scheduler.hpp>
#include <kernel/task/task.hpp>
#include <kernel/elf/elf.hpp>
#include <initrd/initrd.hpp>
#include <kernel/log/dmesg.hpp>
#include <logger.hpp>
#include <string.hpp>

extern "C" void debug_write(const char *s);
extern "C" void debug_write_hex(uint64_t value);

namespace kernel {
namespace daemon {

/// Registered daemon entries.
static DaemonEntry entries_[MAX_DAEMONS] = {};

/// @brief True when @p pid names a live task (M1/F6 #516 self-heal:
///        distinguishes a live daemon from a stale PID cell without
///        trusting the id alone — a recycled TCB id must not suppress
///        a restart).  Lock-free id-table read; no scheduler lock.
static bool daemon_task_live(uint64_t pid) {
    if (pid == 0) {
        return false;
    }
    auto *task = Scheduler::find_task(pid);
    if (task == nullptr || task->magic != TaskControlBlock::TCB_MAGIC) {
        return false;
    }
    return task->state != TaskState::TERMINATED &&
           task->state != TaskState::REAPED;
}
/// Number of registered daemons.
static uint64_t num_daemons_ = 0;
/// @brief Per-entry restart claim bits (issue #191, INV-S2, F-S1-3):
/// restart_index has two callers (tick poll, supervisor task) that
/// interleave when the tick preempts the supervisor between the
/// live-check and the pid update. The claim makes the second entrant
/// answer NOT_STALE (the next pass retries) instead of double-spawning.
/// ISR-safe atomics, no lock — the tick path is preemption context. One
/// word covers MAX_DAEMONS (checked).
/// #719: a claim is an in-flight RAII token owned by a call frame, so it
/// is cleared on snapshot rewind (restore_state): the holder's frame is
/// discarded and its release can never run. capture_state does NOT clear
/// it - capture does not discard execution.
static uint64_t g_restart_busy_mask = 0;
static_assert(MAX_DAEMONS <= 64, "restart claim mask is one word");

/// @brief Consecutive-failure budget (#573 F21 close-out): per-entry
/// streak of failed restart attempts plus a terminal latch. A systematic
/// denial (frozen PMM denies every elf::load) never consumes
/// restart_count, so without this the tick tail logs DAEMON spam on every
/// cadence forever and splits TEST SUMMARY. The streak counts consecutive
/// failures only (any OK clears it); reaching MAX_RESTART_COUNT latches
/// the entry: one terminal row, then silence. All accesses are relaxed
/// __atomic_* (INV-573-2b: claim-serialised inside restart_index, atomic
/// stores on the quiesced/test paths, atomic loads in the supervisor).
/// No new lock, no allocation, no logging on the latched path.
static uint64_t g_restart_fail_streak[MAX_DAEMONS] = {};
static uint64_t g_restart_suppressed_mask = 0ULL;
#if CONFIG_DAEMON_CRASH_RESTART
/// Per-entry death-to-restart latch (issue #515 R3): set by notify_death,
/// cleared by admin terminate() / restart-OK / reset / snapshot rewind.
/// One word like the suppressed mask (MAX_DAEMONS <= 64 asserted below);
/// ISR-safe atomics (relaxed, same discipline as the streak/mask words),
/// no lock, no allocation.
static uint64_t g_restart_wanted_mask = 0ULL;
#endif

/// @brief Record one failed restart attempt for @p index with the
/// outcome that refused it. Emits the single terminal row (Logger::error
/// + DAEMON+7, already catalogued "give-up") exactly once, on the
/// attempt that reaches the budget.
static void note_restart_failure(uint64_t index, uint64_t outcome) noexcept {
    const uint64_t streak = __atomic_add_fetch(
        &g_restart_fail_streak[index], 1ULL, __ATOMIC_RELAXED);
    if (streak < MAX_RESTART_COUNT) {
        return;
    }
    const uint64_t bit = 1ULL << index;
    if ((__atomic_fetch_or(&g_restart_suppressed_mask, bit,
                           __ATOMIC_RELAXED) &
         bit) != 0) {
        return;
    }
    Logger::error("daemon_mgr: '%s' restart budget exhausted "
                  "(%lu consecutive failures, last outcome=%lu)",
                  entries_[index].name, streak, outcome);
    log::dmesg_push_sev(log::ErrorSubsystem::DAEMON,
                        log::kDmesgBase_DAEMON + 7, log::LogSeverity::ERROR,
                        entries_[index].name, streak);
}

/// @brief Clear the failure budget for @p index (genuine recovery,
/// explicit reset, or test-isolation rewind).
static void clear_restart_failure(uint64_t index) noexcept {
    __atomic_store_n(&g_restart_fail_streak[index], 0ULL,
                     __ATOMIC_RELAXED);
    __atomic_fetch_and(&g_restart_suppressed_mask, ~(1ULL << index),
                       __ATOMIC_RELAXED);
}

/// @brief RAII release for one restart claim (covers every exit path).
struct RestartClaim {
    uint64_t bit = 0;
    bool armed = false;
    ~RestartClaim() {
        if (armed) {
            __atomic_fetch_and(&g_restart_busy_mask, ~bit,
                               __ATOMIC_RELEASE);
        }
    }
};

/// Suppress [DAEMON] died serial output (e.g. during reboot_from_table
/// teardown).
static bool suppress_death_msg_ = false;

/// @brief Lock-free deferred restart request flag (issue #476 S1): the
/// timer-ISR tick tail only sets this bit + safe-Notify-pokes the init/
/// service task; the task-context drain runs restart_stale_daemons().
static uint8_t g_deferred_restart = 0;
/// @brief Safe Notify pulse used to wake the init/service reaper task.
inline constexpr uint64_t kDeferredRestartNotify = 0x4452; ///< "DR"

/// @brief Initialize the daemon manager — clear all entries and reset count.
void init() {
    for (uint64_t i = 0; i < MAX_DAEMONS; ++i) {
        entries_[i].name = nullptr;
        entries_[i].pid = 0;
    }
    num_daemons_ = 0;
    __atomic_store_n(&g_deferred_restart, 0, __ATOMIC_RELEASE);
}

bool register_daemon(const char *name, const char *initrd_path,
                     void (*set_pid)(uint64_t), uint64_t (*get_pid)()) {
    if (num_daemons_ >= MAX_DAEMONS)
        return false;

    entries_[num_daemons_].name = name;
    entries_[num_daemons_].initrd_path = initrd_path;
    entries_[num_daemons_].pid = get_pid ? get_pid() : 0;
    entries_[num_daemons_].restart_count = 0;
    entries_[num_daemons_].set_pid_fn = set_pid;
    entries_[num_daemons_].get_pid_fn = get_pid;
    entries_[num_daemons_].ss_budget = 0;
    entries_[num_daemons_].on_restart_fn = nullptr;
    entries_[num_daemons_].sdf_role = 0xFF;
    entries_[num_daemons_].priority = 0;
    ++num_daemons_;

    Logger::info("daemon_mgr: registered '%s' at path '%s' (PID=%d)", name,
                 initrd_path, entries_[num_daemons_ - 1].pid);
    return true;
}

bool register_daemon_ex(const char *name, const char *initrd_path,
                        void (*set_pid)(uint64_t), uint64_t (*get_pid)(),
                        uint64_t ss_budget, void (*on_restart)(uint64_t),
                        uint64_t sdf_role, uint64_t priority) {
    if (!register_daemon(name, initrd_path, set_pid, get_pid)) {
        return false;
    }
    entries_[num_daemons_ - 1].ss_budget = ss_budget;
    entries_[num_daemons_ - 1].on_restart_fn = on_restart;
    entries_[num_daemons_ - 1].sdf_role = sdf_role;
    entries_[num_daemons_ - 1].priority = priority;
    return true;
}

/// @brief Kill and re-register all daemons — resets state and clears count.
void reset_clear_daemons() {
    for (uint64_t i = 0; i < num_daemons_; ++i) {
        entries_[i].restart_count = 0;
        entries_[i].pid = 0;
        // #573 F21 close-out: the consecutive-failure budget is per-entry
        // restart policy state like restart_count — reboot re-registers
        // fresh entries at the same indices, so a stale latch would
        // silently suppress them (the latched LIMIT path is log-free).
        clear_restart_failure(i);
#if CONFIG_DAEMON_CRASH_RESTART
        // I7: a reboot must not resurrect a restart request.
        __atomic_fetch_and(&g_restart_wanted_mask, ~(1ULL << i),
                           __ATOMIC_RELAXED);
#endif
        if (entries_[i].set_pid_fn) {
            entries_[i].set_pid_fn(0);
        }
    }
    num_daemons_ = 0;
    __atomic_store_n(&g_deferred_restart, 0, __ATOMIC_RELEASE);
#if defined(CONFIG_DEBUG)
    Logger::info("daemon_mgr: all daemon states reset");
#endif
}

/// @brief Notify the manager that a daemon has exited.
/// @param pid  PID of the daemon that died.
void set_suppress_death_msg(bool v) {
    suppress_death_msg_ = v;
}

void notify_death(uint64_t pid, bool log_only) {
#if CONFIG_DAEMON_CRASH_RESTART
    // A zero pid is not a valid entry key: the loop below would
    // wildcard-match the first never-started entry and (with the latch on)
    // arm an innocent restart request — plus the spurious 'died (PID=0x0)'
    // row terminate() provokes after its funnel already cleared the cell.
    if (pid == 0) {
        return;
    }
#endif
    for (uint64_t i = 0; i < num_daemons_; ++i) {
        if (entries_[i].pid == pid) {
            if (!suppress_death_msg_) {
                debug_write("[DAEMON] '");
                debug_write(entries_[i].name);
                debug_write("' died (PID=");
                debug_write_hex(pid);
                debug_write("), restart_count=");
                debug_write_hex(entries_[i].restart_count);
                debug_write("\n");
            }
            if (!log_only) {
                log::dmesg_push_sev(log::ErrorSubsystem::DAEMON,
                                    log::kDmesgBase_DAEMON + 1,
                                    log::LogSeverity::ERROR,
                                    entries_[i].name, pid);
            }

            // Reset PID via the module's setter so all IPC
            // callers immediately fail
            if (entries_[i].set_pid_fn) {
                entries_[i].set_pid_fn(0);
            }
            entries_[i].pid = 0;
#if CONFIG_DAEMON_CRASH_RESTART
            // Arm exactly one restart attempt for this entry (issue #515
            // R3). Admin terminate() clears it below, so an explicit stop
            // never restarts (#564 precedent).
            __atomic_fetch_or(&g_restart_wanted_mask, 1ULL << i,
                              __ATOMIC_RELAXED);
#endif
            return;
        }
    }
}

/// @brief Snapshot all daemon entries for test isolation.
/// @param[out] out_entries  Array to copy entries into (must hold MAX_DAEMONS).
/// @param[out] num_out      Set to the current daemon count.
void capture_state(DaemonEntry *out_entries, uint64_t &num_out) {
    for (uint64_t i = 0; i < MAX_DAEMONS; ++i) {
        out_entries[i] = entries_[i];
    }
    num_out = num_daemons_;
    // The failure budget is per-test-isolation policy state like
    // entries_ (quiesced snapshot context): rewind it both directions.
    for (uint64_t i = 0; i < MAX_DAEMONS; ++i) {
        __atomic_store_n(&g_restart_fail_streak[i], 0ULL,
                         __ATOMIC_RELAXED);
    }
    __atomic_store_n(&g_restart_suppressed_mask, 0ULL, __ATOMIC_RELAXED);
#if CONFIG_DAEMON_CRASH_RESTART
    // I7 snapshot symmetry: a round-trip must never resurrect a request.
    __atomic_store_n(&g_restart_wanted_mask, 0ULL, __ATOMIC_RELAXED);
#endif
}

/// @brief Restore daemon entries from a captured snapshot (test isolation).
/// @param[in] entries_in  Array of entries to restore.
/// @param[in] num_in      Number of entries to restore.
void restore_state(const DaemonEntry *entries_in, uint64_t num_in) {
    for (uint64_t i = 0; i < MAX_DAEMONS; ++i) {
        entries_[i] = entries_in[i];
    }
    num_daemons_ = (num_in > MAX_DAEMONS) ? MAX_DAEMONS : num_in;
    __atomic_store_n(&g_deferred_restart, 0, __ATOMIC_RELEASE);
    // I7 snapshot symmetry: zero every restart-policy mask FIRST.  The
    // reconcile below may arm exactly the entries it clears, so an arm
    // inherited from the restored world (or from a capture) must be gone
    // before any new one is set.
    for (uint64_t i = 0; i < MAX_DAEMONS; ++i) {
        __atomic_store_n(&g_restart_fail_streak[i], 0ULL,
                         __ATOMIC_RELAXED);
    }
    __atomic_store_n(&g_restart_suppressed_mask, 0ULL, __ATOMIC_RELAXED);
    // #719: a restart claim is an in-flight RAII token owned by a call
    // frame.  Snapshot restore rewinds task stacks/TCBs, so any bit set
    // here belongs to a discarded post-snapshot holder whose
    // RestartClaim destructor can never run; clear it silently (the
    // quiesce window is log-free) so an entry can never stay permanently
    // claim-busy.  Mutual exclusion inside the restored world is intact:
    // no holder exists after the rewind.
    __atomic_store_n(&g_restart_busy_mask, 0ULL, __ATOMIC_RELEASE);
#if CONFIG_DAEMON_CRASH_RESTART
    __atomic_store_n(&g_restart_wanted_mask, 0ULL, __ATOMIC_RELAXED);
#endif
    // Reconcile against the restored live task set (#707): the snapshot
    // rewinds MemPool/TCB/id_table in lockstep, so a restored pid can only
    // resolve a snapshot-era task or nothing - a pid that names a
    // dead/absent task is cleared with the death funnel's single-writer
    // sequence (proxy cell first, then the table) so the supervisor
    // re-spawns instead of every later RPC talking to a corpse.  The
    // post-snapshot replacement TCB is NEVER adopted: its memory was
    // already rewound.  This deliberately emits no DAEMON+1 dmesg row and
    // no serial (unlike the notify_death-based path it replaces) - it runs
    // in the BSP IF=0 quiesce window.
    for (uint64_t i = 0; i < num_daemons_; ++i) {
        if (entries_[i].pid != 0 && !daemon_task_live(entries_[i].pid)) {
            if (entries_[i].set_pid_fn != nullptr) {
                entries_[i].set_pid_fn(0);
            }
            entries_[i].pid = 0;
#if CONFIG_DAEMON_CRASH_RESTART
            __atomic_fetch_or(&g_restart_wanted_mask, 1ULL << i,
                              __ATOMIC_RELAXED);
#endif
        } else if (entries_[i].set_pid_fn != nullptr) {
            // Covers both a live pid (cell re-synced to the restored world)
            // and a restored pid == 0 (post-snapshot cell residue cleared).
            entries_[i].set_pid_fn(entries_[i].pid);
        }
    }
}

/// @brief Restart the entry at @p index — the single restart mutator
/// (issue #191, INV-S2). Both the tick poll and the supervisor call
/// this; re-entrancy is benign (a live entry answers NOT_STALE).
RestartOutcome restart_index(uint64_t index) {
    if (index >= num_daemons_) {
        return RestartOutcome::INDEX_RANGE;
    }
    RestartClaim claim{};
    claim.bit = 1ULL << index;
    if ((__atomic_fetch_or(&g_restart_busy_mask, claim.bit,
                           __ATOMIC_ACQUIRE) &
         claim.bit) != 0) {
        // A restart for this entry is already in progress on the other
        // caller (tick vs supervisor): skip benignly, next pass retries.
        return RestartOutcome::NOT_STALE;
    }
    claim.armed = true;
    const uint64_t i = index;
    // Terminal latch (#573 F21 close-out): a budget-exhausted entry
    // answers LIMIT with no load, no allocation, no logging (INV-573-3).
    if ((__atomic_load_n(&g_restart_suppressed_mask, __ATOMIC_RELAXED) &
         (1ULL << i)) != 0) {
        return RestartOutcome::LIMIT;
    }
    {
        if (entries_[i].pid != 0) {
            // M1/F6 (#516): PID cell liveness self-heal.  A funnel death
            // clears the cell synchronously, but anything that ever missed
            // the funnel (pre-M1 corpses, direct TERMINATED marks) leaves
            // a stale PID that would suppress the restart forever.  A dead
            // id heals the cell (bounded serial + dmesg row) and falls
            // through into the restart body below; a live id keeps the
            // skip.  Restart-count semantics unchanged.
            if (daemon_task_live(entries_[i].pid)) {
                return RestartOutcome::NOT_STALE;
            }
            log::dmesg_push_sev(log::ErrorSubsystem::DAEMON,
                                log::kDmesgBase_DAEMON + 12,
                                log::LogSeverity::WARN, entries_[i].name,
                                entries_[i].pid);
            notify_death(entries_[i].pid);
        }

        // Check restart limit
        if (entries_[i].restart_count >= MAX_RESTART_COUNT) {
            // Emit the give-up row exactly once: a latched entry never
            // reaches this block again (early return above). Pin the
            // streak at the budget so the state reads terminal.
            if ((__atomic_load_n(&g_restart_suppressed_mask,
                                 __ATOMIC_RELAXED) &
                 (1ULL << i)) == 0) {
                Logger::warn(
                    "daemon_mgr: '%s' restart limit reached (%d), giving up",
                    entries_[i].name, entries_[i].restart_count);
                // Issue #234: give-up enters the ring (no further action).
                log::dmesg_push_sev(log::ErrorSubsystem::DAEMON,
                                    log::kDmesgBase_DAEMON + 7,
                                    log::LogSeverity::ERROR,
                                    entries_[i].name,
                                    entries_[i].restart_count);
                __atomic_fetch_or(&g_restart_suppressed_mask, (1ULL << i),
                                   __ATOMIC_RELAXED);
                __atomic_store_n(&g_restart_fail_streak[i],
                                 MAX_RESTART_COUNT, __ATOMIC_RELAXED);
            }
            return RestartOutcome::LIMIT;
        }

        // Try to find the initrd file
        initrd::InitrdFile f = initrd::find(entries_[i].initrd_path);
        if (!f.data) {
            // Try with ./ prefix
            char with_dot[256];
            with_dot[0] = '.';
            with_dot[1] = '/';
            size_t j = 0;
            while (entries_[i].initrd_path[j] && j < 254) {
                with_dot[j + 2] = entries_[i].initrd_path[j];
                ++j;
            }
            with_dot[j + 2] = '\0';
            f = initrd::find(with_dot);
        }
        if (!f.data) {
            // First failure of a streak logs; the rest are silent until
            // the terminal row (note_restart_failure). Keeps the failure
            // visible without per-cadence spam under systematic denial.
            if (__atomic_load_n(&g_restart_fail_streak[i],
                                __ATOMIC_RELAXED) == 0) {
                Logger::warn(
                    "daemon_mgr: '%s' initrd file not found, cannot restart",
                    entries_[i].name);
                // Issue #234: restart-attempt failures enter the ring.
                log::dmesg_push_sev(log::ErrorSubsystem::DAEMON,
                                    log::kDmesgBase_DAEMON + 8,
                                    log::LogSeverity::ERROR, entries_[i].name,
                                    0);
            }
            note_restart_failure(i, static_cast<uint64_t>(
                                        RestartOutcome::MISSING_IMAGE));
            return RestartOutcome::MISSING_IMAGE;
        }

        auto *hdr = reinterpret_cast<const kernel::elf::ELF64Header *>(f.data);
        if (!kernel::elf::validate_header(hdr)) {
            if (__atomic_load_n(&g_restart_fail_streak[i],
                                __ATOMIC_RELAXED) == 0) {
                Logger::warn(
                    "daemon_mgr: '%s' invalid ELF header, cannot restart",
                    entries_[i].name);
                log::dmesg_push_sev(log::ErrorSubsystem::DAEMON,
                                    log::kDmesgBase_DAEMON + 8,
                                    log::LogSeverity::ERROR, entries_[i].name,
                                    0);
            }
            note_restart_failure(i, static_cast<uint64_t>(
                                        RestartOutcome::BAD_ELF));
            return RestartOutcome::BAD_ELF;
        }

        auto *task = kernel::elf::load(hdr, f.data, f.size);
        if (!task) {
            if (__atomic_load_n(&g_restart_fail_streak[i],
                                __ATOMIC_RELAXED) == 0) {
                Logger::warn(
                    "daemon_mgr: '%s' elf::load failed, cannot restart",
                    entries_[i].name);
                log::dmesg_push_sev(log::ErrorSubsystem::DAEMON,
                                    log::kDmesgBase_DAEMON + 8,
                                    log::LogSeverity::ERROR, entries_[i].name,
                                    0);
            }
            note_restart_failure(i, static_cast<uint64_t>(
                                        RestartOutcome::LOAD_FAILED));
            return RestartOutcome::LOAD_FAILED;
        }

        // #564 F11/G1: a restarted daemon rejoins with its boot-row
        // priority (proc-mgr 4); 0 = legacy 20 for every pre-existing
        // row. period_ticks stays 10 — every row is 10.
        const uint64_t restart_priority =
            (entries_[i].priority != 0) ? entries_[i].priority : 20ULL;
        task->priority = restart_priority;
        task->base_priority = restart_priority;
        task->period_ticks = 10;
        {
            size_t j = 0;
            while (entries_[i].name && entries_[i].name[j] &&
                   j < CONFIG_TASK_NAME_LEN - 1) {
                task->name[j] = entries_[i].name[j];
                ++j;
            }
            task->name[j] = '\0';
        }
        {
            uint64_t bg = 0;
            // Entry budget wins when set (register_daemon_ex); legacy
            // name-based defaults preserved otherwise (unchanged behavior).
            // Issue #194: no per-PD name ternary — the budget comes from
            // the TaskDef row/entry (timer-srv SS(1,10,0)) only.
            uint64_t budget = entries_[i].ss_budget;
            if (budget == 0) {
                budget = (strcmp(entries_[i].name, "iocd") == 0) ? 3ULL : 2ULL;
            }
            task->init_sporadic_server(budget, 10, bg, 1);
        }

        // Issue #48 (VERIFY NEED step-a blocker 3): a restarted daemon
        // must rejoin under the same exemption the boot path grants
        // (taskdefs reboot_from_table: set_edf_exempt for every
        // SPORADIC_SERVER). Without it the replacement stays admission-
        // counted and every restart permanently consumes Liu-Leyland
        // budget until runelf is denied — a restart reservation leak.
        Scheduler::set_edf_exempt(*task, true);

        // Issue #636: enforced admission — destroy-on-deny before any
        // pid/restart_count/hook/regrant side effect. Exempt (above) makes
        // LUB denial unreachable; only table-full/duplicate-id can deny.
        // Tick-tail context (scheduler_tick tail, lock-free): deny logging
        // and destroy share the tail with flush_zombies/reap_orphans frees.
        const auto adm = kernel::Scheduler::add_task_err(*task);
        if (adm != kernel::errors::SchedulerError::SCHED_ERR_OK) {
            // Destroy stays unconditional (no leak on any leg); only the
            // warn is first-failure-gated like the other failure legs.
            if (__atomic_load_n(&g_restart_fail_streak[i],
                                __ATOMIC_RELAXED) == 0) {
                Logger::warn("daemon_mgr: '%s' admission failed (err=%s)",
                             entries_[i].name,
                             kernel::errors::error_string(adm));
            }
            kernel::TaskControlBlock::destroy(task);
            note_restart_failure(i, static_cast<uint64_t>(
                                        RestartOutcome::ADMISSION_DENIED));
            return RestartOutcome::ADMISSION_DENIED;
        }

        ++entries_[i].restart_count;
        entries_[i].pid = task->id;
        if (entries_[i].set_pid_fn) {
            entries_[i].set_pid_fn(task->id);
        }
        // Issue #194: restart comes from the TaskDef row/entry hook
        // (on_restart_fn) only — no per-name special case (the timer-srv
        // epoch bump lives in pd_restart_timer_srv).
        if (entries_[i].on_restart_fn != nullptr) {
            entries_[i].on_restart_fn(task->id);
        }
        // Issue #275: a restarted ramdiskd lost its CSpace with the old
        // task — re-grant storage and push the handles (fail-closed).
        if (entries_[i].name != nullptr &&
            strcmp(entries_[i].name, "ramdiskd") == 0)
            kernel::ramdiskd::regrant(task->id);

        debug_write("[DAEMON] '");
        debug_write(entries_[i].name);
        debug_write("' restarted (PID=");
        debug_write_hex(task->id);
        debug_write(", restart #");
        debug_write_hex(entries_[i].restart_count);
        debug_write(")\n");
        log::dmesg_push_sev(log::ErrorSubsystem::DAEMON,
                            log::kDmesgBase_DAEMON + 2, log::LogSeverity::INFO,
                            entries_[i].name, task->id);
        // Genuine recovery re-arms the full consecutive-failure budget.
        clear_restart_failure(i);
#if CONFIG_DAEMON_CRASH_RESTART
        // Consume the armed request (issue #515 R3): exactly one attempt
        // per death — failures keep the bit so the existing budget retries.
        __atomic_fetch_and(&g_restart_wanted_mask, ~(1ULL << i),
                           __ATOMIC_RELAXED);
#endif
        return RestartOutcome::OK;
    }
}

/// @brief Restart any daemons whose PID is 0 (crashed / never started).
/// Respects MAX_RESTART_COUNT per daemon; logs warnings on failure.
/// Thin loop over restart_index() — no behavioural delta for the legacy
/// tick path (issue #191, INV-S2).
void restart_stale_daemons() {
    for (uint64_t i = 0; i < num_daemons_; ++i) {
        (void)restart_index(i);
    }
}

void request_deferred_restart() noexcept {
    if (__atomic_exchange_n(&g_deferred_restart, 1, __ATOMIC_ACQ_REL) != 0) {
        return;
    }
    // Safe Notify poke: bounded id-table lookup + Notify::notify (the same
    // lock-free wake shape supervisor::service_pending uses).  The reaper
    // task drains in task context; a lost pulse is re-poked on the next
    // tick because the flag stays set until the drain takes it.
    auto *init_task = Scheduler::find_task(1);
    if (init_task != nullptr && init_task->magic == TaskControlBlock::TCB_MAGIC) {
        init_task->notify.notify(kDeferredRestartNotify);
    }
}

bool deferred_restart_pending() noexcept {
    return __atomic_load_n(&g_deferred_restart, __ATOMIC_ACQUIRE) != 0;
}

void service_deferred_restart() noexcept {
    if (__atomic_exchange_n(&g_deferred_restart, 0, __ATOMIC_ACQ_REL) == 0) {
        return;
    }
    // Single restart authority (INV-S1): a deferred request latched while
    // the supervisor was not yet ready is dropped once it owns restarts.
    if (kernel::supervisor::owns_restart()) {
        return;
    }
    restart_stale_daemons();
}

uint64_t entry_count() {
    return num_daemons_;
}

bool daemon_alive(uint64_t pid) {
    return daemon_task_live(pid);
}

/// @brief Ensure a daemon is running — reload from initrd ELF if needed.
/// @param name  Name of the daemon to check / restart.
void ensure_running(const char *name) {
    for (uint64_t i = 0; i < num_daemons_; ++i) {
        if (!entries_[i].name || strcmp(entries_[i].name, name) != 0)
            continue;

        // Already running — verify the task is still alive
        if (entries_[i].pid != 0) {
            auto *task = Scheduler::find_task(entries_[i].pid);
            if (task && task->magic == TaskControlBlock::TCB_MAGIC &&
                task->state != TaskState::TERMINATED) {
                return; // healthy
            }
            // Stale PID — fall through to restart
            entries_[i].pid = 0;
        }

        // Load ELF from initrd (same logic as restart_stale_daemons)
        initrd::InitrdFile f = initrd::find(entries_[i].initrd_path);
        if (!f.data) {
            char with_dot[256];
            with_dot[0] = '.';
            with_dot[1] = '/';
            size_t j = 0;
            while (entries_[i].initrd_path[j] && j < 254) {
                with_dot[j + 2] = entries_[i].initrd_path[j];
                ++j;
            }
            with_dot[j + 2] = '\0';
            f = initrd::find(with_dot);
        }
        if (!f.data) {
            Logger::warn(
                "daemon_mgr: ensure_running('%s') — initrd file not found",
                name);
            return;
        }

        auto *hdr = reinterpret_cast<const kernel::elf::ELF64Header *>(f.data);
        if (!kernel::elf::validate_header(hdr)) {
            Logger::warn("daemon_mgr: ensure_running('%s') — invalid ELF",
                         name);
            return;
        }

        auto *task = kernel::elf::load(hdr, f.data, f.size);
        if (!task) {
            Logger::warn("daemon_mgr: ensure_running('%s') — elf::load failed",
                         name);
            return;
        }

        // #564 F11/G1 (twin of the restart_index resolution above, P3):
        // a respawned daemon rejoins with its boot-row priority
        // (proc-mgr 4); 0 = legacy 20. period_ticks stays 10.
        const uint64_t respawn_priority =
            (entries_[i].priority != 0) ? entries_[i].priority : 20ULL;
        task->priority = respawn_priority;
        task->base_priority = respawn_priority;
        task->period_ticks = 10;
        {
            size_t j = 0;
            while (entries_[i].name && entries_[i].name[j] &&
                   j < CONFIG_TASK_NAME_LEN - 1) {
                task->name[j] = entries_[i].name[j];
                ++j;
            }
            task->name[j] = '\0';
        }
        {
            uint64_t bg = 0;
            uint64_t budget = entries_[i].ss_budget;
            if (budget == 0) {
                budget =
                    (strcmp(entries_[i].name, "iocd") == 0) ? 3ULL : 2ULL;
            }
            task->init_sporadic_server(budget, 10, bg, 1);
        }

        // Issue #48 (VERIFY NEED step-a blocker 3): same boot-path
        // exemption as restart_stale_daemons above — a re-spawned daemon
        // must not become admission-counted.
        Scheduler::set_edf_exempt(*task, true);

        // Issue #636: enforced admission — destroy-on-deny before any
        // pid/hook side effect (same tick-tail context as above).
        const auto adm = Scheduler::add_task_err(*task);
        if (adm != errors::SchedulerError::SCHED_ERR_OK) {
            Logger::warn("daemon_mgr: '%s' admission failed (err=%s)",
                         entries_[i].name, errors::error_string(adm));
            TaskControlBlock::destroy(task);
            return;
        }

        entries_[i].pid = task->id;
        entries_[i].restart_count = 0;
        if (entries_[i].set_pid_fn) {
            entries_[i].set_pid_fn(task->id);
        }
        // Issue #194: same row-hook-only restart as restart_stale_daemons
        // above (pd_restart_timer_srv owns the timer-srv epoch bump).
        if (entries_[i].on_restart_fn != nullptr) {
            entries_[i].on_restart_fn(task->id);
        }
        // Issue #275: re-grant storage to a (re)spawned ramdiskd.
        if (entries_[i].name != nullptr &&
            strcmp(entries_[i].name, "ramdiskd") == 0)
            kernel::ramdiskd::regrant(task->id);

        debug_write("[DAEMON] '");
        debug_write(entries_[i].name);
        debug_write("' ensured (PID=");
        debug_write_hex(task->id);
        debug_write(")\n");
        log::dmesg_push_sev(log::ErrorSubsystem::DAEMON,
                            log::kDmesgBase_DAEMON + 3, log::LogSeverity::INFO,
                            entries_[i].name, task->id);
        return;
    }

    Logger::warn("daemon_mgr: ensure_running('%s') — no daemon with that name",
                 name);
}

/// @brief Terminate a daemon by name — marks task TERMINATED and clears entry.
/// @param name  Name of the daemon to terminate.
void terminate(const char *name) {
    for (uint64_t i = 0; i < num_daemons_; ++i) {
        if (!entries_[i].name || strcmp(entries_[i].name, name) != 0)
            continue;

        if (entries_[i].pid == 0) {
            // Already dead — nothing to do
            return;
        }

        auto *task = Scheduler::find_task(entries_[i].pid);
        auto *current = Scheduler::current_task();
        if (task && task != current &&
            task->magic == TaskControlBlock::TCB_MAGIC &&
            task->state != TaskState::TERMINATED) {
            // Issue #593: funnel through terminate_err (DeathCause::Admin)
            // instead of marking TERMINATED inline — the funnel dequeues,
            // marks, zombie-lists (the deferred-drain residence the old
            // mark never gave the corpse), wakes a waitpid parent, and
            // latches the admin death (F4 clearing inherited, no new
            // site).  No switch-away is owed: this-CPU current is excluded
            // above, an AP-live target is refused below with zero mutation,
            // and a remote non-current target needs only dequeue + release.
            // Single-caller contract (design-review-593-r1 S3): only
            // terminate() targets daemons and the entry PID clears on
            // success, so no concurrent production caller exists;
            // terminate_err performs no under-lock liveness re-check, so a
            // concurrent double-terminate would double-release — the
            // TERMINATED guard above covers the sequential case only.
            const errors::SchedulerError term_err = Scheduler::terminate_err(
                *task, 0, kernel::ipc::DeathCause::Admin);
            if (term_err != errors::SCHED_ERR_OK) {
                // Fail closed (issue #197 class): an AP-live daemon keeps
                // its entry and its PID — never free a live stack.  The
                // funnel already emitted SCHED+14; DAEMON+13 fires here.
                // restart_stale_daemons skips live PIDs, so no spin.
                Logger::warn(
                    "daemon_mgr: terminate('%s') refused (remote-current)",
                    entries_[i].name);
                log::dmesg_push_sev(log::ErrorSubsystem::DAEMON,
                                     log::kDmesgBase_DAEMON + 13,
                                     log::LogSeverity::WARN, entries_[i].name,
                                     entries_[i].pid);
                return;
            }
        }

        notify_death(entries_[i].pid); // clears PID + calls set_pid_fn(0)
        entries_[i].restart_count = 0; // allow subsequent ensure_running
        // #573: keep the consecutive-failure budget symmetric with
        // restart_count — a terminated entry restarts fresh.
        clear_restart_failure(i);
#if CONFIG_DAEMON_CRASH_RESTART
        // Admin stop wins (issue #515 R3, I5): the funnel above already
        // armed the latch via notify_death — clear it after, so an
        // explicit terminate never restarts, in either regime. Order is
        // load-bearing: later cleanup-time notify_death(this->id)
        // (task.cpp) cannot re-arm because no entry still holds that pid.
        __atomic_fetch_and(&g_restart_wanted_mask, ~(1ULL << i),
                           __ATOMIC_RELAXED);
#endif

        debug_write("[DAEMON] '");
        debug_write(entries_[i].name);
        debug_write("' terminated\n");
        log::dmesg_push_sev(log::ErrorSubsystem::DAEMON,
                            log::kDmesgBase_DAEMON + 4, log::LogSeverity::INFO,
                            entries_[i].name, 0);
        return;
    }

    Logger::warn("daemon_mgr: terminate('%s') — no daemon with that name",
                 name);
}

/// @brief Reset a daemon's restart count and PID so it can be restarted.
/// @param name  Name of the daemon to reset.
void reset_restart_count(const char *name) {
    for (uint64_t i = 0; i < num_daemons_; ++i) {
        if (entries_[i].name && strcmp(entries_[i].name, name) == 0) {
            entries_[i].restart_count = 0;
            entries_[i].pid = 0;
            // Boot/test-path entry point (never the tick tail): clear
            // the consecutive-failure budget alongside the count.
            clear_restart_failure(i);
#if CONFIG_DAEMON_CRASH_RESTART
            // Per-index clear (not a whole-word store: other entries'
            // armed requests are not this entry's to drop).
            __atomic_fetch_and(&g_restart_wanted_mask, ~(1ULL << i),
                               __ATOMIC_RELAXED);
#endif
            if (entries_[i].set_pid_fn) {
                entries_[i].set_pid_fn(0);
            }
            Logger::info("daemon_mgr: reset restart count for '%s'", name);
            return;
        }
    }
    Logger::warn("daemon_mgr: no daemon named '%s' found", name);
}

/// @brief Return a const reference to the i-th daemon entry.
/// @param index  Entry index (0-based).
/// @return DaemonEntry reference (sentinel if out of range).
const DaemonEntry &get_entry(uint64_t index) {
    if (index >= MAX_DAEMONS) {
        static DaemonEntry sentinel = {};
        return sentinel;
    }
    return entries_[index];
}

bool restart_suppressed(uint64_t index) {
    if (index >= MAX_DAEMONS) {
        return false;
    }
    return (__atomic_load_n(&g_restart_suppressed_mask, __ATOMIC_RELAXED) &
            (1ULL << index)) != 0;
}

uint64_t restart_fail_streak(uint64_t index) {
    if (index >= MAX_DAEMONS) {
        return 0;
    }
    return __atomic_load_n(&g_restart_fail_streak[index], __ATOMIC_RELAXED);
}
#if CONFIG_DAEMON_CRASH_RESTART
bool restart_wanted(uint64_t index) {
    if (index >= MAX_DAEMONS) {
        return false;
    }
    return (__atomic_load_n(&g_restart_wanted_mask, __ATOMIC_RELAXED) &
            (1ULL << index)) != 0;
}
#endif

#if defined(CONFIG_DEBUG)
void restart_claim_inject_for_test(uint64_t index) noexcept {
    if (index >= MAX_DAEMONS) {
        return;
    }
    __atomic_fetch_or(&g_restart_busy_mask, 1ULL << index, __ATOMIC_RELAXED);
}

bool restart_claim_busy_for_test(uint64_t index) noexcept {
    if (index >= MAX_DAEMONS) {
        return false;
    }
    return (__atomic_load_n(&g_restart_busy_mask, __ATOMIC_RELAXED) &
            (1ULL << index)) != 0;
}
#endif

bool is_managed(uint64_t pid) {
    if (pid == 0)
        return false;
    for (uint64_t i = 0; i < num_daemons_; ++i) {
        if (entries_[i].name != nullptr && entries_[i].pid == pid)
            return true;
    }
    return false;
}

} // namespace daemon
} // namespace kernel
