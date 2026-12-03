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

/// @file test.cpp
/// @brief Kernel test framework implementation.

#include <test.hpp>
#include <logger.hpp>
#include <string.hpp>
#include <kernel/core/global_state.hpp>
#include <kernel/task/scheduler.hpp>
#include <kernel/test/park_seam.hpp>
#include <kernel/arch/hal/irq_guard.hpp>
#include <kernel/daemon/daemon_mgr.hpp>
#include <kernel/memory/pmm.hpp>
#include <kernel/test/test_isolate.hpp>
#include <kernel/test/test_cleanup.hpp>
#include <kernel/test/test_watchdog.hpp>
#include <kernel/vfs/vfsd.hpp>
#include <kernel/driver/iocd.hpp>
#include <kernel/arch/io.hpp>
#include <kernel/arch/qemu_debugcon.hpp>
#include <kernel/arch/timer.hpp>
#include <kernel/arch/timer.hpp>

#ifdef CONFIG_PROFILING
#include <kernel/profiling/sampler.hpp>
#endif
#if defined(CONFIG_PROFILING) || defined(CONFIG_COVERAGE) || \
    defined(CONFIG_GCOV_LINE)
#include <kernel/gcov/gcov_handler.hpp>
#endif

namespace kernel {
namespace test {

TestCase Registry::tests_[MAX_TESTS];
size_t Registry::count_ = 0;
size_t Registry::passed_ = 0;
size_t Registry::failed_ = 0;
size_t Registry::test_count_ = 0;
size_t Registry::test_failed_ = 0;
ClassSection Registry::sections_[MAX_CLASSES] = {};
size_t Registry::class_count_ = 0;
size_t Registry::expected_count_ = 0;
const char *Registry::current_name_ = nullptr;

// Issue #359 P0: TSC at run start (raw_counter never rewinds, unlike
// Timer::ticks_ which snapshot_restore rewinds after every test).
// Set by every run_* entry point next to its start_ns sample.
static uint64_t g_run_start_tsc = 0;

// PfA-A: the harness injects one TestContext so the scheduler's ISR-visible
// test flags live here (not as scheduler globals).  Production boots with
// Scheduler::get_test_context() == nullptr.
static TestContext g_test_context;
static bool g_test_context_injected = false;

void set_kernel_entry_ns() {
    kernel::gs::set_kernel_entry_ns();
}

void Registry::init() {
    count_ = 0;
    passed_ = 0;
    failed_ = 0;
    test_count_ = 0;
    test_failed_ = 0;
    expected_count_ = 0;
}

void Registry::register_test(const TestCase& tc) {
    if (count_ >= MAX_TESTS) {
        Logger::error("Test registry full (%d tests)", MAX_TESTS);
        return;
    }
    tests_[count_++] = tc;
}

const TestCase* Registry::tests() { return tests_; }
size_t Registry::count() { return count_; }
size_t Registry::class_count() { return class_count_; }
const ClassSection* Registry::class_section(size_t i) {
    return (i < class_count_) ? &sections_[i] : nullptr;
}

void Registry::record_failure(const char* file, int line, const char* expr) {
    ++failed_;
    Logger::error("[TEST:FAIL] %s:%d: %s", file, line, expr);
}

void Registry::record_failure_fmt(const char* file, int line, const char* fmt, ...) {
    ++failed_;
    Logger::raw_write("\033[1;31m[TEST:FAIL] \033[0m");
    Logger::raw_write(file);
    Logger::raw_write(":");
    Logger::print_dec(line);
    Logger::raw_write(": ");
    __va_list args;
    va_start(args, fmt);
    Logger::vprint_raw(fmt, args);
    va_end(args);
    Logger::raw_write("\n");
}

void Registry::record_success() {
    ++passed_;
}

void Registry::record_test(bool passed) {
    ++test_count_;
    if (!passed) ++test_failed_;
}

void Registry::record_class_section(const char* name, size_t start, size_t count) {
    if (class_count_ >= MAX_CLASSES) return;
    sections_[class_count_].name  = name;
    sections_[class_count_].start = start;
    sections_[class_count_].count = count;
    ++class_count_;
}

void Registry::set_current_test_name(const char* name) { current_name_ = name; }

const char* Registry::current_test_name() { return current_name_; }

// Tag a task's `name` with the origin test case (and optional role tag) so that
// any leaked/orphaned task printed by the scheduler dump is traceable to the
// test that created it.  Truncates safely to CONFIG_TASK_NAME_LEN.
static void tag_task_name(TaskControlBlock& task, const char* tag) {
    const char* test = Registry::current_test_name();
    if (!test)
        return; // no active test — leave the default "task_N" name
    char buf[CONFIG_TASK_NAME_LEN];
    size_t pos = 0;
    if (tag) {
        for (const char* p = tag; *p && pos < CONFIG_TASK_NAME_LEN - 1; ++p)
            buf[pos++] = *p;
        if (pos < CONFIG_TASK_NAME_LEN - 1)
            buf[pos++] = ':';
    }
    for (const char* p = test; *p && pos < CONFIG_TASK_NAME_LEN - 1; ++p)
        buf[pos++] = *p;
    buf[pos] = '\0';
    __builtin_memcpy(task.name, buf, pos + 1);
}

TaskControlBlock* create_named_task(void (*entry)(), uint64_t priority,
                                     uint64_t period_ticks, const char* tag) {
    TaskControlBlock* t = TaskControlBlock::create(entry, priority, period_ticks);
    if (t)
        tag_task_name(*t, tag);
    return t;
}

void add_task_named(TaskControlBlock& task, const char* tag) {
    tag_task_name(task, tag);
    Scheduler::add_task(task);
}

void Registry::reset() {
    passed_ = 0;
    failed_ = 0;
    test_count_ = 0;
    test_failed_ = 0;
    expected_count_ = 0;
}

void Registry::clear() {
    count_ = 0;
    passed_ = 0;
    failed_ = 0;
    test_count_ = 0;
    test_failed_ = 0;
    expected_count_ = 0;
    class_count_ = 0;
}

size_t Registry::passed() { return passed_; }
size_t Registry::failed() { return failed_; }
size_t Registry::total() { return passed_ + failed_; }
size_t Registry::test_count() { return test_count_; }
size_t Registry::test_passed() { return test_count_ - test_failed_; }
size_t Registry::test_failed() { return test_failed_; }

void Registry::set_expected_count(size_t n) { expected_count_ = n; }
size_t Registry::expected_count() { return expected_count_; }

static void append_leak_detail(const ResourceCounters& before, const ResourceCounters& after) {
    struct LeakItem {
        const char* name;
        size_t before_val;
        size_t after_val;
    };
    LeakItem items[] = {
        {"MemPool0", before.mempool_used[0], after.mempool_used[0]},
        {"PMM", before.pmm_pages_used, after.pmm_pages_used},
        {"Tasks", before.tasks, after.tasks},
        {"BufPool", before.bufpool_entries, after.bufpool_entries},
        {"MsgQueues", before.msg_queues, after.msg_queues},
        {"Notifies", before.notifies, after.notifies},
        {"EventGroups", before.event_groups, after.event_groups},
        {"Drivers", before.drivers, after.drivers},
        {"PipeBufs", before.pipe_buffers, after.pipe_buffers},
        {"VNodes", before.vnodes, after.vnodes},
        {"OpenFDs", before.open_fds, after.open_fds},
    };
    bool first = true;
    for (auto& item : items) {
        if (item.after_val != item.before_val) {
            if (first) {
                Logger::raw_write(" [LEAK: ");
                first = false;
            } else {
                Logger::raw_write(", ");
            }
            Logger::raw_write(item.name);
            Logger::raw_write(" ");
            int diff = (int)item.after_val - (int)item.before_val;
            if (diff >= 0) {
                Logger::raw_write("+");
                Logger::print_dec(diff);
            } else {
                Logger::raw_write("-");
                Logger::print_dec(-diff);
            }
        }
    }
    if (!first) {
        Logger::raw_write("]");
    }
}

// ---- Fixed-column test table ----
// Per-test S: lines render as an aligned table (CLASS / TEST / N/M /
// RESULT).  Widths cover every registered id with headroom (longest
// aggregate/special class: 16; longest test id measured: 58).  Overflow
// never truncates — the field just runs long, so FAIL lines stay fully
// greppable.  The `S: ` prefix and the `n/m: PASS|FAIL [LEAK: ...]`
// tokens are unchanged (docs grep them; the harness keys on serial
// growth plus the byte-stable TEST SUMMARY block below).
static constexpr size_t kTableClassWidth = 18;
static constexpr size_t kTableTestWidth = 62;
static constexpr size_t kTableCountWidth = 9;

static void table_write_char(char c) {
    // Logger::putchar is private; single-char raw_write instead.
    char tmp[2] = {c, '\0'};
    Logger::raw_write(tmp);
}

static void table_write_padded(const char* s, size_t width) {
    size_t n = 0;
    while (s[n] != '\0' && n < width) {
        table_write_char(s[n]);
        ++n;
    }
    while (n < width) {
        table_write_char(' ');
        ++n;
    }
}

static void table_write_count(size_t num, size_t total) {
    char num_buf[32];
    int pos = 0;
    size_t v = num;
    if (v == 0) num_buf[pos++] = '0';
    else {
        char rev[32];
        int rp = 0;
        while (v > 0) { rev[rp++] = '0' + (v % 10); v /= 10; }
        while (rp > 0) num_buf[pos++] = rev[--rp];
    }
    num_buf[pos++] = '/';
    v = total;
    if (v == 0) num_buf[pos++] = '0';
    else {
        char rev[32];
        int rp = 0;
        while (v > 0) { rev[rp++] = '0' + (v % 10); v /= 10; }
        while (rp > 0) num_buf[pos++] = rev[--rp];
    }
    num_buf[pos] = '\0';
    size_t len = static_cast<size_t>(pos);
    for (size_t i = len; i < kTableCountWidth; ++i) {
        table_write_char(' ');
    }
    Logger::raw_write(num_buf);
}

static void print_table_header() {
    Logger::raw_write("   ");
    table_write_padded("CLASS", kTableClassWidth);
    Logger::raw_write(" ");
    table_write_padded("TEST", kTableTestWidth);
    Logger::raw_write(" ");
    for (size_t i = 3; i < kTableCountWidth; ++i) table_write_char(' ');
    Logger::raw_write("N/M: RESULT\n");
    Logger::raw_write("   ");
    for (size_t i = 0; i < kTableClassWidth; ++i) table_write_char('-');
    Logger::raw_write(" ");
    for (size_t i = 0; i < kTableTestWidth; ++i) table_write_char('-');
    Logger::raw_write(" ");
    for (size_t i = 0; i < kTableCountWidth; ++i) table_write_char('-');
    Logger::raw_write(": ------\n");
}

static void print_test_header(const TestCase& tc, const char* test_class, size_t test_num, size_t total_tests) {
    Logger::raw_write("S: ");
    table_write_padded((test_class != nullptr) ? test_class : "", kTableClassWidth);
    Logger::raw_write(" ");
    // suite::name, truncated defensively at the column width (never
    // reached in practice: longest registered id is 58).
    size_t w = 0;
    while (tc.suite[w] != '\0' && w < kTableTestWidth) {
        table_write_char(tc.suite[w]);
        ++w;
    }
    if (tc.suite[0] != '\0' && w < kTableTestWidth) {
        Logger::raw_write("::");
        w += 2;
    }
    size_t n = 0;
    while (tc.name[n] != '\0' && w < kTableTestWidth) {
        table_write_char(tc.name[n]);
        ++n;
        ++w;
    }
    while (w < kTableTestWidth) {
        table_write_char(' ');
        ++w;
    }
    Logger::raw_write(" ");
    table_write_count(test_num, total_tests);
    Logger::raw_write(": ");
}

static void run_one(const TestCase& tc, const char* test_class, size_t test_num, size_t total_tests) {
    ResourceCounters before_rsrc = {};
    kernel::test::ResourceTracker::instance().capture(before_rsrc);
    size_t before_fail = Registry::failed();

    // #578 park-test seam (DEBUG-only opt-in per test). The scope arms
    // before the body and disarms before the after_rsrc capture; the
    // armed window never crosses a test boundary (snapshot_restore
    // asserts the same). A flagged test in a build without the seam
    // (release) is a harness error, recorded — never silently skipped.
    // #556 direct-switch seam: same discipline; both flags may combine
    // (park scope outer, direct scope inner).
    const bool want_seam =
        (tc.flags & kernel::test::TF_PARK_DEPTH0) != 0;
    const bool want_direct =
        (tc.flags & kernel::test::TF_DIRECT_DEPTH0) != 0;
    auto run_body = [&]() {
        if (tc.factory) {
            TestBase* t = tc.factory();
            t->execute();
            delete t;
        } else {
            tc.func();
        }
    };
    if (want_seam && !kernel::test::park_seam_supported()) {
        Registry::record_failure("run_one", 0, "TF_PARK_DEPTH0 without seam");
    } else if (want_direct && !kernel::test::direct_seam_supported()) {
        Registry::record_failure("run_one", 0,
                                 "TF_DIRECT_DEPTH0 without seam");
    } else if (want_seam || want_direct) {
        const uint64_t seam_depth_entry = arch::irq_guard_depth_own();
        if (want_seam) {
            kernel::test::ParkSeamScope seam;
            if (!seam.armed()) {
                Registry::record_failure("run_one", 0,
                                         "park seam failed to arm");
            } else if (want_direct) {
                kernel::test::DirectSeamScope direct_seam;
                if (!direct_seam.armed()) {
                    Registry::record_failure("run_one", 0,
                                             "direct seam failed to arm");
                } else {
                    run_body();
                }
                if (kernel::test::direct_seam_active()) {
                    Registry::record_failure("run_one", 0,
                                             "direct seam leaked armed");
                }
            } else {
                run_body();
            }
        } else {
            kernel::test::DirectSeamScope seam;
            if (!seam.armed()) {
                Registry::record_failure("run_one", 0,
                                         "direct seam failed to arm");
            } else {
                run_body();
            }
        } // dtors disarm here, before the after_rsrc capture below
        if (kernel::test::park_seam_active()) {
            Registry::record_failure("run_one", 0, "park seam leaked armed");
        }
        if (kernel::test::direct_seam_active()) {
            Registry::record_failure("run_one", 0,
                                     "direct seam leaked armed");
        }
        if (arch::irq_guard_depth_own() != seam_depth_entry) {
            Registry::record_failure("run_one", 0,
                                     "seam depth not restored");
        }
    } else if (tc.factory) {
        TestBase* t = tc.factory();
        t->execute();
        delete t;
    } else {
        tc.func();
    }

    ResourceCounters after_rsrc = {};
    kernel::test::ResourceTracker::instance().capture(after_rsrc);

    bool passed = (Registry::failed() == before_fail);

    print_test_header(tc, test_class, test_num, total_tests);
    Logger::raw_write(passed ? "PASS" : "FAIL");
    if (!passed) {
        append_leak_detail(before_rsrc, after_rsrc);
    }
    Logger::raw_write("\n");

    Registry::record_test(passed);
}

static const char* get_test_class(size_t test_index) {
    for (size_t ci = 0; ci < Registry::class_count(); ++ci) {
        auto* cs = Registry::class_section(ci);
        if (cs && test_index >= cs->start && test_index < cs->start + cs->count) {
            return cs->name;
        }
    }
    return "";
}

void run_all() {
    Registry::reset();
    size_t n = Registry::count();
    if (n == 0) {
        Logger::warn("No tests registered");
        return;
    }

    Logger::info("[TEST:RUN] Running %d test(s)", n);
    print_table_header();

    uint64_t start_ns = arch::Timer::ns();
    g_run_start_tsc = arch::Timer::raw_counter();

    for (size_t i = 0; i < n; ++i) {
        auto& tc = Registry::tests()[i];
        const char* test_class = get_test_class(i);

        kernel::test::watchdog_arm(30000, tc.name);
        run_one(tc, test_class, i + 1, n);
        kernel::test::watchdog_disarm();
    }

    uint64_t end_ns = arch::Timer::ns();
    print_report(start_ns, end_ns);
}

void run_safe() {
    Registry::reset();
    size_t n = Registry::count();
    if (n == 0) {
        Logger::warn("No tests registered");
        return;
    }

    Logger::info("[TEST:RUN] Running test(s) (safe mode)");
    print_table_header();

    uint64_t start_ns = arch::Timer::ns();
    g_run_start_tsc = arch::Timer::raw_counter();
    size_t run_index = 0;

    for (size_t i = 0; i < n; ++i) {
        auto& tc = Registry::tests()[i];
        if (tc.flags & TF_USER) continue;
        if (!(tc.flags & TF_RELEASE)) continue;

        ++run_index;
        const char* test_class = get_test_class(i);

        run_one(tc, test_class, run_index, n);
    }

    uint64_t end_ns = arch::Timer::ns();
    print_report(start_ns, end_ns);
}

void run_filtered(uint8_t required_flags, bool use_isolation) {
    Registry::reset();
    size_t n = Registry::count();
    if (n == 0) {
        Logger::warn("No tests registered");
        // Issue #381: the harness watches the debugcon stream, but Logger
        // routes to UART while the suite is inactive (set_test_active
        // happens below, after this early return).  Mirror the notice to
        // the debugcon so the empty-class detector can see it (no-op off
        // x86_64, where the harness already watches serial).
        arch::QemuDebugcon::write("No tests registered\n");
        return;
    }

    size_t run_count = 0;
    Logger::info("[TEST:RUN] Running filtered test(s) (flags=%u)", (unsigned)required_flags);

    // Pre-count tests matching the filter — this is the expected count.
    // If post-run test_count_ differs, tests were silently lost.
    size_t expected = 0;
    for (size_t i = 0; i < n; ++i) {
        auto& tc = Registry::tests()[i];
        if (tc.flags & TF_USER) continue;
        if (required_flags && !(tc.flags & required_flags)) continue;
        if (kernel::gs::get_filter_bench() && (tc.flags & TF_BENCH)) continue;
        ++expected;
    }
    Registry::set_expected_count(expected);

    // PfA-A: inject the test context and mark the suite active BEFORE the
    // pre-suite window (ensure_monitor spawns the prio-127 deadline monitor at
    // line ~394; snapshot_create follows).  is_test_active() gates the on_tick
    // monitor-wake via harness_owns_lifecycle(): while it is false the monitor
    // is woken every tick and can starve the prio-10 harness before it reaches
    // set_test_active(true) — a self-sustaining pre-suite stall under load
    // (issues #280/#299: init READY+enqueued but never dispatched; tick
    // counters prove ticks/switch_to_task run).  Marking the suite active here
    // closes that window so the captured baseline is also quiescent.  The
    // per-snapshot_restore re-set below remains (harmless, defensive).
    if (!g_test_context_injected) {
        g_test_context = TestContext{};
        Scheduler::set_test_context(&g_test_context);
        g_test_context_injected = true;
    }
    Scheduler::set_test_active(true);

    // Pre-condition: ensure deadline-monitor task exists before snapshot
    // sizing, so the monitor is counted in the task count from the start.
#if CONFIG_DEADLINE_MONITOR_TASK
    Scheduler::ensure_monitor();
#endif

    // Take a snapshot of the entire kernel state before the first test so
    // we can restore it between individual tests (full isolation).
    bool snapshot_ok = false;
    if (use_isolation && n > 0) {
        snapshot_ok = kernel::test::snapshot_create();
        if (!snapshot_ok) {
            Logger::warn("Test snapshot creation failed — isolation disabled");
        }
    }

    uint64_t start_ns = arch::Timer::ns();
    g_run_start_tsc = arch::Timer::raw_counter();
    Logger::raw_write("[TEST_START] ns=");
    Logger::print_dec(start_ns);
    Logger::raw_write("\n");
    print_table_header();

    for (size_t i = 0; i < n; ++i) {
        auto& tc = Registry::tests()[i];
        // Match: if required_flags is 0 (debug), run all non-user tests.
        // If required_flags has TF_RELEASE set, run only tests with TF_RELEASE.
        if (tc.flags & TF_USER) continue;
        if (required_flags && !(tc.flags & required_flags)) continue;
        if (kernel::gs::get_filter_bench() && (tc.flags & TF_BENCH)) continue;

        for (size_t ci = 0; ci < Registry::class_count(); ++ci) {
            auto* cs = Registry::class_section(ci);
            if (cs && i == cs->start) {
                Logger::raw_write("\n--- ");
                Logger::raw_write(cs->name);
                Logger::raw_write(" ---\n");
            }
        }

        ++run_count;
        const char* test_class = get_test_class(i);

        // Arm the per-test watchdog (30 seconds = 30000 ticks at 1 kHz)
        char wd_name[128];
        int wp = 0;
        const char* ws = tc.suite;
        while (*ws && wp < 60) wd_name[wp++] = *ws++;
        if (wp > 0 && tc.suite[0]) { wd_name[wp++] = ':'; wd_name[wp++] = ':'; }
        ws = tc.name;
        while (*ws && wp < 126) wd_name[wp++] = *ws++;
        wd_name[wp] = '\0';
        kernel::test::watchdog_check_inline();
        kernel::test::watchdog_arm(30000, wd_name);

        Logger::info("[RUN_PRE] vfsd_pid=%u iocd_pid=%u",
                     kernel::vfsd::get_vfsd_pid(), kernel::iocd::get_iocd_pid());
        run_one(tc, test_class, run_count, expected);

        kernel::test::watchdog_disarm();
        kernel::test::watchdog_check_inline();

        // Restore the snapshot after each test so the next test starts
        // from a clean slate (tasks, memory, daemons, page tables).
        if (snapshot_ok) {
            char test_buf[128];
            int pos = 0;
            const char* s = tc.suite;
            while (*s && pos < 120) test_buf[pos++] = *s++;
            if (pos > 0 && tc.suite[0]) { test_buf[pos++] = ':'; test_buf[pos++] = ':'; }
            s = tc.name;
            while (*s && pos < 126) test_buf[pos++] = *s++;
            test_buf[pos] = '\0';
            kernel::test::snapshot_restore(test_buf);
            // Defensive re-assert: run_filtered now sets the test context and
            // test_active BEFORE snapshot_create(), so the suite is already
            // marked active across the restore.  Kept so a future reorder
            // cannot silently re-open the pre-suite monitor-wake starvation
            // (issues #280/#299).
            Scheduler::set_test_active(true);
        }
    }

    uint64_t end_ns = arch::Timer::ns();

    if (snapshot_ok) {
        kernel::test::snapshot_destroy();
        kernel::test::reload_daemon_tasks();
        kernel::daemon::restart_stale_daemons();
    } else {
        kernel::test::test_cleanup_all();
    }

    if (run_count == 0) {
        Logger::warn("No tests matched flags 0x%x", required_flags);
    }

#ifdef CONFIG_PROFILING
    // Dump profiling samples at the end of the test class
    kernel::test::profiling_dump_samples();
#endif

    print_report(start_ns, end_ns);

    Scheduler::set_test_active(false);

    // Drain serial TX FIFO so the full test report is flushed to the
    // expect script before QEMU exits (fixes BUGS.md #012).
    {
        static constexpr uint16_t COM1       = 0x3F8;
        static constexpr uint16_t COM1_LSR   = 0x3FD;
        // Write a final newline so any buffered line is emitted.
        while ((arch::inb(COM1_LSR) & 0x20) == 0) { }
        arch::outb(COM1, '\n');
        while ((arch::inb(COM1_LSR) & 0x20) == 0) { }
        arch::outb(COM1, '\r');
        // Wait for THR empty (bit 5) then TSR empty (bit 6).
        while ((arch::inb(COM1_LSR) & 0x20) == 0) { }
        while ((arch::inb(COM1_LSR) & 0x40) == 0) { }
    }
}

void run_debug() {
    run_filtered(0, true);
}

void run_benchmarks() {
    run_filtered(TF_BENCH, true);
}

void run_release() {
    run_filtered(TF_RELEASE, false);
}

[[noreturn]] void shutdown_kernel(uint64_t result) {
    // Disable interrupts so no timer/IRQ can fire and produce more
    // serial output after the summary.
    arch::cli();
    // Drain serial TX FIFO before signalling QEMU to exit.
    {
        static constexpr uint16_t COM1       = 0x3F8;
        static constexpr uint16_t COM1_LSR   = 0x3FD;
        while ((arch::inb(COM1_LSR) & 0x20) == 0) { }
        arch::outb(COM1, '\n');
        while ((arch::inb(COM1_LSR) & 0x20) == 0) { }
        arch::outb(COM1, '\r');
        while ((arch::inb(COM1_LSR) & 0x20) == 0) { }
        while ((arch::inb(COM1_LSR) & 0x40) == 0) { }
    }
#ifdef CONFIG_COVERAGE
    // Dump the executed-function set BEFORE QEMU is signalled to exit: the
    // ACPI sleep write below tears the VM down immediately (the dump would
    // be lost).  Interrupts are already disabled (see arch::cli() above), so
    // the table cannot change while it is serialised.
    gcov_flush_to_serial();
#endif

#ifdef CONFIG_GCOV_LINE
    // Phase A: stream the per-translation-unit gcov profile (real line/branch
    // coverage) the same way - before the ACPI exit write, interrupts off.
    //
    // The per-TU registration hooks run HERE, not at boot: they only publish
    // the gcov_info pointers into our table, while the arc counters are
    // incremented by the instrumented code from the very first instruction
    // regardless of registration.  Running them during early boot crashed
    // before any output; registering at dump time is equally correct and
    // needs no working kernel state.
    gcov_run_ctors();
    gcov_line_dump_to_serial();
#endif

#ifdef CONFIG_PROFILING
    // Debug marker before dump
    arch::outb(0x3F8, '[');
    arch::outb(0x3F8, 'D');
    arch::outb(0x3F8, 'U');
    arch::outb(0x3F8, 'M');
    arch::outb(0x3F8, 'P');
    arch::outb(0x3F8, ']');
    // Add timeout to prevent infinite blocking
    for (int timeout = 0; timeout < 10000 && ((arch::inb(0x3FD) & 0x20) == 0); ++timeout) { arch::io_wait(); }
    
    gcov_flush_to_serial();
    kernel::profiling::Sampler::dump_to_serial();
    // Drain serial TX FIFO after dumping samples to ensure output is flushed
    for (int timeout = 0; timeout < 10000 && ((arch::inb(0x3FD) & 0x40) == 0); ++timeout) { arch::io_wait(); }
    // Reduced delay
    for (int i = 0; i < 50000; ++i) { arch::io_wait(); }
    
    // Debug marker after dump
    arch::outb(0x3F8, '[');
    arch::outb(0x3F8, 'D');
    arch::outb(0x3F8, 'O');
    arch::outb(0x3F8, 'N');
    arch::outb(0x3F8, 'E');
    arch::outb(0x3F8, ']');
    for (int timeout = 0; timeout < 10000 && ((arch::inb(0x3FD) & 0x40) == 0); ++timeout) { arch::io_wait(); }
    for (int i = 0; i < 50000; ++i) { arch::io_wait(); }
#endif

    // Signal QEMU to exit via multiple methods with io_wait() between
    // attempts to ensure each out* instruction completes.  Even if none
    // work (e.g. UEFI intercepts legacy ports), the Makefile kills QEMU
    // from the host side after the expect script exits.
    arch::io_wait();
    arch::outw(arch::QEMU_ACPI_PORT, 0x2000);
    arch::io_wait();
    arch::outw(arch::QEMU_SHUTDOWN_PORT, 0x2000);
    arch::io_wait();

    arch::qemu_debug_exit(static_cast<uint8_t>(result));
    arch::io_wait();
    // Keyboard controller reset (triple fault -> QEMU exit with -no-reboot)
    {
        uint8_t good;
        do {
            good = arch::inb(0x64);
        } while (good & 0x02);
        arch::io_wait();
        arch::outb(0x64, 0xFE);
    }
    arch::io_wait();
    // If QEMU doesn't exit, halt permanently.
    for (;;) {
        arch::hlt();
    }
    __builtin_unreachable();
}

void run_registered(uint8_t required_flags) {
    // When no explicit flags and the current class is a bench variant,
    // run benchmarks only.  For non-bench classes (e.g. "all", "safe"),
    // skip TF_BENCH tests to keep the suite within QEMU timeout.
    bool is_bench = kernel::gs::get_current_class() &&
                    kernel::gs::get_current_class()[0] == 'b' &&
                    kernel::gs::get_current_class()[1] == 'e';
    if (required_flags == 0 && !is_bench) {
        // Run non-benchmark tests only
        kernel::gs::set_filter_bench(true);
        run_filtered(0, true);
        kernel::gs::set_filter_bench(false);
    } else {
        run_filtered(required_flags, true);
    }
    if (kernel::gs::get_class_auto_shutdown()) {
        uint64_t result = (Registry::test_failed() == 0) ? 0 : 1;
        shutdown_kernel(result);
    }
}

#ifdef CONFIG_PROFILING
/// @brief Dump profiling samples to debugcon (0xE9) which is muxed with COM1.
/// Can be called explicitly by test framework when test class completes.
void profiling_dump_samples() {
    // Also write to COM1 so it appears in serial capture
    static constexpr uint16_t COM1 = 0x3F8;
    static constexpr uint16_t COM1_LSR = 0x3FD;
    static constexpr uint32_t SERIAL_DRAIN_POLL_LIMIT = 100000;
    
    // Wait for COM1 TX FIFO ready (bounded: a stalled UART must never hang
    // the shutdown path; CODING_STYLE section 6 fully-bounded loops).
    for (uint32_t poll = 0;
         poll < SERIAL_DRAIN_POLL_LIMIT &&
             ((arch::inb(COM1_LSR) & 0x20) == 0);
         ++poll) {
        arch::io_wait();
    }
    
    // Very visible marker before dump
    arch::outb(COM1, '\\');
    arch::outb(COM1, 'n');
    arch::outb(COM1, '=');
    arch::outb(COM1, '=');
    arch::outb(COM1, '=');
    arch::outb(COM1, ' ');
    arch::outb(COM1, 'P');
    arch::outb(COM1, 'R');
    arch::outb(COM1, 'O');
    arch::outb(COM1, 'F');
    arch::outb(COM1, 'I');
    arch::outb(COM1, 'L');
    arch::outb(COM1, 'I');
    arch::outb(COM1, 'N');
    arch::outb(COM1, 'G');
    arch::outb(COM1, ' ');
    arch::outb(COM1, 'D');
    arch::outb(COM1, 'U');
    arch::outb(COM1, 'M');
    arch::outb(COM1, 'P');
    arch::outb(COM1, ' ');
    arch::outb(COM1, 'S');
    arch::outb(COM1, 'T');
    arch::outb(COM1, 'A');
    arch::outb(COM1, 'R');
    arch::outb(COM1, 'T');
    arch::outb(COM1, ' ');
    arch::outb(COM1, '=');
    arch::outb(COM1, '=');
    arch::outb(COM1, '=');
    arch::outb(COM1, '\\');
    arch::outb(COM1, 'n');
    
    arch::outb(0xE9, '[');
    arch::outb(0xE9, 'D');
    arch::outb(0xE9, 'U');
    arch::outb(0xE9, 'M');
    arch::outb(0xE9, 'P');
    arch::outb(0xE9, ']');
    
    gcov_flush_to_serial();
    kernel::profiling::Sampler::dump_to_serial();
    
    // Very visible marker after dump
    for (uint32_t poll = 0;
         poll < SERIAL_DRAIN_POLL_LIMIT &&
             ((arch::inb(COM1_LSR) & 0x20) == 0);
         ++poll) {
        arch::io_wait();
    }
    arch::outb(COM1, '\\');
    arch::outb(COM1, 'n');
    arch::outb(COM1, '=');
    arch::outb(COM1, '=');
    arch::outb(COM1, '=');
    arch::outb(COM1, ' ');
    arch::outb(COM1, 'P');
    arch::outb(COM1, 'R');
    arch::outb(COM1, 'O');
    arch::outb(COM1, 'F');
    arch::outb(COM1, 'I');
    arch::outb(COM1, 'L');
    arch::outb(COM1, 'I');
    arch::outb(COM1, 'N');
    arch::outb(COM1, 'G');
    arch::outb(COM1, ' ');
    arch::outb(COM1, 'D');
    arch::outb(COM1, 'U');
    arch::outb(COM1, 'M');
    arch::outb(COM1, 'P');
    arch::outb(COM1, ' ');
    arch::outb(COM1, 'E');
    arch::outb(COM1, 'N');
    arch::outb(COM1, 'D');
    arch::outb(COM1, ' ');
    arch::outb(COM1, '=');
    arch::outb(COM1, '=');
    arch::outb(COM1, '=');
    arch::outb(COM1, '\\');
    arch::outb(COM1, 'n');
    
    arch::outb(0xE9, '[');
    arch::outb(0xE9, 'D');
    arch::outb(0xE9, 'O');
    arch::outb(0xE9, 'N');
    arch::outb(0xE9, 'E');
    arch::outb(0xE9, ']');
}
#endif

void set_class_auto_shutdown(bool enabled) {
    kernel::gs::set_class_auto_shutdown(enabled);
}

void run_suite(const char* suite_name) {
    Registry::reset();
    size_t n = Registry::count();

    Logger::info("[TEST:RUN] Suite: %s", suite_name);

    // Take snapshot once before the suite for isolation
    bool snapshot_ok = true;
    if (n > 0) {
        snapshot_ok = kernel::test::snapshot_create();
        if (!snapshot_ok) {
            Logger::warn("Test snapshot creation failed — isolation disabled");
        }
    }

    uint64_t start_ns = arch::Timer::ns();
    g_run_start_tsc = arch::Timer::raw_counter();
    size_t run = 0;
    print_table_header();

    for (size_t i = 0; i < n; ++i) {
        auto& tc = Registry::tests()[i];
        if (tc.suite[0] == '\0') continue;
        if (strcmp(tc.suite, suite_name) != 0) continue;

        ++run;
        const char* test_class = get_test_class(i);

        run_one(tc, test_class, run, n);

        // Restore kernel state between tests (tasks, MemPool, page tables)
        if (snapshot_ok) {
            char test_buf[128];
            int pos = 0;
            const char* s = tc.suite;
            while (*s && pos < 120) test_buf[pos++] = *s++;
            if (pos > 0 && tc.suite[0]) { test_buf[pos++] = ':'; test_buf[pos++] = ':'; }
            s = tc.name;
            while (*s && pos < 126) test_buf[pos++] = *s++;
            test_buf[pos] = '\0';
            kernel::test::snapshot_restore(test_buf);
        }
    }

    uint64_t end_ns = arch::Timer::ns();

    if (snapshot_ok) {
        kernel::test::snapshot_destroy();
        kernel::test::reload_daemon_tasks();
        kernel::daemon::restart_stale_daemons();
    }

    if (run == 0) {
        Logger::warn("No tests found for suite '%s'", suite_name);
    }

    print_report(start_ns, end_ns);
}

namespace {

// Bounds-checked summary appends (issue #573): every print_report
// byte flows through these two helpers; truncation (never overrun)
// on absurd inputs.
void append_str(char *buf, size_t cap, size_t &pos, const char *text) {
    for (size_t i = 0; text[i] != '\0' && pos + 1 < cap; ++i) {
        buf[pos++] = text[i];
    }
}

void append_dec(char *buf, size_t cap, size_t &pos, uint64_t value) {
    char digits[24];
    int len = 0;
    if (value == 0) {
        digits[len++] = '0';
    } else {
        while (value > 0 && len < 23) {
            digits[len++] = static_cast<char>('0' + (value % 10ULL));
            value /= 10ULL;
        }
    }
    for (int i = len - 1; i >= 0 && pos + 1 < cap; --i) {
        buf[pos++] = digits[i];
    }
}

} // namespace

void print_report(uint64_t start_ns, uint64_t end_ns) {
    size_t tp = Registry::test_passed();
    size_t tf = Registry::test_failed();
    size_t tt = tp + tf;
    size_t exp = Registry::expected_count();
    uint64_t elapsed_ms = (end_ns > start_ns) ? ((end_ns - start_ns) / 1000000ULL) : 0;

    Logger::raw_write("[TEST_END] ns=");
    Logger::print_dec(end_ns);
    Logger::raw_write(" elapsed_ms=");
    Logger::print_dec(elapsed_ms);
    Logger::raw_write("\n");

    // Issue #573: bounded summary render. One 384 B stack buffer,
    // every byte appended through the bounds-checked helpers below,
    // a single raw_write at the end. Worst case ~270 B (banner 4
    // lines + 5-6 field lines + TSC line), so the cap never binds in
    // practice; on absurd inputs the tail truncates instead of
    // overrunning. No lock, no IrqGuard, no allocation, no
    // dmesg/klog traffic — byte-identical to the previous
    // per-field raw_write sequence (run-test.exp summary regex
    // unchanged). The expected-count WARN below renders through the
    // same helper into a second stack buffer.
    char buf[384] = {};
    size_t pos = 0;
    append_str(buf, sizeof(buf), pos, "\n");
    append_str(buf, sizeof(buf), pos, "==============================\n");
    append_str(buf, sizeof(buf), pos, " TEST SUMMARY\n");
    append_str(buf, sizeof(buf), pos, "==============================\n");
    append_str(buf, sizeof(buf), pos, "  PLANNED:         ");
    append_dec(buf, sizeof(buf), pos, exp);
    append_str(buf, sizeof(buf), pos, "\n");
    append_str(buf, sizeof(buf), pos, "  EXECUTED:        ");
    append_dec(buf, sizeof(buf), pos, tt);
    append_str(buf, sizeof(buf), pos, "\n");
    append_str(buf, sizeof(buf), pos, "  TIME_ELAPSED_MS: ");
    append_dec(buf, sizeof(buf), pos, elapsed_ms);
    append_str(buf, sizeof(buf), pos, "\n");
    uint64_t entry_ns = kernel::gs::get_kernel_entry_ns();
    if (entry_ns > 0 && start_ns > entry_ns) {
        uint64_t boot_ms = (start_ns - entry_ns) / 1000000ULL;
        append_str(buf, sizeof(buf), pos, "  BOOT_TIME_MS:    ");
        append_dec(buf, sizeof(buf), pos, boot_ms);
        append_str(buf, sizeof(buf), pos, "\n");
    }
    append_str(buf, sizeof(buf), pos, "  PASSED:          ");
    append_dec(buf, sizeof(buf), pos, tp);
    append_str(buf, sizeof(buf), pos, "\n");
    append_str(buf, sizeof(buf), pos, "  FAILED:          ");
    append_dec(buf, sizeof(buf), pos, tf);
    append_str(buf, sizeof(buf), pos, "\n");
    append_str(buf, sizeof(buf), pos, "==============================\n");
    // Issue #359 P0: guest TSC cycles for the run, for host-side
    // wall-truth analysis (wall ms per class is recorded host-side;
    // TSC never rewinds, unlike Timer::ticks_ which snapshot_restore
    // rewinds after every test).  Placed AFTER the closing ==== so the
    // expect TEST SUMMARY regex (which ends at FAILED+====) keeps
    // matching.
    append_str(buf, sizeof(buf), pos, "  TSC_CYCLES:      ");
    append_dec(buf, sizeof(buf), pos,
               arch::Timer::raw_counter() - g_run_start_tsc);
    append_str(buf, sizeof(buf), pos, "\n");
    append_str(buf, sizeof(buf), pos, "\n");
    buf[pos] = '\0';
    Logger::raw_write(buf);

    if (exp != tt) {
        char wbuf[96] = {};
        size_t wpos = 0;
        append_str(wbuf, sizeof(wbuf), wpos, "[WARN] Expected ");
        append_dec(wbuf, sizeof(wbuf), wpos, exp);
        append_str(wbuf, sizeof(wbuf), wpos, " tests, but only ");
        append_dec(wbuf, sizeof(wbuf), wpos, tt);
        append_str(wbuf, sizeof(wbuf), wpos,
                   " reported results — tests may have been lost\n");
        wbuf[wpos] = '\0';
        Logger::raw_write(wbuf);
    }

    Logger::raw_write("\n");
}

} // namespace test
} // namespace kernel
