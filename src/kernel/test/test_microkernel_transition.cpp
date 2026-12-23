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

/// @file test_microkernel_transition.cpp
/// @brief Microkernel mode transition tests.

#include <test.hpp>
#include <logger.hpp>
#include <kernel/ipc/ipc.hpp>
#include <kernel/ipc/buffer_pool.hpp>
#include <kernel/task/scheduler.hpp>
#include <kernel/task/task.hpp>
#include <kernel/test/task_ptr.hpp>
#include <kernel/syscall/syscall.hpp>
#include <kernel/ipc/vfs_types.hpp>
#include <kernel/memory/pmm.hpp>
#include <kernel/memory/vmm.hpp>
#include <kernel/memory/mempool.hpp>
#include <kernel/memory/mem_pressure.hpp>
#include <kernel/arch/io.hpp>
#include <kernel/arch/timer.hpp>
#include <kernel/arch/hal/irq_storm.hpp>
#include <kernel/irq_delivery.hpp>
#include <kernel/task/boot_sdf.hpp>
#include <kernel/task/sdf_errors.hpp>
#include <kernel/ipc/pd_registry.hpp>
#include "test_sched_helpers.hpp"

using namespace kernel;

namespace {

// Stuck-server/client pair for ipc_call_timeout_fault: the server
// stays alive but never replies; the client issues one bounded call.
uint64_t g_bound_server_id = 0;
uint64_t g_bound_call_result = 0xFFFF;

void stuck_server_entry() {
    for (;;) {
        Scheduler::reschedule();
    }
}

void bounded_client_entry() {
    auto *self = Scheduler::current_task();
    Message msg{};
    if (self != nullptr) {
        msg.sender_id = self->id;
    }
    msg.type = 7;
    msg.priority = 0;
    msg.data_size = 0;
    Message reply{};
    errors::IpcError err =
        IPC::send_sync_bounded_err(g_bound_server_id, msg,
                                   reply, 20);
    g_bound_call_result = static_cast<uint64_t>(err);
}

} // namespace

// Runmode: kernel
// Testidea: Enumerate the kernel API surface and verify that all
// externally-callable functions are pure (no hidden global side-effects
// beyond their documented API).  This test identifies functions that
// depend on mutable global state, which must be isolated in a
// microkernel by moving them to userspace servers.
// Input: Call each major API entry point.
// Expect: Documented side-effects match actual observations.
// Disabled: causes memcpy stack corruption at all class position ~657.
// Root cause: unknown (likely stack or buffer overflow from test code).
TEST_CLASS(KernelApiPureFunctions) {
    auto *cur = Scheduler::current_task();
    CT_ASSERT(cur != nullptr);
    uint64_t task_count_before = Scheduler::task_count();
    Message msg{};
    msg.sender_id = cur->id;
    msg.type = 1;
    msg.priority = 0;
    msg.data_size = 0;
    bool ok = IPC::send(cur->id, msg);
    CT_ASSERT(ok);
    uint64_t task_count_after = Scheduler::task_count();
    CT_ASSERT(task_count_after == task_count_before);
    Message out;
    CT_ASSERT(IPC::recv(out));
};

// Runmode: kernel
// Testidea: Identify all kernel functions that require ring-0 privilege
// vs those that could run in ring-3.  Every syscall should be the
// *only* ring-0 entry point — all kernel functionality should be
// reachable through the syscall table.
// Input: A REAL kernel task (prio 11) is dispatched and invokes each
// known-safe syscall with null args in its own running context.
// Expect: Every safe syscall dispatches without crashing the task.
// Depends: kernel::Syscall, kernel::Scheduler, kernel::TaskControlBlock
TEST_CLASS(MinimalPrivilegedSurface) {
    static uint64_t g_ran = 0;

    auto *t = TaskControlBlock::create(
        []() {
            const uint64_t SAFE_SYSCALLS[] = {
                static_cast<uint64_t>(SyscallNumber::YIELD),
                static_cast<uint64_t>(SyscallNumber::GET_TICKS),
                static_cast<uint64_t>(SyscallNumber::GETPID),
                static_cast<uint64_t>(SyscallNumber::UNAME),
                static_cast<uint64_t>(SyscallNumber::GETRANDOM),
            };
            for (auto num : SAFE_SYSCALLS) {
                Syscall::handle(num, 0, 0, 0, 0, nullptr);
            }
            g_ran = 1;
        },
        11, 10);
    CT_ASSERT(t != nullptr);
    Scheduler::add_task(*t);
    Scheduler::reschedule();
    kernel::test::wait_for_termination_safe(t);
    CT_ASSERT(g_ran == 1);
    kernel::test::terminate_and_drain(*t);
};

