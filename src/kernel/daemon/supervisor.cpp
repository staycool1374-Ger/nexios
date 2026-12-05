#include <kernel/daemon/supervisor.hpp>
#include <kernel/nexios_config.h>

#if CONFIG_SUPERVISOR

/*
 * NexIOS RTOS — In-kernel M5 supervisor skeleton (issue #191).
 * Whole TU is `#if CONFIG_SUPERVISOR`-guarded (empty TU when 0).
 * Watches all PDs (DeathNotify), interim restart (dispose own slots +
 * sdf_rebind, epoch publish), R-MEM observation sink. Fail-closed
 * everywhere (INV-S10); no lock held, no spin without bound (§11.3).
 */

#include <kernel/daemon/daemon_mgr.hpp>
#include <kernel/ipc/death_notify.hpp>
#include <kernel/log/dmesg_catalog.hpp>
#include <logger.hpp>
#include <kernel/memory/mem_pressure_notify.hpp>
#include <kernel/task/boot_sdf.hpp>
#include <kernel/task/scheduler.hpp>
#include <kernel/task/task.hpp>
#include <kernel/arch/hal/timer.hpp>

#if CONFIG_CAP_BROKER
#include <kernel/cap/cap_broker.hpp>
#endif

namespace kernel {
namespace supervisor {
namespace {

constexpr uint64_t kNoRole = 0xFF;

ServerRecord g_slots[sdf::kPdRoleCount] = {};
uint64_t g_entry_role[CONFIG_MAX_DAEMONS] = {};
uint64_t g_sup_pid = 0;
uint32_t g_sup_gen = 0;
bool g_ready = false;
uint8_t g_dead_reported = 0;
uint32_t g_epoch = 1;
uint32_t g_server_epoch[sdf::kPdRoleCount] = {};

bool task_live_sup(const TaskControlBlock *t) {
    return t != nullptr && t->magic == TaskControlBlock::TCB_MAGIC &&
           t->state != TaskState::TERMINATED &&
           t->state != TaskState::REAPED;
}

TaskControlBlock *resolve_sup() {
    const uint64_t pid =
        __atomic_load_n(&g_sup_pid, __ATOMIC_RELAXED);
    const uint32_t gen =
        __atomic_load_n(&g_sup_gen, __ATOMIC_RELAXED);
    TaskControlBlock *cand = Scheduler::find_task(pid);
    if (cand != nullptr && cand->generation == gen &&
        task_live_sup(cand)) {
        return cand;
    }
    return nullptr;
}

void note_dead_owner_cb(uint64_t dead_id, uint32_t dead_gen) {
#if CONFIG_CAP_BROKER
    cap_broker::note_dead_owner(
        static_cast<uint32_t>(dead_id), dead_gen);
#else
    (void)dead_id;
    (void)dead_gen;
#endif
}

} // namespace

bool owns_restart() noexcept {
#if CONFIG_SUPERVISOR
    if (!__atomic_load_n(&g_ready, __ATOMIC_ACQUIRE)) {
        return false;
    }
    return resolve_sup() != nullptr;
#else
    return false;
#endif
}

bool alive() noexcept {
    return resolve_sup() != nullptr;
}

/// Public face of resolve_sup() (issue #640): id+generation
/// re-resolution, nullptr when none/dead — no second resolution path.
TaskControlBlock *task() noexcept {
    return resolve_sup();
}

uint32_t epoch() noexcept {
    return __atomic_load_n(&g_epoch, __ATOMIC_RELAXED);
}

uint32_t server_epoch(sdf::PdRole role) noexcept {
    const uint64_t idx = static_cast<uint64_t>(role);
    if (idx >= sdf::kPdRoleCount) {
        return 0;
    }
    return __atomic_load_n(&g_server_epoch[idx], __ATOMIC_RELAXED);
}

ServerRecord record(sdf::PdRole role) noexcept {
    ServerRecord out{};
    const uint64_t idx = static_cast<uint64_t>(role);
    if (idx < sdf::kPdRoleCount) {
        out = g_slots[idx];
    }
    return out;
}

ServerRecord record_at(uint64_t index) noexcept {
    ServerRecord out{};
    if (index < CONFIG_MAX_DAEMONS) {
        const uint64_t role = g_entry_role[index];
        if (role < sdf::kPdRoleCount) {
            out = g_slots[role];
        }
    }
    return out;
}

uint64_t watched_count() noexcept {
    uint64_t count = 0;
    for (uint64_t i = 0; i < sdf::kPdRoleCount; ++i) {
        count += g_slots[i].watched;
    }
    return count;
}

void snapshot_reset() noexcept {
    // Test-isolation reset: clear readiness (the next pass re-publishes)
    // AND the watch-install cache. DeathNotify::snapshot_reset() empties
    // the registry, so a stale watched==1 would skip the re-watch and
    // leave the PD silently unsupervised (INV-S4, F-S2-1). Epochs and
    // counters stay monotonic like the mem_pressure slot — documented.
    __atomic_store_n(&g_ready, false, __ATOMIC_RELEASE);
    __atomic_store_n(&g_dead_reported, 0, __ATOMIC_RELEASE);
    // Issue #662: release each role slot's watch before zeroing so the
    // registry and this cache stay capacity-correct (a reset that drops
    // only the cache would strand ACTIVE slots against a future full
    // registry). unwatch takes only the leaf DeathNotify s_lock_: no
    // nesting (no scheduler/zombie/VFS/queue lock), no ENSURE or throw
    // site on the path, single cached resolve_sup() (null-guarded), and
    // the loop is bounded by construction (kPdRoleCount == 17 per the
    // static_assert in boot_sdf.hpp × kMaxWatches compares) — the same
    // call shape reconcile_once() already makes from plain task context.
    TaskControlBlock *sup = resolve_sup();
    for (uint64_t i = 0; i < sdf::kPdRoleCount; ++i) {
        if (sup != nullptr && g_slots[i].pid != 0)
            ipc::DeathNotify::unwatch(*sup, g_slots[i].pid);
        g_slots[i].watched = 0;
        g_slots[i].pid = 0;
        g_slots[i].generation = 0;
    }
    for (uint64_t i = 0; i < CONFIG_MAX_DAEMONS; ++i) {
        g_entry_role[i] = kNoRole;
    }
}

void service_pending() noexcept {
    TaskControlBlock *sup = resolve_sup();
    if (sup == nullptr) {
        // INV-S10 one-shot (F-S2-4): the supervisor died after publishing
        // readiness — the legacy tick poll resumes restarts below us.
        if (__atomic_load_n(&g_ready, __ATOMIC_ACQUIRE) != 0 &&
            __atomic_exchange_n(&g_dead_reported, 1,
                                __ATOMIC_ACQ_REL) == 0) {
            log::dmesg_push_sev(log::ErrorSubsystem::DAEMON,
                                log::kDmesgBase_DAEMON + 21,
                                log::LogSeverity::ERROR, "supervisor dead",
                                0);
        }
        return;
    }
    // Bounded scan (CONFIG_MAX_DAEMONS), allocation-free, idempotent:
    // a repeated poke is a no-op (INV-S8, mem_pressure precedent).
    for (uint64_t i = 0; i < daemon::entry_count(); ++i) {
        const daemon::DaemonEntry &entry = daemon::get_entry(i);
        bool stale = false;
        if (entry.pid != 0) {
            stale = !daemon::daemon_alive(entry.pid);
        } else if (entry.restart_count > 0
#if CONFIG_DAEMON_CRASH_RESTART
                   // Issue #515 R3: a death record arms one restart
                   // attempt for a never-restarted entry (crash path).
                   || daemon::restart_wanted(i)
#endif
        ) {
            // S3-2: restarted-before = a prior restart cycle exists.
            stale = true;
        }
        if (stale) {
            sup->notify.notify(ipc::DEATH_WAKE_PULSE);
            return;
        }
    }
}

void reconcile_once(TaskControlBlock *self) {
    // (a) Reconcile (INV-S4): state derived from live task state every
    // pass; a snapshot reset needs no supervisor hook.
    for (uint64_t i = 0; i < daemon::entry_count(); ++i) {
        const daemon::DaemonEntry &entry = daemon::get_entry(i);
        const uint64_t role = entry.sdf_role;
        g_entry_role[i] = role;
        const uint64_t slot =
            (role < sdf::kPdRoleCount) ? role : sdf::kPdRoleCount;
        if (entry.pid != 0 && daemon::daemon_alive(entry.pid)) {
            if (slot < sdf::kPdRoleCount) {
                if (g_slots[slot].watched == 0) {
                    if (ipc::DeathNotify::watch(*self, entry.pid, 0)) {
                        g_slots[slot].watched = 1;
                    } else {
                        log::dmesg_push_sev(
                            log::ErrorSubsystem::DAEMON,
                            log::kDmesgBase_DAEMON + 14,
                            log::LogSeverity::ERROR, entry.name,
                            entry.pid);
                        log::dmesg_push_sev(
                            log::ErrorSubsystem::DAEMON,
                            log::kDmesgBase_DAEMON + 17,
                            log::LogSeverity::ERROR, entry.name,
                            entry.pid);
                        continue;
                    }
                }
                g_slots[slot].pid = entry.pid;
                {
                    TaskControlBlock *live =
                        Scheduler::find_task(entry.pid);
                    if (live != nullptr && task_live_sup(live)) {
                        g_slots[slot].generation = live->generation;
                    }
                    g_slots[slot].restart_class = static_cast<uint8_t>(
                        sdf::sdf_role_restart_class(
                            static_cast<sdf::PdRole>(slot)));
                }
            }
        } else {
            if (slot < sdf::kPdRoleCount && entry.pid != 0) {
                ipc::DeathNotify::unwatch(*self, entry.pid);
                g_slots[slot].watched = 0;
                g_slots[slot].pid = 0;
                g_slots[slot].generation = 0;
            }
        }
    }
    // (b) Publish readiness after the first successful pass.
    if (!__atomic_load_n(&g_ready, __ATOMIC_RELAXED)) {
        __atomic_store_n(&g_ready, true, __ATOMIC_RELEASE);
    }
}

void service_pass(TaskControlBlock *self, uint64_t pulse) {
    // (d) On every wake: drain death records to exhaustion. Stamp the
    // observation tick on the role slot at drain time (Q4: the QE bound
    // leg compares this against the record's die_tick, ≤ 2 ticks given
    // the pulse READY-marked us at the funnel).
    ipc::DeathRecord rec{};
    while (ipc::DeathNotify::recv(*self, rec) == 1) {
        for (uint64_t i = 0; i < daemon::entry_count(); ++i) {
            const daemon::DaemonEntry &entry =
                daemon::get_entry(i);
            if (entry.pid == rec.dead_id) {
                const uint64_t role = g_entry_role[i];
                if (role < sdf::kPdRoleCount) {
                    g_slots[role].last_death_tick = rec.die_tick;
                    g_slots[role].last_observed_tick =
                        arch::Timer::ticks();
                }
                note_dead_owner_cb(rec.dead_id, rec.dead_gen);
            }
        }
    }
    // R-MEM sink (INV-S11): copy the record + one DAEMON WARN.
    // Observation only — no fail-safe, no retype (deferred to #634).
    if ((pulse & 0xFFFFFFFFFFFF0000ULL) ==
        (mem_pressure::kMemPressurePulseBase & 0xFFFFFFFFFFFF0000ULL)) {
        const mem_pressure::PressureRecord record_now =
            mem_pressure::record();
        for (uint64_t r = 0; r < sdf::kPdRoleCount; ++r) {
            g_slots[r].pressure_count += 1;
        }
        (void)record_now;
        Logger::warn("supervisor: pressure warning observed");
        log::dmesg_push_sev(
            log::ErrorSubsystem::DAEMON,
            log::kDmesgBase_DAEMON + 20, log::LogSeverity::WARN,
            "supervisor pressure", record_now.count);
    }
    // Restart decision per stale entry (INV-S1 single authority:
    // this task is the only restart driver while owns_restart()).
    for (uint64_t i = 0; i < daemon::entry_count(); ++i) {
        const daemon::DaemonEntry &entry = daemon::get_entry(i);
        bool stale = false;
        if (entry.pid != 0) {
            stale = !daemon::daemon_alive(entry.pid);
        } else if (entry.restart_count > 0
#if CONFIG_DAEMON_CRASH_RESTART
                   // Issue #515 R3: a death record arms one restart
                   // attempt for a never-restarted entry (crash path).
                   || daemon::restart_wanted(i)
#endif
        ) {
            stale = true;
        }
        if (!stale) {
            continue;
        }
        const uint64_t role = g_entry_role[i];
        sdf::RestartClass cls = sdf::RestartClass::Restartable;
        if (role < sdf::kPdRoleCount) {
            cls = sdf::sdf_role_restart_class(
                static_cast<sdf::PdRole>(role));
        }
        if (cls == sdf::RestartClass::Critical) {
            // Q12: supervisor/mem-mgr death is critical — withhold
            // restart, report, continue (fail-safe drive is M12).
            Logger::warn("supervisor: critical member died, "
                         "restart withheld (Q12)");
            log::dmesg_push_sev(
                log::ErrorSubsystem::DAEMON,
                log::kDmesgBase_DAEMON + 15, log::LogSeverity::WARN,
                entry.name, entry.pid);
            if (role < sdf::kPdRoleCount) {
                g_slots[role].denied += 1;
            }
            continue;
        }
        const daemon::RestartOutcome outcome =
            daemon::restart_index(i);
        if (outcome == daemon::RestartOutcome::OK) {
            __atomic_fetch_add(&g_epoch, 1U, __ATOMIC_RELAXED);
            if (role < sdf::kPdRoleCount) {
                __atomic_fetch_add(&g_server_epoch[role], 1U,
                                   __ATOMIC_RELAXED);
                g_slots[role].epoch = server_epoch(
                    static_cast<sdf::PdRole>(role));
                g_slots[role].restarts += 1;
                g_slots[role].last_observed_tick =
                    arch::Timer::ticks();
            }
            log::dmesg_push_sev(
                log::ErrorSubsystem::DAEMON,
                log::kDmesgBase_DAEMON + 18, log::LogSeverity::INFO,
                entry.name, epoch());
        } else {
            // Latched terminal (#573 F21 close-out): restart_index
            // already emitted the single terminal row; re-logging it
            // on every supervisor pass would return the summary-
            // splitting spam through this caller. Skip silently, keep
            // the denied accounting.
            const bool latched =
                outcome == daemon::RestartOutcome::LIMIT &&
                daemon::restart_suppressed(i);
            if (!latched) {
                Logger::warn("supervisor: restart failed (outcome=%u)",
                             static_cast<uint32_t>(outcome));
                log::dmesg_push_sev(
                    log::ErrorSubsystem::DAEMON,
                    log::kDmesgBase_DAEMON + 16, log::LogSeverity::ERROR,
                    entry.name, static_cast<uint64_t>(outcome));
            }
            if (role < sdf::kPdRoleCount) {
                g_slots[role].denied += 1;
            }
        }
    }
}

void main() {
    TaskControlBlock *self = Scheduler::current_task();
    if (self == nullptr) {
        return;
    }
    self->notify.init();
    (void)mem_pressure::register_supervisor(*self);
    __atomic_store_n(&g_sup_pid, self->id, __ATOMIC_RELAXED);
    __atomic_store_n(&g_sup_gen, self->generation, __ATOMIC_RELAXED);

    // Reconcile once up front: installs the death watches before any
    // death can occur unwatched (Q4 observability needs the record
    // latched at the funnel) and publishes readiness.
    reconcile_once(self);
    for (;;) {
        // Sleep until the death pulse, the R-MEM pulse, or the tick-tail
        // poke re-arms us (a stale cell re-pokes on the next tick, so a
        // single dropped pulse is re-covered while a cell is still dead).
        // No spin (§11.3). wait() consumes exactly one pending pulse and
        // returns it — falling through (never `continue`) is what delivers
        // the wake to the drain below; the drain itself is the re-poll
        // (F-S1-1: the old `wait(); continue;` dropped every wakeup).
        uint64_t pulse = 0;
        if (!self->notify.try_wait(&pulse)) {
            pulse = self->notify.wait();
        }
        reconcile_once(self);
        service_pass(self, pulse);
    }
}

} // namespace supervisor
} // namespace kernel

#endif // CONFIG_SUPERVISOR
