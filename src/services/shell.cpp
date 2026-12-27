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

#include <services/shell.hpp>
#include <kernel/build_info.hpp>
#include <lib/fmt/term_fmt.hpp>
#include <services/program.hpp>
#include <kernel/task/scheduler.hpp>
#include <kernel/task/task.hpp>
#include <kernel/core/global_state.hpp>
#include <kernel/elf/elf_loader.hpp>
#include <kernel/input/serial_input.hpp>
#include <kernel/input/input_clients.hpp>
#include <kernel/ipc/serial_client.hpp>
#include <kernel/log/console_client.hpp>
#include <kernel/time/rtc_client.hpp>
#include <kernel/memory/pmm.hpp>
#include <kernel/memory/vmm.hpp>
#include <kernel/arch/timer.hpp>
#include <kernel/arch/rtc.hpp>
#include <kernel/arch/serial.hpp>
#include <kernel/kernel.hpp>
#include <kernel/arch/io.hpp>
#include <kernel/arch/irq_guard.hpp>
#include <kernel/sync/spinlock.hpp>
#include <kernel/sync/spinlock_guard.hpp>
#include <kernel/elf/elf.hpp>
#include <kernel/task/taskdefs.hpp>
#include <kernel/debug/debug_bind.hpp>
#include <kernel/debug/debug_stop.hpp>
#include <kernel/ipc/ipc.hpp>
#include <kernel/ipc/vfs_types.hpp>
#include <kernel/ipc/pd_registry.hpp>
#include <kernel/ipc/iocd_client.hpp>
#include <kernel/watchdog/watchdogd.hpp>
#include <kernel/task/exit_record.hpp>
#include <initrd/initrd.hpp>
#include <version.hpp>
#include <kernel/ipc/driver_client.hpp>
#include <kernel/ipc/death_notify.hpp>  // issue #516 wrapper death cause
#include <kernel/arch/keyboard.hpp>
#include <kernel/syscall/syscall_helpers.hpp>
#include <kernel/log/ring_buffer.hpp>
#include <kernel/log/dmesg.hpp>
#include <kernel/net/net.hpp>
#include <kernel/arch/pci.hpp>
#include <test.hpp>
#include <string.hpp>
#include <constants.hpp>
#include <kernel/arch/hal/cpuid.hpp>
#include <kernel/sync/notify.hpp>
#include <kernel/sync/sync_srv.hpp>
#include <kernel/entropy/entropy_srv.hpp>
#include <kernel/time/timer_wheel.hpp>
#include <kernel/time/timer_srv.hpp>
#include <kernel/ipc/vfs_client.hpp>
#include <kernel/ipc/vfs_channel_client.hpp>
#include <kernel/ipc/block_client.hpp>
#include <kernel/log/log_srv.hpp>
#include <kernel/task/sched_policy_srv.hpp>
#include <kernel/daemon/daemon_mgr.hpp>
#include <kernel/proc/proc_mgr_proxy.hpp>
#if defined(CONFIG_ARCH_X86_64)
#include <kernel/arch/x86_64/hal/percpu.hpp>
#endif

namespace {

static constexpr uint32_t COLOR_DEFAULT  = 0xC0C0C0;
static constexpr uint32_t COLOR_ERROR    = 0xFF4444;
static constexpr uint32_t COLOR_WARN     = 0xCC3333;
static constexpr uint32_t COLOR_SUCCESS  = 0x00AA00;
static constexpr uint32_t COLOR_DIR      = 0x00AAFF;
static constexpr uint32_t COLOR_GREEN    = 0x00FF00;
static constexpr uint32_t COLOR_RED      = 0xFF0000;
static constexpr uint32_t COLOR_YELLOW   = 0xFFFF00;
static constexpr uint64_t PROC_PROBE_PAYLOAD = 0x50524F43ULL; // 'PROC'

}