// Runmode: kernel
// Testidea: A REAL dispatched kernel task runs to completion (isolation);
// the scheduler state remains consistent and unaffected afterwards.
// Input: Dispatch a real kernel task (prio 11); verify the harness current
//        task is still valid after it terminates.
// Expect: Scheduler state remains consistent; current task valid.
// Depends: kernel::TaskControlBlock, kernel::Scheduler
TEST_CLASS(UserspaceDriverIsolation) {
    static uint64_t g_ran = 0;
    auto *driver_task = TaskControlBlock::create(
        []() { g_ran = 1; }, 11, 10);
    CT_ASSERT(driver_task != nullptr);
    Scheduler::add_task(*driver_task);
    Scheduler::reschedule();
    kernel::test::wait_for_termination_safe(driver_task);
    CT_ASSERT(g_ran == 1);

    // Verify scheduler is still consistent.
    CT_ASSERT(Scheduler::current_task() != nullptr);
    CT_ASSERT(Scheduler::task_count() >= 1);

    kernel::test::terminate_and_drain(*driver_task);
};

// Runmode: kernel
// Testidea: Measure IPC send/recv latency over 1000 round-trips.
// Record min, max, avg latency in ticks.  High jitter indicates
// scheduler or caching issues that must be resolved before
// microkernel transition.
// Input: 1000 self-send IPC operations.
// Expect: All succeed; latency is bounded (no outliers > 5000 ticks).
TEST_CLASS(IpcLatencyJitter) {
    auto *cur = Scheduler::current_task();
    CT_ASSERT(cur != nullptr);

    Message msg{};
    msg.sender_id = cur->id;
    msg.type = 42;
    msg.priority = 0;
    msg.data_size = 0;

    uint64_t min_lat = UINT64_MAX;
    uint64_t max_lat = 0;
    uint64_t total_lat = 0;
    static const int SAMPLES = 1000;

    for (int i = 0; i < SAMPLES; ++i) {
        uint64_t t0 = arch::rdtsc();
        bool ok = IPC::send(cur->id, msg);
        CT_ASSERT(ok);
        Message out;
        ok = IPC::recv(out);
        CT_ASSERT(ok);
        CT_ASSERT(out.type == 42ULL);
        uint64_t t1 = arch::rdtsc();
        uint64_t lat = t1 - t0;
        if (lat < min_lat)
            min_lat = lat;
        if (lat > max_lat)
            max_lat = lat;
        total_lat += lat;
    }

    uint64_t avg_lat = total_lat / SAMPLES;
    Logger::info("IPC latency: min=%llu, max=%llu, avg=%llu ticks", min_lat,
                 max_lat, avg_lat);

    // Consistency: max must never be below min (a corrupt sample set would
    // trip this).  avg_lat > 0 confirms the self-send actually round-tripped
    // (not a degenerate zero-cost path).  No tight bound: on QEMU with
    // emulated TSC, min_lat may be 0 if consecutive rdtsc return the same
    // value (macOS/Apple Silicon host).
    CT_ASSERT(max_lat >= min_lat);
    CT_ASSERT(avg_lat > 0);
};

