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

/// @file posix_time.cpp
/// @brief Kernel-internal sleep registry + conversions (issue #194).

#include <kernel/time/posix_time.hpp>
#include <kernel/time/timerfd.hpp>
#include <kernel/time/timer_srv.hpp>
#include <kernel/time/rtc_client.hpp>
#include <kernel/arch/cpu_context.hpp>
#include <kernel/arch/hal/irq_guard.hpp>
#include <kernel/arch/hal/timer.hpp>
#include <kernel/arch/hal/rtc.hpp>
#include <kernel/ipc/driver_client.hpp>
#include <kernel/ipc/pd_registry.hpp>
#include <kernel/sync/irq_spinlock_guard.hpp>
#include <kernel/sync/spinlock_order.hpp>
#include <kernel/task/boot_sdf.hpp>
#include <kernel/task/scheduler.hpp>
#include <kernel/task/sched_context.hpp>
#include <kernel/task/park_trace.hpp> // issue #647 Phase-2 arm/fire witness
#include <kernel/test/resource_tracker.hpp>

namespace kernel {
namespace time {

namespace {

constexpr uint64_t kNsPerSec = 1000000000ULL;
constexpr uint64_t kUint64Max = 0xFFFFFFFFFFFFFFFFULL;

} // namespace

// ---------------------------------------------------------------------------
// RTC client (#476 S1): boot discovery/latched cache + task-context
// rtc-pd read; ISR/early contexts read the cache only.
// ---------------------------------------------------------------------------
namespace rtc_client {
namespace {

bool g_booted = false;
bool g_wall_available = false;
uint64_t g_boot_epoch_sec = 0;
uint64_t g_cached_secs = 0;
const char *g_source = "none";
#if CONFIG_DRIVER_PD_RTC
bool g_rtc_bound = false;
uint32_t g_rtc_bound_epoch = 0;
#endif

bool cache_only_context() noexcept {
    if (!arch::interrupts_enabled()) {
        return true;
    }
    if (kernel::isr_nesting_own() != 0) {
        return true;
    }
    if (Scheduler::current_task() == nullptr) {
        return true;
    }
    if (Scheduler::scheduler_lock_held()) {
        return true;
    }
    if (sync::spinlock_held_by_current_count() != 0) {
        return true;
    }
    return false;
}

} // namespace

void boot_discover() noexcept {
    if (g_booted) {
        return;
    }
    g_booted = true;
    arch::RTC::init();
    const uint64_t secs = arch::RTC::read_seconds();
    g_boot_epoch_sec = secs;
    g_cached_secs = secs;
#if defined(CONFIG_ARCH_X86_64)
    g_wall_available = secs != 0;
    g_source = "cmos";
#else
    g_wall_available = arch::RTC::available();
    g_source = arch::RTC::source_name();
#endif
}

const BootDescriptor &boot_descriptor() noexcept {
    boot_discover();
    static BootDescriptor desc{};
    desc.wall_clock_available = g_wall_available;
    desc.boot_epoch_sec = g_boot_epoch_sec;
    desc.source = g_source;
    return desc;
}

uint64_t boot_seconds() noexcept {
    boot_discover();
    return g_boot_epoch_sec;
}

bool wall_clock_available() noexcept {
    boot_discover();
    return g_wall_available;
}

const char *source_name() noexcept {
    boot_discover();
    return g_source;
}

uint64_t read_seconds() noexcept {
    boot_discover();
    if (cache_only_context()) {
        return g_cached_secs;
    }
#if CONFIG_DRIVER_PD_RTC
    if (sdf::pd_owns_device(sdf::PdRole::RTC)) {
        const uint32_t epoch = pd_registry::epoch();
        if (!pd_registry::role_alive(sdf::PdRole::RTC)) {
            return g_cached_secs; // PD-dead: cached boot epoch (degraded)
        }
        if (!g_rtc_bound || g_rtc_bound_epoch != epoch) {
            if (driver_client::pd_bind_rtc()) {
                g_rtc_bound = true;
                g_rtc_bound_epoch = epoch;
            }
        }
        if (!g_rtc_bound) {
            return g_cached_secs;
        }
        auto *cur = Scheduler::current_task();
        if (cur == nullptr) {
            return g_cached_secs;
        }
        driver_client::DriverRpc req{};
        req.op = static_cast<uint8_t>(driver_client::DrvOp::RTC_READ);
        req.owner_id = static_cast<uint32_t>(cur->id);
        req.owner_gen = cur->generation;
        req.epoch = epoch;
        driver_client::DriverRpc reply{};
        if (driver_client::pd_rpc(sdf::PdRole::RTC, req, reply) &&
            reply.status == 0 && reply.arg0 != 0) {
            g_cached_secs = reply.arg0;
            return g_cached_secs;
        }
        return g_cached_secs; // fail-closed/degraded
    }
#endif
    const uint64_t secs = arch::RTC::read_seconds();
    if (secs != 0) {
        g_cached_secs = secs;
    }
    return secs;
}

void read_time(arch::tm &out) noexcept {
    const uint64_t secs = read_seconds();
    const uint64_t days = secs / 86400;
    uint64_t rem = secs % 86400;
    out.tm_hour = static_cast<int>(rem / 3600);
    rem %= 3600;
    out.tm_min = static_cast<int>(rem / 60);
    out.tm_sec = static_cast<int>(rem % 60);
    uint64_t day_count = days;
    int year = 1970;
    for (; year < 10000; ++year) {
        const bool leap =
            (year % 4 == 0) && (year % 100 != 0 || year % 400 == 0);
        const uint64_t year_days = leap ? 366 : 365;
        if (day_count < year_days) {
            break;
        }
        day_count -= year_days;
    }
    out.tm_year = year - 1900;
    const bool leap = (year % 4 == 0) && (year % 100 != 0 || year % 400 == 0);
    static const uint8_t mdays[12] = {31, 28, 31, 30, 31, 30,
                                      31, 31, 30, 31, 30, 31};
    int month = 0;
    for (; month < 12; ++month) {
        uint8_t dim = mdays[month];
        if (month == 1 && leap) {
            dim = 29;
        }
        if (day_count < dim) {
            break;
        }
        day_count -= dim;
    }
    out.tm_mon = month;
    out.tm_mday = static_cast<int>(day_count + 1);
    out.tm_wday = 0;
    out.tm_yday = 0;
    out.tm_isdst = 0;
}

bool ensure_bound() noexcept {
    return driver_client::pd_bind_rtc();
}

bool push_anchor_epoch() noexcept {
    return driver_client::pd_rtc_push_epoch();
}

} // namespace rtc_client

#if CONFIG_PARK_DIAG
namespace {
// Wake-latency diagnostics (#647, DEBUG-only): TU-local, bounded,
// allocation-free. Indexed task_id % kSleepDiagSlots; every read is
// generation-validated so a recycled TCB never yields stale data.
struct SleepDiagRecord {
    uint64_t task_id = 0;
    uint32_t generation = 0;
    uint64_t arm_tick = 0;
    uint64_t arm_ns = 0;
    uint64_t fire_tick = 0;
    uint64_t fire_ns = 0;
    uint64_t budget_ns = 0;
    uint32_t fired = 0;
};
inline constexpr uint64_t kSleepDiagSlots = 8;
SleepDiagRecord g_sleep_diag[kSleepDiagSlots] = {};
uint64_t g_sleep_arm_total = 0;
uint64_t g_sleep_fire_total = 0;
uint64_t g_sleep_drop_invalid = 0;
uint64_t g_sleep_drop_generation = 0;
uint64_t g_sleep_drop_unarmed = 0;
uint64_t g_sleep_fire_total_wheel = 0;
uint64_t g_sleep_lat_hist[16] = {};
} // namespace
#endif

uint64_t PosixTime::sat_add(uint64_t left, uint64_t right) noexcept {
    if (kUint64Max - left < right) {
        return kUint64Max;
    }
    return left + right;
}

bool PosixTime::timespec_to_ns(const TimespecU &spec,
                               uint64_t &out_ns) noexcept {
    if (spec.sec < 0 || spec.nsec < 0 || spec.nsec >= 1000000000) {
        return false;
    }
    const auto secs = static_cast<uint64_t>(spec.sec);
    if (secs > kUint64Max / kNsPerSec) {
        out_ns = kUint64Max;
        return true;
    }
    uint64_t total = secs * kNsPerSec;
    const auto nsec = static_cast<uint64_t>(spec.nsec);
    if (kUint64Max - total < nsec) {
        out_ns = kUint64Max;
        return true;
    }
    out_ns = total + nsec;
    return true;
}

TimespecU PosixTime::ns_to_timespec(uint64_t total_ns) noexcept {
    TimespecU out{};
    uint64_t secs = total_ns / kNsPerSec;
    if (secs > static_cast<uint64_t>(0x7FFFFFFFFFFFFFFFLL)) {
        out.sec = 0x7FFFFFFFFFFFFFFFLL;
        out.nsec = 999999999;
        return out;
    }
    out.sec = static_cast<int64_t>(secs);
    out.nsec = static_cast<int64_t>(total_ns % kNsPerSec);
    return out;
}





















bool PosixTime::sleep_arm(TaskControlBlock &task,
                          uint64_t budget_ns) noexcept {
    if (budget_ns == 0) {
        return true;
    }
    // Issue #738: defensive cancel-first (older arm) before clearing the
    // expiry flag so a late fire from the cancelled slot cannot re-set it.
    if (__atomic_load_n(&task.sleep_armed, __ATOMIC_ACQUIRE)) {
        sleep_cancel(task);
    }
    __atomic_store_n(&task.sleep_expired, false, __ATOMIC_RELEASE);
    task.sleep_gen = task.generation;
    const uint64_t now_ns = arch::Timer::ns_monotonic();
    uint64_t expiry_ns = sat_add(now_ns, budget_ns);
    if (expiry_ns < now_ns) {
        expiry_ns = kUint64Max;
    }
    task.sleep_expiry_ns = expiry_ns;
#if CONFIG_PARK_DIAG
    {
        // #647: initialize the record BEFORE publishing armed/arming so a
        // valid fire cannot be erased by a post-arm reset; reuse now_ns.
        SleepDiagRecord &rec =
            g_sleep_diag[task.id % kSleepDiagSlots];
        rec.task_id = task.id;
        rec.generation = task.generation;
        rec.arm_tick = arch::Timer::ticks();
        rec.arm_ns = now_ns;
        rec.fire_tick = 0;
        rec.fire_ns = 0;
        rec.budget_ns = budget_ns;
        rec.fired = 0;
    }
#endif
    // Issue #738: publish armed=true BEFORE TimerWheel::arm — the wheel
    // guard restores IF on return and a pending tick can fire the slot
    // immediately; a callback must never observe a live slot unarmed.
    // Single-owner: no cancel targets a task concurrent with its own arm.
    __atomic_store_n(&task.sleep_armed, true, __ATOMIC_RELEASE);
    if (!TimerWheel::arm(0, expiry_ns, sleep_fire, &task,
                         &task.sleep_handle)) {
        __atomic_store_n(&task.sleep_armed, false, __ATOMIC_RELEASE);
#if CONFIG_PARK_DIAG
        SleepDiagRecord &rec = g_sleep_diag[task.id % kSleepDiagSlots];
        rec.task_id = 0;
        rec.generation = 0;
#endif
        return false;
    }
#if CONFIG_PARK_DIAG
    {
        // Success-only accounting after the slot is live.
        __atomic_fetch_add(&g_sleep_arm_total, 1, __ATOMIC_RELAXED);
        const uint64_t arm_ticks =
            CONFIG_TICK_HZ != 0
                ? (budget_ns *
                   static_cast<uint64_t>(CONFIG_TICK_HZ)) /
                      1000000000ULL
                : 0;
        park_trace_record(ParkTraceKind::SleepArm, task, arm_ticks, 0);
    }
#endif
    return true;
}

void PosixTime::sleep_cancel(TaskControlBlock &task) noexcept {
    if (!__atomic_load_n(&task.sleep_armed, __ATOMIC_ACQUIRE)) {
        return;
    }
    __atomic_store_n(&task.sleep_armed, false, __ATOMIC_RELEASE);
    TimerWheel::cancel(task.sleep_handle);
}

void PosixTime::drain_owner(TaskControlBlock &task) noexcept {
    sleep_cancel(task);
}

void PosixTime::reapply_wakes(uint32_t sched_cpu) noexcept {
    // Issue #194 INV-T3: no POSIX waiters live in the kernel any more.
    (void)sched_cpu;
}

void PosixTime::sleep_fire(void *context) noexcept {
    auto *task = static_cast<TaskControlBlock *>(context);
#if CONFIG_PARK_DIAG
    // #647: stamp on entry BEFORE the early-return gates below, so a
    // dropped fire is still observable (drop_invalid/drop_generation/
    // drop_unarmed name the exact gate). Callback context: no logging.
    const uint64_t fire_tick = arch::Timer::ticks();
    const uint64_t fire_ns = arch::Timer::ns_monotonic();
#endif
    if (!TaskControlBlock::is_valid(task)) {
#if CONFIG_PARK_DIAG
        __atomic_fetch_add(&g_sleep_drop_invalid, 1, __ATOMIC_RELAXED);
        // #647 Phase-2: fire witness, gate index 1 (invalid).
        park_trace_record(ParkTraceKind::SleepFire, *task, 0, 1);
#endif
        return;
    }
    // Issue #738: acquire-load armed before reading plain sleep_gen.
    const bool armed = __atomic_load_n(&task->sleep_armed, __ATOMIC_ACQUIRE);
    if (task->generation != task->sleep_gen) {
#if CONFIG_PARK_DIAG
        __atomic_fetch_add(&g_sleep_drop_generation, 1, __ATOMIC_RELAXED);
        // #647 Phase-2: fire witness, gate index 2 (generation).
        park_trace_record(ParkTraceKind::SleepFire, *task, 0, 2);
#endif
        return;
    }
    if (!armed) {
#if CONFIG_PARK_DIAG
        __atomic_fetch_add(&g_sleep_drop_unarmed, 1, __ATOMIC_RELAXED);
        // #647 Phase-2: fire witness, gate index 3 (unarmed).
        park_trace_record(ParkTraceKind::SleepFire, *task, 0, 3);
#endif
        return;
    }
#if CONFIG_PARK_DIAG
    {
        SleepDiagRecord &rec =
            g_sleep_diag[task->id % kSleepDiagSlots];
        if (rec.task_id == task->id &&
            rec.generation == task->generation) {
            rec.fire_tick = fire_tick;
            rec.fire_ns = fire_ns;
            rec.fired = 1;
            uint64_t lat = 0;
            if (fire_tick >= rec.arm_tick) {
                lat = fire_tick - rec.arm_tick;
            }
            uint64_t bucket = lat;
            if (bucket > 15) {
                bucket = 15;
            }
            __atomic_fetch_add(&g_sleep_lat_hist[bucket], 1,
                               __ATOMIC_RELAXED);
            // #647 Phase-2: fire witness, gate index 0 (passed).
            park_trace_record(ParkTraceKind::SleepFire, *task, lat, 0);
        }
        __atomic_fetch_add(&g_sleep_fire_total, 1, __ATOMIC_RELAXED);
        __atomic_fetch_add(&g_sleep_fire_total_wheel, 1, __ATOMIC_RELAXED);
    }
#endif
    __atomic_store_n(&task->sleep_expired, true, __ATOMIC_RELEASE);
}



void PosixTime::snapshot_reset() noexcept {
    // Issue #194: no in-kernel timer/timerfd/anchor state remains; keep
    // the tracker baseline alignment only.
    test::ResourceTracker::instance().track_posix_timer_reset();
    test::ResourceTracker::instance().track_posix_timerfd_reset();
}

#if CONFIG_PARK_DIAG
void PosixTime::posix_time_diag_sleep_get(uint64_t task_id,
                                          uint32_t generation,
                                          SleepDiagSnapshot &out) noexcept {
    out = SleepDiagSnapshot{};
    const SleepDiagRecord &rec = g_sleep_diag[task_id % kSleepDiagSlots];
    if (rec.task_id != task_id || rec.generation != generation) {
        return;
    }
    out.arm_tick = rec.arm_tick;
    out.arm_ns = rec.arm_ns;
    out.fire_tick = rec.fire_tick;
    out.fire_ns = rec.fire_ns;
    out.budget_ns = rec.budget_ns;
    out.task_id = rec.task_id;
    out.generation = rec.generation;
    out.fired = rec.fired;
}

void PosixTime::posix_time_diag_snapshot(SleepDiagSnapshot &out) noexcept {
    out = SleepDiagSnapshot{};
    out.arm_total = __atomic_load_n(&g_sleep_arm_total, __ATOMIC_RELAXED);
    out.fire_total = __atomic_load_n(&g_sleep_fire_total, __ATOMIC_RELAXED);
    out.drop_invalid =
        __atomic_load_n(&g_sleep_drop_invalid, __ATOMIC_RELAXED);
    out.drop_generation =
        __atomic_load_n(&g_sleep_drop_generation, __ATOMIC_RELAXED);
    out.drop_unarmed =
        __atomic_load_n(&g_sleep_drop_unarmed, __ATOMIC_RELAXED);
    out.fire_total_wheel =
        __atomic_load_n(&g_sleep_fire_total_wheel, __ATOMIC_RELAXED);
    for (uint64_t i = 0; i < 16; ++i) {
        out.latency_hist[i] =
            __atomic_load_n(&g_sleep_lat_hist[i], __ATOMIC_RELAXED);
    }
}
#endif


namespace timerfd {

namespace {

struct TimerfdShareRef {
    uint64_t current;
    uint32_t refs;
};

constexpr size_t kMaxShareRefs = 64;
sync::SpinLock g_share_refs_lock{sync::LockRank::Leaf};
TimerfdShareRef g_share_refs[kMaxShareRefs] = {};

// Match by timerfd slot index (low 32 bits of the packed tag): TIMER_SRV
// bumps the slot generation on every disarm, so every generation ever
// carried by a descriptor of the same slot must resolve to the latest
// published tag (chained disarm/dup transitions stay transitive).
bool share_ref_entry_matches(const TimerfdShareRef &e,
                             uint64_t tag) noexcept {
    return e.refs != 0 &&
           (e.current & 0xFFFFFFFFULL) == (tag & 0xFFFFFFFFULL);
}

void share_ref_retain(uint64_t tag) noexcept {
    if (tag == 0) {
        return;
    }
    sync::IrqSpinLockGuard guard(g_share_refs_lock);
    size_t free_idx = kMaxShareRefs;
    for (size_t i = 0; i < kMaxShareRefs; ++i) {
        if (share_ref_entry_matches(g_share_refs[i], tag)) {
            if (g_share_refs[i].refs < 0xFFFFFFFFU) {
                g_share_refs[i].refs++;
            }
            return;
        }
        if (g_share_refs[i].refs == 0 && free_idx == kMaxShareRefs) {
            free_idx = i;
        }
    }
    if (free_idx < kMaxShareRefs) {
        g_share_refs[free_idx].current = tag;
        g_share_refs[free_idx].refs = 2;
    }
}

uint64_t share_ref_resolve(uint64_t tag) noexcept {
    if (tag == 0) {
        return 0;
    }
    sync::IrqSpinLockGuard guard(g_share_refs_lock);
    for (size_t i = 0; i < kMaxShareRefs; ++i) {
        if (share_ref_entry_matches(g_share_refs[i], tag)) {
            return g_share_refs[i].current;
        }
    }
    return tag;
}

void share_ref_retag(uint64_t old_tag, uint64_t new_tag) noexcept {
    if (old_tag == 0 || new_tag == 0) {
        return;
    }
    if ((old_tag & 0xFFFFFFFFULL) != (new_tag & 0xFFFFFFFFULL)) {
        return;
    }
    sync::IrqSpinLockGuard guard(g_share_refs_lock);
    for (size_t i = 0; i < kMaxShareRefs; ++i) {
        if (share_ref_entry_matches(g_share_refs[i], old_tag)) {
            g_share_refs[i].current = new_tag;
            return;
        }
    }
}

bool share_ref_release(uint64_t tag, uint64_t &out_resolved) noexcept {
    out_resolved = tag;
    if (tag == 0) {
        return true;
    }
    sync::IrqSpinLockGuard guard(g_share_refs_lock);
    for (size_t i = 0; i < kMaxShareRefs; ++i) {
        if (share_ref_entry_matches(g_share_refs[i], tag)) {
            out_resolved = g_share_refs[i].current;
            if (g_share_refs[i].refs > 1) {
                g_share_refs[i].refs--;
                return false;
            }
            g_share_refs[i].current = 0;
            g_share_refs[i].refs = 0;
            return true;
        }
    }
    return true;
}

} // namespace





uint64_t resolve_tag(uint64_t tag) noexcept {
    return share_ref_resolve(tag);
}

void set_tag(uint64_t old_tag, uint64_t new_tag) noexcept {
    share_ref_retag(old_tag, new_tag);
}

void retain_tag(uint64_t tag) noexcept { share_ref_retain(tag); }

void close_tag(uint64_t tag, uint64_t owner_id, uint32_t owner_gen) noexcept {
    uint64_t resolved = 0;
    if (!share_ref_release(tag, resolved)) {
        return;
    }
    if (resolved == 0) {
        return;
    }
    const uint32_t slot = static_cast<uint32_t>(resolved & 0xFFFFFFFFULL);
    const uint32_t gen =
        static_cast<uint32_t>((resolved >> 32) & 0xFFFFFFFFULL);
    timer_srv::timerfd_disarm(slot, gen);
    (void)owner_id;
    (void)owner_gen;
}

} // namespace timerfd

} // namespace time
} // namespace kernel
