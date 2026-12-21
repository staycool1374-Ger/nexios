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

/// @file daemon_mgr.hpp
/// @brief Daemon lifecycle manager — registration, spawning, death
/// notification, and restart.

#include <types.hpp>

namespace kernel {
namespace daemon {

static constexpr uint64_t MAX_DAEMONS = CONFIG_MAX_DAEMONS;
static constexpr uint64_t MAX_RESTART_COUNT = 10;

/// @brief Entry for a single managed daemon.
struct DaemonEntry {
    const char *name;             ///< Human-readable daemon name.
    const char *initrd_path;      ///< Path to the ELF in the initrd.
    uint64_t pid;                 ///< Current PID (0 if not running).
    uint64_t restart_count;       ///< Number of automatic restarts performed.
    void (*set_pid_fn)(uint64_t); ///< Callback to store the PID.
    uint64_t (*get_pid_fn)();     ///< Callback to retrieve the current PID.
    /// @brief Sporadic-server budget for (re)spawn (issue #48).
    /// 0 = legacy name-based default (iocd 3 else 2); non-zero overrides.
    uint64_t ss_budget = 0;
    /// @brief Supervisor hook on (re)spawn: re-derive caps (issue #48:
    /// sdf_rebind; #191 pattern). Null = pid-cell only (legacy daemons).
    void (*on_restart_fn)(uint64_t) = nullptr;
    /// @brief SDF role index for the supervisor (issue #191, M5):
    /// 0xFF = no SDF row (non-composed daemons vfsd/iocd/watchdogd/
    /// ramdiskd keep pre-M5 behaviour).
    uint64_t sdf_role = 0xFF;
    /// @brief Boot-row priority to rejoin with on (re)spawn (#564 F11:
    /// proc-mgr is the only row below 20). 0 = legacy constant 20.
    uint64_t priority = 0;
};

/// @brief Restart outcome (issue #191): every exit of the single restart
/// mutator is named — no silent path.
enum class RestartOutcome : uint8_t {
    OK = 0,          ///< Restarted (or entry already live: NOT_STALE).
    NOT_STALE = 1,   ///< Entry live — no action taken.
    LIMIT = 2,       ///< Budget exhausted: restart_count hit
                     ///  MAX_RESTART_COUNT, or the consecutive-failure
                     ///  streak did (#573 F21 close-out terminal latch).
                     ///  Terminal: exactly one give-up row, then silence.
    MISSING_IMAGE = 3, ///< No initrd image registered for the entry.
    BAD_ELF = 4,     ///< ELF load failed (invalid image).
    LOAD_FAILED = 5, ///< Spawn/admission failed after load.
    ADMISSION_DENIED = 6, ///< add_task_err denied publication (#636).
    INDEX_RANGE = 7, ///< Entry index out of range.
};

/// @brief Initialize the daemon manager and spawn registered daemons.
void init();

/// @brief Kill and re-register all daemons (used during recovery).
/// Also resets num_daemons_ to 0 so fresh registrations work.
void reset_clear_daemons();
/// @brief Register a daemon for lifecycle management.
/// @param name Human-readable name for the daemon.
/// @param initrd_path Path to the daemon ELF in the initrd.
/// @param set_pid Callback to store the PID when the daemon is spawned.
/// @param get_pid Callback to retrieve the daemon's current PID.
/// @return true if registered successfully.
bool register_daemon(const char *name, const char *initrd_path,
                     void (*set_pid)(uint64_t), uint64_t (*get_pid)());
/// @brief Extended registration with sporadic-server budget + supervisor
/// restart hook (issue #48 driver PDs; timer-srv pattern generalized).
/// @param ss_budget Sporadic-server budget (0 = legacy name-based default).
/// @param on_restart Supervisor hook run after every (re)spawn (may be null).
/// @param sdf_role SDF role index for the supervisor (issue #191, M5);
///        0xFF = no SDF row (default, preserves all current callers).
/// @param priority Boot-row priority carried for restart fidelity
///        (#564 F11: a respawned daemon rejoins with its row priority;
///        0 = legacy constant 20, keeps every current caller identical).
/// @return true if registered successfully.
bool register_daemon_ex(const char *name, const char *initrd_path,
                        void (*set_pid)(uint64_t), uint64_t (*get_pid)(),
                        uint64_t ss_budget, void (*on_restart)(uint64_t),
                        uint64_t sdf_role = 0xFF, uint64_t priority = 0);
/// @brief Notify the daemon manager that a daemon has exited.
/// @param pid      PID of the daemon that died.
/// @param log_only If true, skip dmesg push (test isolation cleanup).
void notify_death(uint64_t pid, bool log_only = false);
/// @brief Suppress or re-enable the "[DAEMON] ... died" serial message.
///        Used by reboot_from_table() to avoid noise during teardown.
void set_suppress_death_msg(bool v);
/// @brief Restart any daemons that have died (up to MAX_RESTART_COUNT each).
/// Task-context API (tests/supervisor/service drain); ISR/tick paths must
/// issue request_deferred_restart() instead (issue #476 S1).
void restart_stale_daemons();
/// @brief Lock-free deferred restart request (timer-ISR tick tail): sets
/// the deferred flag and Notify-pokes the init/service task exactly once
/// on the 0→1 transition.  Never calls restart_stale_daemons/compose/
/// rebind/PMM/cap/blocking IPC from ISR context.
void request_deferred_restart() noexcept;
/// @brief True when a deferred restart request is pending (diagnostic).
bool deferred_restart_pending() noexcept;
/// @brief Task-context drain: take the deferred flag and run the existing
/// restart loop (init/reaper task before wait; no scheduler lock held).
void service_deferred_restart() noexcept;
/// @brief Restart the entry at @p index (issue #191): the single restart
/// mutator — both the tick poll and the supervisor call this; there is
/// no second copy of the body. Re-entrancy is benign: a live entry
/// answers NOT_STALE.
/// Consecutive-failure budget (#573 F21 close-out): failure legs that
/// never consume restart_count (MISSING_IMAGE/BAD_ELF/LOAD_FAILED/
/// ADMISSION_DENIED) count a per-entry streak instead; reaching
/// MAX_RESTART_COUNT latches the entry (one terminal DAEMON+7 row, then
/// silent LIMIT). Any OK clears the streak; reset_restart_count and
/// snapshot capture/restore clear it too.
/// @return Named outcome for every exit (no silent path).
RestartOutcome restart_index(uint64_t index);
/// @brief True when @p index is latched terminally (consecutive-failure
/// budget exhausted or restart_count limit hit). Read-only, false when
/// out of range. Queried by the supervisor to skip re-logging latched
/// entries; QE may pin the latch on it.
bool restart_suppressed(uint64_t index);
/// @brief Current consecutive-failure streak for @p index (0 when out
/// of range, or after any OK / reset / snapshot rewind). Read-only.
/// QE may pin the budget progression on it.
uint64_t restart_fail_streak(uint64_t index);
#if CONFIG_DAEMON_CRASH_RESTART
/// @brief True when @p index carries an armed death-to-restart request
/// (issue #515 R3): a death record arms exactly one restart attempt;
/// admin terminate clears it. Read-only, false when out of range or
/// when the knob is off (the declaration is guarded too, so the OFF
/// token stream is unchanged).
bool restart_wanted(uint64_t index);
#endif
#if defined(CONFIG_DEBUG)
/// @name QE-only test seam (issue #719)
/// Inject/query one restart claim bit to simulate a rewind-orphaned
/// RestartClaim.  Never called by production code; restore_state()
/// clears an injected bit, so the seam is self-cleaning.
/// Out-of-range index is a no-op / false.
void restart_claim_inject_for_test(uint64_t index) noexcept;
bool restart_claim_busy_for_test(uint64_t index) noexcept;
#endif
/// @brief Number of registered daemon entries.
uint64_t entry_count();
/// @brief True when @p pid names a live managed daemon task.
bool daemon_alive(uint64_t pid);

/// @brief Ensure a daemon is running.  If its PID is 0 or the task is no
///        longer valid, reload it from the initrd ELF immediately.
///        Bypasses the restart_index() consecutive-failure budget by design
///        (#573 OQ-4: every call is explicit; zero production callers).
void ensure_running(const char *name);

/// @brief Terminate a daemon by name.  Marks the task as TERMINATED and
///        clears the daemon entry so ensure_running will reload it.
void terminate(const char *name);

/// @brief Reset a daemon's restart count so it can be restarted again.
///        Sets restart_count=0, pid=0, and calls set_pid_fn(0).
void reset_restart_count(const char *name);

/// @brief Return a const reference to the i-th daemon entry.
const DaemonEntry &get_entry(uint64_t index);

/// @brief True when @p pid is a currently managed daemon task.
/// Used by snapshot-restore to preserve daemon CSpaces (persistent
/// system state holding grants): test fixtures must never break them.
bool is_managed(uint64_t pid);

/// @name Test-isolation helpers
/// @brief Copy all daemon entries and count into @p entries_out / @p num_out.
void capture_state(DaemonEntry *out_entries, uint64_t &num_out);
/// @brief Restore daemon entries and count, reconciling against the
///        restored live task set (issue #707).
/// @param[in] entries_in  Captured entries (must hold MAX_DAEMONS).
/// @param[in] num_in      Captured count (clamped to MAX_DAEMONS).
///
/// Copies the table, clamps the count, zeroes the restart-policy masks
/// and the per-entry restart claim word FIRST (#719: a claim cannot
/// legitimately survive a rewind - its holder's frame was rewound, so
/// the restored world starts claim-free; capture_state deliberately does
/// not clear it, because capture does not discard execution), then for
/// every active entry: a nonzero pid naming a dead/absent
/// task is cleared (proxy cell via set_pid_fn(0), then pid=0; under
/// CONFIG_DAEMON_CRASH_RESTART the entry's g_restart_wanted bit is armed so
/// the supervisor re-spawns), and every remaining active entry's proxy PID
/// cell is re-derived through set_pid_fn (single writer - covers a live
/// pid and a restored pid==0 over post-snapshot residue).
///
/// Never adopts, revives, dereferences or frees a post-snapshot TCB (its
/// memory was rewound); orphan disposal is the pre-rewind harness step.
/// Generation safety comes from the restored id table + magic/state
/// filter, not a stored pointer.  Hard preconditions: single caller
/// (snapshot_restore, after the pool/registry restore) inside the BSP
/// IF=0 quiesce window; lock-free, allocation-free, log-free; idempotent.
/// Deliberate dmesg delta: the clear emits no DAEMON+1 row and no serial
/// (the notify_death-based harness loop it replaces did).
void restore_state(const DaemonEntry *entries_in, uint64_t num_in);

} // namespace daemon
} // namespace kernel