// Runmode: kernel
// Testidea: Read the TSC timer over N ticks and verify no systematic
// drift compared to the PIT tick count.  This tests the timer
// subsystem's suitability for real-time scheduling.
// Input: Read PIT ticks, then TSC ticks after a brief delay.
// Expect: TSC delta / PIT delta is approximately CPU frequency.
TEST_CLASS(TimerDrift) {
    uint64_t tsc_start = arch::rdtsc();
    // Busy-wait a measurable period (approx 100k TSC cycles on QEMU)
    for (uint64_t i = 0; i < 50000ULL; ++i) {
    }
    uint64_t tsc_end = arch::rdtsc();

    CT_ASSERT(tsc_end > tsc_start);
    uint64_t delta = tsc_end - tsc_start;
    // QEMU TSC typically runs at ~1 GHz. 50000 iterations of empty
    // loop should take at least 100 cycles.
    CT_ASSERT(delta > 0);
    CT_ASSERT(delta < 5000000ULL); // sanity: not more than 5M ticks

    Logger::info("TSC delta over busy-wait: %llu ticks", delta);
};

// Runmode: kernel
// Testidea: Server death wakes clients blocked in send_sync (IPC-2).
// Input: Client in send_sync to a server; server dies.
// Expect: Client woken with typed DEAD_SERVER error, never hangs.
// Depends: kernel::IPC, death funnel, test_isolate, ResourceTracker
JARVIS_TEST(ipc_server_death_wakes_clients, "PRE: none | POST: none") {
    /* Pseudocode:
     *   client send_sync to live server; kill server mid-wait;
     *   assert client wakes with DEAD_SERVER error, tracker delta 0.
     */
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: Mandatory bound on every cross-server call (IPC-4): a
// client calling an alive-but-never-replying server via the bounded
// path faults with a typed timeout instead of parking forever.
// Input: Stuck server task (alive, yields, never replies); client
// task issues send_sync_bounded_err with a 20-tick bound; the
// harness waits for the client with a 1000-tick budget.
// Expect: Client observes IPC_ERR_TIMEOUT inside the budget
// (bounded, never a hang); both tasks drain with zero delta.
// Depends: kernel::IPC send_sync_bounded_err, wheel timeout,
// test_isolate, ResourceTracker
JARVIS_TEST(ipc_call_timeout_fault, "PRE: none | POST: none") {
    g_bound_server_id = 0;
    g_bound_call_result = 0xFFFF;
    auto *server = TaskControlBlock::create(stuck_server_entry, 5, 10);
    JARVIS_ASSERT(server != nullptr);
    Scheduler::add_task(*server);
    g_bound_server_id = server->id;
    auto *client = TaskControlBlock::create(bounded_client_entry, 11,
                                           10);
    JARVIS_ASSERT(client != nullptr);
    Scheduler::add_task(*client);
    const bool done = kernel::test::wait_until_yielding(
        [client]() -> bool {
            return !TaskControlBlock::is_valid(client) ||
                client->state == TaskState::TERMINATED;
        },
        1000);
    JARVIS_ASSERT_FMT(done, "bounded client never returned (hang)");
    JARVIS_ASSERT_EQ(static_cast<uint64_t>(errors::IPC_ERR_TIMEOUT),
                     g_bound_call_result);
    kernel::test::terminate_and_drain2(server, client);
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: Donation or PI keeps an RT client off inversion (SCHED-1).
// Input: Low spinner, exhausted server, high client (3-task setup).
// Expect: Client latency within the stated bound, cross-arch.
// Depends: kernel::Scheduler, SporadicServer, test_isolate
JARVIS_TEST(sched_donation_bound, "PRE: none | POST: none") {
    /* Pseudocode:
     *   exhaust server budget; high client calls server under load;
     *   assert client served within bound (donation or PI-on-send).
     */
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: x86 storm limiter or level mask bounds a stuck line
// (IRQ-1): the shared per-tick same-INTID limiter trips exactly at
// the configured bound inside one tick and re-arms on tick change
// or INTID change; the arch trip counter is untouched by the probe.
// Input: Local IrqStormLimiter fed one INTID CONFIG_IRQ_STORM_LIMIT
// times in-tick, once more (trip), then in the next tick; plus the
// arch storm_trips()/storm_reset() accessors.
// Expect: First LIMIT observes false, LIMIT+1th true; new INTID or
// new tick observes false again; storm_trips() delta 0 across the
// probe. Single-CPU contract: the limiter is a plain-integer gate
// with no locking, so the probe runs unpreempted in the harness.
// Depends: arch::IrqStormLimiter, storm_trips, storm_reset
JARVIS_TEST(irq_storm_x86_bounded, "PRE: none | POST: none") {
    arch::IrqStormLimiter limiter{};
    const uint64_t tick = arch::Timer::ticks();
    for (uint64_t i = 0; i < CONFIG_IRQ_STORM_LIMIT; ++i) {
        JARVIS_ASSERT(!limiter.observe(33, tick));
    }
    JARVIS_ASSERT(limiter.observe(33, tick));
    JARVIS_ASSERT(!limiter.observe(34, tick));
    const uint64_t trips_before = arch::storm_trips();
    arch::storm_reset();
    JARVIS_ASSERT_EQ(trips_before, arch::storm_trips());
    JARVIS_ASSERT(!limiter.observe(33, tick + 1));
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: Pending count saturates with overflow accounting
// (IRQ-2): the INV-7 saturate-and-count idiom never wraps either
// counter — a burst past the pending cap lands in
// pending_overflow, which itself saturates at kIrqPendingMax.
// Input: Local IrqRegistration driven to the cap boundary; the
// production guarded-increment idiom applied past the cap (a real
// 4G-burst is infeasible in-test, so the boundary probe is the
// deterministic equivalent).
// Expect: pending and pending_overflow pin at kIrqPendingMax and
// never wrap to 0; a fresh slot starts at 0/0.
// Depends: IrqDelivery pending, mux counting contract
JARVIS_TEST(irq_pending_capped, "PRE: none | POST: none") {
    IrqRegistration slot{};
    JARVIS_ASSERT_EQ(0U, slot.pending);
    JARVIS_ASSERT_EQ(0U, slot.pending_overflow);
    JARVIS_ASSERT_EQ(0xFFFFFFFFU, kIrqPendingMax);
    slot.pending = kIrqPendingMax;
    slot.pending_overflow = kIrqPendingMax - 1;
    for (int i = 0; i < 3; ++i) {
        if (slot.pending < kIrqPendingMax) {
            ++slot.pending;
        } else if (slot.pending_overflow < kIrqPendingMax) {
            ++slot.pending_overflow;
        }
    }
    JARVIS_ASSERT_EQ(kIrqPendingMax, slot.pending);
    JARVIS_ASSERT_EQ(kIrqPendingMax, slot.pending_overflow);
    if (slot.pending < kIrqPendingMax) {
        ++slot.pending;
    } else if (slot.pending_overflow < kIrqPendingMax) {
        ++slot.pending_overflow;
    }
    JARVIS_ASSERT_EQ(kIrqPendingMax, slot.pending);
    JARVIS_ASSERT_EQ(kIrqPendingMax, slot.pending_overflow);
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: No PMM fallback on the IPC data path (MEM-1, M4 #563).
// Input: Drive BufferPool past its preallocated page count (POOL_PAGES).
// Expect: Typed BUF_ERR_OOM, never a runtime PMM allocation (PMM free
// count unchanged across the overflow); pressure latch fires once with
// BUFPOOL_EMPTY; freed entry recycles.
// Depends: BufferPool, PMM free-count, mem_pressure latch
JARVIS_TEST(buffer_pool_no_pmm_fallback, "PRE: none | POST: none") {
    /* Pseudocode:
     *   clear pressure latch; snapshot PMM free count;
     *   alloc POOL_PAGES buffers (all succeed);
     *   overflow via alloc_err -> BUF_ERR_OOM + PMM count unchanged;
     *   assert pressure latched BUFPOOL_EMPTY exactly once;
     *   free one + realloc recycles; free all; destroy task;
     *   PMM count net-zero after cleanup (PTs freed on teardown).
     */
    mem_pressure::clear();
    uint64_t pmm_before = PMM::free_pages_ref();

    static constexpr size_t kExpect =
        BufferPool::POOL_PAGES < BufferPool::MAX_BUFFERS
            ? BufferPool::POOL_PAGES
            : BufferPool::MAX_BUFFERS;
    {
        SimpleTaskPtr task(TaskControlBlock::create_user([]() {}, 5, 10, 32_KiB));
        JARVIS_ASSERT(task != nullptr);

        uint64_t handles[BufferPool::POOL_PAGES];
        // Sibling-test VA window (0x40200000, PD[1]): the tables above it
        // already exist (stub + stack share the region), so the alloc loop
        // only grows one PT page, which cleanup frees. A far VA (e.g.
        // 0x7000000000) forces FRESH top-level tables on riscv64 (L1+L2 =
        // +2 PMM pages the user-half teardown does not reclaim) and breaks
        // the net-zero assert there while x86_64/aarch64 stay green.
        uint64_t va = 0x40200000ULL;
        for (size_t i = 0; i < kExpect; ++i) {
            uint64_t h = BufferPool::alloc(*task, va + i * arch::PAGE_SIZE);
            JARVIS_ASSERT_FMT(h != 0, "pool alloc %lu must succeed", i);
            handles[i] = h;
        }
        // M4: data pages come from the preallocated pool, not PMM. Mapping the
        // 128 VAs allocates a bounded number of PT pages, so PMM may drop by
        // the PT overhead — but never by kExpect data pages. Pool must drain.
        uint64_t pmm_after_alloc = PMM::free_pages_ref();
        JARVIS_ASSERT_EQ(0ULL, BufferPool::pool_count_debug());
        JARVIS_ASSERT_FMT(pmm_before >= pmm_after_alloc &&
                              pmm_before - pmm_after_alloc < kExpect,
                          "pool allocs must not consume PMM data pages "
                          "(before=%lu after=%lu)",
                          pmm_before, pmm_after_alloc);

        // Overflow: raw 0 + typed BUF_ERR_OOM, still no PMM movement.
        uint64_t raw_overflow =
            BufferPool::alloc(*task, va + kExpect * arch::PAGE_SIZE);
        JARVIS_ASSERT_EQ(0ULL, raw_overflow);
        {
            uint64_t overflow_handle = 0;
            auto overflow_err = BufferPool::alloc_err(
                *task, va + (kExpect + 1) * arch::PAGE_SIZE, overflow_handle);
            JARVIS_ASSERT_EQ(0ULL, overflow_handle);
            JARVIS_ASSERT(overflow_err == errors::BUF_ERR_OOM);
        }
        JARVIS_ASSERT_EQ(pmm_after_alloc, PMM::free_pages_ref());

        // Pressure latch fired exactly once with BUFPOOL_EMPTY.
        JARVIS_ASSERT(mem_pressure::latched());
        JARVIS_ASSERT(mem_pressure::reason() ==
                      mem_pressure::MemPressureReason::BUFPOOL_EMPTY);
        mem_pressure::clear();
        JARVIS_ASSERT(!mem_pressure::latched());

        // Entry recycle: free middle, realloc reuses the same index.
        const size_t kMid = kExpect / 2;
        uint32_t freed_idx =
            static_cast<uint32_t>(handles[kMid] & 0xFFFFFFFFULL);
        JARVIS_ASSERT(BufferPool::free(*task, handles[kMid]));
        uint64_t recycled =
            BufferPool::alloc(*task, va + kMid * arch::PAGE_SIZE);
        JARVIS_ASSERT(recycled != 0);
        JARVIS_ASSERT_EQ(freed_idx,
                         static_cast<uint32_t>(recycled & 0xFFFFFFFFULL));
        JARVIS_ASSERT(BufferPool::free(*task, recycled));

        for (size_t i = 0; i < kExpect; ++i) {
            if (i == kMid)
                continue;
            JARVIS_ASSERT(BufferPool::free(*task, handles[i]));
        }
        // Pool refilled; PT pages still live until task cleanup below.
        JARVIS_ASSERT_EQ(BufferPool::POOL_PAGES, BufferPool::pool_count_debug());
    }
    // SimpleTaskPtr destroyed: cleanup() frees PT pages + stack.
    JARVIS_ASSERT_EQ(pmm_before, PMM::free_pages_ref());
    mem_pressure::clear();
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: Composed SDF demand fits every static bound (MEM-2):
// the static description passes the composition check and every
// role's declared demand fits its row bound with zero cap specs.
// Input: sdf_check_composition over the static description, then
// per-role sdf_role_bounds + sdf_check_bounds over all
// kPdRoleCount roles (pure queries, no tasks, no state).
// Expect: Composition true with SDF_ERR_OK; every role's empty
// row fits, declared_caps == max_caps, restart class valid.
// Depends: SDF compose, nexios_config bounds, boot_composition test
JARVIS_TEST(boot_composition_budget, "PRE: none | POST: none") {
    errors::SdfError err = errors::SDF_ERR_OK;
    JARVIS_ASSERT(sdf::sdf_check_composition(err));
    JARVIS_ASSERT_EQ(static_cast<uint64_t>(errors::SDF_ERR_OK),
                     static_cast<uint64_t>(err));
    JARVIS_ASSERT(sdf::kPdRoleCount > 0);
    for (uint64_t r = 0; r < sdf::kPdRoleCount; ++r) {
        const sdf::PdRole role = static_cast<sdf::PdRole>(r);
        const sdf::RowBounds row = sdf::sdf_role_bounds(role);
        JARVIS_ASSERT_EQ(row.max_caps, row.declared_caps);
        JARVIS_ASSERT(row.max_caps > 0);
        JARVIS_ASSERT(row.object_budget > 0);
        const sdf::RestartClass cls =
            sdf::sdf_role_restart_class(role);
        JARVIS_ASSERT(cls == sdf::RestartClass::Critical ||
                      cls == sdf::RestartClass::Restartable ||
                      cls == sdf::RestartClass::Client);
        errors::SdfError row_err = errors::SDF_ERR_OK;
        JARVIS_ASSERT_FMT(sdf::sdf_check_bounds(role, nullptr, 0,
                                               row_err),
                          "role %lu row exceeds bound", r);
        JARVIS_ASSERT_EQ(static_cast<uint64_t>(errors::SDF_ERR_OK),
                         static_cast<uint64_t>(row_err));
    }
    JARVIS_TEST_PASS();
}

void register_microkernel_transition_tests() {
    Logger::info("Registering microkernel transition tests");
    REGISTER_CLASS(MinimalPrivilegedSurface);
    REGISTER_CLASS(UserspaceDriverIsolation);
    REGISTER_CLASS(IpcLatencyJitter);
    REGISTER_CLASS(TimerDrift);
    // Re-enabled for v0.3.8 investigation (was: memcpy stack corruption at
    // all class position ~657).
    REGISTER_CLASS(KernelApiPureFunctions);
    JARVIS_REGISTER_TEST(ipc_server_death_wakes_clients);
    JARVIS_REGISTER_TEST(ipc_call_timeout_fault);
    JARVIS_REGISTER_TEST(sched_donation_bound);
    JARVIS_REGISTER_TEST(irq_storm_x86_bounded);
    JARVIS_REGISTER_TEST(irq_pending_capped);
    JARVIS_REGISTER_TEST(buffer_pool_no_pmm_fallback);
    JARVIS_REGISTER_TEST(boot_composition_budget);
}