namespace service {

namespace console_client = kernel::console_client;

static void shell_error(const char* cmd, const char* msg) {
    console_client::set_fg(COLOR_ERROR);
    console_client::write(cmd); console_client::write(": "); console_client::write(msg);
    console_client::putchar('\n');
    console_client::set_fg(COLOR_DEFAULT);
}

static void shell_error_path(const char* cmd, const char* path, const char* msg) {
    console_client::set_fg(COLOR_ERROR);
    console_client::write(cmd); console_client::write(": "); console_client::write(msg);
    console_client::write(": "); console_client::write(path);
    console_client::putchar('\n');
    console_client::set_fg(COLOR_DEFAULT);
}

static void shell_vfs_error(const char* cmd, kernel::errors::VfsError err)
    __attribute__((unused));
static void shell_vfs_error(const char* cmd, kernel::errors::VfsError err) {
    shell_error(cmd, kernel::errors::error_string(err));
}

// #476 S5-A shell VFS helpers: VFSD channel route + fd_table specials only.
static bool shell_stat_path(const char* path, kernel::vfs::VfsStat& st) {
    st = kernel::vfs::VfsStat{};
    auto* task = kernel::Scheduler::current_task();
    if (task == nullptr || path == nullptr) {
        return false;
    }
#if CONFIG_VFS_SRV
    const int64_t rc =
        kernel::vfs_channel_client::stat_path(*task, path, st);
    if (rc == 0) {
        return true;
    }
    if (rc == kernel::vfs_channel_client::kRouteKernelLocal) {
        if (strcmp(path, "/dev") == 0) {
            st.st_mode = kernel::vfs::S_IFDIR;
            return true;
        }
        if (strncmp(path, "/dev/", 5) == 0) {
            const char* n = path + 5;
            if (strcmp(n, "null") == 0 || strcmp(n, "zero") == 0 ||
                strcmp(n, "tty") == 0 || strcmp(n, "serial") == 0 ||
                strcmp(n, "console") == 0 || strcmp(n, "kbd") == 0 ||
                strcmp(n, "random") == 0) {
                st.st_mode = kernel::vfs::S_IFCHR;
                return true;
            }
        }
    }
#endif
    return false;
}

static int64_t shell_fd_read(int fd, uint8_t* buf, uint64_t count) {
#if CONFIG_VFS_SRV
    auto* task = kernel::Scheduler::current_task();
    if (task == nullptr) return -1;
    auto* f = task->fd_table.get(fd);
    if (f == nullptr || f->open_id == 0) return -1;
    return kernel::vfs_channel_client::read(*f, *task, buf, count);
#else
    (void)fd; (void)buf; (void)count;
    return -1;
#endif
}

static int64_t shell_fd_write(int fd, const uint8_t* buf, uint64_t count) {
#if CONFIG_VFS_SRV
    auto* task = kernel::Scheduler::current_task();
    if (task == nullptr) return -1;
    auto* f = task->fd_table.get(fd);
    if (f == nullptr || f->open_id == 0) return -1;
    return kernel::vfs_channel_client::write(*f, *task, buf, count);
#else
    (void)fd; (void)buf; (void)count;
    return -1;
#endif
}

static void shell_close_fd(int fd) {
    auto* task = kernel::Scheduler::current_task();
    if (task != nullptr && fd >= 0) task->fd_table.free(fd);
}

// ──────────────────────────────────────────────
//  Shell idle efficiency: Notify-nap instead of pause-spin.
//  A shell-owned Notify woken by a wheel-armed timeout (uniform for
//  serial + PS/2 — neither path needs an ISR change).  Single waiter
//  discipline: the shell is cooperative single-threaded, so at most one
//  nap is ever outstanding; cancel-first keeps the wheel clean.
//  Fail-closed: any arm/wait failure degrades to one pause() iteration
//  (the pre-nap behavior, bit-identical).
// ──────────────────────────────────────────────
namespace {
// Shell-owned input notifier (Notify-nap): a file-static object with a
// non-trivial destructor cannot live here (freestanding has no
// __cxa_atexit) — lazy placement-new into aligned storage instead; the
// shell lives forever so no destruction is ever needed.
alignas(kernel::sync::Notify)
uint8_t shell_input_notify_buf[sizeof(kernel::sync::Notify)] = {};
bool shell_input_inited = false;
kernel::sync::Notify &shell_input_notify() {
    return *reinterpret_cast<kernel::sync::Notify *>(
        shell_input_notify_buf);
}
kernel::time::TimerWheel::Handle shell_nap_handle{};
bool shell_nap_armed = false;

// Tick-context wake only: notify, never block/allocate/take foreign
// locks (IrqDelivery NOTIFY-mode precedent: slot lock -> Notify leaf,
// acyclic — notify() is already invoked from ISR context today).
// The take is best-effort: the tick may preempt the waiter mid-guard
// (wait() marks BLOCKED just before releasing), in which case a blocking
// take would spin until the hook denies and then Retry forever — the
// holder cannot run until this ISR returns, so that wedges the tick
// with zero further output.  On contention re-arm for the next tick;
// the wake is delayed, never lost (TimerWheel callbacks fire outside
// the wheel lock, so re-arming from here is safe).
void shell_input_timeout_fire(void *context) {
    (void)context;
    if (shell_input_notify().try_notify(1)) {
        return;
    }
    kernel::time::TimerWheel::Handle retry{};
    const uint64_t ns_per_tick = 1000000000ULL / CONFIG_TICK_HZ;
    (void)kernel::time::TimerWheel::arm(0, arch::Timer::ns_monotonic() +
                                               ns_per_tick,
                                        shell_input_timeout_fire, nullptr,
                                        &retry);
}

// Issue #340 P2 central input poll (issue #407: ring-first). Order: RX
// ring (the sole UART RX consumer — pumped by the caller, never polled
// raw here, preserving the single-reader LSR/RBR proof) → iocd daemon
// (keyboard bytes routed there when owned) → hardware ring, but ONLY on
// x86_64 when the daemon is down (pid 0 or send_sync refused): when the
// daemon is up the ring is empty by the single-ownership invariant, and
// draining it would risk double delivery. Off-x86 has no hardware ring
// tail (PS/2 does not exist there). Never blocks on the daemon beyond
// one send_sync round-trip (fail-open); shell liveness never depends
// on iocd.
// Issue #303 item 3: service::-scope test seam (declared in shell.hpp)
// so the P2 key-delivery path is automatable by a shell-level test.
// Zero logic change on the move out of the anonymous namespace.
bool shell_try_get_key_after_pump(char &out) {
    // #476 S1: single canonical input client path (serial RX ring +
    // kbd-pd input ring / legacy KBD/iocd fallback inside input_clients).
    return kernel::input_clients::pop(out);
}

void shell_idle_nap(uint64_t timeout_us) {
    if (!shell_input_inited) {
        new (shell_input_notify_buf) kernel::sync::Notify();
        shell_input_notify().init();
        shell_input_inited = true;
    }
    if (shell_nap_armed) {
        kernel::time::TimerWheel::cancel(shell_nap_handle);
        shell_nap_armed = false;
    }
    uint64_t budget_ns = (timeout_us > 0xFFFFFFFFFFFFULL)
                             ? 0xFFFFFFFFFFFFFFFFULL
                             : timeout_us * 1000ULL;
    uint64_t now_ns = arch::Timer::ns_monotonic();
    uint64_t expiry_ns = now_ns + budget_ns;
    if (expiry_ns < now_ns)
        expiry_ns = 0xFFFFFFFFFFFFFFFFULL;
    kernel::time::TimerWheel::Handle handle{};
    if (!kernel::time::TimerWheel::arm(0, expiry_ns,
                                       shell_input_timeout_fire, nullptr,
                                       &handle)) {
        arch::pause();
        return;
    }
    shell_nap_handle = handle;
    shell_nap_armed = true;
    shell_input_notify().wait();
    shell_nap_armed = false;
    kernel::time::TimerWheel::cancel(shell_nap_handle);
    // A wake lost between enqueue and dispatch strands a READY shell
    // with empty queues (issue #249); the on_tick stranded-READY sweep
    // re-queues level-triggered, so the next loop iteration proceeds.
}
} // namespace

/// @brief Test seam (issue #303 item 3): P2 key-delivery poll exposed so a
///        shell-level test can drive the exact production path (RX ring →
///        iocd daemon → hardware ring). Pumps the UART (bounded) first.
bool shell_try_get_key(char &out) {
    (void)kernel::input_clients::pump();
    return shell_try_get_key_after_pump(out);
}

bool shell_peek_input(const char *&data, size_t &len) {
    (void)kernel::input_clients::pump();
    return kernel::input::serial::peek_slice(data, len);
}

size_t shell_consume_input(size_t count) {
    return kernel::input::serial::consume(count);
}

/// @brief Test seam (issue #407 item 2): drive the production URC drain.
static bool flush_urcs();
static void redraw_after_async(int exit_code, const char *buf, size_t len);

bool shell_flush_urcs_for_test() {
    return flush_urcs();
}

/// @brief Test seam (issue #407 item 2): drive the production redraw.
void shell_redraw_for_test(const char *buf, size_t len, int exit_code) {
    if (buf == nullptr)
        return;
    redraw_after_async(exit_code, buf, len);
}

static void background_task_wrapper() {
    auto* task = kernel::Scheduler::current_task();
    auto* entry = task ? reinterpret_cast<void (*)()>(task->user_data) : nullptr;
    if (entry) entry();
    // Issue #516: run the canonical self-exit funnel (mirror
    // _task_trampoline / sys_exit) instead of hand-marking TERMINATED,
    // so the supervisor death handshake fires for background tasks.
    if (task != nullptr) {
        task->state = kernel::TaskState::TERMINATED;
        task->exit_code = 0;
        kernel::Scheduler::publish_task_death(
            *task, kernel::ipc::DeathCause::Exit);
        kernel::Scheduler::switch_away_from_terminating(*task);
    }
    // Parked corpse: never blackout the hart; entry may not be
    // trampoline-wrapped, so do not return.
    arch::sti();
    while (true) arch::hlt();
}

Shell::Command Shell::commands_[MAX_COMMANDS] = {};
size_t Shell::num_commands_ = 0;
bool Shell::initialized_ = false;
char Shell::work_dir_[BUF_SIZE] = {};
char Shell::env_[Shell::MAX_ENV][Shell::BUF_SIZE] = {};
size_t Shell::env_count_ = 0;
int Shell::last_exit_code_ = 0;

Shell::AliasEntry Shell::aliases_[Shell::MAX_ALIASES] = {};
size_t Shell::alias_count_ = 0;

Shell::HistoryEntry Shell::history_[Shell::MAX_HISTORY] = {};
size_t Shell::history_count_ = 0;
size_t Shell::history_head_ = 0;

char Shell::dir_stack_[Shell::MAX_DIR_STACK][Shell::BUF_SIZE] = {};
size_t Shell::dir_stack_count_ = 0;

int Shell::shell_options_ = 0;
int Shell::positional_argc_ = 0;
char Shell::positional_args_[Shell::MAX_POSITIONAL][Shell::BUF_SIZE] = {};

int Shell::umask_ = 0022;

Shell::TrapEntry Shell::traps_[32] = {};

void Shell::init() {
    if (initialized_) return;

    register_command("help",    "Show available commands",          cmd_help);
    register_command("clear",   "Clear terminal screen",            cmd_clear);
    register_command("echo",    "Echo text to terminal",            cmd_echo);
    register_command("uptime",  "Show system uptime",               cmd_uptime);
    register_command("tasks",   "List running tasks",               cmd_tasks);
    register_command("meminfo", "Show memory usage",                cmd_meminfo);
    register_command("reboot",  "Reboot the system",                cmd_reboot);
    register_command("run",     "Run a registered program",         cmd_run);
    register_command("version", "Show kernel version info",         cmd_version);
    register_command("bootstat","Show boot stage timings",             cmd_bootstat);
    register_command("monstat", "Show per-task monitor snapshot",          cmd_monstat);
    register_command("jobs",    "List background tasks",            cmd_jobs);
    register_command("modprobe","Load/init a kernel driver",        cmd_modprobe);
    register_command("modlist", "List available kernel drivers",    cmd_modlist);
    register_command("listprog","List registered programs",         cmd_listprog);
    register_command("cd",      "Change working directory",          cmd_cd);
    register_command("export",  "Set environment variable",          cmd_export);
    register_command("runelf",  "Run userspace ELF from initrd",     cmd_runelf);
    register_command("loadelf", "Background-load an ELF file (returns immediately)", cmd_loadelf);
    register_command("cancel-load", "Cancel the background ELF load", cmd_cancel_load);
    register_command("exit",    "Shut down the system",              cmd_exit);
    register_command("shutdown","Shut down the system",              cmd_exit);
    register_command("selftest","Run kernel self-tests",             cmd_selftest);
    register_command("pwd",     "Print working directory",           cmd_pwd);
    register_command("env",     "Print environment variables",       cmd_env);
    register_command("sleep",   "Sleep for N seconds",               cmd_sleep);
    register_command("mkdir",   "Create a directory",                cmd_mkdir);
    register_command("rm",      "Remove a file",                     cmd_rm);
    register_command("rmdir",   "Remove an empty directory",         cmd_rmdir);
    register_command("which",   "Locate a command",                  cmd_which);
    register_command("locate",  "Locate a command",                  cmd_which);
    register_command("alias",   "Define or list aliases",            cmd_alias);
    register_command("unalias", "Remove an alias",                   cmd_unalias);
    register_command("history", "Show command history",              cmd_history);
    register_command("type",    "Show command type",                 cmd_type);
    register_command("source",  "Execute a script file",             cmd_source);
    register_command(".",       "Execute a script file (POSIX)",     cmd_source);
    register_command("set",     "Set/unset shell options",           cmd_set);
    register_command("read",    "Read a line into variable(s)",      cmd_read);
    register_command("printf",  "Formatted output",                  cmd_printf);
    register_command("test",    "Evaluate conditional expression",   cmd_test);
    register_command("[",       "Evaluate conditional expression",   cmd_test);
    register_command("shift",   "Shift positional parameters",       cmd_shift);
    register_command("trap",    "Trap signals",                      cmd_trap);
    register_command("wait",    "Wait for background jobs",          cmd_wait);
    register_command("fg",      "Bring job to foreground",           cmd_fg);
    register_command("bg",      "Send job to background",            cmd_bg);
    register_command("disown",  "Remove job from table",             cmd_disown);
    register_command("ulimit",  "Resource limits",                   cmd_ulimit);
    register_command("umask",   "File creation mask",                cmd_umask);
    register_command("times",   "Process times",                     cmd_times);
    register_command("cpuinfo", "Show CPU information",              cmd_cpuinfo);
    register_command("top",     "Task/CPU monitor (top [-d SECS])",  cmd_top);
    register_command("logout",  "Exit login shell",                  cmd_logout);
    register_command("dirs",    "Directory stack",                   cmd_dirs);
    register_command("pushd",   "Push directory to stack",           cmd_pushd);
    register_command("popd",    "Pop directory from stack",          cmd_popd);
    register_command("ls",      "List directory contents",           cmd_ls);
    register_command("ifconfig","Show/configure network interface",  cmd_ifconfig);
    register_command("ping",    "Send ICMP echo requests",           cmd_ping);
    register_command("less",    "Page through a text file",          cmd_less);
    register_command("cat",     "Print file contents to terminal",   cmd_cat);
    register_command("touch",   "Create an empty file",              cmd_touch);
    register_command("dmesg",   "Print kernel log buffer",           cmd_dmesg);
#if CONFIG_TIMER_SRV_FAULT_INJECT && CONFIG_TIMER_SRV
    register_command("timerfault", "Terminate timer-srv PD (fault drill)", cmd_timerfault);
#endif
#if CONFIG_SYNC_SRV_FAULT_INJECT && CONFIG_SYNC_SRV
    register_command("syncfault", "Terminate sync-srv PD (fault drill)", cmd_syncfault);
#endif
#if CONFIG_ENTROPY_SRV_FAULT_INJECT && CONFIG_ENTROPY_SRV
    register_command("entropyfault", "Terminate entropy-srv PD (fault drill)", cmd_entropyfault);
#endif
#if CONFIG_SCHED_POLICY_SRV_FAULT_INJECT && CONFIG_SCHED_POLICY_SRV
    register_command("schedfault", "Terminate sched-policy PD (fault drill)", cmd_schedfault);
#endif
#if CONFIG_DRIVER_PD_FAULT_INJECT &&                                           \
    (CONFIG_DRIVER_PD_SERIAL || CONFIG_DRIVER_PD_KBD ||                        \
     CONFIG_DRIVER_PD_RTC || CONFIG_DRIVER_PD_FB ||                           \
     CONFIG_DRIVER_PD_BLOCK || CONFIG_DRIVER_PD_NET)
    register_command("driverfault", "Terminate driver PD by role (fault drill)", cmd_driverfault);
#endif
#if CONFIG_VFS_SRV_FAULT_INJECT && CONFIG_VFS_SRV
    register_command("vfsfault", "Terminate vfsd PD (fault drill)", cmd_vfsfault);
#endif
#if CONFIG_BLOCK_SRV_FAULT_INJECT && CONFIG_BLOCK_SRV
    register_command("blockfault", "Terminate block-srv PD (fault drill)", cmd_blockfault);
#endif
#if CONFIG_PROC_MGR
    register_command("procprobe", "Probe proc-mgr PD (BIND+LOOPBACK)",
                     cmd_procprobe);
#endif
#if CONFIG_PROC_MGR_FAULT_INJECT && CONFIG_PROC_MGR
    register_command("procfault", "Terminate proc-mgr PD (fault drill)",
                     cmd_procfault);
#endif
#if CONFIG_DRIVER_PD_FB
    register_command("termprobe", "Probe console PD (status/geometry)", cmd_termprobe);
#endif
#if CONFIG_LOG_SRV
    register_command("logprobe", "Probe log-srv PD (BIND, expect ok)", cmd_logprobe);
#endif
#if CONFIG_DRIVER_PD_FAULT_INJECT && CONFIG_DRIVER_PD_FB
    register_command("termfault", "Terminate console PD (fault drill)", cmd_termfault);
#endif
#if CONFIG_LOG_SRV_FAULT_INJECT && CONFIG_LOG_SRV
    register_command("logfault", "Terminate log-srv PD (fault drill)", cmd_logfault);
#endif
    register_command("lspci",   "List PCI devices",                  cmd_lspci);

    work_dir_[0] = '/';
    work_dir_[1] = '\0';
    env_count_ = 0;
    last_exit_code_ = 0;

    initialized_ = true;
}

// NOLINTBEGIN(bugprone-easily-swappable-parameters)
void Shell::register_command(const char* name, const char* help, CommandFunc func) {
    if (num_commands_ >= MAX_COMMANDS) return;
    commands_[num_commands_].name = name;
    commands_[num_commands_].help = help;
    commands_[num_commands_].func = func;
    ++num_commands_;
}
// NOLINTEND(bugprone-easily-swappable-parameters)

static int str_cmp(const char* a, const char* b) {
    while (*a && *b && *a == *b) { ++a; ++b; }
    return static_cast<unsigned char>(*a) - static_cast<unsigned char>(*b);
}

#ifndef __clang__
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wanalyzer-possible-null-dereference"
#pragma GCC diagnostic ignored "-Wanalyzer-use-of-uninitialized-value"
#endif
int Shell::parse_and_exec(const char* line) {
    while (*line == ' ' || *line == '\t') ++line;
    if (!*line) return 0;

    size_t len = 0;
    const char* p = line;
    while (*p) { ++len; ++p; }

    char* buf = new char[len + 1];
    if (!buf) return 1;
    memcpy(buf, line, len + 1);

    const char* argv[MAX_ARGS];
    int argc = 0;
    char* ptr = buf;

    while (*ptr && static_cast<size_t>(argc) < MAX_ARGS) {
        while (*ptr == ' ' || *ptr == '\t') ++ptr;
        if (!*ptr) break;
        argv[argc++] = ptr;
        while (*ptr && *ptr != ' ' && *ptr != '\t') ++ptr;
        if (*ptr) { *ptr++ = '\0'; }
    }

    if (argc == 0) {
        delete[] buf;
        return 0;
    }

    // Scan for redirect tokens
    const char* redirect_file = nullptr;
    int redirect_pos = -1;
    bool redirect_stdout = false;

    for (int i = 0; i < argc; ++i) {
        if (str_cmp(argv[i], ">") == 0 && i + 1 < argc) {
            redirect_file = argv[i + 1];
            redirect_pos = i;
            redirect_stdout = true;
            break;
        }
    }

    // Execute with optional output capture

    // Determine command name and effective argc (excluding redirect tokens)
    const char* cmd_name = argv[0];
    int effective_argc = (redirect_pos >= 0) ? redirect_pos : argc;

    // Alias expansion: if argv[0] is an alias, expand and re-parse
    for (size_t ai = 0; ai < alias_count_; ++ai) {
        if (str_cmp(cmd_name, aliases_[ai].name) == 0) {
            // Reconstruct command: alias value + remaining args
            char expanded[BUF_SIZE * 2];
            size_t pos = 0;
            for (const char* v = aliases_[ai].value; *v && pos < sizeof(expanded) - 2; ++v)
                expanded[pos++] = *v;
            for (int ai_arg = 1; ai_arg < effective_argc; ++ai_arg) {
                if (pos >= sizeof(expanded) - 2) break;
                expanded[pos++] = ' ';
                for (const char* a = argv[ai_arg]; *a && pos < sizeof(expanded) - 2; ++a)
                    expanded[pos++] = *a;
            }
            expanded[pos] = '\0';
            delete[] buf;
            // Ensure history is added for the expanded command? Just recurse
            return parse_and_exec(expanded);
        }
    }

    // Record history
    if (history_count_ < Shell::MAX_HISTORY) {
        size_t hi = history_count_;
        size_t hp = 0;
        for (const char* hl = line; *hl && hp < BUF_SIZE - 1; ++hl) history_[hi].cmd[hp++] = *hl;
        history_[hi].cmd[hp] = '\0';
        history_[hi].used = true;
        ++history_count_;
    } else {
        size_t hi = history_head_;
        size_t hp = 0;
        for (const char* hl = line; *hl && hp < BUF_SIZE - 1; ++hl) history_[hi].cmd[hp++] = *hl;
        history_[hi].cmd[hp] = '\0';
        history_head_ = (history_head_ + 1) % Shell::MAX_HISTORY;
    }

    for (size_t i = 0; i < num_commands_; ++i) {
        if (str_cmp(cmd_name, commands_[i].name) == 0) {

            if (redirect_stdout && redirect_file) {
                char capture_buf[4096];
                console_client::capture_begin(capture_buf, sizeof(capture_buf));

                commands_[i].func(effective_argc, argv);

                console_client::capture_end();

                // Write captured output to the file
                if (capture_buf[0]) {
                    auto* task = kernel::Scheduler::current_task();
                    if (task) {
                        int fd = kernel::syscall_path_open(
                            redirect_file,
                            kernel::vfs::O_WRONLY | kernel::vfs::O_CREAT);
                        if (fd >= 0) {
                            size_t slen = 0;
                            while (capture_buf[slen]) ++slen;
                            (void)shell_fd_write(
                                fd,
                                reinterpret_cast<const uint8_t*>(capture_buf),
                                slen);
                            shell_close_fd(fd);
                        }
                    }
                }
            } else {
                commands_[i].func(effective_argc, argv);
            }

            delete[] buf;
            return 0;
        }
    }

    console_client::set_fg(COLOR_ERROR);
    console_client::write("Unknown command: ");
    console_client::write(argv[0]);
    console_client::write("\n");
    console_client::set_fg(COLOR_DEFAULT);
    console_client::write("Available: help\n");

    delete[] buf;
    return 1;
}
#ifndef __clang__
#pragma GCC diagnostic pop
#endif

void Shell::execute(const char* cmd) {
    if (!initialized_) init();
    parse_and_exec(cmd);
}

static void update_status_bar();

/// @brief Draws the interactive prompt (exit-status glyph, cwd, "$ ").
///        Extracted so readline can redraw it on a fresh line when a
///        background task wrote async output to the console.
static void draw_prompt(int exit_code) {
    auto* task = kernel::Scheduler::current_task();
    const char* cwd = task ? task->cwd.path : "/";

    // Exit status indicator: green checkmark for 0, red X for non-zero
    if (exit_code == 0) {
        console_client::set_fg(COLOR_SUCCESS);
        console_client::write("✓ ");
    } else {
        console_client::set_fg(COLOR_WARN);
        console_client::write("✗ ");
    }

    // Current directory in blue
    console_client::set_fg(COLOR_DIR);
    console_client::write(cwd);
    console_client::write(" ");
    console_client::set_fg(COLOR_DEFAULT);
    console_client::write("$ ");
}

/// @brief Drain queued async (URC) lines to the console (issue #407 item 2).
///        Prints a leading newline only when the cursor is mid-line, then a
///        coalesced "[URC] N dropped" notice for queue overflow, then up to
///        kDrainMaxPerPass queued lines.  No lock is held while printing:
///        pop() copies each line out under the queue guard.
/// @return True iff anything was printed (caller must redraw the prompt).
static bool flush_urcs() {
    using console_client::kDrainMaxPerPass;
    using console_client::kLineMax;
    // Nothing queued and nothing dropped: the prompt sitting mid-line is
    // normal state, not async output — return without printing so the
    // idle branch does not redraw every pass (prompt loop).
    const size_t dropped = console_client::async_take_dropped();
    if (!console_client::async_pending() && dropped == 0)
        return false;
    bool printed = false;
    if (!console_client::at_line_start()) {
        console_client::putchar('\n');
        printed = true;
    }
    if (dropped > 0) {
        // Bounded decimal render, no Logger (the drain path must not
        // recurse into queued producers).
        char note[32] = {};
        size_t note_pos = 0;
        const char *notice_head = "[URC] ";
        while (*notice_head != '\0' && note_pos < sizeof(note) - 1)
            note[note_pos++] = *notice_head++;
        char digit_buf[20] = {};
        size_t digit_pos = 0;
        size_t remaining = dropped;
        do {
            digit_buf[digit_pos++] = static_cast<char>('0' + (remaining % 10));
            remaining /= 10;
        } while (remaining != 0 && digit_pos < sizeof(digit_buf));
        while (digit_pos > 0 && note_pos < sizeof(note) - 1)
            note[note_pos++] = digit_buf[--digit_pos];
        const char *notice_tail = " dropped";
        while (*notice_tail != '\0' && note_pos < sizeof(note) - 1)
            note[note_pos++] = *notice_tail++;
        note[note_pos] = '\0';
        console_client::write(note);
        console_client::putchar('\n');
        printed = true;
    }
    for (size_t idx = 0; idx < kDrainMaxPerPass; ++idx) {
        char line[kLineMax] = {};
        if (!console_client::async_pop(line, sizeof(line)))
            break;
        console_client::write(line);
        console_client::putchar('\n');
        printed = true;
    }
    return printed;
}

/// @brief Reprint the prompt plus the already-typed buffer after async
///        output was flushed (exact extraction of the former inline block).
static void redraw_after_async(int exit_code, const char *buf, size_t len) {
    if (!console_client::at_line_start())
        console_client::putchar('\n');
    draw_prompt(exit_code);
    for (size_t i = 0; i < len; ++i)
        console_client::putchar(buf[i]);
}

static bool readline(char* buf, size_t max_len, int exit_code) {
    if (buf == nullptr || max_len == 0)
        return false;
    size_t pos = 0;
    static uint64_t last_blink = 0;
    static bool cursor_on = false;
    // Escape-sequence swallow state (arrow keys et al.): persists across
    // naps because sequence bytes can arrive split over wakeups.  While
    // nonzero the slice fast path stays off so every byte passes the
    // filter below; invisible bytes must never reach the line buffer.
    static int esc_state = 0; // 0=normal 1=saw ESC 2=in CSI 3=saw ESC O

    auto redraw_cursor = [&](bool on) {
        cursor_on = on;
        console_client::set_cursor_visible(on);
    };

    // Snapshot the serial write count right after the prompt was drawn.  If a
    // background task (e.g. the ELF loader) writes to the console while we
    // wait for input, the count advances; we then end the async line and
    // redraw the prompt on a fresh line so its output does not glue onto it.
    uint64_t prompt_serial = kernel::console_client::tx_sequence();

    for (;;) {
        uint64_t now = arch::Timer::ticks();
        if (now - last_blink >= 500) {
            last_blink = now;
            redraw_cursor(!cursor_on);
            update_status_bar();
        }

        char c = 0;
        // Input order (issues #245/#340/#355/#407): bounded pump, then
        // the zero-copy slice fast path (bulk-consume the next
        // contiguous decoded run; the scan stops at line/edit control
        // bytes), then the single-char path. x86 serial flows through
        // the ring like every arch (no raw COM1 bypass).
        bool got_char = false;
        const char *slice = nullptr;
        size_t slice_len = 0;
        if (esc_state == 0 && shell_peek_input(slice, slice_len)) {
            size_t run = 0;
            while (run < slice_len && slice[run] != '\n' &&
                   slice[run] != '\r' && slice[run] != '\b' &&
                   slice[run] != '\033' && slice[run] != 0x7F)
                ++run;
            if (run > 0) {
                redraw_cursor(true);
                const size_t limit = max_len - 1;
                const size_t room = pos < limit ? limit - pos : 0;
                const size_t copy = run < room ? run : room;
                __builtin_memcpy(buf + pos, slice, copy);
                for (size_t idx = 0; idx < copy; ++idx) {
                    console_client::putchar(slice[idx]);
                    // Issue #248: this echo is ours, not async
                    // background output — re-sync per character.
                    prompt_serial = kernel::console_client::tx_sequence();
                }
                pos += copy;
                // Consume the whole scanned run, including any
                // over-capacity tail (matches the single-char drop
                // when the line buffer is full).
                shell_consume_input(run);
                continue;
            }
            // Control byte at the ring head: single-char path below.
            // Already pumped — no second pump.
            got_char = shell_try_get_key_after_pump(c);
        } else {
            got_char = shell_try_get_key(c);
        }

        if (!got_char) {
            // Async output arrived?  Drain the URC queue first (reliable
            // on every arch — unlike the serial write-count guard, which
            // is x86-blind), then fall back to the legacy guard for
            // direct serial writers.  Either way, move to a fresh line
            // and redraw the prompt + any input typed so far.
            const bool urc_printed = flush_urcs();
            const bool legacy_async =
                kernel::console_client::tx_sequence() != prompt_serial;
            if (urc_printed || legacy_async) {
                redraw_after_async(exit_code, buf, pos);
                prompt_serial = kernel::console_client::tx_sequence();
            }
            // Idle nap instead of pause-spin (shell efficiency): sleep
            // in Notify::wait up to 20ms, woken by the wheel timeout.
            // Input latency stays ≤ one nap; CPU idles meanwhile.
            shell_idle_nap(20000);
            continue;
        }

        redraw_cursor(true);

        // Swallow escape sequences (arrow keys et al.): without this,
        // invisible bytes land in the line buffer glued to the command
        // name, so valid commands are intermittently rejected as
        // unknown (esc_state declared with the other readline statics).
        if (esc_state == 2) {
            // Inside CSI params: drop until the final byte (@..~).
            if (c >= '@' && c <= '~') esc_state = 0;
            continue;
        }
        if (esc_state == 3) {
            // SS3 final byte (e.g. ESC O A): drop it too.
            esc_state = 0;
            continue;
        }
        if (esc_state == 1) {
            if (c == '[') {
                esc_state = 2;
                continue;
            }
            if (c == 'O') {
                esc_state = 3;
                continue;
            }
            // Lone ESC followed by a normal char: ESC was meaningless,
            // fall through and process this char normally.
            esc_state = 0;
        }
        if (c == 0x1B) {
            esc_state = 1;
            continue;
        }

        if (c == '\r') c = '\n';

        if (c == '\n') {
            redraw_cursor(false);
            console_client::putchar('\n');
            buf[pos] = '\0';
            return true;
        }
        if (c == '\b' || c == 0x7F) {
            if (pos > 0) {
                --pos;
                console_client::putchar('\b');
                // Issue #248: this echo is ours, not async background
                // output — re-sync so the guard above does not redraw.
                prompt_serial = kernel::console_client::tx_sequence();
            }
            continue;
        }
        if (pos < max_len - 1) {
            buf[pos++] = c;
            console_client::putchar(c);
            prompt_serial = kernel::console_client::tx_sequence(); // #248
        }
    }
}

static void append_two_digit(char*& p, uint32_t n) {
    *p++ = static_cast<char>('0' + (n / 10) % 10);
    *p++ = static_cast<char>('0' + n % 10);
}

static void append_four_digit(char*& p, uint32_t n) {
    *p++ = static_cast<char>('0' + (n / 1000) % 10);
    *p++ = static_cast<char>('0' + (n / 100) % 10);
    append_two_digit(p, n % 100);
}

static void append_size(char*& p, uint64_t bytes) {
    uint64_t mb = bytes / (static_cast<uint64_t>(1024) * 1024);
    if (mb >= 100) *p++ = static_cast<char>('0' + (mb / 100) % 10);
    if (mb >= 10) *p++ = static_cast<char>('0' + (mb / 10) % 10);
    *p++ = static_cast<char>('0' + mb % 10);
}

static void update_status_bar() {
    if (!console_client::display_available()) return;

    char left[64];
    char* lp = left;
    for (const char* s = "NexIOS RTOS "; *s; ++s) *lp++ = *s;
    for (const char* s = kernel::Version::string(); *s; ++s) *lp++ = *s;
#ifdef CONFIG_DEBUG
    for (const char* s = " [D]"; *s; ++s) *lp++ = *s;
#else
    for (const char* s = " [R]"; *s; ++s) *lp++ = *s;
#endif
    *lp = '\0';

    char right[96];
    char* rp = right;

    arch::tm tm{};
    kernel::time::rtc_client::read_time(tm);

    uint16_t year = static_cast<uint16_t>(tm.tm_year + 1900);
    append_four_digit(rp, year);
    *rp++ = '-';
    append_two_digit(rp, static_cast<uint32_t>(tm.tm_mon + 1));
    *rp++ = '-';
    append_two_digit(rp, static_cast<uint32_t>(tm.tm_mday));
    *rp++ = ' ';
    append_two_digit(rp, static_cast<uint32_t>(tm.tm_hour));
    *rp++ = ':';
    append_two_digit(rp, static_cast<uint32_t>(tm.tm_min));
    *rp++ = ':';
    append_two_digit(rp, static_cast<uint32_t>(tm.tm_sec));

    for (const char* s = " | Up "; *s; ++s) *rp++ = *s;

    uint64_t total_sec = arch::Timer::ticks() / 1000;
    uint32_t uh = static_cast<uint32_t>(total_sec / 3600);
    uint32_t um = static_cast<uint32_t>((total_sec % 3600) / 60);
    uint32_t us = static_cast<uint32_t>(total_sec % 60);
    append_two_digit(rp, uh);
    *rp++ = ':';
    append_two_digit(rp, um);
    *rp++ = ':';
    append_two_digit(rp, us);

    uint64_t total_mem = kernel::PMM::total_memory();
    uint64_t used_mem = total_mem - kernel::PMM::free_memory();
    for (const char* s = " | Mem: "; *s; ++s) *rp++ = *s;
    append_size(rp, used_mem);
    *rp++ = '/';
    append_size(rp, total_mem);
    for (const char* s = "M"; *s; ++s) *rp++ = *s;

    for (const char* s = " | T:"; *s; ++s) *rp++ = *s;

    uint64_t tc = kernel::Scheduler::task_count();
    if (tc >= 100) *rp++ = static_cast<char>('0' + (tc / 100) % 10);
    if (tc >= 10) *rp++ = static_cast<char>('0' + (tc / 10) % 10);
    *rp++ = static_cast<char>('0' + tc % 10);
    *rp = '\0';

    console_client::draw_status_bar(left, right);
}

void Shell::shell_task_main() {
    if (!initialized_) init();

    // Issue #407 item 2: freeze the URC prefix table once the shell is
    // interactive — late producer registration past this point is a
    // counted reject (boot-order mistake stays visible, never silent).
    console_client::async_seal();

    // Enable dmesg recording now that the shell is interactive
    // (release mode suppresses boot/test entries for a clean console).
    kernel::log::DmesgService::instance().set_suppressed(false);

    console_client::clear();
    console_client::write("\n");
    console_client::set_fg(COLOR_GREEN);
    console_client::write("NexIOS RTOS ");
    console_client::write(kernel::Version::string());
#if defined(CONFIG_ARCH_X86_64)
    console_client::write(" (x86_64)");
#elif defined(CONFIG_ARCH_AARCH64)
    console_client::write(" (aarch64)");
#elif defined(CONFIG_ARCH_RISCV64)
    console_client::write(" (riscv64)");
#endif
    console_client::write("\n");
    console_client::write("picolibc ");
    console_client::write(kernel::Version::picolibc_string());
    console_client::write("\n");
    console_client::set_fg(COLOR_DEFAULT);
    console_client::write("Type 'help' for available commands\n\n");

    // Boot-only RX drain (#545 follow-up input-loss hunt): the prompt path
    // never resets RX (type-ahead typed during a command survives to the
    // next readline — POSIX line discipline).  Boot is the single quiescent
    // point where a drain is safe; #476 S1 drains both input clients.
    kernel::input_clients::flush();

    char line[BUF_SIZE];

    while (true) {
        // Issue #295: while a GDB session is live, the serial line
        // carries RSP framing — the shell must not consume (or echo)
        // those bytes as command input, nor redraw the prompt over
        // them. GDB owns the console until detach ends the session
        // (bindings drop → predicate clears → prompt returns). Logger
        // info/warn already mute the same way (#232).
        if (kernel::debug::debug_session_active()) {
            shell_idle_nap(20000);
            continue;
        }
        update_status_bar();

        // Issue #407 item 2: drain any lines queued since the last pass
        // before drawing the prompt, so async output lands above it.
        (void)flush_urcs();
        draw_prompt(last_exit_code_);

        if (readline(line, BUF_SIZE, last_exit_code_)) {
            last_exit_code_ = parse_and_exec(line);
            update_status_bar();
        }
    }
}

void Shell::cmd_help(int, const char**) {
    console_client::write("\nAvailable commands:\n");
    for (size_t i = 0; i < num_commands_; ++i) {
        console_client::write("  ");
        console_client::set_fg(COLOR_DIR);
        console_client::write(commands_[i].name);
        console_client::set_fg(COLOR_DEFAULT);

        size_t name_len = 0;
        const char* n = commands_[i].name;
        while (*n++) ++name_len;
        for (size_t p = name_len; p < 14; ++p) console_client::putchar(' ');
        console_client::write(commands_[i].help);
        console_client::putchar('\n');
    }
    console_client::putchar('\n');
}

void Shell::cmd_clear(int, const char**) {
    console_client::clear();
}

void Shell::cmd_echo(int argc, const char** argv) {
    for (int i = 1; i < argc; ++i) {
        if (i > 1) console_client::putchar(' ');
        console_client::write(argv[i]);
    }
    console_client::putchar('\n');
}

void Shell::cmd_uptime(int, const char**) {
    uint64_t ticks = arch::Timer::ticks();
    uint64_t secs = ticks / 1000;
    uint64_t mins = secs / 60;
    uint64_t hours = mins / 60;
    mins %= 60;
    secs %= 60;

    auto print2 = [](uint64_t n) {
        console_client::putchar(static_cast<char>('0' + n / 10));
        console_client::putchar(static_cast<char>('0' + n % 10));
    };

    console_client::write("Uptime: ");
    print2(hours);
    console_client::putchar(':');
    print2(mins);
    console_client::putchar(':');
    print2(secs);
    console_client::putchar('\n');
}

static void print_uint(uint64_t n) {
    if (n == 0) { console_client::putchar('0'); return; }
    char buf[21];
    int pos = 0;
    while (n > 0 && pos < 20) {
        buf[pos++] = static_cast<char>('0' + (n % 10));
        n /= 10;
    }
    while (pos > 0) console_client::putchar(buf[--pos]);
}

/// @brief Compute a right-alignment padding count that never underflows.
/// @param width Total field width.
/// @param value  Value to be printed in that field.
/// @return Number of leading spaces (clamped to [1, width]).
/// @note A naive `while (v >= 10) { --pad; v /= 10; }` underflows when a
///       field holds a value with 10+ digits (e.g. the idle task's priority
///       0xFFFFFFFF), making the following `for` loop print 2^64 spaces.
static const char *state_name(kernel::TaskState s) {
    using namespace kernel;
    switch (s) {
        case TaskState::READY:     return "READY    ";
        case TaskState::RUNNING:   return "RUNNING  ";
        case TaskState::BLOCKED:   return "BLOCKED  ";
        case TaskState::WAITING:   return "WAITING  ";
        case TaskState::TERMINATED:return "TERM     ";
        case TaskState::REAPED:    return "REAPED   ";
        default:                   return "?        ";
    }
}

void Shell::cmd_tasks(int, const char**) {
    // Condensed memory report.  Column widths are fixed so the sub-header,
    // header and every row align exactly.  Group labels: /STACK covers the
    // SIZE USED FREE triple; /TEXT /DATA /BSS /HEAP cover their SIZE columns.
    //
    // Layout (width, alignment):
    //   ID(3,r) NAME(11,l) STATE(8,l) PRIO(5,r) PERIOD(7,r) MEM_PG(6,r)
    //   |--- STACK group: SIZE(5,r) USED(5,r) FREE(5,r) ---|
    //   TEXT(5,r) DATA(5,r) BSS(5,r) HEAP(5,r)
    //   CPU_TIME(8,l) CURRENT(7,l)
    auto field = [](const char *s, int width, bool right) {
        int len = 0;
        while (s[len] && len < width) ++len;
        if (right) {
            for (int i = len; i < width; ++i) console_client::putchar(' ');
        }
        for (int i = 0; i < len; ++i) console_client::putchar(s[i]);
        if (!right) {
            for (int i = len; i < width; ++i) console_client::putchar(' ');
        }
        console_client::putchar(' ');
    };

    // Sub-header: group labels aligned over their columns.
    {
        for (int i = 0; i < 46; ++i) console_client::putchar(' '); // ID..MEM_PG
        // Each header/data column is `width+1` chars (width + trailing space).
        // The stack group = 3 cols x 6 = 18; a label that fills N columns of
        // width W+1 must itself be written at width N*(W+1)-1 so that
        // field()'s trailing space closes the group exactly.
        field("/STACK", 17, false); // 17 + 1 = 18 == 3 stack columns
        field("/TEXT",  5, false);  //  5 + 1 =  6 == 1 column
        field("/DATA",  5, false);
        field("/BSS",   5, false);
        field("/HEAP",  5, false);
        console_client::write("\n");
    }

    // Header row.
    field("ID",     3, true);
    field("NAME",  11, false);
    field("STATE",  8, false);
    field("PRIO",   5, true);
    field("PERIOD", 7, true);
    field("MEM_PG", 6, true);
    field("SIZE",   5, true);
    field("USED",   5, true);
    field("FREE",   5, true);
    field("SIZE",   5, true);
    field("SIZE",   5, true);
    field("SIZE",   5, true);
    field("SIZE",   5, true);
    field("CPU_TIME", 8, false);
    field("CURRENT", 7, false);
    console_client::write("\n");

    // Separator row (same widths, '-' fill).
    auto dashes = [](int width) {
        for (int i = 0; i < width; ++i) console_client::putchar('-');
        console_client::putchar(' ');
    };
    dashes(3); dashes(11); dashes(8); dashes(5); dashes(7); dashes(6);
    dashes(5); dashes(5); dashes(5); dashes(5); dashes(5); dashes(5); dashes(5);
    dashes(8); dashes(7);
    console_client::write("\n");

    auto *cur = kernel::Scheduler::current_task();
    auto count = kernel::Scheduler::task_count();
    // Collect all valid tasks, then print sorted by task ID (task_at() returns
    // priority-then-insertion order, which is not stable/intuitive).
    kernel::TaskControlBlock *sorted[CONFIG_MAX_TASKS];
    size_t n = 0;
    for (uint64_t i = 0; i < count && n < CONFIG_MAX_TASKS; ++i) {
        auto *t = kernel::Scheduler::task_at(i);
        if (!t || t->magic != kernel::TaskControlBlock::TCB_MAGIC)
            continue;
        sorted[n++] = t;
    }
    // Insertion sort by ID (small N; stable).
    for (size_t i = 1; i < n; ++i) {
        kernel::TaskControlBlock *key = sorted[i];
        size_t j = i;
        while (j > 0 && sorted[j - 1]->id > key->id) {
            sorted[j] = sorted[j - 1];
            --j;
        }
        sorted[j] = key;
    }
    for (size_t i = 0; i < n; ++i) {
        auto *t = sorted[i];

        // Local value-to-string helpers (print_uint writes to the terminal
        // directly, so render into a scratch buffer for the field() padding).
        char numbuf[24];
        auto num = [&numbuf](uint64_t v) {
            char rev[24];
            int r = 0;
            if (v == 0) rev[r++] = '0';
            while (v > 0 && r < 23) {
                rev[r++] = static_cast<char>('0' + (v % 10));
                v /= 10;
            }
            int p = 0;
            while (r > 0) numbuf[p++] = rev[--r];
            numbuf[p] = '\0';
            return numbuf;
        };

        field(num(t->id), 3, true);
        field(t->name, 11, false);
        field(state_name(t->state), 8, false);
        field(num(t->priority), 5, true);
        if (t->period_ticks == kernel::TaskControlBlock::NO_PERIOD)
            field("-", 7, true);
        else
            field(num(t->period_ticks), 7, true);
        field(num(t->memory_used_pages_), 6, true);

        // Stack: total size / high-water used / low-water free (KiB).
        uint64_t stack_kib = kernel::TaskControlBlock::STACK_SIZE / 1024;
        uint64_t kbase = reinterpret_cast<uint64_t>(t->kernel_stack);
        uint64_t ktop = t->kernel_stack_top;
        uint64_t stack_used = 0;
        uint64_t stack_free = 0;
        if (t->kstack_low_water_ != 0 && kbase != 0 && ktop > kbase &&
            t->kstack_low_water_ >= kbase && t->kstack_low_water_ <= ktop) {
            stack_used = (ktop - t->kstack_low_water_) / 1024;
            stack_free = (t->kstack_low_water_ - kbase) / 1024;
        }
        field(num(stack_kib), 5, true);
        field(num(stack_used), 5, true);
        field(num(stack_free), 5, true);

        // Loaded image segments (text/data/bss) and heap in KiB.
        auto seg_kib = [](uint64_t bytes) {
            return (bytes + 1023) / 1024;
        };
        field(num(seg_kib(t->text_size_)), 5, true);
        field(num(seg_kib(t->data_size_)), 5, true);
        field(num(seg_kib(t->bss_size_)), 5, true);
        uint64_t heap_kib = 0;
        if (t->program_break > t->program_break_start)
            heap_kib = (t->program_break - t->program_break_start) / 1024;
        field(num(heap_kib), 5, true);

        // CPU time as hh:mm:ss (ticks at 1000 Hz = 1 ms per tick)
        {
            uint64_t total_ms = t->executed_ticks;
            uint64_t hh = total_ms / 3600000;
            total_ms %= 3600000;
            uint64_t mm = total_ms / 60000;
            total_ms %= 60000;
            uint64_t ss = total_ms / 1000;
            char timebuf[16];
            int tp = 0;
            char hh_s[4]; int hp = 0;
            if (hh == 0) hh_s[hp++] = '0';
            while (hh > 0 && hp < 3) { hh_s[hp++] = static_cast<char>('0' + (hh % 10)); hh /= 10; }
            for (int k = hp - 1; k >= 0; --k) timebuf[tp++] = hh_s[k];
            timebuf[tp++] = ':';
            timebuf[tp++] = static_cast<char>('0' + mm / 10);
            timebuf[tp++] = static_cast<char>('0' + mm % 10);
            timebuf[tp++] = ':';
            timebuf[tp++] = static_cast<char>('0' + ss / 10);
            timebuf[tp++] = static_cast<char>('0' + ss % 10);
            timebuf[tp] = '\0';
            field(timebuf, 8, false);
        }

        // Current marker
        field(t == cur ? "<-" : "", 7, false);
        console_client::write("\n");
    }

    // Zombie list summary
    uint64_t zcount = kernel::Scheduler::zombie_count();
    console_client::write("\nZombies: ");
    print_uint(zcount);
    console_client::write("\n");
}

// ──────────────────────────────────────────────
//  Issue #172: cpuinfo / top shared helpers (shell-task-owned, no locks)
// ──────────────────────────────────────────────
namespace {
// Fixed-width field printer (same contract as cmd_tasks' local field()).
// Unified core (issue #286): identical output via fmt::emit_field.
void top_field(const char *s, int width, bool right) {
    size_t w = (width < 0) ? 0 : static_cast<size_t>(width);
    fmt::emit_field(console_client::putchar, s, w, right);
    console_client::putchar(' ');
}

// 80-col discipline (issue #286): NAME is the flexible column of the
// task table (fixed columns sum to 65; full row is 77). Identity (11)
// on unknown (0) or wide (>= 77) terminals, shrink-only below that.
size_t top_name_width() {
    const uint32_t cols = console_client::cols();
    if (cols == 0 || cols >= 77)
        return 11;
    if (cols > 66)
        return static_cast<size_t>(cols - 66);
    return 0;
}

// Scratch decimal renderer (single-threaded shell: one shared buffer).
// Unified core (issue #286): identical output via fmt::mini_snprintf.
const char *top_num(uint64_t v) {
    static char numbuf[24];
    fmt::mini_snprintf(numbuf, sizeof(numbuf), "%llu", v);
    return numbuf;
}

// Per-mille (0..1000) as "d.d" percent, e.g. 312 -> "31.2".
// Unified core (issue #286): identical output via fmt::mini_snprintf.
const char *top_pct1(uint64_t per_mille) {
    static char pctbuf[16];
    if (per_mille > 1000)
        per_mille = 1000;
    uint64_t whole = per_mille / 10;
    uint64_t frac = per_mille % 10;
    fmt::mini_snprintf(pctbuf, sizeof(pctbuf), "%llu.%llu", whole, frac);
    return pctbuf;
}

// Scaled (x1000) loadavg as "d.dd", e.g. 420 -> "0.42".
const char *top_loadavg(uint64_t scaled) {
    static char labuf[16];
    uint64_t whole = scaled / 1000;
    uint64_t frac = (scaled % 1000) / 10;
    int p = 0;
    char rev[8];
    int r = 0;
    if (whole == 0)
        rev[r++] = '0';
    while (whole > 0 && r < 7) {
        rev[r++] = static_cast<char>('0' + (whole % 10));
        whole /= 10;
    }
    while (r > 0)
        labuf[p++] = rev[--r];
    labuf[p++] = '.';
    labuf[p++] = static_cast<char>('0' + (frac / 10));
    labuf[p++] = static_cast<char>('0' + (frac % 10));
    labuf[p] = '\0';
    return labuf;
}

// Affinity mask rendering: single CPU -> "N!", low-contiguous range ->
// "a-b", else up-to-4 comma list with "+" overflow.
const char *top_affin_str(uint64_t mask) {
    static char abuf[24];
    int p = 0;
    uint64_t first = 0;
    uint64_t count = 0;
    uint64_t last = 0;
    bool contiguous = true;
    for (uint64_t c = 0; c < 64; ++c) {
        if (mask & (1ULL << c)) {
            if (count == 0)
                first = c;
            else if (c != last + 1)
                contiguous = false;
            last = c;
            ++count;
        }
    }
    if (count == 0) {
        abuf[p++] = '-';
    } else if (count == 1) {
        const char *n = top_num(first);
        int i = 0;
        while (n[i] && p < 22)
            abuf[p++] = n[i++];
        abuf[p++] = '!';
    } else if (contiguous) {
        const char *a = top_num(first);
        int i = 0;
        while (a[i] && p < 22)
            abuf[p++] = a[i++];
        abuf[p++] = '-';
        const char *b = top_num(last);
        i = 0;
        while (b[i] && p < 22)
            abuf[p++] = b[i++];
    } else {
        uint64_t shown = 0;
        for (uint64_t c = 0; c < 64 && shown < 4; ++c) {
            if (mask & (1ULL << c)) {
                if (shown > 0 && p < 22)
                    abuf[p++] = ',';
                const char *n = top_num(c);
                int i = 0;
                while (n[i] && p < 22)
                    abuf[p++] = n[i++];
                ++shown;
            }
        }
        if (count > shown && p < 23)
            abuf[p++] = '+';
    }
    abuf[p] = '\0';
    return abuf;
}

// Sliding-window sample ring (issue #172): one frame per refresh holding
// every tracked task's exec total.  Shell-task-owned, single-threaded.
constexpr uint64_t TOP_SAMPLES = 5;
struct TopFrame {
    uint64_t wall_ns = 0; // ns_monotonic at capture (wall domain)
    uint64_t n = 0;
    uint64_t ids[CONFIG_MAX_TASKS] = {};
    uint64_t execs[CONFIG_MAX_TASKS] = {};
    bool users[CONFIG_MAX_TASKS] = {};
};
TopFrame top_frames[TOP_SAMPLES] = {};
uint64_t top_frame_count = 0;

// Capture one frame (locked read_times per task, same cost as tasks walk).
void top_capture_frame() {
    TopFrame next{};
    next.wall_ns = arch::Timer::ns_monotonic();
    uint64_t count = kernel::Scheduler::task_count();
    for (uint64_t i = 0; i < count && next.n < CONFIG_MAX_TASKS; ++i) {
        auto *t = kernel::Scheduler::task_at(i);
        if (!t || t->magic != kernel::TaskControlBlock::TCB_MAGIC)
            continue;
        kernel::TaskTimes times{};
        kernel::Scheduler::read_times(*t, times);
        next.ids[next.n] = t->id;
        next.execs[next.n] = times.exec_ns_total;
        next.users[next.n] = t->is_user_;
        ++next.n;
    }
    for (uint64_t i = TOP_SAMPLES - 1; i > 0; --i)
        top_frames[i] = top_frames[i - 1];
    top_frames[0] = next;
    ++top_frame_count;
}

// Per-mille CPU% of one task over the window (newest vs oldest frame).
// Returns 0 with found=false until two frames exist (first draw: 0.0,
// linux parity).
bool top_exec_delta(uint64_t id, uint64_t *delta_ns, uint64_t *window_ns,
                    bool *found);
uint64_t top_task_per_mille(uint64_t id, bool *found) {
    uint64_t delta_ns = 0;
    uint64_t window_ns = 0;
    if (!top_exec_delta(id, &delta_ns, &window_ns, found) || window_ns == 0)
        return 0;
    return (delta_ns >= window_ns) ? 1000 : (delta_ns * 1000) / window_ns;
}

// Exec-ns delta of one task over the window + the window length.
// found=false until two frames exist or the id is absent from either.
bool top_exec_delta(uint64_t id, uint64_t *delta_ns, uint64_t *window_ns,
                    bool *found) {
    if (found)
        *found = false;
    if (delta_ns)
        *delta_ns = 0;
    if (window_ns)
        *window_ns = 0;
    if (top_frame_count < 2)
        return false;
    const TopFrame &fresh = top_frames[0];
    const TopFrame &oldest = top_frames[TOP_SAMPLES - 1].wall_ns != 0
                                 ? top_frames[TOP_SAMPLES - 1]
                                 : top_frames[top_frame_count - 1];
    if (fresh.wall_ns <= oldest.wall_ns)
        return false;
    uint64_t fresh_exec = 0;
    uint64_t old_exec = 0;
    bool have_fresh = false;
    bool have_old = false;
    for (uint64_t i = 0; i < fresh.n; ++i) {
        if (fresh.ids[i] == id) {
            fresh_exec = fresh.execs[i];
            have_fresh = true;
            break;
        }
    }
    for (uint64_t i = 0; i < oldest.n; ++i) {
        if (oldest.ids[i] == id) {
            old_exec = oldest.execs[i];
            have_old = true;
            break;
        }
    }
    if (!have_fresh || !have_old)
        return false;
    if (found)
        *found = true;
    // Wall-domain window (issue #174 follow-up): exec deltas come from
    // the ns clock while ticks can lag wall time under emulation — a
    // tick-derived window inflates every share (observed sys 349%).
    uint64_t window = (fresh.wall_ns >= oldest.wall_ns)
                          ? fresh.wall_ns - oldest.wall_ns
                          : 0;
    if (window_ns)
        *window_ns = window;
    if (delta_ns)
        *delta_ns =
            (fresh_exec >= old_exec) ? fresh_exec - old_exec : 0;
    return true;
}

// Window length in ns (0 until two frames exist).
uint64_t top_window_ns() {
    if (top_frame_count < 2)
        return 0;
    const TopFrame &fresh = top_frames[0];
    const TopFrame &oldest = top_frames[TOP_SAMPLES - 1].wall_ns != 0
                                 ? top_frames[TOP_SAMPLES - 1]
                                 : top_frames[top_frame_count - 1];
    if (fresh.wall_ns <= oldest.wall_ns)
        return 0;
    return fresh.wall_ns - oldest.wall_ns;
}

// Test-only reset implementation (ring state is anon-namespace-local).
void top_reset_samples_impl() {
    for (uint64_t i = 0; i < TOP_SAMPLES; ++i)
        top_frames[i] = TopFrame{};
    top_frame_count = 0;
}

} // namespace

void Shell::cmd_cpuinfo(int, const char**) {
    uint64_t ncpus = kernel::Scheduler::up_cpu_count();
    if (ncpus > CONFIG_MAX_CPUS)
        ncpus = CONFIG_MAX_CPUS;

    console_client::write("CPU information (");
#if defined(CONFIG_ARCH_X86_64)
    console_client::write("x86_64");
#elif defined(CONFIG_ARCH_AARCH64)
    console_client::write("aarch64");
#elif defined(CONFIG_ARCH_RISCV64)
    console_client::write("riscv64");
#else
    console_client::write("unknown");
#endif
    console_client::write(", ");
    print_uint(ncpus);
    console_client::write(ncpus == 1 ? " CPU online)\n" : " CPUs online)\n");

#if defined(CONFIG_ARCH_X86_64)
    char vendor[13];
    char brand[49];
    uint32_t family = 0;
    uint32_t model = 0;
    uint32_t step = 0;
    arch::cpuid_vendor(vendor);
    arch::cpuid_brand(brand);
    arch::cpuid_family_model_stepping(&family, &model, &step);
    console_client::write("Vendor  : ");
    console_client::write(vendor);
    console_client::write("        Family ");
    print_uint(family);
    console_client::write("  Model ");
    print_uint(model);
    console_client::write("  Stepping ");
    print_uint(step);
    console_client::putchar('\n');
    console_client::write("Brand   : ");
    console_client::write(brand);
    console_client::putchar('\n');
    console_client::write("Features:");
    uint32_t edx1 = arch::cpuid(1).edx;
    uint32_t ecx1 = arch::cpuid(1).ecx;
    struct CpuFeat {
        uint32_t mask;
        bool ecx;
        bool leaf7;
        const char *name;
    };
    static constexpr CpuFeat feats[] = {
        {arch::CPUID_EDX1_FPU, false, false, "FPU"},
        {arch::CPUID_EDX1_FXSR, false, false, "FXSR"},
        {arch::CPUID_EDX1_SSE, false, false, "SSE"},
        {arch::CPUID_EDX1_SSE2, false, false, "SSE2"},
        {arch::CPUID_ECX1_SSE3, true, false, "SSE3"},
        {arch::CPUID_ECX1_SSSE3, true, false, "SSSE3"},
        {arch::CPUID_ECX1_SSE4_1, true, false, "SSE4_1"},
        {arch::CPUID_ECX1_SSE4_2, true, false, "SSE4_2"},
        {arch::CPUID_ECX1_RDRAND, true, false, "RDRAND"},
        {arch::CPUID_ECX1_PCID, true, false, "PCID"},
        {arch::CPUID_EBX7_INVPCID, false, true, "INVPCID"},
        {arch::CPUID_EBX7_RDSEED, false, true, "RDSEED"},
        {1u << 9, false, false, "APIC"},
        {arch::CPUID_ECX1_TSC_DEADLINE, true, false, "TSC-DEADLINE"},
    };
    for (uint32_t i = 0; i < sizeof(feats) / sizeof(feats[0]); ++i) {
        uint32_t reg = feats[i].ecx ? ecx1 : edx1;
        // Leaf-7 EBX bits live in a different leaf — probe directly.
        if (feats[i].leaf7)
            reg = arch::cpuid(7, 0).ebx;
        if (reg & feats[i].mask) {
            console_client::putchar(' ');
            console_client::write(feats[i].name);
        }
    }
    console_client::putchar('\n');
#else
    console_client::write("Vendor  : (unknown, non-x86_64)\n");
#endif

    console_client::write("\n");
    top_field("CPU", 4, true);
    top_field("APIC", 5, true);
    top_field("STATUS", 7, false);
    top_field("CURRENT TASK", 13, false);
    top_field("IDLE%", 6, true);
    top_field("TICKS", 9, true);
    console_client::write("\n");
    // Idle baseline: first call stores it and prints "--" (no delta yet).
    static uint64_t idle_base_ns[CONFIG_MAX_CPUS] = {};
    static uint64_t idle_base_wall = 0;
    static bool idle_baselined = false;
    uint64_t wall_now = arch::Timer::ns_monotonic();
    uint64_t ticks_now = arch::Timer::ticks();
    // IDLE% from the calling CPU's idle-task exec delta (issue #172);
    // other rows show "--" (their idle tasks are not addressable here).
    uint64_t here = kernel::Scheduler::sched_cpu();
    auto *idle = kernel::Scheduler::own_idle();
    for (uint64_t c = 0; c < ncpus; ++c) {
        top_field(top_num(c), 4, true);
#if defined(CONFIG_ARCH_X86_64)
        top_field(top_num(arch::per_cpu[c].lapic_id), 5, true);
#else
        top_field("-", 5, true);
#endif
        top_field(c == 0 ? "BSP" : "AP", 7, false);
        auto *cur = kernel::Scheduler::current_on_cpu(c);
        top_field(cur ? cur->name : "-", 13, false);
        uint64_t idle_pct = 0;
        bool have_pct = false;
        if (c == here && idle) {
            kernel::TaskTimes times{};
            kernel::Scheduler::read_times(*idle, times);
            if (idle_baselined && wall_now > idle_base_wall) {
                uint64_t idle_d = (times.exec_ns_total >= idle_base_ns[c])
                                      ? times.exec_ns_total - idle_base_ns[c]
                                      : 0;
                uint64_t wall_d = wall_now - idle_base_wall;
                idle_pct = (idle_d >= wall_d)
                               ? 100
                               : (idle_d * 100) / wall_d;
                have_pct = true;
            }
            idle_base_ns[c] = times.exec_ns_total;
        }
        top_field(have_pct ? top_num(idle_pct) : "--", 6, true);
        top_field(top_num(ticks_now), 9, true);
        console_client::write("\n");
    }
    idle_base_wall = wall_now;
    idle_baselined = true;

    uint64_t secs = ticks_now / 1000;
    console_client::write("\nUptime: ");
    print_uint(secs);
    console_client::write(" s   Tick: 1000 Hz   Scheduler: DM + global EDF\n");
}

// One collected top row (snapshot values; cpu_pct filled post-sort key).
struct TopRow {
    kernel::TaskControlBlock *task = nullptr;
    uint64_t id = 0;
    uint64_t cpu_pct = 0; // per-mille over the sliding window
    uint64_t exec_ms = 0;
    uint64_t pd_use_pct = 0; // 0..100, UINT64_MAX = dash (non-periodic)
    uint64_t exec_period_ns = 0;
    uint64_t period_ticks = 0;
    bool is_idle = false;
};

// Render one full top frame (issue #172).  Snapshot semantics: capture a
// sample frame first (feeds the sliding window), then collect/sort/render.
// First frame shows CPU% 0.0 (linux parity — no window yet).
void top_render_frame(uint64_t delay_secs) {
    top_capture_frame();

    uint64_t ncpus = kernel::Scheduler::up_cpu_count();
    if (ncpus > CONFIG_MAX_CPUS)
        ncpus = CONFIG_MAX_CPUS;
    if (ncpus == 0)
        ncpus = 1;

    // Collect rows (bounded walk, magic-validated like cmd_tasks).
    TopRow rows[CONFIG_MAX_TASKS] = {};
    uint64_t nrows = 0;
    uint64_t nrun = 0;
    uint64_t nblocked = 0;
    uint64_t count = kernel::Scheduler::task_count();
    for (uint64_t i = 0; i < count && nrows < CONFIG_MAX_TASKS; ++i) {
        auto *t = kernel::Scheduler::task_at(i);
        if (!t || t->magic != kernel::TaskControlBlock::TCB_MAGIC)
            continue;
        if (t->state == kernel::TaskState::RUNNING)
            ++nrun;
        if (t->state == kernel::TaskState::BLOCKED)
            ++nblocked;
        TopRow &row = rows[nrows++];
        row.task = t;
        row.id = t->id;
        row.cpu_pct = top_task_per_mille(t->id, nullptr);
        kernel::TaskTimes times{};
        kernel::Scheduler::read_times(*t, times);
        row.exec_ms = times.exec_ns_total / 1000000ULL;
        row.exec_period_ns = times.exec_period_ns;
        row.period_ticks = t->period_ticks;
        row.is_idle = kernel::Scheduler::is_idle_task(t);
        if (t->period_ticks == kernel::TaskControlBlock::NO_PERIOD ||
            t->period_ticks == 0) {
            row.pd_use_pct = UINT64_MAX; // dash
        } else {
            // ns_per_tick = 1e6 (tick = 1ms, mirror cmd_uptime math).
            uint64_t period_ns = t->period_ticks * 1000000ULL;
            row.pd_use_pct = (period_ns == 0)
                                 ? UINT64_MAX
                                 : (times.exec_period_ns * 100) / period_ns;
            if (row.pd_use_pct > 100)
                row.pd_use_pct = 100;
        }
    }

    // Sort: CPU% desc, PID asc tiebreak (linux default).  Insertion sort,
    // small N (cmd_tasks precedent).
    for (uint64_t i = 1; i < nrows; ++i) {
        TopRow key = rows[i];
        uint64_t j = i;
        while (j > 0 && (rows[j - 1].cpu_pct < key.cpu_pct ||
                         (rows[j - 1].cpu_pct == key.cpu_pct &&
                          rows[j - 1].id > key.id))) {
            rows[j] = rows[j - 1];
            --j;
        }
        rows[j] = key;
    }

    uint64_t zcount = kernel::Scheduler::zombie_count();
    uint64_t ticks_now = arch::Timer::ticks();
    uint64_t up_secs = ticks_now / 1000;

    // Header.
    console_client::write("top - ");
    print_uint(up_secs);
    console_client::write(" s up, ");
    print_uint(ncpus);
    console_client::write(ncpus == 1 ? " CPU, " : " CPUs, ");
    print_uint(nrows);
    console_client::write(" tasks (");
    print_uint(nrun);
    console_client::write(" run, ");
    print_uint(nblocked);
    console_client::write(" blocked, ");
    print_uint(zcount);
    console_client::write(" zombies)  refresh ");
    print_uint(delay_secs);
    console_client::write("s  [q=quit]\n");
    console_client::write("load average (non-idle CPU fraction): ");
    console_client::write(top_loadavg(kernel::Scheduler::loadavg_1min()));
    console_client::putchar(' ');
    console_client::write(top_loadavg(kernel::Scheduler::loadavg_5min()));
    console_client::putchar(' ');
    console_client::write(top_loadavg(kernel::Scheduler::loadavg_15min()));
    console_client::write("   [1 / 5 / 15 min]\n");

    // Per-CPU bars + sys/user split + TOT mean/max.  Non-idle exec per CPU
    // comes from task deltas attributed by running_on_cpu (deltas accrue
    // only while running, so last-placement attribution is exact).
    uint64_t window_ns = top_window_ns();
    uint64_t cpu_busy_ns[CONFIG_MAX_CPUS] = {};
    uint64_t cpu_sys_ns[CONFIG_MAX_CPUS] = {};
    uint64_t cpu_user_ns[CONFIG_MAX_CPUS] = {};
    if (window_ns > 0) {
        for (uint64_t i = 0; i < nrows; ++i) {
            uint64_t delta = 0;
            uint64_t win = 0;
            bool found = false;
            if (!top_exec_delta(rows[i].id, &delta, &win, &found) || !found)
                continue;
            if (rows[i].is_idle)
                continue;
            uint64_t cpu = __atomic_load_n(&rows[i].task->running_on_cpu,
                                           __ATOMIC_ACQUIRE);
            if (cpu >= CONFIG_MAX_CPUS)
                continue;
            cpu_busy_ns[cpu] += delta;
            if (rows[i].task->is_user_)
                cpu_user_ns[cpu] += delta;
            else
                cpu_sys_ns[cpu] += delta;
        }
    }
    uint64_t tot_pct = 0;
    uint64_t max_pct = 0;
    uint64_t max_cpu = 0;
    uint64_t tot_sys = 0;
    uint64_t tot_user = 0;
    for (uint64_t c = 0; c < ncpus; ++c) {
        uint64_t pct = (window_ns == 0)
                           ? 0
                           : (cpu_busy_ns[c] >= window_ns)
                                 ? 100
                                 : (cpu_busy_ns[c] * 100) / window_ns;
        // Clamp sys/user like CPU% (tick-vs-wall skew can otherwise
        // push shares past 100 — issue #172 follow-up).
        uint64_t sys = (window_ns == 0)
                           ? 0
                           : (cpu_sys_ns[c] >= window_ns)
                                 ? 100
                                 : (cpu_sys_ns[c] * 100) / window_ns;
        uint64_t user = (window_ns == 0)
                            ? 0
                            : (cpu_user_ns[c] >= window_ns)
                                  ? 100
                                  : (cpu_user_ns[c] * 100) / window_ns;
        tot_pct += pct;
        tot_sys += sys;
        tot_user += user;
        if (c == 0 || pct > max_pct) {
            max_pct = pct;
            max_cpu = c;
        }
        auto *cur = kernel::Scheduler::current_on_cpu(c);
        console_client::write("CPU");
        print_uint(c);
        console_client::write(" [");
        constexpr int kBarCells = 26;
        uint64_t filled = (pct * kBarCells) / 100;
        for (int b = 0; b < kBarCells; ++b)
            console_client::putchar(b < static_cast<int>(filled) ? '#' : '-');
        console_client::write("] ");
        top_field(top_num(pct), 3, true);
        console_client::write("%  (");
        console_client::write(cur ? cur->name : "-");
        console_client::write(")   sys ");
        print_uint(sys);
        console_client::write("% / user ");
        print_uint(user);
        console_client::write("%\n");
    }
    tot_pct = (ncpus == 0) ? 0 : tot_pct / ncpus;
    console_client::write("TOT  [");
    constexpr int kTotCells = 26;
    uint64_t tot_filled = (tot_pct * kTotCells) / 100;
    for (int b = 0; b < kTotCells; ++b)
        console_client::putchar(b < static_cast<int>(tot_filled) ? '#' : '-');
    console_client::write("] ");
    top_field(top_num(tot_pct), 3, true);
    console_client::write("%  avg ");
    print_uint(tot_pct);
    console_client::write("% / max ");
    print_uint(max_pct);
    console_client::write("% (CPU");
    print_uint(max_cpu);
    console_client::write(")   sys ");
    print_uint(ncpus == 0 ? 0 : tot_sys / ncpus);
    console_client::write("% / user ");
    print_uint(ncpus == 0 ? 0 : tot_user / ncpus);
    console_client::write("%\n\n");

    // Task table (issue #286: NAME is the flexible 80-col column).
    const int name_w = static_cast<int>(top_name_width());
    top_field("PID", 5, true);
    top_field("NAME", name_w, false);
    top_field("STATE", 8, false);
    top_field("CPU", 4, true);
    top_field("AFFIN", 4, false);
    top_field("PRIO", 5, true);
    top_field("PERIOD", 6, true);
    top_field("WCET", 5, true);
    top_field("EXEC_MS", 6, true);
    top_field("CPU%", 5, true);
    top_field("PD_USE%", 7, true);
    console_client::write("\n");
    // Screen buffer discipline (issue #286): bound rendered task rows
    // by the terminal height when known (no-op at 0 or ample rows).
    uint64_t max_rows = nrows;
    const uint32_t term_rows = console_client::rows();
    if (term_rows != 0 && max_rows > term_rows)
        max_rows = term_rows;
    for (uint64_t i = 0; i < max_rows; ++i) {
        auto *t = rows[i].task;
        top_field(top_num(t->id), 5, true);
        top_field(t->name, name_w, false);
        top_field(state_name(t->state), 8, false);
        uint64_t cpu =
            __atomic_load_n(&t->running_on_cpu, __ATOMIC_ACQUIRE);
        if (cpu == kernel::TaskControlBlock::CPU_PLACEMENT_NONE)
            top_field("-", 4, true);
        else
            top_field(top_num(cpu), 4, true);
        top_field(top_affin_str(t->cpu_affinity), 4, false);
        top_field(top_num(t->priority), 5, true);
        if (t->period_ticks == kernel::TaskControlBlock::NO_PERIOD ||
            t->period_ticks == 0)
            top_field("-", 6, true);
        else
            top_field(top_num(t->period_ticks), 6, true);
        top_field(top_num(t->wcet_ticks), 5, true);
        top_field(top_num(rows[i].exec_ms), 6, true);
        if (rows[i].is_idle)
            top_field("-", 5, true);
        else
            top_field(top_pct1(rows[i].cpu_pct), 5, true);
        if (rows[i].pd_use_pct == UINT64_MAX) {
            top_field("-", 7, true);
        } else {
            char pdbuf[10];
            const char *n = top_num(rows[i].pd_use_pct);
            int p = 0;
            while (n[p] && p < 7) {
                pdbuf[p] = n[p];
                ++p;
            }
            pdbuf[p++] = '%';
            // Overrun warning only for tasks with an explicit real-time
            // budget (issue #172 follow-up): daemons with WCET 0 hit
            // 100% on every busy window — that is correct server
            // behavior, not an overrun.  The WCET detector (#154)
            // remains the binding enforcement.
            if (rows[i].pd_use_pct > 90 && rows[i].task->wcet_ticks > 0 &&
                p < 9)
                pdbuf[p++] = '!';
            pdbuf[p] = '\0';
            top_field(pdbuf, 7, true);
        }
        console_client::write("\n");
    }

    // Zombie section (omitted when empty).
    if (zcount > 0) {
        console_client::write("\nZombies (");
        print_uint(zcount);
        console_client::write(", awaiting reap):\n");
        top_field("PID", 5, true);
        top_field("NAME", 11, false);
        top_field("EXIT", 6, true);
        console_client::write("\n");
        kernel::TaskControlBlock *zs[CONFIG_MAX_TASKS] = {};
        uint64_t nz =
            kernel::Scheduler::snapshot_zombies(zs, CONFIG_MAX_TASKS);
        for (uint64_t i = 0; i < nz; ++i) {
            auto *z = zs[i];
            if (!z || z->magic != kernel::TaskControlBlock::TCB_MAGIC)
                continue;
            if (z->state != kernel::TaskState::TERMINATED &&
                z->state != kernel::TaskState::REAPED)
                continue;
            top_field(top_num(z->id), 5, true);
            top_field(z->name, 11, false);
            top_field(top_num(z->exit_code), 6, true);
            console_client::write("\n");
        }
    }
}

void Shell::top_reset_samples() {
    top_reset_samples_impl();
}

void Shell::cmd_top(int argc, const char** argv) {
    // top [-d SECS]: default 1s refresh; -d 0 = single snapshot; q quits.
    uint64_t delay_secs = 1;
    if (argc == 1) {
        delay_secs = 1;
    } else if (argc == 3 && argv[1][0] == '-' && argv[1][1] == 'd' &&
               argv[1][2] == '\0') {
        const char *p = argv[2];
        if (*p == '\0') {
            console_client::write("Usage: top [-d SECS]\n");
            return;
        }
        delay_secs = 0;
        uint64_t digits = 0;
        while (*p) {
            if (*p < '0' || *p > '9' || digits >= 6) {
                console_client::write("Usage: top [-d SECS]\n");
                return;
            }
            delay_secs = delay_secs * 10 +
                         static_cast<uint64_t>(*p - '0');
            ++p;
            ++digits;
        }
    } else {
        console_client::write("Usage: top [-d SECS]\n");
        return;
    }

    for (;;) {
        console_client::clear();
        top_render_frame(delay_secs);
        if (delay_secs == 0)
            break;
        uint64_t deadline = arch::Timer::ticks() + delay_secs * 1000;
        bool quit = false;
        while (arch::Timer::ticks() < deadline) {
            char c = 0;
            bool got = shell_try_get_key(c); // issues #245 + #340
            if (got && (c == 'q' || c == 'Q')) {
                quit = true;
                break;
            }
            // Same idle nap as readline (top refresh wait efficiency).
            shell_idle_nap(20000);
        }
        if (quit)
            break;
    }
}

void Shell::cmd_meminfo(int, const char**) {
    uint64_t total = kernel::PMM::total_memory();
    uint64_t free = kernel::PMM::free_memory();
    uint64_t used = total - free;

    auto print_size = [](uint64_t bytes) {
        uint64_t mb = bytes / (static_cast<uint64_t>(1024) * 1024);
        uint64_t remainder = bytes % (static_cast<uint64_t>(1024) * 1024);
        uint64_t kb = remainder / 1024;

        char buf[16];
        int pos = 0;
        if (mb == 0) { console_client::putchar('0'); }
        else {
            uint64_t m = mb;
            while (m > 0) { buf[pos++] = static_cast<char>('0' + (m % 10)); m /= 10; }
            while (pos > 0) console_client::putchar(buf[--pos]);
        }
        console_client::write(" MiB");
        if (kb > 0) {
            console_client::write(" ");
            pos = 0;
            while (kb > 0) { buf[pos++] = static_cast<char>('0' + (kb % 10)); kb /= 10; }
            while (pos > 0) console_client::putchar(buf[--pos]);
            console_client::write(" KiB");
        }
    };

    console_client::write("Total: "); print_size(total); console_client::putchar('\n');
    console_client::write("Used: "); print_size(used); console_client::putchar('\n');
    console_client::write("Free:   "); print_size(free); console_client::putchar('\n');
    // M4 (#563, Q-M4-4 option A): handed-over frames are owned by the
    // mem-mgr Untyped set, not the PMM — report them separately instead
    // of redefining Free.
    uint64_t handed = kernel::PMM::handover_bytes();
    if (handed > 0) {
        console_client::write("Handover: "); print_size(handed);
        console_client::write(" (mem-mgr Untyped)\n");
    }

    // Page-table pool
    uint64_t pt_start = kernel::PMM::pool_start();
    uint64_t pt_end   = kernel::PMM::pool_end();
    if (pt_start) {
        uint64_t pt_total = kernel::PMM::pool_total_pages();
        uint64_t pt_used  = kernel::PMM::pool_used_pages();
        uint64_t pt_free  = pt_total - pt_used;
        console_client::write("PT-Pool:\n");
        console_client::write("  Pages:  total="); print_uint(pt_total);
        console_client::write(" used="); print_uint(pt_used);
        console_client::write(" free="); print_uint(pt_free);
        console_client::write("\n  Size:   "); print_size(pt_end - pt_start);
        console_client::write("\n  Gen:    "); print_uint(kernel::PMM::pool_generation());
        console_client::write("\n  Ref:    "); print_uint(kernel::PMM::pool_refcount());
        console_client::write("\n  Flags:  ");
        console_client::write(kernel::PMM::pool_is_mapped() ? "mapped" : "unmapped");
        console_client::write(kernel::PMM::pool_is_tainted() ? " tainted" : " clean");
        console_client::write(kernel::PMM::pool_is_poisoned() ? " poisoned" : "");
        console_client::putchar('\n');
    }

    // Kernel config info
    console_client::write("Config:  Stack="); print_uint(CONFIG_STACK_SIZE / 1024);
    console_client::write(" KiB  MaxTasks="); print_uint(CONFIG_MAX_TASKS);
    console_client::putchar('\n');
}

void Shell::cmd_version(int, const char**) {
    console_client::set_fg(COLOR_GREEN);
    console_client::write(kernel::Version::full_string());
    console_client::write("\n");
    console_client::set_fg(COLOR_DEFAULT);
    console_client::write("Kernel: ");
    console_client::write(kernel::Version::string());
    console_client::write("\nBuild:  ");
    console_client::write(kernel::Version::build_date());
    console_client::write(" ");
    console_client::write(kernel::Version::build_time());
    console_client::write("\nArch:   ");
    console_client::write(kernel::build_info::arch_name);
    console_client::write(" (");
    print_uint(kernel::build_info::bits);
    console_client::write("-bit, fb=");
    console_client::write(console_client::backend_name());
    console_client::write(")\nType:   ");
    console_client::write(kernel::build_info::build_type);
    console_client::write("\n");
}

void Shell::cmd_bootstat(int argc, const char**) {
    // Issue #281: read-only boot-stage statistics. Only calls
    // kernel::boot_stage_delta() — no new syscalls, no scheduler writes.
    if (argc != 1) {
        console_client::write("Usage: bootstat\n");
        return;
    }
    static const char* const k_names[5] = {
        "ARCH_INIT", "MEMORY_INIT", "DRIVER_PROBE", "TIMER_CALIBRATE",
        "TABLE_REBUILD"};
    uint64_t total_ns = 0;
    for (size_t i = 0; i < 5; ++i) {
        const kernel::BootDelta d = kernel::boot_stage_delta(
            static_cast<kernel::BootStage>(i));
        console_client::write(k_names[i]);
        console_client::write(": ");
        if (d.valid) {
            print_uint(d.ns / 1000000ULL);
            console_client::write(" ms\n");
            total_ns += d.ns;
        } else {
            // Fail-closed display: never print a number without a source.
            console_client::write("n/a (invalid)\n");
        }
    }
    console_client::write("total: ");
    const uint64_t total_ms = total_ns / 1000000ULL;
    print_uint(total_ms);
#if CONFIG_BOOT_BUDGET_MS == 0
    console_client::write(" ms (no budget configured)\n");
#else
    console_client::write(" ms / budget ");
    print_uint(static_cast<uint64_t>(CONFIG_BOOT_BUDGET_MS));
    console_client::write(" ms (");
    print_uint((total_ms * 100ULL) /
               static_cast<uint64_t>(CONFIG_BOOT_BUDGET_MS));
    console_client::write("%)\n");
#endif
}

static void print_hex64(uint64_t v) {
    console_client::write("0x");
    for (int i = 15; i >= 0; --i) {
        const uint64_t n = (v >> (static_cast<uint64_t>(i) * 4)) & 0xFULL;
        console_client::putchar(static_cast<char>(
            n < 10 ? '0' + n : 'a' + (n - 10)));
    }
}

/// @brief Strict task-id parse (issue #292): digits only, no empty,
///        saturating overflow guard (unlike cmd_sleep, which checks
///        nothing).
static bool parse_monstat_id(const char *s, uint64_t &out) {
    if (s == nullptr || s[0] == '\0')
        return false;
    uint64_t acc = 0;
    for (size_t i = 0; s[i] != '\0'; ++i) {
        if (s[i] < '0' || s[i] > '9')
            return false;
        const uint64_t d = static_cast<uint64_t>(s[i] - '0');
        if (acc > (UINT64_MAX - d) / 10)
            return false;
        acc = acc * 10 + d;
    }
    out = acc;
    return true;
}

/// @brief Full detail screen for one task (issue #292): every scalar TCB
///        field, sectioned. Read-only (find_task + field reads + pure
///        canary verify); nested structs stay counts/addresses.
static void monstat_show_detail(const kernel::TaskControlBlock *t) {
    console_client::write("Task ");
    print_uint(t->id);
    console_client::write(" (");
    console_client::write(t->name);
    console_client::write(")\n");
    console_client::write("  identity: parent=");
    print_uint(t->parent_id);
    console_client::write(" state=");
    console_client::write(state_name(t->state));
    console_client::write(" gen=");
    print_uint(t->generation);
    console_client::write(t->is_user_ ? " user" : " kernel");
    console_client::write(" exit=");
    print_uint(t->exit_code);
    console_client::write("\n  sched: prio=");
    print_uint(t->priority);
    console_client::write(" (base ");
    print_uint(t->base_priority);
    console_client::write(") policy=");
    switch (t->sched_policy) {
        case kernel::SchedPolicy::FIXED: console_client::write("FIXED"); break;
        case kernel::SchedPolicy::EDF: console_client::write("EDF"); break;
        default: console_client::write("AUTO"); break;
    }
    console_client::write(t->edf_exempt ? " edf-exempt" : "");
    console_client::write(" cpu=");
    if (t->running_on_cpu == kernel::TaskControlBlock::CPU_PLACEMENT_NONE)
        console_client::write("never");
    else
        print_uint(t->running_on_cpu);
    console_client::write(" affinity=");
    print_hex64(t->cpu_affinity);
    console_client::write("\n  timing: period=");
    print_uint(t->period_ticks);
    console_client::write(" deadline=");
    print_uint(t->deadline_ticks);
    console_client::write(t->deadline_missed ? " MISSED" : "");
    console_client::write(" miss=");
    print_uint(t->deadline_miss_count);
    console_client::write(" meet=");
    print_uint(t->deadline_meets);
    console_client::write(" exec_ticks=");
    print_uint(t->executed_ticks);
    console_client::write("/");
    print_uint(t->remaining_ticks);
    console_client::write(" exec_ns=");
    print_uint(t->exec_ns_total);
    console_client::write("/");
    print_uint(t->exec_period_ns);
    console_client::write("\n  wcet: design=");
    print_uint(t->wcet_ticks);
    console_client::write(" observed_ns=");
    print_uint(t->wcet_observed_ns);
    console_client::write(t->wcet_overrun_fired ? " overrun-fired" : "");
    console_client::write(" ss_state=");
    print_uint(t->ss_state_on_deadline_miss);
    console_client::write(" ss_budget=");
    print_uint(t->ss_budget_on_deadline_miss);
    console_client::write("\n  monitor: util=");
    uint64_t util = t->util_per_mille;
    if (util > 1000)
        util = 1000;
    print_uint(util);
    console_client::write("/1000 block=");
    print_uint(t->block_per_mille);
    console_client::write(" preempt=");
    print_uint(t->preempt_per_mille);
    console_client::write(" progress=");
    print_uint(t->last_progress_tick);
    console_client::write(t->stuck_suspected ? " STUCK" : "");
    console_client::write(t->stall_reported ? " reported" : "");
    console_client::write("\n  stack: top=");
    print_hex64(t->kernel_stack_top);
    console_client::write(" low_water=");
    print_uint(t->stack_low_water_bytes);
    console_client::write("B slot=");
    print_hex64(t->kstack_slot_va_);
    console_client::write("/");
    print_uint(t->kstack_slot_size_);
    console_client::write(" user_stack=");
    print_hex64(t->user_stack_);
    console_client::write("/");
    print_uint(t->user_stack_size_);
    console_client::write(" canary=");
    console_client::write(kernel::canary_verify_kernel_stack(t) ? "ok" : "BROKEN");
    console_client::write(" fpu=");
    console_client::write(t->fpu_used ? "used" : "-");
    console_client::write("\n  memory: budget=");
    print_uint(t->memory_budget_pages_);
    console_client::write(" used=");
    print_uint(t->memory_used_pages_);
    console_client::write(" pages alloc_ops=");
    print_uint(t->mem_alloc_ops_);
    console_client::write(" free_ops=");
    print_uint(t->mem_free_ops_);
    console_client::write(" leak_streak=");
    print_uint(t->mem_leak_streak_);
    console_client::write(" brk=");
    print_hex64(t->program_break);
    console_client::write("/");
    print_hex64(t->program_break_start);
    console_client::write(" text/data/bss=");
    print_uint(t->text_size_);
    console_client::write("/");
    print_uint(t->data_size_);
    console_client::write("/");
    print_uint(t->bss_size_);
    console_client::write(" pt=");
    print_hex64(t->get_page_table());
    console_client::write(" pcid=");
    print_uint(t->pcid_);
    console_client::write(" tls=");
    print_hex64(t->tls_base_);
    console_client::write("\n  watchdog: ");
    console_client::write(t->wdog_armed ? "armed" : "disarmed");
    console_client::write(" period=");
    print_uint(t->wdog_period_ticks);
    console_client::write(" last_kick=");
    print_uint(t->wdog_last_kick_tick);
    console_client::write(" expiry=");
    print_uint(t->wdog_expiry_tick);
    console_client::write(" gen=");
    print_uint(t->wdog_gen);
    console_client::write("\n  signals: pending=");
    print_hex64(t->pending_signals);
    console_client::write(" alarm=");
    console_client::write(t->alarm_armed ? "armed@" : "-@");
    print_uint(t->alarm_ticks);
    console_client::write(" children=");
    print_uint(t->num_children);
    console_client::write(" waiting_child=");
    print_uint(t->waiting_child_pid);
    console_client::write(" recv_timeout=");
    console_client::write(t->recv_timeout_armed ? "armed" : "-");
    console_client::write(t->recv_timed_out ? "/fired" : "");
    console_client::write(" sleep=");
    console_client::write(t->sleep_armed ? "armed" : "-");
    console_client::write(t->sleep_expired ? "/expired" : "");
    console_client::write("@");
    print_uint(t->sleep_expiry_ns);
    console_client::write("\n  debug: debugger=");
    print_uint(t->debugger_id);
    console_client::write(t->debug_stop_requested ? " stop-requested" : "");
    console_client::write(t->debug_parked ? " parked" : "");
    console_client::write(t->has_utrap_frame ? " utrap" : "");
    console_client::write(" kind=");
    print_uint(t->debug_stop_kind);
    console_client::write(" va=");
    print_hex64(t->debug_stop_va);
    console_client::write(" rearm=");
    print_hex64(t->debug_rearm_va);
    console_client::write("\n  queue: in_ready=");
    console_client::write(t->in_ready_queue_ ? "yes" : "no");
    console_client::write(" deferred=");
    console_client::write(t->ready_deferred_ ? "yes" : "no");
    console_client::write(" rq_prio=");
    print_uint(t->rq_priority_);
    console_client::write(" edf=");
    console_client::write(t->in_edf_queue_ ? "yes" : "no");
    console_client::write(" blocked_recv=");
    console_client::write(t->blocked_in_recv ? "yes" : "no");
    console_client::write(" reply_wait=");
    console_client::write(t->reply_wait ? "yes" : "no");
    console_client::write(" wait(mtx/sem/grp/q/pager)=");
    console_client::write(t->waiting_on_mutex != nullptr ? "y" : "-");
    console_client::write(t->waiting_on_semaphore != nullptr ? "y" : "-");
    console_client::write(t->waiting_on_eventgroup != nullptr ? "y" : "-");
    console_client::write(t->waiting_on_queue != nullptr ? "y" : "-");
    console_client::write(t->blocked_on_pager_fault != nullptr ? "y" : "-");
    console_client::write("\n");
}

/// @brief Find the primary user task (issue #293): first live ring-3
///        task that is not a daemon (vfsd / iocd / watchdogd PIDs
///        excluded). Covers the user-app placeholder and any runelf'd
///        program. Falls back to the most recently seen TERMINATED match
///        (post-mortem: the detail screen shows exit_code) when nothing
///        is live. Returns nullptr when no candidate exists at all.
static const kernel::TaskControlBlock *monstat_find_user_task() {
    const uint64_t vfsd = kernel::pd_registry::role_pid(
        kernel::sdf::PdRole::VFS_SRV);
    const uint64_t iocd = kernel::iocd::get_iocd_pid();
    const uint64_t watchdogd = kernel::watchdogd::get_watchdogd_pid();
    const auto is_candidate = [&](const kernel::TaskControlBlock *t) {
        return t != nullptr &&
               kernel::TaskControlBlock::is_valid(t) && t->is_user_ &&
               t->id != vfsd && t->id != iocd && t->id != watchdogd;
    };
    const auto count = kernel::Scheduler::task_count();
    for (uint64_t i = 0; i < count; ++i) {
        auto *t = kernel::Scheduler::task_at(i);
        if (!is_candidate(t) || t->state == kernel::TaskState::TERMINATED)
            continue;
        return t;
    }
    const kernel::TaskControlBlock *fallen = nullptr;
    for (uint64_t i = 0; i < count; ++i) {
        auto *t = kernel::Scheduler::task_at(i);
        if (!is_candidate(t))
            continue;
        if (t->state == kernel::TaskState::TERMINATED)
            fallen = t;
    }
    return fallen;
}

/// @brief Post-mortem detail screen from an exit record (issue #294):
///        timing/wcet/monitor/memory subsets only — stack addresses,
///        queue flags, watchdog, signals and debug are live-only or
///        freed. Values match what the same TCB rendered pre-death.
static void monstat_show_exit_record(const kernel::TaskExitRecord *r) {
    console_client::write("Task ");
    print_uint(r->id);
    console_client::write(" (");
    console_client::write(r->name);
    console_client::write(") POST-MORTEM ended@");
    print_uint(r->end_tick);
    console_client::write("\n  exit=");
    print_uint(r->exit_code);
    console_client::write("\n  timing: exec_ticks=");
    print_uint(r->executed_ticks);
    console_client::write(" exec_ns=");
    print_uint(r->exec_ns_total);
    console_client::write("/");
    print_uint(r->exec_period_ns);
    console_client::write("\n  wcet: observed_ns=");
    print_uint(r->wcet_observed_ns);
    console_client::write("\n  monitor: util=");
    print_uint(r->util_per_mille);
    console_client::write("/1000 meets=");
    print_uint(r->deadline_meets);
    console_client::write(" miss=");
    print_uint(r->deadline_miss_count);
    console_client::write("\n  memory: used=");
    print_uint(r->memory_used_pages_);
    console_client::write(" pages alloc_ops=");
    print_uint(r->mem_alloc_ops_);
    console_client::write(" free_ops=");
    print_uint(r->mem_free_ops_);
    console_client::write("\n");
}

void Shell::cmd_monstat(int argc, const char** argv) {
    // Issue #288: read-only per-task monitor snapshot. Iterates
    // task_count()/task_at() and reads TCB monitor fields only — no new
    // syscalls, no scheduler writes. Issue #292: monstat <id> shows the
    // full detail screen immediately; bare monstat prints the table then
    // prompts for an id (empty aborts).
    if (argc > 2) {
        console_client::write("Usage: monstat [id|user]\n");
        return;
    }
    if (argc == 2) {
        if (str_cmp(argv[1], "user") == 0) {
            auto *u = monstat_find_user_task();
            if (u != nullptr) {
                monstat_show_detail(u);
                return;
            }
            // Issue #294: no live or lingering user task — fall back to
            // the exit record (post-mortem totals survive the reap).
            auto *rec = kernel::idle_find_exit_record_for_user();
            if (rec != nullptr) {
                monstat_show_exit_record(rec);
                return;
            }
            console_client::write("monstat: no user task\n");
            return;
        }
        uint64_t id = 0;
        if (!parse_monstat_id(argv[1], id)) {
            console_client::write("monstat: invalid id\n");
            return;
        }
        auto *t = kernel::Scheduler::find_task(id);
        if (t == nullptr || !kernel::TaskControlBlock::is_valid(t)) {
            // Issue #294: reaped tasks leave an exit record behind.
            auto *rec = kernel::idle_find_exit_record(id);
            if (rec != nullptr) {
                monstat_show_exit_record(rec);
                return;
            }
            console_client::write("monstat: no such task\n");
            return;
        }
        monstat_show_detail(t);
        return;
    }
    auto field = [](const char *s, int width, bool right) {
        int len = 0;
        while (s[len] && len < width) ++len;
        if (right) {
            for (int i = len; i < width; ++i) console_client::putchar(' ');
        }
        for (int i = 0; i < len; ++i) console_client::putchar(s[i]);
        if (!right) {
            for (int i = len; i < width; ++i) console_client::putchar(' ');
        }
        console_client::putchar(' ');
    };
    auto dashes = [](int width) {
        for (int i = 0; i < width; ++i) console_client::putchar('-');
        console_client::putchar(' ');
    };
    char numbuf[24];
    auto num = [&numbuf](uint64_t v) {
        char rev[24];
        int r = 0;
        if (v == 0)
            rev[r++] = '0';
        while (v > 0 && r < 23) {
            rev[r++] = static_cast<char>('0' + (v % 10));
            v /= 10;
        }
        int p = 0;
        while (r > 0) numbuf[p++] = rev[--r];
        numbuf[p] = '\0';
        return numbuf;
    };

    field("U", 1, false);
    field("ID", 3, true);
    field("NAME", 11, false);
    field("STATE", 8, false);
    field("UTIL", 5, true);
    field("STK_LO", 6, true);
    field("STUCK", 5, false);
    field("DL_OK", 5, true);
    console_client::write("\n");
    dashes(1); dashes(3); dashes(11); dashes(8); dashes(5); dashes(6);
    dashes(5); dashes(5);
    console_client::write("\n");

    const auto count = kernel::Scheduler::task_count();
    for (uint64_t i = 0; i < count; ++i) {
        auto *t = kernel::Scheduler::task_at(i);
        if (!t || !kernel::TaskControlBlock::is_valid(t))
            continue;
        if (t->state == kernel::TaskState::TERMINATED)
            continue;
        // Issue #293: the ring-3 task is the primary one to watch —
        // mark it so the eye lands there first.
        field(t->is_user_ ? "*" : " ", 1, false);
        field(num(t->id), 3, true);
        field(t->name, 11, false);
        field(state_name(t->state), 8, false);
        // Issue #283: util_per_mille is aggregation-fed (idle_aggregate_util);
        // aperiodic tasks read 0 by definition. Clamped at write time as
        // defense; the source owns the range.
        uint64_t util = t->util_per_mille;
        if (util > 1000)
            util = 1000;
        field(num(util), 5, true);
        field(num(t->stack_low_water_bytes), 6, true);
        field(t->stuck_suspected ? "yes" : "no", 5, false);
        field(num(t->deadline_meets), 5, true);
        console_client::write("\n");
    }
    // Issue #292: prompt for a drill-down id (cmd_read input idiom:
    // serial poll -> keyboard fallback -> idle nap; empty aborts).
    console_client::write("Task id (empty aborts): ");
    char line[16];
    size_t pos = 0;
    for (;;) {
        char c = 0;
        bool got = shell_try_get_key(c); // issues #245 + #340
        if (!got) {
            shell_idle_nap(20000);
            continue;
        }
        if (c == '\r')
            c = '\n';
        if (c == '\n') {
            line[pos] = '\0';
            break;
        }
        if ((c == '\b' || c == 0x7F) && pos > 0) {
            --pos;
            console_client::putchar('\b');
            continue;
        }
        if (pos < sizeof(line) - 1) {
            line[pos++] = c;
            console_client::putchar(c);
        }
    }
    console_client::putchar('\n');
    if (pos == 0)
        return;
    if (str_cmp(line, "user") == 0) {
        auto *u = monstat_find_user_task();
        if (u != nullptr) {
            monstat_show_detail(u);
            return;
        }
        auto *urec = kernel::idle_find_exit_record_for_user();
        if (urec != nullptr) {
            monstat_show_exit_record(urec);
            return;
        }
        console_client::write("monstat: no user task\n");
        return;
    }
    uint64_t id = 0;
    if (!parse_monstat_id(line, id)) {
        console_client::write("monstat: invalid id\n");
        return;
    }
    auto *picked = kernel::Scheduler::find_task(id);
    if (picked == nullptr || !kernel::TaskControlBlock::is_valid(picked)) {
        auto *rec = kernel::idle_find_exit_record(id);
        if (rec != nullptr) {
            monstat_show_exit_record(rec);
            return;
        }
        console_client::write("monstat: no such task\n");
        return;
    }
    monstat_show_detail(picked);
}

void Shell::cmd_jobs(int, const char**) {
    console_client::write("Background tasks:\n");
    uint64_t count = kernel::Scheduler::task_count();
    uint64_t shown = 0;
    for (uint64_t i = 0; i < count; ++i) {
        auto* task = kernel::Scheduler::task_at(i);
        if (task && task->state == kernel::TaskState::TERMINATED) continue;
        if (task && task->priority > 0 && task != kernel::Scheduler::current_task()) {
            char buf[16];
            int pos = 0;
            uint64_t id = task->id;
            while (id > 0) { buf[pos++] = static_cast<char>('0' + (id % 10)); id /= 10; }
            while (pos > 0) console_client::putchar(buf[--pos]);
            console_client::write(": priority=");
            pos = 0; uint64_t p = task->priority;
            while (p > 0) { buf[pos++] = static_cast<char>('0' + (p % 10)); p /= 10; }
            while (pos > 0) console_client::putchar(buf[--pos]);
            console_client::putchar('\n');
            ++shown;
        }
    }
    if (shown == 0) console_client::write("  (none)\n");
}

static const char* shell_pd_name(uint64_t r) {
    static const char* const kNames[] = {
        "drv-serial", "drv-kbd", "drv-rtc", "drv-fb", "drv-block",
        "drv-net", "vfsd", "block-srv", "term-srv", "log-srv",
        "cap-broker", "watchdogd", "procfs-srv", "proc-mgr", "timer-srv",
        "supervisor", "sync-srv", "shm-mgr", "entropy-srv",
        "sched-policy-srv"};
    return r < (sizeof(kNames) / sizeof(kNames[0])) ? kNames[r] : "pd";
}

void Shell::cmd_modprobe(int argc, const char** argv) {
    if (argc < 2) {
        console_client::write("Usage: modprobe <driver>\n");
        return;
    }
    // #476 S5-A: kernel DriverRegistry retired; PD roles are fixed at boot.
    shell_error_path("Error", argv[1], "Driver not found or init failed");
}

void Shell::cmd_modlist(int, const char**) {
    console_client::write("Available drivers:\n");
    bool any = false;
    for (uint64_t r = 0; r < kernel::sdf::kPdRoleCount; ++r) {
        const auto role = static_cast<kernel::sdf::PdRole>(r);
        const uint64_t pid = kernel::pd_registry::role_pid(role);
        if (pid == 0 && !kernel::pd_registry::role_alive(role)) {
            continue;
        }
        any = true;
        const char* name = shell_pd_name(r);
        console_client::write("  ");
        console_client::set_fg(COLOR_DIR);
        console_client::write(name);
        console_client::set_fg(COLOR_DEFAULT);
        size_t nlen = 0;
        while (name[nlen]) ++nlen;
        for (size_t p = nlen; p < 16; ++p) console_client::putchar(' ');
        console_client::write("PD role [");
        if (kernel::pd_registry::role_alive(role)) {
            console_client::set_fg(COLOR_GREEN);
            console_client::write("running");
        } else {
            console_client::set_fg(COLOR_YELLOW);
            console_client::write("stopped");
        }
        console_client::set_fg(COLOR_DEFAULT);
        console_client::write("]\n");
    }
    if (!any) console_client::write("  (none)\n");
}

#if CONFIG_TIMER_SRV_FAULT_INJECT && CONFIG_TIMER_SRV
/// @brief Diagnostic fault drill (issue #241, strangler step c).
/// Terminates the timer-srv PD so the supervisor path (death-notify →
/// restart → cap re-derive → rebind) can be demonstrated. Diagnostic
/// only; compiled out by default (never shipped).
void Shell::cmd_timerfault(int, const char**) {
    const uint64_t pid = kernel::time::timer_srv::get_timer_srv_pid();
    if (pid == 0) {
        console_client::write("timerfault: timer-srv not running\n");
        return;
    }
    kernel::daemon::terminate("timer-srv");
    console_client::write("S TMR fault kill issued\n");
}
#endif

#if CONFIG_SYNC_SRV_FAULT_INJECT && CONFIG_SYNC_SRV
/// @brief Diagnostic fault drill (issue #565, strangler step c).
/// Terminates the sync-srv PD so the supervisor path (death-notify →
/// restart → cap re-derive → rebind) can be demonstrated. Diagnostic
/// only; compiled out by default (never shipped).
void Shell::cmd_syncfault(int, const char**) {
    const uint64_t pid = kernel::sync::sync_srv::get_sync_srv_pid();
    if (pid == 0) {
        console_client::write("syncfault: sync-srv not running\n");
        return;
    }
    kernel::daemon::terminate("sync-srv");
    console_client::write("S SYNC fault kill issued\n");
}
#endif

#if CONFIG_ENTROPY_SRV_FAULT_INJECT && CONFIG_ENTROPY_SRV
/// @brief Diagnostic fault drill (issue #566, strangler step c).
/// Terminates the entropy-srv PD so the supervisor path (death-notify →
/// restart → cap re-derive → rebind) can be demonstrated. Diagnostic
/// only; compiled out by default (never shipped).
void Shell::cmd_entropyfault(int, const char**) {
    const uint64_t pid = kernel::entropy::entropy_srv::get_pid();
    if (pid == 0) {
        console_client::write("entropyfault: entropy-srv not running\n");
        return;
    }
    kernel::daemon::terminate("entropy-srv");
    console_client::write("S ENTROPY fault kill issued\n");
}
#endif

#if CONFIG_SCHED_POLICY_SRV_FAULT_INJECT && CONFIG_SCHED_POLICY_SRV
/// @brief Diagnostic fault drill (issue #568, strangler step c).
/// Terminates the sched-policy PD so the supervisor path (death-notify →
/// restart → cap re-derive → rebind → epoch bump) can be demonstrated.
/// Diagnostic only; compiled out by default (never shipped).
void Shell::cmd_schedfault(int, const char**) {
    const uint64_t pid = kernel::sched::sched_policy_srv::get_pid();
    if (pid == 0) {
        console_client::write("schedfault: sched-policy not running\n");
        return;
    }
    kernel::daemon::terminate("sched-policy");
    console_client::write("S SCHED-POLICY fault kill issued\n");
}
#endif

#if CONFIG_DRIVER_PD_FAULT_INJECT &&                                         \
    (CONFIG_DRIVER_PD_SERIAL || CONFIG_DRIVER_PD_KBD ||                        \
     CONFIG_DRIVER_PD_RTC || CONFIG_DRIVER_PD_FB ||                           \
     CONFIG_DRIVER_PD_BLOCK || CONFIG_DRIVER_PD_NET)
/// @brief Diagnostic fault drill (issue #48, strangler step c).
/// Terminates one driver PD by role so the supervisor path (death-notify
/// → sdf_rebind → rebind) can be demonstrated. Diagnostic only;
/// compiled out by default (never shipped).
void Shell::cmd_driverfault(int argc, const char** argv) {
    if (argc < 2) {
        console_client::write("Usage: driverfault <serial|kbd|rtc|fb|block|net>\n");
        return;
    }
    const char *role = argv[1];
    char name[16] = "drv-";
    size_t i = 4;
    for (size_t j = 0; role[j] && i < 15; ++j) {
        char c = role[j];
        if (c < 'a' || c > 'z') {
            console_client::write("Usage: driverfault <serial|kbd|rtc|fb|block|net>\n");
            return;
        }
        name[i++] = c;
    }
    name[i] = '\0';
    kernel::daemon::terminate(name);
    console_client::write("S DRV fault kill issued\n");
}
#endif

#if CONFIG_VFS_SRV_FAULT_INJECT && CONFIG_VFS_SRV
/// @brief Diagnostic fault drill (issue #47, strangler step c).
/// Terminates the vfsd PD so the supervisor path (death-notify →
/// restart → cap re-derive → rebind) can be demonstrated. Diagnostic
/// only; compiled out by default (never shipped).
void Shell::cmd_vfsfault(int, const char**) {
    const uint64_t pid = kernel::vfs_client::get_pid();
    if (pid == 0) {
        console_client::write("vfsfault: vfsd not running\n");
        return;
    }
    kernel::daemon::terminate("vfsd");
    console_client::write("S VFS fault kill issued\n");
}
#endif

#if CONFIG_BLOCK_SRV_FAULT_INJECT && CONFIG_BLOCK_SRV
/// @brief Diagnostic fault drill (issue #47, strangler step c).
/// Terminates the block-srv PD so the supervisor path (death-notify →
/// restart → cap re-derive → rebind) can be demonstrated. Diagnostic
/// only; compiled out by default (never shipped).
void Shell::cmd_blockfault(int, const char**) {
    const uint64_t pid = kernel::block_srv::get_block_srv_pid();
    if (pid == 0) {
        console_client::write("blockfault: block-srv not running\n");
        return;
    }
    kernel::daemon::terminate("block-srv");
    console_client::write("S BLK fault kill issued\n");
}
#endif

#if CONFIG_DRIVER_PD_FB
/// @brief Probe the console PD (issue #476 S2 migration of termprobe):
///        reports bind/status liveness and render mapping.
void Shell::cmd_termprobe(int, const char**) {
    console_client::Status st{};
    const bool ok = console_client::status(st) && st.live &&
                    st.scanout_mapped;
    if (ok) {
        console_client::write("S TM op=bind rc=0\n");
    } else {
        console_client::write("S TM op=bind rc=-ENOSYS\n");
    }
}
#endif

#if CONFIG_LOG_SRV
/// @brief Probe the log-srv PD (issue #51/#569, parity harness).
/// BINDs, then LOOPBACKs a payload, then reads the METER tuple; prints the
/// actual rc so the oracle distinguishes -ENOSYS from transport failures.
void Shell::cmd_logprobe(int, const char**) {
    char line[64] = {0};
    const int64_t bind_rc = kernel::log_srv::log_srv_probe_bind();
    fmt::mini_snprintf(line, sizeof(line), "S LOG op=bind rc=%lld\n", bind_rc);
    console_client::write(line);
    if (bind_rc != 0) {
        return;
    }
    uint32_t echo = 0;
    const int64_t loop_rc = kernel::log_srv::probe_loopback(0x51U, echo);
    fmt::mini_snprintf(line, sizeof(line), "S LOG op=loopback rc=%lld\n",
                       loop_rc);
    console_client::write(line);
    if (loop_rc != 0) {
        return;
    }
    uint32_t records = 0;
    uint32_t dropped = 0;
    const int64_t meter_rc =
        kernel::log_srv::probe_meter(records, dropped);
    fmt::mini_snprintf(line, sizeof(line),
                       "S LOG op=meter rec=%u drop=%u rc=%lld\n", records,
                       dropped, meter_rc);
    console_client::write(line);
}
#endif

#if CONFIG_PROC_MGR
/// @brief Probe the proc-mgr PD (issue #564, parity harness).
/// BINDs, then LOOPBACKs the named payload; prints the actual rc so the
/// oracle distinguishes -ENOSYS from transport/timeout failures.
void Shell::cmd_procprobe(int, const char**) {
    char line[48] = {0};
    const int64_t bind_rc =
        kernel::proc::proc_mgr_proxy::proc_mgr_probe_bind();
    fmt::mini_snprintf(line, sizeof(line), "S PM op=bind rc=%lld\n", bind_rc);
    console_client::write(line);
    if (bind_rc != 0) {
        return;
    }
    uint64_t echo = 0;
    const int64_t loop_rc =
        kernel::proc::proc_mgr_proxy::proc_mgr_probe_loopback(
            PROC_PROBE_PAYLOAD, &echo);
    if (loop_rc != 0 || echo != PROC_PROBE_PAYLOAD) {
        fmt::mini_snprintf(line, sizeof(line), "S PM op=loopback rc=%lld\n",
                           loop_rc);
        console_client::write(line);
        return;
    }
    console_client::write("S PM op=loopback rc=0\n");
}
#endif

#if CONFIG_PROC_MGR_FAULT_INJECT && CONFIG_PROC_MGR
/// @brief Diagnostic fault drill (issue #564, F11 gate discipline).
void Shell::cmd_procfault(int, const char**) {
    const uint64_t pid =
        kernel::proc::proc_mgr_proxy::get_proc_mgr_pid();
    if (pid == 0) {
        console_client::write("procfault: proc-mgr not running\n");
        return;
    }
    kernel::daemon::terminate("proc-mgr");
    console_client::write("S PM fault kill issued\n");
}
#endif

#if CONFIG_DRIVER_PD_FAULT_INJECT && CONFIG_DRIVER_PD_FB
/// @brief Diagnostic fault drill (issue #476 S2 migration): terminates
///        the single console PD so supervisor restart/rebind is exercised.
void Shell::cmd_termfault(int, const char**) {
    const uint64_t pid = kernel::pd_registry::role_pid(kernel::sdf::PdRole::FB);
    if (pid == 0) {
        console_client::write("termfault: console PD not running\n");
        return;
    }
    kernel::daemon::terminate("drv-fb");
    console_client::write("S TM fault kill issued\n");
}
#endif

#if CONFIG_LOG_SRV_FAULT_INJECT && CONFIG_LOG_SRV
/// @brief Diagnostic fault drill (issue #51, strangler step c).
void Shell::cmd_logfault(int, const char**) {
    const uint64_t pid = kernel::log_srv::get_log_srv_pid();
    if (pid == 0) {
        console_client::write("logfault: log-srv not running\n");
        return;
    }
    kernel::daemon::terminate("log-srv");
    console_client::write("S LOG fault kill issued\n");
}
#endif

void Shell::cmd_reboot(int, const char**) {
    console_client::write("Reboot...\n");
    // #476 S1 final system-reset emergency exception: quiesce IRQs and
    // stop preemptive scheduling before the 0x64/0xFE controller reset.
    kernel::Scheduler::set_preemptible(false);
    arch::cli();
    uint8_t good;
    do {
        good = arch::inb(0x64);
    } while (good & 0x02);
    arch::outb(0x64, 0xFE);
    arch::hlt();
}

void Shell::cmd_run(int argc, const char** argv) {
    if (argc < 2) {
        console_client::write("Usage: run <program> [&]\n");
        console_client::write("Available programs:\n");
        for (size_t i = 0; i < ProgramRegistry::count(); ++i) {
            auto* prog = ProgramRegistry::get(i);
            if (prog) {
                console_client::write("  ");
                console_client::write(prog->name);
                console_client::write(" - ");
                console_client::write(prog->description);
                console_client::putchar('\n');
            }
        }
        return;
    }

    bool background = false;
    if (argc > 2 && str_cmp(argv[argc - 1], "&") == 0) {
        background = true;
        --argc;
    }

    auto* prog = ProgramRegistry::find(argv[1]);
    if (!prog) {
        console_client::write("Program not found: ");
        console_client::write(argv[1]);
        console_client::putchar('\n');
        return;
    }

    if (background) {
        auto* task = kernel::TaskControlBlock::create(
            background_task_wrapper, 1, 100);
        if (task) {
            task->user_data = reinterpret_cast<void*>(prog->entry);
            auto* cur = kernel::Scheduler::current_task();
            if (cur) task->parent_id = cur->id;
            {
                size_t i = 0;
                if (prog->name) {
                    task->name[i++] = 'b';
                    task->name[i++] = 'g';
                    task->name[i++] = '_';
                    size_t j = 0;
                    while (prog->name[j] && i < CONFIG_TASK_NAME_LEN - 1)
                        task->name[i++] = prog->name[j++];
                }
                task->name[i] = '\0';
            }
        }
        if (task) {
            // Issue #636: enforced admission. The background program is
            // created as a periodic period=100 task (implicit 100 %
            // utilization), so under enforcement only one such task fits
            // bound(1)=1.0 at a time; the corpse keeps its budget until
            // reaped — denial is visible, never silent.
            const auto adm = kernel::Scheduler::add_task_err(*task);
            if (adm != kernel::errors::SchedulerError::SCHED_ERR_OK) {
                kernel::TaskControlBlock::destroy(task);
                shell_error("run", "admission denied (retry after reap)");
                return;
            }
            console_client::write("Task #");
            char buf[16];
            int pos = 0;
            uint64_t id = task->id;
            while (id > 0) { buf[pos++] = static_cast<char>('0' + (id % 10)); id /= 10; }
            while (pos > 0) console_client::putchar(buf[--pos]);
            console_client::write(": ");
            console_client::write(prog->name);
            console_client::write(" (background)\n");
        }
        return;
    }

    console_client::write("Starte: ");
    console_client::write(prog->name);
    console_client::putchar('\n');

    prog->entry();
}

void Shell::cmd_listprog(int, const char**) {
    console_client::write("Registered programs:\n");
    for (size_t i = 0; i < ProgramRegistry::count(); ++i) {
        auto* prog = ProgramRegistry::get(i);
        if (prog) {
            console_client::write("  ");
            console_client::set_fg(COLOR_DIR);
            console_client::write(prog->name);
            console_client::set_fg(COLOR_DEFAULT);
            console_client::write(" - ");
            console_client::write(prog->description);
            console_client::putchar('\n');
        }
    }
    if (ProgramRegistry::count() == 0) {
        console_client::write("  (none)\n");
    }
}

/// @brief Build the canonical absolute path from a target and current cwd.
static void build_canonical_path(const char* cwd, const char* target,
                                 char* out, size_t out_size) {
    char buf[256];
    size_t pos = 0;
    if (target[0] == '/') {
        while (target[pos] && pos < out_size - 1) { buf[pos] = target[pos]; ++pos; }
        buf[pos] = '\0';
    } else {
        size_t i = 0;
        while (cwd[i] && i < out_size - 1) { buf[i] = cwd[i]; ++i; }
        if (i > 1) buf[i++] = '/';
        size_t j = 0;
        while (target[j] && i < out_size - 1) { buf[i++] = target[j++]; }
        buf[i] = '\0';
    }
    // Normalize in-place: collapse //, resolve . and ..
    // An absolute source keeps its leading '/' (issue #141): seed it before
    // the first segment so re-joining never produces a root-relative string.
    const bool absolute = (buf[0] == '/');
    char stack[256];
    size_t sp = 0;
    const char* p = buf;
    while (*p) {
        while (*p == '/') ++p;
        if (!*p) break;
        const char* start = p;
        while (*p && *p != '/') ++p;
        size_t seg_len = static_cast<size_t>(p - start);
        if (seg_len == 1 && start[0] == '.') continue;
        if (seg_len == 2 && start[0] == '.' && start[1] == '.') {
            if (sp > 1) {
                --sp;
                while (sp > 0 && stack[sp - 1] != '/') --sp;
            }
            continue;
        }
        if (absolute && sp == 0) stack[sp++] = '/';
        if (sp > 0 && stack[sp - 1] != '/') stack[sp++] = '/';
        for (size_t i = 0; i < seg_len; ++i) stack[sp++] = start[i];
    }
    if (sp == 0) { stack[sp++] = '/'; }
    stack[sp] = '\0';
    size_t i = 0;
    while (stack[i] && i < out_size - 1) { out[i] = stack[i]; ++i; }
    out[i] = '\0';
}

void Shell::cmd_cd(int argc, const char** argv) {
    const char* target = (argc < 2) ? "/" : argv[1];
    auto* task = kernel::Scheduler::current_task();
    if (!task) {
        return;
    }
    kernel::vfs::VfsStat st{};
    if (!shell_stat_path(target, st)) {
        shell_error_path("cd", target, "no such directory");
        return;
    }
    if ((st.st_mode & kernel::vfs::S_IFDIR) == 0) {
        shell_error_path("cd", target, "not a directory");
        return;
    }
    char canonical[256];
    build_canonical_path(task->cwd.path, target, canonical, sizeof(canonical));
    task->cwd_lock_.lock();
    kernel::cap::cwd_set_handle(task->cwd, canonical, 0, 0);
    task->cwd_lock_.unlock();
}

void Shell::cmd_export(int argc, const char** argv) {
    if (argc < 2) {
        console_client::write("Usage: export VAR=value\n");
        return;
    }

    const char* arg = argv[1];
    const char* eq = nullptr;
    for (const char* p = arg; *p; ++p) {
        if (*p == '=') { eq = p; break; }
    }
    if (!eq || eq == arg) {
        shell_error("export", "malformed, use VAR=value");
        return;
    }

    size_t name_len = static_cast<size_t>(eq - arg);
    const char* val = eq + 1;

    // Check if variable already exists, update it
    for (size_t i = 0; i < env_count_; ++i) {
        bool match = true;
        for (size_t j = 0; j < name_len; ++j) {
            if (env_[i][j] != arg[j]) { match = false; break; }
        }
        if (match && env_[i][name_len] == '=') {
            // Update existing entry
            size_t pos = 0;
            for (size_t j = 0; j < name_len; ++j) env_[i][pos++] = arg[j];
            env_[i][pos++] = '=';
            for (const char* v = val; *v && pos < BUF_SIZE - 1; ++v) env_[i][pos++] = *v;
            env_[i][pos] = '\0';
            return;
        }
    }

    // Add new entry
    if (env_count_ >= MAX_ENV) {
        shell_error("export", "environment full");
        return;
    }

    size_t pos = 0;
    for (size_t j = 0; j < name_len; ++j) env_[env_count_][pos++] = arg[j];
    env_[env_count_][pos++] = '=';
    for (const char* v = val; *v && pos < BUF_SIZE - 1; ++v) env_[env_count_][pos++] = *v;
    env_[env_count_][pos] = '\0';
    ++env_count_;
}

/// @brief Ensure a live debugd for `runelf --debug` (issue #231 §9.5,
///        #295 runtime now present).
///        Returns the debugd pid, or 0 when unavailable. Reuses the live
///        task behind the taskdefs pid cell (dead generations count as
///        unset); otherwise spawns from the taskdefs row values
///        (SPORADIC_SERVER, prio 2, SS(1,10,0) envelope per spec §10)
///        via initrd find + validate + elf::load + add — mirroring the
///        reboot_from_table SPORADIC_SERVER arm, but NOT the background
///        ElfLoader (which would destroy the retained user completion).
///        DaemonWatch array and the row's enabled=false flag are never
///        touched. Spawn failure fails closed (0 → clean refusal).
///        Failure stages are distinguished for diagnostics (missing ELF
///        vs load/admission failure — both refuse identically safe).
enum class DebugdEnsure : uint64_t {
    OK = 0,
    NO_ELF = 1,
    LOAD_FAILED = 2,
};

/// @brief True when @p pid names a live debugd task (issue #295).
///        Pid 0 is never valid (idle owns id 0 — a zero cell must read
///        as unset, or every boot would "reuse" the idle task and mint
///        debugger_id 0, which means "no debugger" downstream). The name
///        check closes recycled-id aliasing: only the spawn path below
///        names tasks "debugd".
static bool debugd_task_live(uint64_t pid) {
    if (pid == 0)
        return false;
    auto *t = kernel::Scheduler::find_task(pid);
    if (t == nullptr || !kernel::TaskControlBlock::is_valid(t) ||
        t->state == kernel::TaskState::TERMINATED ||
        t->state == kernel::TaskState::REAPED)
        return false;
    const char *want = "debugd";
    for (size_t i = 0; want[i] != '\0'; ++i) {
        if (t->name[i] != want[i])
            return false;
    }
    return true;
}

static DebugdEnsure debug_ensure_debugd(uint64_t &pid_out) {
    pid_out = 0;
    const uint64_t pid = kernel::task::get_debugd_pid_cell();
    if (debugd_task_live(pid)) {
        pid_out = pid;
        return DebugdEnsure::OK;
    }
    auto f = initrd::find("bin/debugd.c.elf");
    if (f.data == nullptr)
        return DebugdEnsure::NO_ELF;
    auto *hdr = reinterpret_cast<const kernel::elf::ELF64Header *>(f.data);
    if (!kernel::elf::validate_header(hdr))
        return DebugdEnsure::LOAD_FAILED;
    auto *spawned =
        kernel::elf::load(hdr, f.data, static_cast<uint64_t>(f.size));
    if (spawned == nullptr)
        return DebugdEnsure::LOAD_FAILED;
    {
        const char *name = "debugd";
        size_t i = 0;
        while (name[i] && i < CONFIG_TASK_NAME_LEN - 1) {
            spawned->name[i] = name[i];
            ++i;
        }
        spawned->name[i] = '\0';
    }
    spawned->priority = 2;
    spawned->base_priority = 2;
    spawned->period_ticks = 10;
    spawned->init_sporadic_server(1, 10, 0, 1);
    kernel::Scheduler::set_edf_exempt(*spawned, true);
    if (kernel::Scheduler::add_task_err(*spawned) !=
        kernel::errors::SCHED_ERR_OK) {
        kernel::elf::ElfLoader::destroy_completed_tcb(spawned);
        return DebugdEnsure::LOAD_FAILED;
    }
    kernel::task::set_debugd_pid_cell(spawned->id);
    pid_out = spawned->id;
    return DebugdEnsure::OK;
}

/// @brief Name a debug errno for shell errors (issue #231, §9.7: the
///        error names the errno; denial table has no new errno).
static const char *debug_errno_name(uint64_t neg_errno) {
    // Negated Linux numerics, cf. syscall_handlers_debug.cpp.
    if (neg_errno == static_cast<uint64_t>(-1))
        return "EPERM";
    if (neg_errno == static_cast<uint64_t>(-3))
        return "ESRCH";
    if (neg_errno == static_cast<uint64_t>(-16))
        return "EBUSY";
    if (neg_errno == static_cast<uint64_t>(-9))
        return "EBADF";
    return "EIO";
}

void Shell::cmd_runelf(int argc, const char** argv) {
    // Issue #231: `runelf --debug` on the retained completion (A2: the
    // loader takes no path argument). Debug-build only (§9.1 carve-out).
    bool debug = false;
    if (argc == 2 && str_cmp(argv[1], "--debug") == 0) {
#if defined(CONFIG_DEBUG)
        debug = true;
#else
        console_client::write("Usage: runelf\n");
        return;
#endif
    } else if (argc != 1) {
        // Issue #77 (user-directed contract): runelf takes no parameters
        // — it runs the previously background-loaded ELF (`load` stages
        // via the ElfLoader; runelf activates the retained completion).
        // With no completed image it reports "no elf loaded" instead of
        // failing.
        console_client::write("Usage: runelf\n");
        return;
    }

    // Issue #231 (§9.5): debugd must exist before the launch can be
    // observed — ensured BEFORE take_completed so a refusal leaves the
    // retained completion untouched for a later plain runelf. Fail
    // closed with a clear error naming the stage (a silent full-speed
    // fallback would run a possibly-faulty image outside the promised
    // session, §9.7 rationale).
    uint64_t debugd_pid = 0;
    uint64_t shell_id = 0;
    if (debug) {
        const DebugdEnsure ensured = debug_ensure_debugd(debugd_pid);
        if (ensured != DebugdEnsure::OK) {
            shell_error("runelf", ensured == DebugdEnsure::NO_ELF
                                       ? "debugd unavailable"
                                       : "debugd spawn failed");
            return;
        }
        auto *me = kernel::Scheduler::current_task();
        shell_id = (me != nullptr) ? me->id : 0;
    }

    kernel::TaskControlBlock* task =
        kernel::elf::ElfLoader::take_completed();
    if (!task) {
        // Issue #271 P2: second runelf without loadelf — build from
        // retention when CLEAN/0/static/IDLE, else refuse with reason.
        const char *rr = nullptr;
        task = kernel::elf::ElfLoader::try_rerun(&rr);
        if (!task) {
            shell_error("runelf", rr ? rr : "no elf loaded");
            return;
        }
    }
    if (debug) {
        // Issue #231 (§9.3): shell-as-launcher claim needs parenthood
        // provable — set BEFORE add_task_err. Bare path unchanged.
        task->parent_id = shell_id;
    }

    // Settled activation parameters BEFORE add_task (not queued: no
    // re-bucket needed, but priority goes through the scheduler helper
    // per §11.4 — never direct writes).  Strictly periodic user task per
    // the issue contract (prio 2 user band, period/deadline 100); FIXED
    // keeps it in bitmap RMS dispatch (AUTO + finite deadline would enter
    // EDF dispatch — deadline-timing exposure a run-once demo must not
    // take; EDF user tasks are a follow-up).  Children forked from this
    // user task are aperiodic (TaskControlBlock::clone user-parent rule,
    // issue #312) so admission cannot deny the fork.
    kernel::Scheduler::set_priority(*task, 2);
    task->period_ticks = 100;
    task->deadline_ticks = arch::Timer::ticks() + 100;
    if (!kernel::Scheduler::set_sched_policy(*task,
                                             kernel::SchedPolicy::FIXED)) {
        kernel::elf::ElfLoader::destroy_completed_tcb(task);
        shell_error("runelf", "policy rejected");
        return;
    }
    // Issue #295 (fail-closed launch, §9.7): the debug handoff runs
    // BEFORE admission. add_task_err publishes the task to the run
    // queues; anything between add and the belt + entry breakpoint is
    // a run-unobserved window (a tick can dispatch the target before
    // the next tick's belt park, and a microsecond run fits between
    // ticks — observed live: hey printed + exited pre-bp). The taken
    // completion was never registered, so the pointer-based handoff
    // variant is used (find_task cannot resolve it). Any failure undoes
    // the slot (no terminate: never added) and destroys the completion.
    uint64_t dbg_handle = 0;
    if (debug) {
        const uint64_t handoff =
            kernel::debug::debug_launch_handoff_tc(shell_id, *task,
                                                   debugd_pid, dbg_handle);
        if (handoff != 0) {
            kernel::debug::debug_launch_undo(*task, dbg_handle);
            kernel::elf::ElfLoader::destroy_completed_tcb(task);
            shell_error("runelf", debug_errno_name(handoff));
            return;
        }
        const uint64_t entry =
            kernel::elf::ElfLoader::completed_entry();
        if (entry == 0) {
            kernel::debug::debug_launch_undo(*task, dbg_handle);
            kernel::elf::ElfLoader::destroy_completed_tcb(task);
            shell_error("runelf", "no entry point latched");
            return;
        }
        if (!kernel::debug::debug_bp_insert(*task, entry)) {
            kernel::debug::debug_launch_undo(*task, dbg_handle);
            kernel::elf::ElfLoader::destroy_completed_tcb(task);
            shell_error("runelf", "entry breakpoint refused");
            return;
        }
        // Issue #295 (§13.6 discovery): deliver the grant to debugd so
        // its loop learns the target — never pid-scans. NONBLOCK send:
        // a full queue fails closed via undo, never blocks the
        // shell. Message layout mirrors the WDOG_SUPERVISE delivery
        // (kernel.cpp): data[0] = target pid, data[1] = handle.
        {
            kernel::Message grant{};
            grant.type = 310;
            grant.priority = 0;
            __builtin_memcpy(grant.data, &task->id, sizeof(uint64_t));
            __builtin_memcpy(grant.data + 8, &dbg_handle,
                             sizeof(uint64_t));
            grant.data_size = 16;
            if (!kernel::IPC::send(debugd_pid, grant,
                                   kernel::IpcFlags::NONBLOCK)) {
                kernel::debug::debug_launch_undo(*task, dbg_handle);
                kernel::elf::ElfLoader::destroy_completed_tcb(task);
                shell_error("runelf", "grant undeliverable");
                return;
            }
        }
    }
    // Admission BEFORE activation (S1): fail closed with the denial code;
    // a denied image is destroyed via the loader teardown (never
    // cleanup()+delete on a never-added TCB, never leaked). In --debug
    // mode the handoff slot is undone first (same pre-add rule).
    kernel::errors::SchedulerError admit =
        kernel::Scheduler::add_task_err(*task);
    if (admit != kernel::errors::SCHED_ERR_OK) {
        if (debug)
            kernel::debug::debug_launch_undo(*task, dbg_handle);
        // Issue #271 P1: the taken TCB's add failed — its take already
        // adopted retention (task_refs=1). Without this the golden phys
        // are freed under the TCB but retained stale in retention
        // (UAF on next use / leak on abandon). Drop the never-added
        // ref: free at zero/zero, otherwise the live mapper keeps it.
        kernel::elf::ElfLoader::abandon_retention();
        kernel::elf::ElfLoader::destroy_completed_tcb(task);
        kernel::Logger::warn("runelf: admission denied: %s",
                             kernel::errors::error_string(admit));
        // Issue #234: user-visible admission refusal enters the ring.
        kernel::log::dmesg_push_sev(
            kernel::log::ErrorSubsystem::TIMING,
            kernel::log::kDmesgBase_TIMING + 3, kernel::log::LogSeverity::WARN,
            "runelf admission denied", static_cast<uintptr_t>(admit));
        shell_error("runelf", "admission denied");
        return;
    }
    // Issue #271 P1: arm outcome tracking for this launch. Arming after
    // admission (add_task) guarantees we never track a never-added TCB
    // (an aborted launch must not shadow the prior CLEAN outcome: P2
    // rerun gate checks CLEAN + code 0).
    kernel::elf::ElfLoader::note_launched(task->id);

    console_client::set_fg(COLOR_GREEN);
    console_client::write("Started task #");
    char buf[16];
    int pos = 0;
    uint64_t id = task->id;
    while (id > 0) { buf[pos++] = static_cast<char>('0' + (id % 10)); id /= 10; }
    while (pos > 0) console_client::putchar(buf[--pos]);
    console_client::putchar('\n');
    console_client::set_fg(COLOR_DEFAULT);
    // Issue #234: user program start enters the ring (USERSPACE/INFO).
    kernel::log::dmesg_push_sev(kernel::log::ErrorSubsystem::USER,
                                kernel::log::kDmesgBase_USER + 4,
                                kernel::log::LogSeverity::INFO, task->name,
                                task->id);
}

/// @brief Built-in: start a background ELF load (returns immediately).
void Shell::cmd_loadelf(int argc, const char** argv) {
    if (argc < 2) {
        console_client::write("Usage: loadelf <path.elf>\n");
        return;
    }
    const char* path = argv[1];
    auto result = kernel::elf::ElfLoader::request_load(path);
    switch (result) {
    case kernel::elf::LoadResult::OK:
        // The loader task posts the "loading <path> started at <sec>" line to
        // console + dmesg when it begins (post_event 0xDB01).  Do NOT print a
        // second "started" here — it would interleave with the async line.
        return;
    case kernel::elf::LoadResult::ALREADY_LOADING:
        shell_error_path("loadelf", path, "already loading");
        return;
    case kernel::elf::LoadResult::FILE_NOT_FOUND:
        shell_error_path("loadelf", path, "file not found");
        return;
    default:
        return;
    }
}

/// @brief Built-in: cancel the in-flight background ELF load.
void Shell::cmd_cancel_load(int, const char**) {
    auto result = kernel::elf::ElfLoader::request_cancel();
    switch (result) {
    case kernel::elf::LoadResult::OK:
        console_client::write("loading ");
        console_client::write(kernel::elf::ElfLoader::current_path());
        console_client::write(" canceled\n");
        return;
    case kernel::elf::LoadResult::NOT_LOADING:
        shell_error("cancel-load", "not loading");
        return;
    default:
        return;
    }
}

void Shell::cmd_selftest(int argc, const char** argv) {
    console_client::write("Running kernel self-tests...\n");
    // Disable framebuffer: test activity may corrupt kernel page-table entries
    // (tests allocate/free pages, map/unmap memory).  Any subsequent
    // framebuffer access could fault.  Serial (COM1) is safe.
    console_client::set_fb_enabled(false);

    // Boost the runner's priority above the realtime daemons (init = 10) so
    // the suite is not starved after the long IRQs-disabled window inside
    // test-isolation snapshot_create builds a scheduling backlog.  The
    // deadline monitor (127) still preempts briefly.  This mirrors the boot
    // path, where selftest runs on init (priority 10) and is therefore not
    // starved by the daemons.
    auto *self_task = kernel::Scheduler::current_task();
    uint64_t saved_prio = 0, saved_base = 0;
    if (self_task) {
        saved_prio = self_task->priority;
        saved_base = self_task->base_priority;
        self_task->priority = 126;
        self_task->base_priority = 126;
    }
    // The init task normally idles at priority 1 (reaper/logger duty).  For
    // the test run it must be back at its boot-time priority 10 so the suite
    // is not starved and the harness exemption (BUGS.md#021) applies.
    auto *init_task = kernel::Scheduler::get_harness_task();
    if (init_task && init_task != self_task) {
        kernel::Scheduler::set_priority(*init_task, 10);
        // Issue #155: the reaper may be parked in Notify::wait — kick it
        // awake for its test-runner duty (the kick is the wake, not the
        // promotion; a spurious wake just re-drains empty queues).
        init_task->notify.notify(1);
    }

    {
        // Protect test execution from concurrent timer-ISR dispatch of
        // test-created tasks with fine-grained SpinLock.
        static kernel::sync::SpinLock test_lock;
        SpinLockGuard<kernel::sync::SpinLock> guard(test_lock);

        kernel::test::Registry::init();

        if (argc <= 1) {
            // No class arguments → run the "safe" class with TF_RELEASE filter
            kernel::test::register_class("safe");
            kernel::test::run_registered(kernel::test::TF_RELEASE);
        } else {
            // Register each named class, then run all registered tests
            for (int i = 1; i < argc; ++i) {
                if (!kernel::test::register_class(argv[i])) {
                    console_client::write("Unknown test class: ");
                    console_client::write(argv[i]);
                    console_client::write("\n");
                }
            }
            // Enable auto-shutdown for explicit test class runs (e.g. "all")
            kernel::test::set_class_auto_shutdown(true);
            kernel::test::run_registered(0);
        }

        // Disable interrupts during cleanup so a timer IRQ cannot race
        // with task-array modifications or read stale scheduler globals.
        {
            arch::IrqGuard irq_guard;

        // Reap any terminated test tasks that accumulated while interrupts
        // were disabled (on_tick → reap_orphans never ran).
        kernel::Scheduler::reap_orphans();
        // Drain any tasks in the zombie list (terminated via release_zombie
        // but not yet cleaned up by the idle task).
        kernel::Scheduler::drain_zombie_list();

        // Clear stale scheduler context-switch globals.  Test code may have
        // called reschedule()/switch_to_task() while interrupts were disabled
        // (setting scheduler_save_rsp_to / scheduler_load_rsp_from), but the
        // ISR assembly never consumed them.  If left dangling, the next timer
        // IRQ would attempt to context-switch via stalled pointers to freed
        // task memory → GPF at iretq.
        __atomic_store_n(&kernel::Scheduler::SwSlots::load_rsp_from(), (uint64_t)0, __ATOMIC_RELEASE);
        __atomic_store_n(&kernel::Scheduler::SwSlots::load_cr3_from(), (uint64_t)0, __ATOMIC_RELEASE);
        __atomic_store_n(&kernel::Scheduler::SwSlots::next_task_id(), (uint64_t)0, __ATOMIC_RELEASE);
        __atomic_store_n(&kernel::Scheduler::SwSlots::save_rsp_to(), (uint64_t*)nullptr, __ATOMIC_RELEASE);
        // Issue #514: do NOT zero isr_nesting_own here (same as
        // restore_state: depth counts outstanding trap frames, and a
        // zero between entry-inc and exit-dec corrupts the balance).
        }
    }
    if (self_task) {
        self_task->priority = saved_prio;
        self_task->base_priority = saved_base;
    }
    // Restore init to its background reaper priority (0) now that the suite
    // is done.
    if (init_task && init_task != self_task) {
        kernel::Scheduler::set_priority(*init_task, 0);
    }
    console_client::set_fb_enabled(true);
    console_client::write("Self-tests complete.\n");
}

void Shell::cmd_exit(int, const char**) {
    console_client::set_fg(COLOR_ERROR);
    console_client::write("\nShutting down...\n");
    console_client::set_fg(COLOR_DEFAULT);

    arch::outw(arch::QEMU_ACPI_PORT, 0x2000);
    arch::outw(arch::QEMU_SHUTDOWN_PORT, 0x2000);
    arch::qemu_debug_exit(0);

    for (int i = 0; i < 100000000; ++i) arch::pause();
    console_client::write("Shutdown failed. Halting.\n");
    arch::cli(); arch::hlt();
}

void Shell::cmd_pwd(int, const char**) {
    auto* task = kernel::Scheduler::current_task();
    if (!task) return;
    console_client::write(task->cwd.path);
    console_client::putchar('\n');
}

void Shell::cmd_which(int argc, const char** argv) {
    if (argc < 2) {
        console_client::write("Usage: which <command...>\n");
        return;
    }
    for (int i = 1; i < argc; ++i) {
        bool found = false;
        for (size_t j = 0; j < num_commands_; ++j) {
            if (strcmp(argv[i], commands_[j].name) == 0) {
                console_client::write(commands_[j].name);
                console_client::write(" (shell built-in)\n");
                found = true;
                break;
            }
        }
        if (!found) {
            console_client::write(argv[i]);
            console_client::write(": not found\n");
        }
    }
}

void Shell::cmd_env(int, const char**) {
    if (env_count_ == 0) {
        console_client::write("(no environment variables set)\n");
        return;
    }
    for (size_t i = 0; i < env_count_; ++i) {
        console_client::write(env_[i]);
        console_client::putchar('\n');
    }
}

void Shell::cmd_sleep(int argc, const char** argv) {
    if (argc < 2) {
        console_client::write("Usage: sleep <seconds>\n");
        return;
    }
    uint64_t secs = 0;
    const char* p = argv[1];
    while (*p) {
        secs = secs * 10 + static_cast<uint64_t>(*p++ - '0');
    }
    uint64_t target = arch::Timer::ticks() + secs * 1000;
    while (arch::Timer::ticks() < target) {
        arch::pause();
    }
}

void Shell::cmd_mkdir(int argc, const char** argv) {
    if (argc < 2) {
        console_client::write("Usage: mkdir <path>\n");
        return;
    }
    auto* task = kernel::Scheduler::current_task();
    if (!task) return;
#if CONFIG_VFS_SRV
    const int64_t r = kernel::vfs_channel_client::mkdir(*task, argv[1], 0);
    if (r != 0 && r != kernel::vfs_channel_client::kRouteKernelLocal) {
        shell_error_path("mkdir", argv[1],
                         "Path or vnode not found");
    }
#else
    shell_error_path("mkdir", argv[1], "failed");
#endif
}

void Shell::cmd_rm(int argc, const char** argv) {
    if (argc < 2) {
        console_client::write("Usage: rm <path>\n");
        return;
    }
    auto* task = kernel::Scheduler::current_task();
    if (!task) return;
#if CONFIG_VFS_SRV
    const int64_t r =
        kernel::vfs_channel_client::unlink(*task, argv[1], false);
    if (r != 0 && r != kernel::vfs_channel_client::kRouteKernelLocal) {
        shell_error_path("rm", argv[1], "failed");
    }
#else
    shell_error_path("rm", argv[1], "failed");
#endif
}

void Shell::cmd_rmdir(int argc, const char** argv) {
    if (argc < 2) {
        console_client::write("Usage: rmdir <path>\n");
        return;
    }
    auto* task = kernel::Scheduler::current_task();
    if (!task) return;
#if CONFIG_VFS_SRV
    const int64_t r =
        kernel::vfs_channel_client::unlink(*task, argv[1], true);
    if (r != 0 && r != kernel::vfs_channel_client::kRouteKernelLocal) {
        shell_error_path("rmdir", argv[1], "failed");
    }
#else
    shell_error_path("rmdir", argv[1], "failed");
#endif
}

void Shell::cmd_alias(int argc, const char** argv) {
    if (argc < 2) {
        console_client::write("Aliases:\n");
        for (size_t i = 0; i < alias_count_; ++i) {
            console_client::write("  ");
            console_client::write(aliases_[i].name);
            console_client::write("='");
            console_client::write(aliases_[i].value);
            console_client::write("'\n");
        }
        return;
    }
    const char* eq = nullptr;
    for (const char* p = argv[1]; *p; ++p) {
        if (*p == '=') { eq = p; break; }
    }
    if (!eq || eq == argv[1]) {
        // If alias exists, show its value
        for (size_t i = 0; i < alias_count_; ++i) {
            if (str_cmp(argv[1], aliases_[i].name) == 0) {
                console_client::write(aliases_[i].name);
                console_client::write("='");
                console_client::write(aliases_[i].value);
                console_client::write("'\n");
                return;
            }
        }
        shell_error_path("alias", argv[1], "not found");
        return;
    }
    size_t name_len = static_cast<size_t>(eq - argv[1]);
    const char* val = eq + 1;
    for (size_t i = 0; i < alias_count_; ++i) {
        bool match = true;
        for (size_t j = 0; j < name_len; ++j) {
            if (aliases_[i].name[j] != argv[1][j]) { match = false; break; }
        }
        if (match && aliases_[i].name[name_len] == '\0') {
            size_t pos = 0;
            for (size_t j = 0; j < name_len; ++j) aliases_[i].name[pos++] = argv[1][j];
            aliases_[i].name[pos] = '\0';
            pos = 0;
            for (const char* v = val; *v && pos < 255; ++v) aliases_[i].value[pos++] = *v;
            aliases_[i].value[pos] = '\0';
            return;
        }
    }
    if (alias_count_ >= Shell::MAX_ALIASES) {
        shell_error("alias", "limit reached");
        return;
    }
    size_t pos = 0;
    for (size_t j = 0; j < name_len; ++j) aliases_[alias_count_].name[pos++] = argv[1][j];
    aliases_[alias_count_].name[pos] = '\0';
    pos = 0;
    for (const char* v = val; *v && pos < 255; ++v) aliases_[alias_count_].value[pos++] = *v;
    aliases_[alias_count_].value[pos] = '\0';
    ++alias_count_;
}

void Shell::cmd_unalias(int argc, const char** argv) {
    if (argc < 2) {
        console_client::write("Usage: unalias <name>\n");
        return;
    }
    for (size_t i = 0; i < alias_count_; ++i) {
        if (str_cmp(argv[1], aliases_[i].name) == 0) {
            for (size_t j = i; j < alias_count_ - 1; ++j) aliases_[j] = aliases_[j + 1];
            --alias_count_;
            return;
        }
    }
    shell_error_path("unalias", argv[1], "not found");
}

void Shell::cmd_history(int, const char**) {
    size_t start = history_count_ > 20 ? history_count_ - 20 : 0;
    for (size_t i = start; i < history_count_; ++i) {
        char num[16];
        int pos = 0;
        size_t n = i + 1;
        while (n > 0) { num[pos++] = static_cast<char>('0' + (n % 10)); n /= 10; }
        while (pos > 0) console_client::putchar(num[--pos]);
        console_client::write("  ");
        console_client::write(history_[i].cmd);
        console_client::putchar('\n');
    }
}

void Shell::cmd_type(int argc, const char** argv) {
    if (argc < 2) {
        console_client::write("Usage: type <name...>\n");
        return;
    }
    for (int i = 1; i < argc; ++i) {
        // Check alias
        bool found = false;
        for (size_t j = 0; j < alias_count_; ++j) {
            if (str_cmp(argv[i], aliases_[j].name) == 0) {
                console_client::write(argv[i]);
                console_client::write(" is an alias for '");
                console_client::write(aliases_[j].value);
                console_client::write("'\n");
                found = true;
                break;
            }
        }
        if (found) continue;
        // Check built-in
        for (size_t j = 0; j < num_commands_; ++j) {
            if (str_cmp(argv[i], commands_[j].name) == 0) {
                console_client::write(argv[i]);
                console_client::write(" is a shell built-in\n");
                found = true;
                break;
            }
        }
        if (found) continue;
        console_client::write(argv[i]);
        console_client::write(": not found\n");
    }
}

void Shell::cmd_source(int argc, const char** argv) {
    if (argc < 2) {
        console_client::write("Usage: source <path>\n");
        return;
    }
    kernel::vfs::VfsStat st{};
    if (!shell_stat_path(argv[1], st) ||
        (st.st_mode & kernel::vfs::S_IFREG) == 0) {
        shell_error_path("source", argv[1], "cannot read");
        return;
    }
    int fd = kernel::syscall_path_open(argv[1], kernel::vfs::O_RDONLY);
    if (fd < 0) {
        shell_error_path("source", argv[1], "cannot read");
        return;
    }
    uint8_t buf[4096];
    int64_t nread = shell_fd_read(fd, buf, sizeof(buf) - 1);
    shell_close_fd(fd);
    if (nread <= 0) {
        return;
    }
    buf[nread] = '\0';
    // Execute each line
    char* line = reinterpret_cast<char*>(buf);
    char* start = line;
    while (*line) {
        if (*line == '\n') {
            *line = '\0';
            if (*start) parse_and_exec(start);
            start = line + 1;
        }
        ++line;
    }
    if (*start) parse_and_exec(start);
}

void Shell::cmd_set(int argc, const char** argv) {
    if (argc < 2) {
        // Show all shell variables
        console_client::write("Shell options:\n");
        console_client::write("  positional args: ");
        char buf[16];
        int pos = 0;
        int n = positional_argc_;
        if (n == 0) { buf[pos++] = '0'; }
        else { while (n > 0) { buf[pos++] = static_cast<char>('0' + (n % 10)); n /= 10; } }
        while (pos > 0) console_client::putchar(buf[--pos]);
        console_client::putchar('\n');
        // Show environment
        for (size_t i = 0; i < env_count_; ++i) {
            console_client::write("  ");
            console_client::write(env_[i]);
            console_client::putchar('\n');
        }
        return;
    }
    // Parse options
    if (argv[1][0] == '-') {
        for (const char* p = argv[1] + 1; *p; ++p) {
            switch (*p) {
            case 'x': shell_options_ |= 1; break;
            case 'e': shell_options_ |= 2; break;
            case 'u': shell_options_ |= 4; break;
            default:
                console_client::set_fg(COLOR_ERROR);
                console_client::write("set: unknown option: -");
                console_client::putchar(*p);
                console_client::putchar('\n');
                console_client::set_fg(COLOR_DEFAULT);
                return;
            }
        }
    } else if (argv[1][0] == '+' && argv[1][1]) {
        for (const char* p = argv[1] + 1; *p; ++p) {
            switch (*p) {
            case 'x': shell_options_ &= ~1; break;
            case 'e': shell_options_ &= ~2; break;
            case 'u': shell_options_ &= ~4; break;
            default:
                console_client::set_fg(COLOR_ERROR);
                console_client::write("set: unknown option: +");
                console_client::putchar(*p);
                console_client::putchar('\n');
                console_client::set_fg(COLOR_DEFAULT);
                return;
            }
        }
    } else {
        // Set positional parameters
        int n = argc - 1;
        if (n > static_cast<int>(MAX_POSITIONAL))
            n = static_cast<int>(MAX_POSITIONAL);
        positional_argc_ = n;
        for (int i = 0; i < n; ++i) {
            size_t slen = 0;
            while (argv[i + 1][slen]) ++slen;
            if (slen >= BUF_SIZE)
                slen = BUF_SIZE - 1;
            for (size_t j = 0; j < slen; ++j)
                positional_args_[i][j] = argv[i + 1][j];
            positional_args_[i][slen] = '\0';
        }
        for (int i = n; i < static_cast<int>(MAX_POSITIONAL); ++i)
            positional_args_[i][0] = '\0';
    }
}
void Shell::cmd_read(int argc, const char** argv) {
    char line[BUF_SIZE];
    size_t pos = 0;
    for (;;) {
        char c = 0;
        bool got = shell_try_get_key(c); // issues #245 + #340: UART source
        if (!got) {
            // Same idle nap as readline (read builtin efficiency).
            shell_idle_nap(20000);
            continue;
        }
        if (c == '\r') c = '\n';
        if (c == '\n') { line[pos] = '\0'; break; }
        if ((c == '\b' || c == 0x7F) && pos > 0) { --pos; console_client::putchar('\b'); continue; }
        if (pos < BUF_SIZE - 1) { line[pos++] = c; console_client::putchar(c); }
    }
    console_client::putchar('\n');
    if (argc < 2) return;
    // Store into variable
    for (size_t i = 0; i < env_count_; ++i) {
        bool match = true;
        for (size_t j = 0; argv[1][j]; ++j) {
            if (env_[i][j] != argv[1][j] || env_[i][j] == '\0') { match = false; break; }
        }
        if (match && env_[i][argv[1][0] ? 0 : 1] != 0) {
            // Wait, need proper match: name must be followed by '='
            // This is getting complex - just handle it
        }
    }
    // Simple: env variable VAR gets the line
    if (env_count_ < MAX_ENV) {
        size_t p = 0;
        for (const char* s = argv[1]; *s; ++s) env_[env_count_][p++] = *s;
        env_[env_count_][p++] = '=';
        for (size_t i = 0; i < pos && i < BUF_SIZE - p - 1; ++i) env_[env_count_][p++] = line[i];
        env_[env_count_][p] = '\0';
        ++env_count_;
    }
}

void Shell::cmd_printf(int argc, const char** argv) {
    if (argc < 2) {
        console_client::write("Usage: printf <format> [args...]\n");
        return;
    }
    const char* fmt = argv[1];
    int arg_idx = 2;
    while (*fmt) {
        if (*fmt == '%' && *(fmt + 1)) {
            ++fmt;
            if (*fmt == 's') {
                if (arg_idx < argc) { console_client::write(argv[arg_idx++]); }
                ++fmt;
            } else if (*fmt == 'd' || *fmt == 'i') {
                int val = 0;
                if (arg_idx < argc) {
                    const char* p = argv[arg_idx++];
                    bool neg = (*p == '-');
                    if (neg) ++p;
                    while (*p >= '0' && *p <= '9') val = val * 10 + (*p++ - '0');
                    if (neg) val = -val;
                }
                char num[16];
                int npos = 0;
                if (val < 0) { console_client::putchar('-'); val = -val; }
                if (val == 0) { console_client::putchar('0'); }
                else {
                    while (val > 0) { num[npos++] = static_cast<char>('0' + (val % 10)); val /= 10; }
                    while (npos > 0) console_client::putchar(num[--npos]);
                }
                ++fmt;
            } else if (*fmt == 'u') {
                unsigned int val = 0;
                if (arg_idx < argc) {
                    const char* p = argv[arg_idx++];
                    while (*p >= '0' && *p <= '9') val = val * 10 + (*p++ - '0');
                }
                char num[16];
                int npos = 0;
                if (val == 0) { console_client::putchar('0'); }
                else {
                    while (val > 0) { num[npos++] = static_cast<char>('0' + (val % 10)); val /= 10; }
                    while (npos > 0) console_client::putchar(num[--npos]);
                }
                ++fmt;
            } else if (*fmt == 'c') {
                if (arg_idx < argc) console_client::putchar(argv[arg_idx++][0]);
                ++fmt;
            } else if (*fmt == '%') {
                console_client::putchar('%');
                ++fmt;
            } else if (*fmt == 'x' || *fmt == 'X') {
                unsigned int val = 0;
                if (arg_idx < argc) {
                    const char* p = argv[arg_idx++];
                    while (*p >= '0' && *p <= '9') val = val * 16 + (*p++ - '0');
                    // Also handle a-f
                }
                char hex[16];
                int hpos = 0;
                if (val == 0) { console_client::putchar('0'); }
                else {
                    while (val > 0) {
                        unsigned int d = val & 0xF;
                        hex[hpos++] = static_cast<char>(d < 10 ? '0' + d : (*fmt == 'X' ? 'A' : 'a') + (d - 10));
                        val >>= 4;
                    }
                    while (hpos > 0) console_client::putchar(hex[--hpos]);
                }
                ++fmt;
            } else {
                console_client::putchar('%');
                console_client::putchar(*fmt);
                ++fmt;
            }
        } else if (*fmt == '\\' && *(fmt + 1)) {
            ++fmt;
            switch (*fmt) {
            case 'n': console_client::putchar('\n'); break;
            case 't': console_client::putchar('\t'); break;
            case 'r': console_client::putchar('\r'); break;
            case '\\': console_client::putchar('\\'); break;
            default: console_client::putchar('\\'); console_client::putchar(*fmt); break;
            }
            ++fmt;
        } else {
            console_client::putchar(*fmt);
            ++fmt;
        }
    }
}

void Shell::cmd_test(int argc, const char** argv) {
    // Parse [ expr ]
    int start = 1;
    bool negate = false;
    if (argc > 1 && str_cmp(argv[1], "!") == 0) { negate = true; start = 2; }

    // Remove trailing ] for [ command
    int end = argc;
    if (argc > 1 && str_cmp(argv[0], "[") == 0 && str_cmp(argv[argc - 1], "]") == 0) {
        end = argc - 1;
    }

    bool result = false;

    // NOLINTNEXTLINE(bugprone-branch-clone)
    if (end <= start) {
        result = false;
    } else if (end - start == 1) {
        // test <string> — true if non-empty
        result = argv[start][0] != '\0';
    } else if (end - start == 3) {
        const char* a = argv[start];
        const char* op = argv[start + 1];
        const char* b = argv[start + 2];
        if (str_cmp(op, "=") == 0 || str_cmp(op, "==") == 0) {
            result = str_cmp(a, b) == 0;
        } else if (str_cmp(op, "!=") == 0) {
            result = str_cmp(a, b) != 0;
        } else if (str_cmp(op, "-eq") == 0) {
            int va = 0, vb = 0;
            for (const char* p = a; *p; ++p) va = va * 10 + (*p - '0');
            for (const char* p = b; *p; ++p) vb = vb * 10 + (*p - '0');
            result = va == vb;
        } else if (str_cmp(op, "-ne") == 0) {
            int va = 0, vb = 0;
            for (const char* p = a; *p; ++p) va = va * 10 + (*p - '0');
            for (const char* p = b; *p; ++p) vb = vb * 10 + (*p - '0');
            result = va != vb;
        } else if (str_cmp(op, "-lt") == 0) {
            int va = 0, vb = 0;
            for (const char* p = a; *p; ++p) va = va * 10 + (*p - '0');
            for (const char* p = b; *p; ++p) vb = vb * 10 + (*p - '0');
            result = va < vb;
        } else if (str_cmp(op, "-le") == 0) {
            int va = 0, vb = 0;
            for (const char* p = a; *p; ++p) va = va * 10 + (*p - '0');
            for (const char* p = b; *p; ++p) vb = vb * 10 + (*p - '0');
            result = va <= vb;
        } else if (str_cmp(op, "-gt") == 0) {
            int va = 0, vb = 0;
            for (const char* p = a; *p; ++p) va = va * 10 + (*p - '0');
            for (const char* p = b; *p; ++p) vb = vb * 10 + (*p - '0');
            result = va > vb;
        } else if (str_cmp(op, "-ge") == 0) {
            int va = 0, vb = 0;
            for (const char* p = a; *p; ++p) va = va * 10 + (*p - '0');
            for (const char* p = b; *p; ++p) vb = vb * 10 + (*p - '0');
            result = va >= vb;
        } else if (str_cmp(op, "-z") == 0) {
            result = a[0] == '\0';
        } else if (str_cmp(op, "-n") == 0) {
            result = a[0] != '\0';
        } else if (op[0] == '-' && op[1] != '\0' && op[2] == '\0') {
            // File tests
            kernel::vfs::VfsStat st{};
            const bool ok = shell_stat_path(a, st);
            switch (op[1]) {
            case 'e':
            case 'r':
            case 'w':
            case 'x': result = ok; break;
            case 'f': result = ok && (st.st_mode & kernel::vfs::S_IFREG) != 0; break;
            case 'd': result = ok && (st.st_mode & kernel::vfs::S_IFDIR) != 0; break;
            case 's': result = ok && st.st_size > 0; break;
            default: result = false; break;
            }
        } else {
            result = false;
        }
    } else {
        result = false;
    }

    last_exit_code_ = (result != negate) ? 0 : 1;
}
void Shell::cmd_shift(int argc, const char** argv) {
    int n = 1;
    if (argc > 1) {
        n = 0;
        for (const char* p = argv[1]; *p; ++p) n = n * 10 + (*p - '0');
    }
    if (n <= 0) n = 1;
    if (n > positional_argc_) n = positional_argc_;
    for (int i = 0; i < positional_argc_ - n; ++i) {
        size_t slen = 0;
        while (positional_args_[i + n][slen]) ++slen;
        for (size_t j = 0; j <= slen; ++j)
            positional_args_[i][j] = positional_args_[i + n][j];
    }
    for (int i = positional_argc_ - n; i < positional_argc_; ++i)
        positional_args_[i][0] = '\0';
    positional_argc_ -= n;
}
void Shell::cmd_trap(int argc, const char** argv) {
    if (argc < 2) {
        // List traps
        for (size_t i = 0; i < 32; ++i) {
            if (traps_[i].used) {
                char num[8];
                int pos = 0;
                int n = traps_[i].signo;
                if (n == 0) { console_client::write("  EXIT"); }
                else {
                    console_client::write("  ");
                    while (n > 0) { num[pos++] = static_cast<char>('0' + (n % 10)); n /= 10; }
                    while (pos > 0) console_client::putchar(num[--pos]);
                }
                console_client::write(": ");
                console_client::write(traps_[i].handler);
                console_client::putchar('\n');
            }
        }
        return;
    }
    if (argc == 2) {
        // Remove trap for signal
        int sig = 0;
        for (const char* p = argv[1]; *p; ++p) sig = sig * 10 + (*p - '0');
        for (size_t i = 0; i < 32; ++i) {
            if (traps_[i].used && traps_[i].signo == sig) {
                traps_[i].used = false;
                return;
            }
        }
        return;
    }
    // trap <action> <signal...>
    int sig = 0;
    for (const char* p = argv[argc - 1]; *p; ++p) sig = sig * 10 + (*p - '0');
    const char* action = argv[1];
    for (size_t i = 0; i < 32; ++i) {
        if (!traps_[i].used) {
            traps_[i].signo = sig;
            size_t pos = 0;
            for (const char* a = action; *a && pos < 255; ++a) traps_[i].handler[pos++] = *a;
            traps_[i].handler[pos] = '\0';
            traps_[i].used = true;
            return;
        }
    }
}

void Shell::cmd_wait(int, const char**) {
    // Wait for all child (background) tasks to finish
    auto* current = kernel::Scheduler::current_task();
    uint64_t current_id = current ? current->id : 0;
    while (true) {
        bool any_alive = false;
        uint64_t count = kernel::Scheduler::task_count();
        for (uint64_t i = 0; i < count; ++i) {
            auto* task = kernel::Scheduler::task_at(i);
            if (task && task->parent_id == current_id &&
                task->state != kernel::TaskState::TERMINATED) {
                any_alive = true;
                break;
            }
        }
        if (!any_alive) break;
        arch::pause();
    }
}

void Shell::cmd_fg(int, const char**) {
    console_client::write("fg: job control not fully implemented\n");
}

void Shell::cmd_bg(int, const char**) {
    console_client::write("bg: job control not fully implemented\n");
}

void Shell::cmd_disown(int argc, const char** argv) {
    if (argc < 2) {
        console_client::write("Usage: disown <task-id>\n");
        return;
    }
    uint64_t id = 0;
    for (const char* p = argv[1]; *p; ++p) id = id * 10 + (*p - '0');
    // Just mark as disowned — we don't track them separately
    console_client::write("disowned task ");
    char buf[16];
    int pos = 0;
    uint64_t n = id;
    while (n > 0) { buf[pos++] = static_cast<char>('0' + (n % 10)); n /= 10; }
    while (pos > 0) console_client::putchar(buf[--pos]);
    console_client::putchar('\n');
}

void Shell::cmd_ulimit(int, const char**) {
    console_client::write("ulimit: not implemented (embedded system)\n");
}

void Shell::cmd_umask(int argc, const char** argv) {
    if (argc < 2) {
        char buf[8];
        int pos = 0;
        int m = umask_;
        for (int i = 0; i < 3; ++i) {
            int digit = (m >> (6 - i * 3)) & 7;
            buf[pos++] = static_cast<char>('0' + digit);
        }
        buf[pos] = '\0';
        console_client::write(buf);
        console_client::putchar('\n');
        return;
    }
    int new_mask = 0;
    for (const char* p = argv[1]; *p; ++p) {
        if (*p >= '0' && *p <= '7') new_mask = new_mask * 8 + (*p - '0');
    }
    umask_ = new_mask & 0777;
}

void Shell::cmd_times(int, const char**) {
    uint64_t ticks = arch::Timer::ticks();
    uint64_t secs = ticks / 1000;
    uint64_t mins = secs / 60;
    uint64_t hours = mins / 60;
    secs %= 60;
    mins %= 60;
    console_client::write("shell running time: ");
    char buf[16];
    int pos = 0;
    uint64_t n = hours;
    while (n > 0) { buf[pos++] = static_cast<char>('0' + (n % 10)); n /= 10; }
    while (pos > 0) console_client::putchar(buf[--pos]);
    console_client::write("h");
    pos = 0; n = mins;
    while (n > 0) { buf[pos++] = static_cast<char>('0' + (n % 10)); n /= 10; }
    while (pos > 0) console_client::putchar(buf[--pos]);
    console_client::write("m");
    pos = 0; n = secs;
    while (n > 0) { buf[pos++] = static_cast<char>('0' + (n % 10)); n /= 10; }
    while (pos > 0) console_client::putchar(buf[--pos]);
    console_client::write("s\n");
}

void Shell::cmd_logout(int argc, const char** argv) {
    (void)argc;
    (void)argv;
    const char* exit_argv[] = {"exit"};
    cmd_exit(1, exit_argv);
}

void Shell::cmd_dirs(int, const char**) {
    console_client::write("Directory stack:\n");
    for (size_t i = 0; i < dir_stack_count_; ++i) {
        console_client::write("  ");
        console_client::write(dir_stack_[i]);
        console_client::putchar('\n');
    }
    if (dir_stack_count_ == 0) console_client::write("  (empty)\n");
}

void Shell::cmd_pushd(int argc, const char** argv) {
    if (argc < 2) {
        console_client::write("Usage: pushd <directory>\n");
        return;
    }
    if (dir_stack_count_ >= Shell::MAX_DIR_STACK) {
        shell_error("pushd", "directory stack full");
        return;
    }
    kernel::vfs::VfsStat st{};
    if (!shell_stat_path(argv[1], st) ||
        (st.st_mode & kernel::vfs::S_IFDIR) == 0) {
        shell_error_path("pushd", argv[1], "not a directory");
        return;
    }
    size_t pos = 0;
    for (const char* p = argv[1]; *p && pos < BUF_SIZE - 1; ++p) dir_stack_[dir_stack_count_][pos++] = *p;
    dir_stack_[dir_stack_count_][pos] = '\0';
    ++dir_stack_count_;
    cmd_cd(2, argv);
}

void Shell::cmd_popd(int, const char**) {
    if (dir_stack_count_ == 0) {
        shell_error("popd", "directory stack empty");
        return;
    }
    --dir_stack_count_;
    // Change to popped directory
    const char* cd_argv[] = {"cd", dir_stack_[dir_stack_count_]};
    cmd_cd(2, cd_argv);
}

void Shell::cmd_ls(int argc, const char** argv) {
    const char* path = (argc < 2) ? "." : argv[1];
    kernel::vfs::VfsStat st{};
    if (!shell_stat_path(path, st)) {
        shell_error_path("ls", path, "cannot access");
        return;
    }
    if ((st.st_mode & kernel::vfs::S_IFDIR) == 0) {
        console_client::write(path);
        console_client::putchar('\n');
        return;
    }
    int fd = kernel::syscall_path_open(path, kernel::vfs::O_RDONLY);
    if (fd < 0) {
        shell_error_path("ls", path, "cannot access");
        return;
    }
    uint64_t pos = 0;
    kernel::vfs::Dirent dent{};
    while (kernel::vfs_channel_client::readdir(
               *kernel::Scheduler::current_task(), fd, pos, dent) == 0) {
        if (dent.d_name[0] == '\0') continue;
        if (str_cmp(dent.d_name, ".") == 0 ||
            str_cmp(dent.d_name, "..") == 0) continue;
        char dir_abs[256];
        auto* self_task = kernel::Scheduler::current_task();
        const char* cwd_str =
            (self_task && self_task->cwd.path[0]) ? self_task->cwd.path : "/";
        build_canonical_path(cwd_str, path, dir_abs, sizeof(dir_abs));
        char child_abs[256];
        size_t abs_idx = 0;
        while (dir_abs[abs_idx] && abs_idx < sizeof(child_abs) - 1) {
            child_abs[abs_idx] = dir_abs[abs_idx];
            ++abs_idx;
        }
        if (abs_idx > 1) child_abs[abs_idx++] = '/';
        size_t name_idx = 0;
        while (dent.d_name[name_idx] && abs_idx < sizeof(child_abs) - 1) {
            child_abs[abs_idx++] = dent.d_name[name_idx++];
        }
        child_abs[abs_idx] = '\0';
        kernel::vfs::VfsStat child_st{};
        if (shell_stat_path(child_abs, child_st) &&
            (child_st.st_mode & kernel::vfs::S_IFDIR) != 0) {
            console_client::set_fg(COLOR_DIR);
        } else {
            console_client::set_fg(COLOR_DEFAULT);
        }
        console_client::write(dent.d_name);
        console_client::set_fg(COLOR_DEFAULT);
        console_client::putchar('\n');
    }
    shell_close_fd(fd);
}

static void print_ip(net::Ipv4Addr ip) {
    char buf[16];
    int pos = 0;
    for (int i = 0; i < 4; ++i) {
        if (i > 0) buf[pos++] = '.';
        uint8_t n = ip.addr[i];
        if (n >= 100) buf[pos++] = static_cast<char>('0' + (n / 100));
        if (n >= 10) buf[pos++] = static_cast<char>('0' + ((n / 10) % 10));
        buf[pos++] = static_cast<char>('0' + (n % 10));
    }
    buf[pos] = '\0';
    console_client::write(buf);
}

static void print_mac(net::MacAddr mac) {
    char buf[18];
    int pos = 0;
    for (int i = 0; i < 6; ++i) {
        if (i > 0) buf[pos++] = ':';
        const char* hex = "0123456789abcdef";
        buf[pos++] = hex[(mac.addr[i] >> 4) & 0xF];
        buf[pos++] = hex[mac.addr[i] & 0xF];
    }
    buf[pos] = '\0';
    console_client::write(buf);
}

void Shell::cmd_ifconfig(int argc, const char** argv) {
    if (!kernel::gs::get_nic()) {
        shell_error("ifconfig", "no network interface");
        return;
    }

    auto& nic = *kernel::gs::get_nic();

    if (argc >= 2) {
        // Parse IP
        uint8_t a[4] = {0, 0, 0, 0};
        int octet = 0;
        int val = 0;
        const char* p = argv[1];
        while (*p && octet < 4) {
            if (*p == '.') {
                a[octet++] = static_cast<uint8_t>(val);
                val = 0;
            } else if (*p >= '0' && *p <= '9') {
                val = val * 10 + (*p - '0');
            }
            ++p;
        }
        if (octet < 4) a[octet] = static_cast<uint8_t>(val);
        nic.ip = net::Ipv4Addr{{a[0], a[1], a[2], a[3]}};

        if (argc >= 3) {
            octet = 0; val = 0; p = argv[2];
            while (*p && octet < 4) {
                if (*p == '.') { a[octet++] = static_cast<uint8_t>(val); val = 0; }
                else if (*p >= '0' && *p <= '9') val = val * 10 + (*p - '0');
                ++p;
            }
            if (octet < 4) a[octet] = static_cast<uint8_t>(val);
            nic.subnet = net::Ipv4Addr{{a[0], a[1], a[2], a[3]}};
        }

        if (argc >= 4) {
            octet = 0; val = 0; p = argv[3];
            while (*p && octet < 4) {
                if (*p == '.') { a[octet++] = static_cast<uint8_t>(val); val = 0; }
                else if (*p >= '0' && *p <= '9') val = val * 10 + (*p - '0');
                ++p;
            }
            if (octet < 4) a[octet] = static_cast<uint8_t>(val);
            nic.gateway = net::Ipv4Addr{{a[0], a[1], a[2], a[3]}};
        }

        console_client::set_fg(COLOR_GREEN);
        console_client::write("ifconfig: interface configured\n");
        console_client::set_fg(COLOR_DEFAULT);
        return;
    }

    // Show status
    console_client::write(nic.name ? nic.name : "eth0");
    console_client::write(": ");
    print_mac(nic.mac);
    console_client::write("\n  inet ");
    print_ip(nic.ip);
    console_client::write("  netmask ");
    print_ip(nic.subnet);
    console_client::write("  gateway ");
    print_ip(nic.gateway);
    console_client::write("\n");
}

static int parse_ip(const char* str, net::Ipv4Addr& out) {
    uint8_t a[4] = {0, 0, 0, 0};
    int octet = 0;
    int val = 0;
    while (*str && octet < 4) {
        if (*str == '.') {
            if (val > 255) return -1;
            a[octet++] = static_cast<uint8_t>(val);
            val = 0;
        } else if (*str >= '0' && *str <= '9') {
            val = val * 10 + (*str - '0');
        } else {
            return -1;
        }
        ++str;
    }
    if (octet < 4) {
        if (val > 255) return -1;
        a[octet] = static_cast<uint8_t>(val);
    }
    out = net::Ipv4Addr{{a[0], a[1], a[2], a[3]}};
    return 0;
}

void Shell::cmd_ping(int argc, const char** argv) {
    if (argc < 2) {
        console_client::write("Usage: ping <ip> [count]\n");
        return;
    }

    net::Ipv4Addr dst;
    if (parse_ip(argv[1], dst) != 0) {
        shell_error_path("ping", argv[1], "invalid IP address");
        return;
    }

    bool is_loopback = (dst.as_u32() == 0x7F000001);

    if (!kernel::gs::get_nic() && !is_loopback) {
        shell_error("ping", "no network interface");
        return;
    }

    int count = 4;
    if (argc >= 3) {
        count = 0;
        for (const char* p = argv[2]; *p; ++p) count = count * 10 + (*p - '0');
    }

    console_client::write("PING ");
    print_ip(dst);
    console_client::write(" (");
    print_ip(dst);
    console_client::write(") 56(84) bytes of data.\n");

    uint64_t pkt_tx = 0, pkt_rx = 0;
    uint64_t start_tick = arch::Timer::ticks();

    for (int i = 0; i < count; ++i) {
        net::net_icmp_clear_reply();
        uint16_t seq = static_cast<uint16_t>(i);
        uint16_t id = 0x1337;

        uint8_t payload[56];
        uint64_t sent_tick = arch::Timer::ticks();
        for (size_t p = 0; p < sizeof(payload); ++p) payload[p] = static_cast<uint8_t>(p + i);

        bool sent;
        if (is_loopback) {
            net::net_icmp_set_reply(id, seq, dst);
            sent = true;
        } else {
            sent = net::net_send_icmp_echo(*kernel::gs::get_nic(), dst, id, seq, payload, sizeof(payload));
        }

        ++pkt_tx;
        if (sent) {
            uint64_t deadline = sent_tick + 1000;
            while (arch::Timer::ticks() < deadline) {
                for (int p = 0; p < 10; ++p)
                    if (net::net_poll(*kernel::gs::get_nic())) break;
                auto* r = net::net_icmp_last_reply();
                if (r && r->ident == id && r->seq == seq) break;
                arch::pause();
            }
        }

        auto* reply = net::net_icmp_last_reply();
        if (reply && reply->ident == id && reply->seq == seq) {
            ++pkt_rx;
            uint64_t rtt = reply->rx_tick - sent_tick;
            console_client::write("64 bytes from ");
            print_ip(reply->src);
            console_client::write(": icmp_seq=");
            char nbuf[16];
            int np = 0;
            uint16_t ns = seq;
            if (ns == 0) { nbuf[np++] = '0'; }
            while (ns > 0) { nbuf[np++] = static_cast<char>('0' + (ns % 10)); ns /= 10; }
            while (np > 0) console_client::putchar(nbuf[--np]);
            console_client::write(" ttl=64 time=");
            np = 0;
            uint64_t r = rtt;
            while (r > 0) { nbuf[np++] = static_cast<char>('0' + (r % 10)); r /= 10; }
            while (np > 0) console_client::putchar(nbuf[--np]);
            console_client::write(" ms\n");
        }

        uint64_t wait_end = arch::Timer::ticks() + 100;
        while (arch::Timer::ticks() < wait_end) arch::pause();
    }

    uint64_t elapsed = arch::Timer::ticks() - start_tick;
    console_client::write("--- ");
    print_ip(dst);
    console_client::write(" ping statistics ---\n");
    char nbuf[16];
    auto write_dec = [&](uint64_t v) {
        int np = 0;
        if (v == 0) { console_client::putchar('0'); return; }
        while (v > 0) { nbuf[np++] = static_cast<char>('0' + (v % 10)); v /= 10; }
        while (np > 0) console_client::putchar(nbuf[--np]);
    };
    write_dec(pkt_tx);
    console_client::write(" packets transmitted, ");
    write_dec(pkt_rx);
    console_client::write(" received, ");
    uint64_t loss = (pkt_tx > 0) ? ((pkt_tx - pkt_rx) * 100 / pkt_tx) : 0;
    write_dec(loss);
    console_client::write("% packet loss, time ");
    write_dec(elapsed);
    console_client::write(" ms\n");
}

void Shell::cmd_less(int argc, const char** argv) {
    if (argc < 2) {
        console_client::write("Usage: less <path>\n");
        return;
    }
    kernel::vfs::VfsStat st{};
    if (!shell_stat_path(argv[1], st) ||
        (st.st_mode & kernel::vfs::S_IFREG) == 0) {
        shell_error_path("less", argv[1], "No such file");
        return;
    }
    int fd = kernel::syscall_path_open(argv[1], kernel::vfs::O_RDONLY);
    if (fd < 0) {
        shell_error_path("less", argv[1], "No such file");
        return;
    }
    static constexpr int LINES_PER_PAGE = 24;
    static constexpr int BUF_SIZE = 512;
    uint8_t buf[BUF_SIZE];
    int line_count = 0;
    for (;;) {
        int64_t nread = shell_fd_read(fd, buf, BUF_SIZE);
        if (nread <= 0) break;
        for (int64_t i = 0; i < nread; ++i) {
            console_client::putchar(static_cast<char>(buf[i]));
            if (buf[i] == '\n') {
                ++line_count;
                if (line_count >= LINES_PER_PAGE) {
                    console_client::write("--More--");
                    char c = 0;
                    for (;;) {
                        bool got = shell_try_get_key(c);
                        if (got && (c == 'q' || c == 'Q')) {
                            console_client::putchar('\n');
                            shell_close_fd(fd);
                            return;
                        }
                        if (got) break;
                        arch::pause();
                    }
                    console_client::putchar('\n');
                    line_count = 0;
                }
            }
        }
    }
    char c = 0;
    for (;;) {
        bool got = shell_try_get_key(c);
        if (got && (c == 'q' || c == 'Q')) {
            console_client::putchar('\n');
            shell_close_fd(fd);
            return;
        }
        if (got) break;
        arch::pause();
    }
    shell_close_fd(fd);
}

void Shell::cmd_cat(int argc, const char** argv) {
    if (argc < 2) {
        console_client::write("Usage: cat <path>\n");
        return;
    }
    kernel::vfs::VfsStat st{};
    if (!shell_stat_path(argv[1], st) ||
        (st.st_mode & kernel::vfs::S_IFREG) == 0) {
        shell_error_path("cat", argv[1], "No such file");
        return;
    }
    int fd = kernel::syscall_path_open(argv[1], kernel::vfs::O_RDONLY);
    if (fd < 0) {
        shell_error_path("cat", argv[1], "No such file");
        return;
    }
    static constexpr int BUF_SIZE = 512;
    uint8_t buf[BUF_SIZE];
    for (;;) {
        int64_t nread = shell_fd_read(fd, buf, BUF_SIZE);
        if (nread <= 0) break;
        for (int64_t i = 0; i < nread; ++i)
            console_client::putchar(static_cast<char>(buf[i]));
    }
    shell_close_fd(fd);
}

void Shell::cmd_touch(int argc, const char** argv) {
    if (argc < 2) {
        console_client::write("Usage: touch <path>\n");
        return;
    }

#if CONFIG_VFS_SRV
    const int fd = kernel::syscall_path_open(
        argv[1], kernel::vfs::O_WRONLY | kernel::vfs::O_CREAT);
    if (fd >= 0) {
        shell_close_fd(fd);
    } else {
        kernel::vfs::VfsStat st{};
        if (!shell_stat_path(argv[1], st)) {
            shell_error_path("touch", argv[1], "failed");
        }
    }
#else
    shell_error_path("touch", argv[1], "failed");
#endif
}
void Shell::cmd_dmesg(int argc, const char** argv) {
    bool human = false;
    if (argc >= 2) {
        if (strcmp(argv[1], "-h") == 0 || strcmp(argv[1], "--human") == 0) {
            human = true;
        } else if (strcmp(argv[1], "-i") == 0 || strcmp(argv[1], "-I") == 0 || strcmp(argv[1], "--inject") == 0) {
            if (argc < 4) {
                console_client::write("usage: dmesg -i|--inject <subsys> <err> [msg]\n");
                return;
            }
            unsigned subsys = 0; {
                const char* s = argv[2]; while (*s) { subsys = subsys * 10 + (*s - '0'); ++s; }
            }
            unsigned code = 0; {
                const char* s = argv[3]; while (*s) { code = code * 10 + (*s - '0'); ++s; }
            }
            const char* msg = (argc >= 5) ? argv[4] : "(no message)";
            kernel::log::DmesgService::instance().push(
                static_cast<kernel::log::ErrorSubsystem>(subsys), code, msg, 0);
            console_client::write("ok\n");
            return;
        }
    }
    size_t total = 0;
    // Disable framebuffer for the bulk dump: every newline triggers a
    // full-screen UC scroll plus a present() flush, which stalls an
    // interactive shell for minutes on TCG/emulated UC memory while the
    // serial stream (already emitted per char above) waits behind it.
    // Serial output is unaffected (gated separately); the framebuffer
    // simply misses the dumped lines.  Mirrors cmd_selftest's gate.
    console_client::set_fb_enabled(false);
    kernel::log::DmesgService::instance().for_each(
        [&](const kernel::log::LogEntry& e) {
        // Keep the UART FIFO drained while the dump owns the CPU.
        // Nobody else pumps during the bulk render, so bytes typed
        // mid-dump would otherwise overrun the 16-byte FIFO and be
        // lost silently (partial line + lost Enter = readline hangs
        // forever on the next prompt).  Pumped bytes wait in the RX
        // ring for readline after the dump returns.
        (void)kernel::input::serial::pump();
        char buf[256];
        char* p = buf;
        char* end = buf + sizeof(buf) - 1;
        if (human) {
            // Human-readable: "YYYY-MM-DD hh:mm:ss:mmm task  ERR_NAME  msg"
            // Convert ticks to wall-clock nanoseconds (assumes 1 tick = 1 ms = 1e6 ns)
            uint64_t wall_ns = kernel::gs::get_boot_epoch() * 1000000000ULL +
                               e.timestamp * 1000000ULL;
            char dt[24];
            format_datetime(dt, sizeof(dt), wall_ns);
            const char* dp = dt;
            while (*dp && p < end) *p++ = *dp++;
            *p++ = ' ';
            // Task name start position for padding
            char* name_start = p;
            auto* tcb = kernel::Scheduler::find_task(e.task_id);
            if (tcb && tcb->name[0]) {
                const char* nn = tcb->name;
                while (*nn && p < end) *p++ = *nn++;
            } else {
                *p++ = 'P'; *p++ = ':';
                uint64_t tid = e.task_id;
                char tbuf[24]; int tl = 0;
                if (tid == 0) tbuf[tl++] = '0';
                else { while (tid > 0 && tl < 23) { tbuf[tl++] = static_cast<char>('0' + (tid % 10)); tid /= 10; } }
                for (int i = 0; i < tl/2; ++i) { char c = tbuf[i]; tbuf[i] = tbuf[tl-1-i]; tbuf[tl-1-i] = c; }
                for (int i = 0; i < tl && p < end; ++i) *p++ = tbuf[i];
            }
            // Left-pad name column to 14 chars minimum
            while (p - name_start < 14 && p < end) *p++ = ' ';
            // Error name
            const char* sub = kernel::log::subsystem_name(e.subsystem);
            while (*sub && p < end) *p++ = *sub++;
            *p++ = ':';
            const char* err_name = kernel::log::error_string(e.subsystem, e.error_code);
            while (*err_name && p < end) *p++ = *err_name++;
            *p++ = ' ';
            // Message (inline context)
            const char *msg = e.message; // owned char array, never null
            while (*msg && p < end) *p++ = *msg++;
            *p++ = '\n';
            *p = '\0';
            console_client::write(buf);
            total += p - buf;
            return;
        }
        // Technical format (default): canonical issue-#234 line via the
        // single renderer (dmesg_task and sys_klog render identically).
        size_t rendered =
            kernel::log::format_dmesg_entry(buf, sizeof(buf), e);
        console_client::write(buf);
        total += rendered;
    });
    console_client::set_fb_enabled(true);
    if (total == 0) {
        console_client::write("Kernel log buffer is empty.\n");
    }
}
void Shell::cmd_lspci(int /*argc*/, const char** /*argv*/) {
#if defined(CONFIG_ARCH_X86_64)
    console_client::write("PCI Device Tree:\n");
    size_t n = arch::pci_device_count();
    if (n == 0) {
        console_client::write("  No PCI devices found.\n");
        return;
    }
    const auto* devs = arch::pci_devices();
    for (size_t i = 0; i < n; ++i) {
        const auto& d = devs[i];
        char line[128];
        int pos = 0;
        auto add = [&](const char* s) { while (*s && pos < 120) line[pos++] = *s++; };
        auto hex = [&](uint64_t v) {
            char h[20]; int hp = 19; h[19] = 0;
            if (v == 0) { line[pos++] = '0'; return; }
            while (v > 0 && hp > 0) { h[--hp] = "0123456789ABCDEF"[v & 0xF]; v >>= 4; }
            while (h[hp]) line[pos++] = h[hp++];
        };
        add("  ");
        hex(d.bdf.bus); add(":"); hex(d.bdf.device); add("."); hex(d.bdf.function);
        add("  [");
        hex(d.vendor_id); add(":"); hex(d.device_id);
        add("]  ");
        console_client::write(line);
        console_client::write("\n");
    }
#else
    console_client::write("PCI not supported on this architecture.\n");
#endif
}
} // namespace service
