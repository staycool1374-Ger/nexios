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

#include <kernel/kernel.hpp>
#include <kernel/core/global_state.hpp>
#include <kernel/task/scheduler_integrity.hpp>
#include <kernel/arch/gdt.hpp>
#include <kernel/arch/idt.hpp>
#include <kernel/arch/timer.hpp>
#include <kernel/arch/apic.hpp>
#include <kernel/arch/irq_latency_histogram.hpp>
#include <kernel/irq_thread.hpp>
#include <kernel/irq_delivery.hpp>
#include <kernel/arch/interrupt_controller.hpp>
#include <kernel/arch/rtc.hpp>
#include <kernel/arch/io.hpp>
#include <kernel/arch/pci.hpp>
#include <kernel/arch/keyboard.hpp>
#include <kernel/arch/qemu_debugcon.hpp>
#include <kernel/arch/serial.hpp>
#include <kernel/profiling/sampler.hpp>
#include <kernel/memory/pmm.hpp>
#include <kernel/arch/page_table.hpp>
#include <kernel/memory/vmm.hpp>
#include <kernel/memory/mempool.hpp>
#include <kernel/iommu/iommu.hpp>
#include <kernel/task/scheduler.hpp>
#include <kernel/task/sched_context.hpp>
#include <kernel/arch/hal/irq_guard.hpp>
#include <kernel/arch/cpu_context.hpp>
#include <kernel/arch/hal/irq_storm.hpp>
#include <kernel/task/admission_selftest.hpp>
#include <kernel/task/task.hpp>
#include <kernel/ipc/ipc.hpp>
#include <kernel/ipc/buffer_pool.hpp>
#include <kernel/ipc/pager_registry.hpp>
#include <kernel/syscall/syscall.hpp>
#include <kernel/driver/driver.hpp>
#include <version.hpp>
#include <kernel/bootparams.hpp>
#include <kernel/sync/sync.hpp>
#include <kernel/multiboot2.hpp>
#include <kernel/elf/elf.hpp>
#include <kernel/elf/elf_loader.hpp>
#include <kernel/vfs/vfs.hpp>
#include <kernel/vfs/vfsd.hpp>
#include <kernel/watchdog/watchdogd.hpp>
#include <kernel/ramdisk/ramdiskd.hpp>
#include <kernel/log/dmesg.hpp>
#include <kernel/log/console_tx.hpp> // issue #718 panic emergency latch
#include <kernel/log/console_client.hpp>
#include <kernel/log/test_verdict.hpp>
#include <kernel/ipc/serial_client.hpp>
#include <kernel/ipc/net_client.hpp>
#include <kernel/time/rtc_client.hpp>
#include <kernel/driver/iocd.hpp>
#include <kernel/driver/ata_pio.hpp>
#include <kernel/driver/ahci.hpp>
#include <kernel/driver/virtio_blk.hpp>
#include <kernel/driver/virtio_net.hpp>
#include <kernel/net/net.hpp>
#include <kernel/vfs/fat32_fs.hpp>
#include <kernel/ipc/ipc_boot.hpp>
#include <kernel/daemon/daemon_mgr.hpp>
#include <kernel/vfs/initrd_fs.hpp>
#include <kernel/random.hpp>
#if defined(CONFIG_ARCH_X86_64)
#include <kernel/arch/x86_64/hal/percpu.hpp>
#include <kernel/arch/x86_64/hal/cpuid_impl.hpp>
#include <kernel/arch/x86_64/hal/io_impl.hpp>
#include <kernel/arch/x86_64/hal/pcid.hpp>
#include <kernel/arch/x86_64/madt.hpp>
#include <kernel/arch/x86_64/hal/smp.hpp>
#include <kernel/arch/x86_64/hal/shootdown_ipi.hpp>
#endif
#include <kernel/vfs/devfs.hpp>
#include <kernel/vfs/procfs.hpp>
#include <kernel/vfs/tmpfs.hpp>
#include <kernel/vfs/ramdisk_fs.hpp>
#if defined(CONFIG_ARCH_AARCH64)
#include <kernel/arch/aarch64/hal/asid.hpp>
#include <kernel/arch/aarch64/hal/fpu.hpp>
#include <kernel/arch/aarch64/hal/percpu.hpp>
#include <kernel/arch/aarch64/hal/gic.hpp>
#include <kernel/arch/aarch64/hal/smp.hpp>
#elif defined(CONFIG_ARCH_RISCV64)
#include <kernel/arch/riscv64/hal/asid.hpp>
#include <kernel/arch/riscv64/hal/fpu.hpp>
#include <kernel/arch/riscv64/hal/percpu.hpp>
#include <kernel/arch/riscv64/hal/smp.hpp>
#endif
#include <initrd/initrd.hpp>
#include <services/program.hpp>
#include <services/shell.hpp>
#include <logger.hpp>
#include <test.hpp>
#include <kernel/task/taskdefs.hpp>
#include <kernel/driver/driver_pds.hpp>
#include <kernel/test/test_config.hpp>
#include <string.hpp>
#include <constants.hpp>
#include <signal.hpp>
#include <kernel/debug/dump.hpp>
#include <kernel/debug/crash_dump.hpp>
#include <kernel/debug/debug_stop.hpp>
#include <fdt/libfdt.h>
#include <fdt/libfdt_internal.h>
#include <string.hpp>

#ifdef CONFIG_PROFILING
extern "C" void gcov_flush_to_serial();
#endif

using namespace arch;

// Set by higherhalf_entry when tests are configured.  Read by init_task_main
// to run the test suite from a proper task context (IF=1) instead of from
// the boot context (IF=0, where reschedule()+hlt() would hang).
static bool g_run_tests = false;

#if defined(CONFIG_ARCH_X86_64) && CONFIG_THREADED_IRQS &&                   \
    !CONFIG_DRIVER_PD_KBD
// Issue #340 P1: threaded keyboard handler (IrqThread task context —
// the ONLY context in which handle_irq may IPC-forward to iocd).
// Named (not a lambda) so the single IPC-capable call site stays
// grep-visible for audit. The non-threaded IDT path below runs in
// ISR context where try_forward_to_iocd refuses by isr_nesting.
// #476 S1: gated off when kbd-pd owns IRQ33/port 0x60.
static void keyboard_threaded_handler(uint64_t, uint64_t, uint64_t) {
    arch::Keyboard::handle_irq();
}
#endif

// ── init_task_main ──────────────────────────────────────────────────────
// Init task entry point for PID 1.  Mounts fstab, runs /etc/rc, then
// blocks as reaper.  Referenced by both the manual pre-test create (below)
// and the post-test task-definition table (taskdefs.cpp).
extern "C" void debug_write(const char *msg);
extern "C" void debug_write_hex(uint64_t value);
extern "C" void debug_write_dec(uint64_t value);
void init_task_main() {
#if defined(CONFIG_DEBUG)
    debug_write("[DIAG] init_task_main entered\n");
#endif
    // Issue #589 acceptance tripwire (READ-ONLY — never write the counter
    // here: ticks are live and tasks run, so INV-NEST-1 no longer holds).
    // A nonzero depth at first task context INDICATES (does not prove)
    // post-handover residual: higher-priority daemons dispatched before
    // init block in recv holding trap frames by design, so the value is
    // dispatch-order-dependent. The census names the discriminating
    // fields: BLOCKED-via-trap is state == BLOCKED && has_utrap_frame
    // (the monotonic entered-via-trap marker, set in Syscall::handle and
    // never cleared), with blocked_in_recv confirming the recv channel.
    {
        const uint64_t entry_depth = kernel::isr_nesting_own();
        if (entry_depth != 0) {
            debug_write("[NEST] task-entry depth=");
            debug_write_hex(entry_depth);
            debug_write("\n");
            for (auto *census_task =
                     kernel::Scheduler::all_tasks().first_ptr();
                 census_task != nullptr;
                 census_task =
                     kernel::Scheduler::all_tasks().next_ptr(census_task)) {
                if (census_task->magic !=
                    kernel::TaskControlBlock::TCB_MAGIC) {
                    continue;
                }
                debug_write("[NEST] task id=");
                debug_write_hex(census_task->id);
                debug_write(" state=");
                debug_write_dec(
                    static_cast<uint64_t>(census_task->state));
                debug_write(" utrap=");
                debug_write_dec(census_task->has_utrap_frame ? 1 : 0);
                debug_write(" recv=");
                debug_write_dec(census_task->blocked_in_recv ? 1 : 0);
                debug_write("\n");
            }
        }
    }
    // Read /etc/fstab and mount entries
    {
        auto fstab = initrd::find("./etc/fstab");
        if (fstab.data) {
            const char *p = reinterpret_cast<const char *>(fstab.data);
            const char *end = p + fstab.size;
            while (p < end) {
                while (p < end && (*p == ' ' || *p == '\t'))
                    ++p;
                if (p >= end || *p == '#' || *p == '\n') {
                    while (p < end && *p != '\n')
                        ++p;
                    if (p < end)
                        ++p;
                    continue;
                }
                char fs_name[32];
                char mp[64];
                int n = 0;
                while (p < end && *p != ' ' && *p != '\t' && *p != '\n' &&
                       n < 31)
                    fs_name[n++] = *p++;
                fs_name[n] = '\0';
                while (p < end && (*p == ' ' || *p == '\t'))
                    ++p;
                n = 0;
                while (p < end && *p != ' ' && *p != '\t' && *p != '\n' &&
                       n < 63)
                    mp[n++] = *p++;
                mp[n] = '\0';
                while (p < end && *p != '\n')
                    ++p;
                if (p < end)
                    ++p;
                if (fs_name[0] && mp[0]) {
                    auto *fs = kernel::vfs::find_fs(fs_name);
                    if (fs && kernel::vfs::mount(*fs, mp) == 0) {
                        kernel::Logger::info("init: mounted %s at %s", fs_name,
                                             mp);
                    } else {
                        // Issue #234: mount failures enter the ring.
                        kernel::Logger::warn("init: mount failed %s at %s",
                                             fs_name, mp);
                        kernel::log::dmesg_push_sev(
                            kernel::log::ErrorSubsystem::INIT,
                            kernel::log::kDmesgBase_INIT + 15,
                            kernel::log::LogSeverity::ERROR, mp, 0);
                    }
                }
            }
        }
    }
    // ── Background ELF loader task (created before the rc runner so a
    //    background-loader rc can dispatch: the servicing task must exist
    //    before the first request.  Still before the test runner, so it is
    //    part of the snapshot baseline and survives snapshot_restore).
    //    Issue #77 step 1 (hard requirement). ──
    kernel::elf::ElfLoader::ensure_task();
    // Read /etc/rc and execute each command
    {
        auto rc = initrd::find("./etc/rc");
        if (rc.data) {
            const char *p = reinterpret_cast<const char *>(rc.data);
            const char *end = p + rc.size;
            while (p < end) {
                while (p < end && (*p == ' ' || *p == '\t'))
                    ++p;
                if (p >= end || *p == '#' || *p == '\n') {
                    while (p < end && *p != '\n')
                        ++p;
                    if (p < end)
                        ++p;
                    continue;
                }
                char line[128];
                int n = 0;
                while (p < end && *p != '\n' && n < 127)
                    line[n++] = *p++;
                line[n] = '\0';
                if (p < end)
                    ++p;
                if (line[0] == '\0')
                    continue;
                char elf_path[160];
                n = 0;
                const char *src = line;
                while (*src && *src != ' ' && *src != '\t' && n < 127)
                    elf_path[n++] = *src++;
                elf_path[n] = '\0';
                // Issue #77 step 6 (DECIDED): argv is deferred — lines
                // carrying arguments are rejected loudly (skip-and-continue
                // per the per-line failure policy), never silently trimmed.
                while (*src == ' ' || *src == '\t')
                    ++src;
                if (*src != '\0') {
                    kernel::Logger::warn(
                        "init: rc line has arguments (deferred), skipping: %s",
                        elf_path);
                    // Issue #234: init-rc events enter the ring (INIT).
                    kernel::log::dmesg_push_sev(
                        kernel::log::ErrorSubsystem::INIT,
                        kernel::log::kDmesgBase_INIT + 1,
                        kernel::log::LogSeverity::WARN, elf_path, 0);
                    continue;
                }
                char elf_path1[160], elf_path2[160];
                int m = 0;
                // Audit S3 (#77): explicit bound (safe by the n<127
                // upstream invariant today, self-evident with the guard).
                for (int i = 0; elf_path[i] && m < 150; ++i)
                    elf_path1[m++] = elf_path[i];
                elf_path1[m++] = '.';
                elf_path1[m++] = 'e';
                elf_path1[m++] = 'l';
                elf_path1[m++] = 'f';
                elf_path1[m] = '\0';
                m = 0;
                for (int i = 0; elf_path[i] && m < 150; ++i)
                    elf_path2[m++] = elf_path[i];
                elf_path2[m++] = '.';
                elf_path2[m++] = 'c';
                elf_path2[m++] = '.';
                elf_path2[m++] = 'e';
                elf_path2[m++] = 'l';
                elf_path2[m++] = 'f';
                elf_path2[m] = '\0';
                auto f = initrd::find(elf_path);
                if (!f.data)
                    f = initrd::find(elf_path1);
                if (!f.data)
                    f = initrd::find(elf_path2);
                if (!f.data) {
                    kernel::Logger::warn("init: rc file not found: %s",
                                         elf_path);
                    kernel::log::dmesg_push_sev(
                        kernel::log::ErrorSubsystem::INIT,
                        kernel::log::kDmesgBase_INIT + 2,
                        kernel::log::LogSeverity::WARN, elf_path, 0);
                    continue;
                }
                // Converged background load (issue #77 step 1): the shell
                // `runelf` and rc share the ElfLoader + take_completed
                // path; direct elf::load keeps no activation role.
                {
                    auto *hdr =
                        reinterpret_cast<const kernel::elf::ELF64Header *>(
                            f.data);
                    if (!kernel::elf::validate_header(hdr)) {
                        kernel::Logger::warn("init: rc invalid ELF: %s",
                                             elf_path);
                        kernel::log::dmesg_push_sev(
                            kernel::log::ErrorSubsystem::INIT,
                            kernel::log::kDmesgBase_INIT + 3,
                            kernel::log::LogSeverity::ERROR, elf_path, 0);
                        continue;
                    }
                    // Issue #77 step 4 / S3: dynamic/interp images rejected
                    // with a clear boot-log error — never silently loaded
                    // to die at rip 0. Shared validate_header stays
                    // ET_EXEC+ET_DYN-capable for the #95 shared-lib loader.
                    if (hdr->type != kernel::elf::ET_EXEC) {
                        kernel::Logger::warn(
                            "init: rc only ET_EXEC supported: %s", elf_path);
                        kernel::log::dmesg_push_sev(
                            kernel::log::ErrorSubsystem::INIT,
                            kernel::log::kDmesgBase_INIT + 4,
                            kernel::log::LogSeverity::ERROR, elf_path, 0);
                        continue;
                    }
                    // Map the initrd-relative path into the VFS domain
                    // (initrd is mounted at /) for the loader, which
                    // re-resolves there.
                    char vfs_path[160];
                    int v = 0;
                    if (elf_path[0] != '/') {
                        vfs_path[v++] = '/';
                    }
                    for (int i = 0; elf_path[i] != '\0'; ++i) {
                        if (v >= 127)
                            break;
                        vfs_path[v++] = elf_path[i];
                    }
                    vfs_path[v] = '\0';
                    if (elf_path[v - (elf_path[0] != '/' ? 1 : 0)] != '\0') {
                        kernel::Logger::warn("init: rc path too long: %s",
                                             elf_path);
                        kernel::log::dmesg_push_sev(
                            kernel::log::ErrorSubsystem::INIT,
                            kernel::log::kDmesgBase_INIT + 5,
                            kernel::log::LogSeverity::WARN, elf_path, 0);
                        continue;
                    }
                    auto lres = kernel::elf::ElfLoader::request_load(vfs_path);
                    if (lres != kernel::elf::LoadResult::OK) {
                        kernel::Logger::warn(
                            "init: rc load not accepted for %s", elf_path);
                        kernel::log::dmesg_push_sev(
                            kernel::log::ErrorSubsystem::INIT,
                            kernel::log::kDmesgBase_INIT + 6,
                            kernel::log::LogSeverity::ERROR, elf_path, 0);
                        continue;
                    }
                    kernel::elf::ElfLoader::wait_loader_idle();
                    if (kernel::elf::ElfLoader::state() !=
                        kernel::elf::LoadState::DONE) {
                        kernel::Logger::warn("init: rc load failed: %s",
                                             elf_path);
                        kernel::log::dmesg_push_sev(
                            kernel::log::ErrorSubsystem::INIT,
                            kernel::log::kDmesgBase_INIT + 7,
                            kernel::log::LogSeverity::ERROR, elf_path, 0);
                        continue;
                    }
                    kernel::TaskControlBlock *task =
                        kernel::elf::ElfLoader::take_completed();
                    if (!task) {
                        kernel::Logger::warn("init: rc load failed: %s",
                                             elf_path);
                        kernel::log::dmesg_push_sev(
                            kernel::log::ErrorSubsystem::INIT,
                            kernel::log::kDmesgBase_INIT + 7,
                            kernel::log::LogSeverity::ERROR, elf_path, 0);
                        continue;
                    }
                    // Settled parameters BEFORE add_task (never add then
                    // mutate); priority via the scheduler helper (§11.4).
                    // Strictly periodic user task (prio 2 user band,
                    // period/deadline 100); FIXED keeps bitmap RMS dispatch
                    // (AUTO + finite deadline would enter EDF dispatch).
                    kernel::Scheduler::set_priority(*task, 2);
                    task->period_ticks = 100;
                    task->deadline_ticks = arch::Timer::ticks() + 100;
                    if (!kernel::Scheduler::set_sched_policy(
                            *task, kernel::SchedPolicy::FIXED)) {
                        kernel::elf::ElfLoader::destroy_completed_tcb(task);
                        kernel::Logger::warn(
                            "init: rc policy rejected: %s", elf_path);
                        kernel::log::dmesg_push_sev(
                            kernel::log::ErrorSubsystem::INIT,
                            kernel::log::kDmesgBase_INIT + 8,
                            kernel::log::LogSeverity::ERROR, elf_path, 0);
                        continue;
                    }
                    // Admission BEFORE activation (S1): fail closed with a
                    // boot-log code; a denied image is destroyed via the
                    // loader teardown (never cleanup()+delete on a
                    // never-added TCB, never leaked).
                    kernel::errors::SchedulerError admit =
                        kernel::Scheduler::add_task_err(*task);
                    if (admit != kernel::errors::SCHED_ERR_OK) {
                        kernel::elf::ElfLoader::destroy_completed_tcb(task);
                        kernel::Logger::warn(
                            "init: rc admission denied for %s: %s", elf_path,
                            kernel::errors::error_string(admit));
                        kernel::log::dmesg_push_sev(
                            kernel::log::ErrorSubsystem::INIT,
                            kernel::log::kDmesgBase_INIT + 9,
                            kernel::log::LogSeverity::ERROR, elf_path,
                            static_cast<uintptr_t>(admit));
                        continue;
                    }
                    kernel::Logger::info("init: started %s", elf_path);
                    // Issue #234: user program start enters the ring.
                    kernel::log::dmesg_push_sev(
                        kernel::log::ErrorSubsystem::USER,
                        kernel::log::kDmesgBase_USER + 4,
                        kernel::log::LogSeverity::INFO, task->name, task->id);
                }
            }
        }
    }

    // ── Wait for daemon readiness ───────────────────────────────
    struct DaemonWatch {
        const char *name;
        uint64_t expected_pid;
        bool ready;
    } watch[] = {
        {"vfsd", kernel::vfsd::get_vfsd_pid(), false},
        {"iocd", kernel::iocd::get_iocd_pid(), false},
        {"watchdogd", kernel::watchdogd::get_watchdogd_pid(), false},
    };
    size_t watch_count = sizeof(watch) / sizeof(watch[0]);

    uint64_t deadline = arch::Timer::ticks() + 500;
    bool degraded = false;

    kernel::Logger::info(
        "[DIAG] init_task_main: starting daemon wait (g_run_tests=%u)",
        (unsigned)g_run_tests);

    while (!degraded) {
        bool all_ready = true;
        for (size_t wi = 0; wi < watch_count; ++wi) {
            if (!watch[wi].ready) {
                all_ready = false;
                break;
            }
        }
        if (all_ready)
            break;

        if (arch::Timer::ticks() >= deadline) {
            kernel::Logger::warn("init: timeout waiting for daemon(s), "
                                 "starting in degraded mode");
            // Issue #234: degraded boot enters the ring.
            kernel::log::dmesg_push_sev(kernel::log::ErrorSubsystem::INIT,
                                        kernel::log::kDmesgBase_INIT + 10,
                                        kernel::log::LogSeverity::ERROR,
                                        "daemon wait timeout", 0);
            degraded = true;
            break;
        }

        kernel::Message boot_msg{};
        while (kernel::IPC::recv(boot_msg)) {
            if (boot_msg.type == kernel::ipc::MSG_DAEMON_READY) {
                for (size_t wi = 0; wi < watch_count; ++wi) {
                    if (!watch[wi].ready &&
                        boot_msg.sender_id == watch[wi].expected_pid) {
                        watch[wi].ready = true;
                        kernel::Logger::info("init: daemon '%s' ready",
                                             watch[wi].name);
                        break;
                    }
                }
            } else if (boot_msg.type == kernel::ipc::MSG_DAEMON_FAILED) {
                for (size_t wi = 0; wi < watch_count; ++wi) {
                    if (boot_msg.sender_id == watch[wi].expected_pid) {
                        kernel::Logger::warn("init: daemon '%s' "
                                             "failed to init",
                                             watch[wi].name);
                        // Issue #234: failed daemon init enters the ring.
                        kernel::log::dmesg_push_sev(
                            kernel::log::ErrorSubsystem::INIT,
                            kernel::log::kDmesgBase_INIT + 11,
                            kernel::log::LogSeverity::ERROR, watch[wi].name,
                            0);
                        break;
                    }
                }
            }
        }

        // hlt without state change: stay READY so the scheduler can
        // pick us up when higher-priority tasks block or finish.
        // IPC::send only wakes BLOCKED tasks (ipc.cpp:183), so WAITING
        // would deadlock — we'd never be resumed after yielding.
        arch::hlt();
    }
    if (!degraded) {
        // Issue #234: clean daemon rendezvous is a boot milestone.
        kernel::log::dmesg_push_sev(kernel::log::ErrorSubsystem::INIT,
                                    kernel::log::kDmesgBase_INIT + 16,
                                    kernel::log::LogSeverity::INFO,
                                    "daemons ready", 0);
        // Issue #277: watchdog handover — mint one WdogCap per
        // supervised daemon into watchdogd's CSpace and deliver the
        // (pid, handle, period) set. watchdogd arms each target and
        // owns subsequent kicks; the kernel-local on_tick scan stays
        // authoritative throughout (grace + degraded fallback below
        // never disable it).
        {
            const uint64_t supervised[] = {
                kernel::vfsd::get_vfsd_pid(),
                kernel::iocd::get_iocd_pid(),
            };
            constexpr uint64_t kSupervisedPeriod = 500;
            uint64_t handles[2] = {static_cast<uint64_t>(-1),
                                   static_cast<uint64_t>(-1)};
            kernel::watchdogd::grant_supervision(supervised, 2, handles);
            for (size_t si = 0; si < 2; ++si) {
                if (supervised[si] == 0 || handles[si] == static_cast<uint64_t>(-1))
                    continue;
                kernel::Message grant{};
                grant.sender_id = 1;
                grant.type = kernel::watchdogd::WDOG_SUPERVISE;
                // Wire layout (documented both sides): userspace reads
                // {sender, type, arg0, arg1, data0} = {sender, type,
                // priority, data[0], data[1]}.
                grant.priority = supervised[si];
                __builtin_memcpy(grant.data, &handles[si], sizeof(uint64_t));
                __builtin_memcpy(grant.data + 8, &kSupervisedPeriod,
                                 sizeof(uint64_t));
                grant.data_size = 16;
                if (!kernel::IPC::send(kernel::watchdogd::get_watchdogd_pid(),
                                       grant, kernel::IpcFlags::NONE)) {
                    // Best-effort supervise grant (issue #348-A): the
                    // watchdog re-syncs via its supervision scan; boot
                    // never blocks on a full queue here.
                    kernel::Logger::warn(
                        "init: watchdog supervise grant refused");
                }
            }
        }
        // Issue #275: ramdisk storage grant — mint one FrameCap per
        // 2 MiB segment into ramdiskd's CSpace and deliver the 8
        // handles. Skipped degraded (no PID, carve failed, or grant
        // refused); ramdiskd serves RAMDISK_ERR_NOGRANT until granted.
        {
            uint64_t handles[8] = {
                static_cast<uint64_t>(-1), static_cast<uint64_t>(-1),
                static_cast<uint64_t>(-1), static_cast<uint64_t>(-1),
                static_cast<uint64_t>(-1), static_cast<uint64_t>(-1),
                static_cast<uint64_t>(-1), static_cast<uint64_t>(-1)};
            const uint64_t rd_pid = kernel::ramdiskd::get_ramdiskd_pid();
            int64_t gr = kernel::ramdiskd::grant_storage(rd_pid, handles);
            if (gr != kernel::ramdiskd::RAMDISK_OK || rd_pid == 0) {
                kernel::Logger::warn("init: ramdisk grant skipped (%d)",
                                     (int)gr);
                kernel::log::dmesg_push_sev(
                    kernel::log::ErrorSubsystem::DAEMON,
                    kernel::log::kDmesgBase_DAEMON + 10,
                    kernel::log::LogSeverity::WARN, "ramdisk grant", 0);
            } else {
                kernel::Message grant{};
                grant.sender_id = 1;
                grant.type = kernel::ramdiskd::RAMDISK_GRANT;
                __builtin_memcpy(grant.data, handles, sizeof(handles));
                grant.data_size = sizeof(handles);
                if (!kernel::IPC::send(rd_pid, grant, kernel::IpcFlags::NONE)) {
                    // Best-effort grant delivery (issue #348-A): ramdiskd
                    // serves NOGRANT until granted; boot continues.
                    kernel::Logger::warn("init: ramdisk grant send refused");
                }
                // Issue #314: mount the flat file store once the grant is
                // delivered (best-effort; a failed mount degrades to raw
                // block access, boot never blocks on it).
                kernel::vfs::ramdisk_fs_try_mount();
            }
        }
    }

#if CONFIG_DRIVER_PD_NET
    // #476 S3: with the net PD live the kernel never probes/programs
    // virtio-net.  Bind the net-pd shared packet rings in task context
    // (after the daemon set is live) and expose them as the net stack
    // NIC; degraded/absent caps fail closed with no NIC.
    {
        static net::Nic g_net_client_nic{};
        if (kernel::net_client::ensure_bound() &&
            net::net_client_attach(g_net_client_nic)) {
            net::net_init(g_net_client_nic, g_net_client_nic.mac,
                          net::Ipv4Addr{{10, 0, 2, 15}},
                          net::Ipv4Addr{{255, 255, 255, 0}},
                          net::Ipv4Addr{{10, 0, 2, 2}});
            debug_write("[BOOT] Net PD NIC bound, IP=10.0.2.15\n");
        } else {
            debug_write("[BOOT] Net PD NIC unavailable (degraded)\n");
        }
    }
#endif // CONFIG_DRIVER_PD_NET

    // ── Run tests from init-task context (IF=1) ──────────────────
#if defined(CONFIG_DEBUG)
    kernel::Logger::info(
        "[DIAG] init_task_main: reached test runner g_run_tests=%u",
        (unsigned)g_run_tests);
#endif
    if (g_run_tests) {
        // BUGS.md#021 harness exemption requires init (PID 1) at priority 10
        // (its boot/test-runner duty priority) during the suite; the base
        // priority in g_task_defs is 0 (background reaper).
        if (auto *self = kernel::Scheduler::current_task()) {
            kernel::Scheduler::set_priority(*self, 10);
        }
        // Issue #321: the suite snapshot must be IPC-quiescent.  The boot
        // grants (ramdisk storage above; watchdog supervision earlier) are
        // delivered just before the suite starts; if a recipient has not yet
        // consumed its grant, snapshot_create() would capture that message
        // inside the receiver's embedded MessageQueue, and the byte-exact
        // MemPool restore would then REPLAY it on every snapshot_restore
        // (duplicate IPC delivery — a correctness landmine for any
        // non-idempotent receiver).  This is a PREVENTIVE structural guarantee
        // (the current tree already settles by scheduling luck; see #321):
        // wait, bounded, until EVERY baseline task's inbox is empty and our
        // own ack inbox is drained, so the captured baseline is empty by
        // construction.  Debug builds only — release runs the suite without
        // snapshot isolation (use_isolation=false), so it needs no settle.
#if defined(CONFIG_DEBUG)
        if (!degraded) {
            const uint64_t settle_deadline = arch::Timer::ticks() + 500;
            while (arch::Timer::ticks() < settle_deadline) {
                // Drop our own inbox (daemon-ready / grant-ack messages).
                kernel::Message drain{};
                while (kernel::IPC::recv(drain)) {
                }
                // Re-resolve the whole task set each pass (no raw TCB pointer
                // is held across the hlt scheduling point).
                bool quiescent = true;
                for (auto *t = kernel::Scheduler::all_tasks().first_ptr(); t;
                     t = kernel::Scheduler::all_tasks().next_ptr(t)) {
                    if (t->magic != kernel::TaskControlBlock::TCB_MAGIC)
                        continue;
                    if (!t->msg_queue.is_empty()) {
                        quiescent = false;
                        break;
                    }
                }
                if (quiescent)
                    break;
                // Yield so the higher-priority daemons (prio 20 > init 10)
                // can run and consume their grants.
                arch::hlt();
            }
        }
#endif
#ifdef CONFIG_DEBUG
        kernel::Logger::info("[TEST] Registry tests=%u classes=%u",
                             (unsigned)kernel::test::Registry::count(),
                             (unsigned)kernel::test::Registry::class_count());
        kernel::test::set_class_auto_shutdown(true);
#if CONFIG_DRIVER_PD_SERIAL
        // #476 S1: bind the serial-PD channel before the first test
        // snapshot so the lazy BIND_CAP RPC never lands inside a test's
        // ResourceTracker window. Best-effort (dead PD -> raw path).
        (void)kernel::serial_client::ensure_bound();
#endif
#if CONFIG_DRIVER_PD_FB
        // #476 S2: establish the tagged console-PD channel before the
        // first test snapshot (BIND_CAP + CONSOLE_MODE warm bind); the
        // lazy PD map RPCs then never land inside a test window.
        // Best-effort — a dead/absent PD just means the degraded
        // serial-only path stays in use.
        (void)kernel::console_client::ensure_bound();
#endif
#if CONFIG_DRIVER_PD_NET
        // #476 S3: warm-bind the net-PD ring channel before the first
        // test snapshot (idempotent with the attach above; degraded
        // when the row is capless/off-x86).
        (void)kernel::net_client::ensure_bound();
#endif
#if CONFIG_TIMER_SRV
        // Issue #194: rendezvous rtc-pd with timer-srv (epoch feed, PD to
        // PD). Best-effort like the console bind above: a dead or absent
        // rtc-pd leaves the server (and the anchor cell) DEGRADED.
        (void)kernel::driver_pds::pd_bind_rtc();
#endif
        kernel::test::run_registered(0);
#else
        kernel::test::set_class_auto_shutdown(false);
        kernel::test::run_filtered(kernel::test::TF_RELEASE, false);
#endif
    }

    // ── Create shell task ───────────────────────────────────────
    {
        auto *shell = kernel::TaskControlBlock::create(
            service::Shell::shell_task_main, 2, 0);
        // Issue #636: enforced admission — set_shell_task and the INIT+17
        // milestone run only on OK; destroy-on-deny reuses the existing
        // creation-failure branch (shell is period 0, so LUB denial is
        // unreachable — only table-full/duplicate-id can deny).
        const auto adm =
            shell ? kernel::Scheduler::add_task_err(*shell)
                  : kernel::errors::SchedulerError::SCHED_ERR_TABLE_FULL;
        if (shell && adm == kernel::errors::SchedulerError::SCHED_ERR_OK) {
            const char *src = "shell";
            size_t i = 0;
            while (src[i] && i < CONFIG_TASK_NAME_LEN - 1) {
                shell->name[i] = src[i];
                ++i;
            }
            shell->name[i] = '\0';
            kernel::Scheduler::set_shell_task(shell);
            // Issue #244: the scheduler already logs the spawn above —
            // no duplicate line.
            // Issue #234: shell availability is a boot milestone.
            kernel::log::dmesg_push_sev(kernel::log::ErrorSubsystem::INIT,
                                        kernel::log::kDmesgBase_INIT + 17,
                                        kernel::log::LogSeverity::INFO,
                                        "shell started", shell->id);
        } else {
            if (shell) {
                kernel::TaskControlBlock::destroy(shell);
            }
            kernel::Logger::warn("init: failed to create shell task");
            // Issue #234: no shell = degraded system, enters the ring.
            kernel::log::dmesg_push_sev(kernel::log::ErrorSubsystem::INIT,
                                        kernel::log::kDmesgBase_INIT + 12,
                                        kernel::log::LogSeverity::ERROR,
                                        "shell task", 0);
        }
    }

    // ── Register keyboard ISR ───────────────────────────────────
    // Must be done AFTER reboot_from_table() (which killed the boot-time
    // IrqThread task).  Only in interactive mode (no test suite): during the
    // test run keyboard input is unused and a persistent IrqThread task would
    // perturb snapshot-isolation task-count expectations.
    // Issue #340 P1: the threaded handler runs handle_irq() in IrqThread
    // task context, where try_forward_to_iocd may IPC-send to iocd. The
    // non-threaded IDT path below runs in ISR context: handle_irq detects
    // that via isr_nesting and takes the decode-only legacy branch (it
    // must never IPC-send — §11.1). Named function (not a lambda) so the
    // single IPC-capable call site stays grep-visible for audit.
    // Issue #340 P2: route keyboard bytes through iocd in interactive
    // mode only. Test runs keep legacy routing (decode tests inject
    // straight into the hardware ring); the cross_boundary test sets
    // ownership explicitly (snapshot-restored).
    if (!g_run_tests) {
#if !CONFIG_DRIVER_PD_KBD
    kernel::iocd::set_keyboard_owned(true);
#if defined(CONFIG_ARCH_X86_64) && CONFIG_THREADED_IRQS
    kernel::IrqThread::create(33, 50, keyboard_threaded_handler,
                              [](uint8_t vector) {
                                  // x86_64: send APIC EOI + PIC EOI
                                  if (arch::APIC::is_enabled())
                                      arch::APIC::eoi();
                                  arch::ArchInterruptController::eoi(vector);
                              });
#elif defined(CONFIG_ARCH_X86_64)
    arch::IDT::register_handler(arch::InterruptVector::KEYBOARD,
                                [](uint64_t, uint64_t, uint64_t) {
                                    arch::Keyboard::handle_irq();
                                    outb(arch::PIC1_CMD, 0x20);
                                });
#endif
#endif // !CONFIG_DRIVER_PD_KBD (kbd-pd owns IRQ33/port 0x60)
    }

    // ── Reap loop — block until a child exits ───────────────────
    // Boot/test-runner duty is done; the reaper + daemon-restart logger only
    // needs background priority (0) so it never starves the shell (prio 2)
    // or the daemons (prio 20).  The shell's `selftest` command raises it
    // back to 10 for the test run.
    auto *reaper_self = kernel::Scheduler::current_task();
    if (reaper_self) {
        kernel::Scheduler::set_priority(*reaper_self, 0);
        // The reaper is best-effort background work, not a hard real-time
        // periodic task.  g_task_defs gives init a nominal period/WCET
        // (period=100, wcet=1) so it participates in RMS while it is the
        // boot/test-runner harness.  Once dropped to prio 0 it can never
        // meet a 100-tick deadline (the shell/daemons always run first),
        // so scan_deadlines() and the WCET scan would flag it every period
        // with LOG_ONLY spam.  Clear the RT budget so the monitors skip it.
        reaper_self->period_ticks = 0;
        reaper_self->deadline_ticks = 0;
        reaper_self->wcet_ticks = 0;
    }
    // Issue #155: sleep in Notify::wait (BLOCKED) instead of spinning.
    // The loop is level-triggered on all three wake sources — zombie
    // count delta across the drain, IPC queue drain, notify try_wait —
    // plus a queue-empty check, so a wake landing while RUNNING can only
    // delay, never stall.  Wakers: zombie birth (terminate() poke),
    // daemon IPC (generic BLOCKED wake on send), selftest kick.
    // No hlt() while BLOCKED (the scheduler runs idle, which hlts).
    for (;;) {
        auto *self = kernel::Scheduler::current_task();
        if (!self) {
            arch::hlt();
            continue;
        }
        uint64_t zombies_before = kernel::Scheduler::zombie_count();
        kernel::Scheduler::drain_zombie_list();
        // #476 S1: task-context drain of the deferred restart request
        // (timer-ISR tick tail only sets the lock-free flag + Notify).
        kernel::daemon::service_deferred_restart();
        bool worked =
            (kernel::Scheduler::zombie_count() != zombies_before);

        kernel::Message msg{};
        while (kernel::IPC::recv(msg)) {
            worked = true;
            if (msg.type == kernel::ipc::MSG_DAEMON_READY) {
                kernel::Logger::info("init: daemon (PID %u) ready "
                                     "(restart)",
                                     msg.sender_id);
            } else if (msg.type == kernel::ipc::MSG_DAEMON_FAILED) {
                kernel::Logger::warn("init: daemon (PID %u) init "
                                     "failed (restart)",
                                     msg.sender_id);
                // Issue #234: restart-time daemon failure enters the ring.
                kernel::log::dmesg_push_sev(
                    kernel::log::ErrorSubsystem::INIT,
                    kernel::log::kDmesgBase_INIT + 11,
                    kernel::log::LogSeverity::ERROR, "daemon restart",
                    msg.sender_id);
            }
        }

        uint64_t wake_value = 0;
        if (self->notify.try_wait(&wake_value))
            worked = true;
        if (worked || !self->msg_queue.is_empty())
            continue;
        self->notify.wait();
    }
}

static void debug_putchar(char c) {
    // #476 S1: route through the console/test-verdict sink: x86 test-active
    // sync debugcon, serial-pd TX ring when live, raw UART emergency/boot/
    // PD-dead (console_tx.cpp owns the single routing predicate).
    kernel::console_client::debug_putc(c);
}

extern "C" void debug_write(const char *s) {
    while (*s)
        debug_putchar(*s++);
}

extern "C" void debug_write_hex(uint64_t value) {
    char hb[17] = "0000000000000000";
    int pos = 16;
    do {
        hb[--pos] = "0123456789ABCDEF"[value & 0xF];
        value >>= 4;
    } while (value);
    debug_write(hb + pos);
}

extern "C" void debug_write_dec(uint64_t value) {
    char db[21] = "00000000000000000000";
    int pos = 20;
    if (value == 0) {
        debug_write("0");
        return;
    }
    do {
        db[--pos] = "0123456789"[value % 10];
        value /= 10;
    } while (value);
    debug_write(db + pos);
}

extern "C" void debug_task_switch(uint64_t old_id, uint64_t new_id,
                                  uint64_t cr3) {
    debug_write("[SWITCH] old=");
    debug_write_hex(old_id);
    debug_write(" new=");
    debug_write_hex(new_id);
    debug_write(" cr3=");
    debug_write_hex(cr3);
    debug_write("\n");
}

extern char kernel_virt_end[];
extern "C" uint8_t _binary_initrd_cpio_start[];
extern "C" uint8_t _binary_initrd_cpio_end[];

#if defined(CONFIG_ARCH_AARCH64)
extern "C" {
void *g_dtb_ptr = nullptr;
}
#endif

#if defined(CONFIG_ARCH_X86_64)
static void init_pic() {
    outb(arch::PIC1_CMD, 0x11);
    outb(arch::PIC2_CMD, 0x11);
    outb(arch::PIC1_DATA, 0x20);
    outb(arch::PIC2_DATA, 0x28);
    outb(arch::PIC1_DATA, 0x04);
    outb(arch::PIC2_DATA, 0x02);
    outb(arch::PIC1_DATA, 0x01);
    outb(arch::PIC2_DATA, 0x01);
    outb(arch::PIC1_DATA, 0x00);
    outb(arch::PIC2_DATA, 0x00);
}
#endif

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
// Issue #45: per-stage boot WCET marks + raw entry stamp. TU-local
// statics, BOOT_ONLY writes from higherhalf_entry (single BSP,
// pre-scheduler — no locks, no alloc, no reschedule on these paths).
// Raw hardware counters (Timer::raw_counter, no init dependency) because
// Timer::ns()/ns_monotonic() read 0 until calibrate() sets the backing
// frequency — a converted stamp would make the budget gate and all
// pre-calibrate deltas permanently invalid. Conversion happens at use
// (gate/print/delta) when the frequency is known.
namespace {
constexpr size_t kBootStageCount =
    static_cast<size_t>(kernel::BootStage::COUNT);
uint64_t s_boot_marks_[5] = {};
uint64_t s_boot_entry_raw_ = 0;

/// @brief Convert a raw counter delta to ns (issue #16 overflow-split:
/// 64-bit only, no 128-bit libcall). Zero frequency or unordered
/// endpoints fail closed to 0 with valid=false, never a false reading.
uint64_t boot_raw_delta_to_ns(uint64_t start, uint64_t end, bool &valid) {
    valid = false;
    const uint64_t freq = arch::Timer::raw_counter_freq_hz();
    if (freq == 0 || end < start)
        return 0;
    const uint64_t delta = end - start;
    const uint64_t sec = delta / freq;
    const uint64_t rem = delta % freq;
    valid = true;
    return sec * 1000000000ULL + (rem * 1000000000ULL) / freq;
}

void boot_mark(kernel::BootStage s) {
    const size_t i = static_cast<size_t>(s);
    if (i >= kBootStageCount)
        return;
    s_boot_marks_[i] = arch::Timer::raw_counter();
}
} // namespace

namespace kernel {
uint64_t boot_stage_mark(BootStage s) noexcept {
    const size_t i = static_cast<size_t>(s);
    if (i >= kBootStageCount)
        return 0;
    return s_boot_marks_[i];
}

BootDelta boot_stage_delta(BootStage s) noexcept {
    BootDelta d = {0, false};
    const size_t i = static_cast<size_t>(s);
    if (i >= kBootStageCount)
        return d;
    const uint64_t start =
        (i == 0) ? s_boot_entry_raw_ : s_boot_marks_[i - 1];
    d.ns = boot_raw_delta_to_ns(start, s_boot_marks_[i], d.valid);
    return d;
}

/// @brief Raw entry stamp for the boot budget gate (issue #45).
uint64_t boot_entry_raw() noexcept {
    return s_boot_entry_raw_;
}
} // namespace kernel

/// @brief Pre-serial POST checkpoint codes (issue #304, x86_64 only).
///        Emitted via arch::post_code() (0x80 + 0x300 mirror) before
///        Logger::init(): ENTRY proves long mode + GDT + bootloader stack;
///        BOOT_STATE proves writable .bss/global access (the #251 family);
///        KERNEL_STACK proves the RSP move — a capture ending at 0xA3 with
///        no serial output localizes the fault to Logger::init/Serial::init.
enum class BootPost : uint8_t { ENTRY = 0xA1, BOOT_STATE = 0xA2, KERNEL_STACK = 0xA3 };

extern "C" void higherhalf_entry(uint64_t magic, uint64_t mb_info) {
#if defined(CONFIG_ARCH_X86_64)
    arch::post_code(static_cast<uint8_t>(BootPost::ENTRY));
#endif
    kernel::gs::boot_info() = BootInfo();
    [[maybe_unused]] kernel::gs::WriteContext ctx{
        kernel::gs::StatePhase::BOOT, 0};
    // Issue #354 (Q3): true when the DTB came from the bootloader/firmware
    // (aarch64 x0, riscv64 OpenSBI a1). The aarch64 embedded fallback DTB
    // (boot.S, x0 == 0) is device-discovery-only: its memory node is ignored
    // by design (dump-time -m goes stale), RAM sizing stays on the fallback.
    [[maybe_unused]] bool dtb_from_bootloader = false;

#if defined(CONFIG_ARCH_X86_64)
    arch::post_code(static_cast<uint8_t>(BootPost::BOOT_STATE));
    kernel::gs::try_set_multiboot(magic, mb_info, ctx);
    // Issue #251: hidden visibility forces direct (non-GOT) binding.
    // Ubuntu GCC defaults to PIE and resolved this extern's GOT slot to an
    // address past the image end under LTO, loading RSP with wild RAM bytes
    // (pre-serial triple fault). Hidden visibility is the toolchain-layer
    // fix: the access pattern matches every other extern the linker binds.
    extern const uint64_t kernel_stack_top __attribute__((visibility("hidden")));
    // Issue #251: kernel_stack_top is a rodata DESCRIPTOR (stack.asm:
    // `kernel_stack_top: dq kernel_stack + 16384`); only the value-load
    // yields the linked stack top, while `&kernel_stack_top` is the
    // descriptor slot's own address (and diverges from set_tss_rsp0
    // below). The Ubuntu-GCC+LTO GOT misresolution must be fixed at the
    // toolchain/linker layer, not by changing load semantics here.
    asm volatile("mov %0, %%rsp\n" : : "r"(kernel_stack_top));
    kernel::gs::boot_info().multiboot_magic = magic;
    kernel::gs::boot_info().multiboot_info = mb_info;
    arch::post_code(static_cast<uint8_t>(BootPost::KERNEL_STACK));
#elif defined(CONFIG_ARCH_AARCH64)
    g_dtb_ptr = reinterpret_cast<void *>(magic);
    kernel::gs::boot_info().dtb_ptr = magic;
    // The boot.S fallback (x0 == 0) substitutes the embedded DTB's PHYSICAL
    // address, which is nonzero — (magic != 0) alone cannot discriminate and
    // is identically true on this arch. Compare against the embedded blob's
    // phys range (link VA minus the HHDM slide, mirroring boot.S) so the
    // embedded memory node stays device-discovery-only by design. Plain
    // extern (no linkage-spec: nested extern "C" is ill-formed); the
    // declarations inherit C linkage from higherhalf_entry's extern "C",
    // same as the kernel_stack_top precedent above.
    extern const uint8_t _binary_virt_dtb_start[];
    extern const uint8_t _binary_virt_dtb_end[];
    {
        const uint64_t emb_start =
            reinterpret_cast<uint64_t>(&_binary_virt_dtb_start) -
            arch::HHDM_OFFSET;
        const uint64_t emb_end =
            reinterpret_cast<uint64_t>(&_binary_virt_dtb_end) -
            arch::HHDM_OFFSET;
        dtb_from_bootloader =
            (magic != 0) && (magic < emb_start || magic >= emb_end);
    }
    (void)mb_info;
    arch::fp_enable();
#elif defined(CONFIG_ARCH_RISCV64)
    kernel::gs::boot_info().hart_id = static_cast<int>(magic);
    kernel::gs::boot_info().dtb_ptr = mb_info;
    dtb_from_bootloader = (mb_info != 0);
    arch::fp_enable();

#endif


    kernel::Logger::init();
    kernel::test::set_kernel_entry_ns();
    // Issue #45: raw entry stamp for the boot budget gate — the ns stamp
    // above reads 0 until Timer::init() calibrates (all archs), so the
    // gate needs an init-independent counter (rdtsc/cntpct/rdtime).
    s_boot_entry_raw_ = arch::Timer::raw_counter();
    kernel::test::Registry::init();
    debug_write("[BOOT] ");
    debug_write(kernel::Version::string());

#ifdef CONFIG_DEBUG
    debug_write(" [DEBUG]");
#else
    debug_write(" [RELEASE]");

#endif

    debug_write("\n");

    debug_write("[BOOT] Arch init...\n");
    arch::GDT::init();
    arch::GDT::load();
#if defined(CONFIG_ARCH_X86_64)
    // Issue #25 (Phase A): point GS_BASE at per_cpu[0] before any ISR can
    // run.  LAPIC ID is filled in once the APIC is up (see below); the
    // isr_stubs.asm gs:0x20/0x28 slots are valid immediately (zeroed).
    arch::percpu_init_bsp(0);
#endif
#if defined(CONFIG_ARCH_AARCH64)
    // Issue #351 slice-2: point TPIDR_EL1 at per_cpu[0] before any ISR
    // can run.  Slice-0 guarantees Aff0 == 0 here (secondaries halt in
    // boot.S); the slots are valid immediately (zeroed).
    arch::percpu_init_bsp(arch::read_mpidr_el1());
#endif
#if defined(CONFIG_ARCH_RISCV64)
    // Issue #351 slice-3: point tp at per_cpu[0] before any trap can run.
    // Harts >0 are firmware-held until HSM bring-up (S2's aa64 slice-0
    // equivalent is the boot.S hart!=0 halt); the slots are valid
    // immediately (zeroed).  The boot hart id comes from OpenSBI in a0.
    arch::percpu_init_bsp(
        static_cast<uint64_t>(kernel::gs::boot_info().hart_id));
#endif
    // Issue #589 (owner option (a)): normalize the ISR-nesting baseline at
    // kernel handover — the last single-threaded, SIE==0,
    // zero-outstanding-frame point (INV-NEST-1); after this the scheduler
    // and traps own the counter. A nonzero observed value is EVIDENCE
    // (firmware/boot-path carry), not an error: it is preserved in the
    // baseline global before being cleared.
    {
        const uint64_t nesting_baseline =
            arch::normalize_isr_nesting_baseline();
        (void)kernel::gs::try_set_isr_nesting_boot_baseline(nesting_baseline,
                                                            ctx);
        debug_write("[BOOT] isr_nesting baseline=");
        debug_write_hex(nesting_baseline);
        debug_write("\n");
    }
#if defined(CONFIG_ARCH_X86_64)
    // Issue #251: same hidden-visibility binding as the RSP switch above —
    // RSP and TSS.RSP0 must resolve to the identical descriptor value.
    extern const uint64_t kernel_stack_top __attribute__((visibility("hidden")));
    arch::GDT::set_tss_rsp0(kernel_stack_top);

    // Enable x87 FPU: clear CR0.EM (bit 2), set CR0.NE (bit 5), set CR0.MP (bit
    // 1)
    uint64_t cr0 = arch::read_cr0();
    cr0 &= ~(1ULL << 2);
    cr0 |= (1ULL << 1);
    cr0 |= (1ULL << 5);
    arch::write_cr0(cr0);

    // Enable FXSAVE/FXRSTOR and SSE: set CR4.OSFXSR (bit 9) and CR4.OSXMMEXCPT
    // (bit 10)
    uint64_t cr4 = arch::read_cr4();
    cr4 |= (1ULL << 9);
    cr4 |= (1ULL << 10);

    // v0.4.0 MP-4: SMEP (CR4 bit 20) + SMAP (CR4 bit 21) — supervisor-mode
    // execution/prevention.  When supported, ring-3 code can no longer execute
    // kernel text/data VAs (SMEP) and the kernel must stac/clac around any
    // user-memory access (SMAP; every such site is wrapped in checked_ptr /
    // the syscall handlers).
#if CONFIG_SMEP || CONFIG_SMAP
    {
        uint32_t max_leaf = 0, ebx = 0, ecx = 0, edx = 0;
        asm volatile("cpuid"
                     : "=a"(max_leaf), "=b"(ebx), "=c"(ecx), "=d"(edx)
                     : "a"(7), "c"(0));
        (void)max_leaf;
        (void)ecx;
        (void)edx;
        // Issue #606: single writer of the stac/clac emission latch.  Placed
        // outside the nested CONFIG_SMAP arm so an SMEP-only build still
        // latches the CPU fact (fail-closed `false` otherwise).  BSP-only,
        // before Scheduler::init / SMP bring-up / daemon spawn — no user
        // copy can run before this store.
        arch::g_smap_supported = (ebx & arch::CPUID_EBX7_SMAP) != 0;
#if CONFIG_SMEP
        if ((ebx & arch::CPUID_EBX7_SMEP) != 0) {
            cr4 |= arch::CR4_SMEP; // CR4.SMEP
        } else {
            debug_write("[BOOT] SMEP not supported by CPU — leaving off\n");
        }
#endif
#if CONFIG_SMAP
        if ((ebx & arch::CPUID_EBX7_SMAP) != 0) {
            cr4 |= arch::CR4_SMAP; // CR4.SMAP
            debug_write("[BOOT] SMAP enabled (stac/clac active)\n");
        } else {
            debug_write("[BOOT] SMAP not supported by CPU — leaving off "
                        "(stac/clac emission gated, #606)\n");
        }
#endif
    }
#endif
#if defined(CONFIG_ARCH_X86_64) && CONFIG_PCID
    // Issue #156: PCID (CR4 bit 17) — process-context identifiers so CR3
    // switches retain TLB entries.  BSP-only probe here; APs mirror it in
    // ap_main (smp.cpp).  Unsupported CPUs keep today's raw-phys publish
    // path (pcid_alloc returns 0 → untagged).
    if (arch::has_pcid()) {
        cr4 |= arch::CR4_PCIDE;
        arch::pcid_init();
        debug_write("[BOOT] PCID enabled\n");
    } else {
        debug_write("[BOOT] PCID not supported by CPU — leaving off\n");
    }
#endif
#if defined(CONFIG_ARCH_X86_64)
    // Issue #338: FSGSBASE (CR4 bit 16) — userspace RDFSBASE so Ring-3
    // libc reads its thread-local block (errno) without a syscall.
    // BSP-only probe here; APs mirror it in ap_main (smp.cpp).  Same
    // CPU floor as the SMEP-era features above; without it the libc
    // errno path faults (#UD), so an unsupported CPU cannot run
    // userspace (loud by design — like SMAP-off above, but fatal).
    if (arch::has_fsgsbase()) {
        cr4 |= arch::CR4_FSGSBASE;
        debug_write("[BOOT] FSGSBASE enabled\n");
    } else {
        debug_write("[BOOT] FSGSBASE not supported by CPU — no userspace\n");
    }
#endif
    arch::write_cr4(cr4);

#endif

    arch::IDT::init();
    arch::IDT::load();

#if defined(CONFIG_ARCH_AARCH64) && CONFIG_PAN
    // v0.4.2 MP-4.4: PAN (privileged access never) — SCTLR_EL1.PAN.
    // When FEAT_PAN is present, stac/clac become real PSTATE.PAN toggles
    // (mirror of x86_64 SMAP); every kernel->user deref stays wrapped.
    if (arch::pan_init()) {
        debug_write("[BOOT] PAN enabled (SCTLR_EL1.PAN)\n");
    } else {
        debug_write("[BOOT] PAN not supported by CPU — leaving off\n");
    }
#endif

#if defined(CONFIG_ARCH_AARCH64) || defined(CONFIG_ARCH_RISCV64)
    arch::ArchInterruptController::init();

#endif


#if defined(CONFIG_ARCH_X86_64)
    {
        uint64_t tag_addr = mb2_find_tag(6);
        if (tag_addr) {
            // Issue #305: fail-closed tag6 validation. The tag's own size
            // is untrusted (entry_size 0 = div-by-zero, size below the
            // header = underflow, entries overrunning into adjacent tags),
            // and each region is untrusted (base+length wraparound would
            // corrupt the max-end PMM sizing below). Rejects skip without
            // adding — never truncate, never clamp a region to fit.
            auto *info = reinterpret_cast<Multiboot2Info *>(
                kernel::gs::get_multiboot_info_ptr());
            uint64_t info_end =
                kernel::gs::get_multiboot_info_ptr() + info->total_size;
            uint64_t avail =
                (info_end > tag_addr) ? (info_end - tag_addr) : 0;
            // NOLINTNEXTLINE(performance-no-int-to-ptr)
            auto *mem_tag = reinterpret_cast<MemoryMapTag *>(tag_addr);
            uint64_t entries = mb2_mmap_validated_count(mem_tag, avail);
            if (entries == 0) {
                debug_write("[BOOT] tag6 has no usable entries "
                            "(malformed or empty)\n");
            }
            for (uint64_t i = 0; i < entries; ++i) {
                auto &entry = mem_tag->entries[i];
                if (entry.length == 0) {
                    debug_write("[BOOT] tag6 entry skipped (zero length)\n");
                    continue;
                }
                if (entry.base_addr + entry.length < entry.base_addr) {
                    debug_write("[BOOT] tag6 entry skipped (overflow)\n");
                    continue;
                }
                kernel::gs::boot_info().add_region(entry.base_addr, entry.length,
                                        entry.type);
            }
        }
    }
#endif

#if defined(CONFIG_ARCH_AARCH64) || defined(CONFIG_ARCH_RISCV64)
    {
        uint64_t dtb_phys = kernel::gs::boot_info().dtb_ptr;
#if defined(CONFIG_ARCH_RISCV64)
        // Issue #29: OpenSBI passes the DTB physical address (a1); the
        // 2 MB boot identity window covers only 0x80200000-0x80400000, so
        // the DTB (typically ~0x8FE00000) faults on raw deref (load page
        // fault, scause=0xD — #209 class).  Alias through the HHDM, which
        // maps all 256 MB RAM (boot.S).  aarch64 keeps its working path.
        // Guard the zero case: the `if (dtb && ...)` below must still skip
        // when no DTB was passed (audit #29: unguarded alias defeats it).
        if (dtb_phys != 0)
            dtb_phys += arch::HHDM_OFFSET;
#endif
        void *dtb = reinterpret_cast<void *>(dtb_phys);
        if (dtb && fdt_check_header(dtb) == 0) {
            // Issue #354 (Q3): the memory node is honored only for a
            // bootloader/firmware DTB. The embedded fallback's memory node
            // reflects the dump-time -m and must never size RAM.
            int offset = fdt_node_offset_by_prop_value(dtb, -1, "device_type",
                                                       "memory", 7);
            if (offset < 0) {
                offset = fdt_subnode_offset_namelen(dtb, 0, "memory", 6);
            }
            if (offset >= 0 && dtb_from_bootloader) {
                int len{};
                const uint32_t *reg = static_cast<const uint32_t *>(
                    fdt_getprop_namelen(dtb, offset, "reg", &len));
                if (reg && len >= 16) {
                    uint64_t base =
                        (static_cast<uint64_t>(fdt32_to_cpu(reg[0])) << 32) |
                        fdt32_to_cpu(reg[1]);
                    uint64_t size =
                        (static_cast<uint64_t>(fdt32_to_cpu(reg[2])) << 32) |
                        fdt32_to_cpu(reg[3]);
                    kernel::gs::boot_info().add_region(base, size, 1);
                }
            }
            int chosen = fdt_subnode_offset_namelen(dtb, 0, "chosen", 6);
            if (chosen >= 0) {
                int len{};
                const char *bootargs = static_cast<const char *>(
                    fdt_getprop_namelen(dtb, chosen, "bootargs", &len));
                if (bootargs && len > 0 && len < 256) {
                    strlcpy(kernel::gs::boot_info().cmdline, bootargs, 256);
                }
            }
        }
    }
#endif

    uint64_t kend =
        reinterpret_cast<uint64_t>(kernel_virt_end) - arch::HHDM_OFFSET;
    uint64_t mem_size = 0;
    // Allocatable-window base: min usable RAM base from the firmware map.
    // arch::RAM_BASE_FALLBACK is 0 on x86_64 (window byte-identical to the
    // pre-window-base behavior) and the QEMU virt RAM base for
    // aarch64/riscv64.
    uint64_t ram_base = arch::RAM_BASE_FALLBACK;
    if (kernel::gs::boot_info().num_mem_regions > 0) {
        for (int i = 0; i < kernel::gs::boot_info().num_mem_regions; ++i) {
            const auto &region = kernel::gs::boot_info().mem_regions[i];
            uint64_t region_end = region.base + region.size;
            if (region_end > mem_size)
                mem_size = region_end;
            if (region.type == 1 && region.base < ram_base)
                ram_base = region.base;
        }
    } else {
#if defined(CONFIG_ARCH_X86_64)
        mem_size = 64_MiB;
#elif defined(CONFIG_ARCH_AARCH64)
        mem_size = arch::RAM_BASE_FALLBACK + 256_MiB;
        // Record the fallback RAM span so boot_info() carries a usable
        // memory configuration even when no DTB/firmware map is provided.
        kernel::gs::boot_info().add_region(
            arch::RAM_BASE_FALLBACK,
            mem_size - arch::RAM_BASE_FALLBACK, 1);
#elif defined(CONFIG_ARCH_RISCV64)
        mem_size = arch::RAM_BASE_FALLBACK + 128_MiB;
        kernel::gs::boot_info().add_region(
            arch::RAM_BASE_FALLBACK,
            mem_size - arch::RAM_BASE_FALLBACK, 1);

#endif

    }
#if defined(CONFIG_ARCH_AARCH64) || defined(CONFIG_ARCH_RISCV64)
    // Issue #354 Slice A: resolve + validate the ECAM base once at boot.
    // (Planner step A6 named early_init, but early_irq_init runs only on
    // test paths — production boot reaches here, with DTB + HHDM live.)
    // Placed AFTER the fallback region is recorded: dtb_from_boot_info
    // requires the blob inside a usable region, and with the embedded DTB
    // the memory-node block is skipped by design, so no region exists yet
    // at the DTB-parse site.
    arch::pci_ecam_discover();
#endif
    kernel::PMM::init(mem_size, arch::PAGE_SIZE_2M, kend, ram_base);
#if defined(CONFIG_ARCH_RISCV64)
    // Issue #29: pin the 64KB boot stack (linker .boot_stack_rv at
    // 0x82000000 — moved up from 0x80E00000 after image growth tripped
    // the stack_base-2MB bound) before any allocation can take it — the
    // BSP stays parked on it until the scheduler starts (same discipline
    // as the Multiboot2 info reservation below).
    kernel::PMM::reserve_range(0x82000000ULL, 0x82100000ULL);
#endif
    // Issue #20/#649: size the global memory budget from the drainable
    // PMM window capacity, not the mem_size span. The span exceeds the
    // 128 MiB HHDM window under the harness (~2x on x86_64); off-x86 it
    // also counts the hole below the RAM base plus the non-HHDM tail
    // (~10-18x). Valid only after PMM::init froze the window geometry
    // above (capacity 0 before init denies every admission: fail-closed).
    // Residual in-window overcount (kernel image, bitmaps, page tables)
    // is harmless: PMM alloc stays the hard gate with budget rollback.
#if CONFIG_MEMORY_BUDGET
    kernel::Scheduler::init_memory_budget(
        kernel::PMM::window_capacity_pages());
#endif
    kernel::VMM::init();

    // Reserve the Multiboot2 info structure GRUB placed above the kernel
    // image (issue #10: a larger kernel shifts GRUB's info placement into the
    // PMM free range; an early allocation would overwrite total_size/framebuffer
    // tag before Framebuffer::init reads them).  GRUB's info is boot-time data
    // that must never be handed to an allocator.
    if (kernel::gs::get_multiboot_magic() == 0x36D76289) {
        uint64_t info_ptr = kernel::gs::get_multiboot_info_ptr();
        if (info_ptr != 0) {
            auto *info = reinterpret_cast<Multiboot2Info *>(info_ptr);
            kernel::PMM::reserve_range(info_ptr, info_ptr + info->total_size);
        }
    }

    // Issue #25 (Phase B3): claim the AP trampoline block BEFORE any PMM
    // allocation (VMM page tables take low pages first-come).  bring_up()
    // copies the blob + wakes APs much later; without this the block is
    // already owned and the AP would execute garbage (triple-fault reset).
#if defined(CONFIG_ARCH_X86_64)
    kernel::smp::reserve_block_early();
#endif

    // v0.4.0 MP-1.5: the per-kernel-task private-data window must not overlap
    // anything the boot kernel PML4 maps — a task that maps a page there gets
    // TRUE cross-task isolation, not an aliased kernel mapping.
    {
        constexpr uint64_t priv_base = CONFIG_KERNEL_PRIV_DATA_BASE;
#if defined(CONFIG_ARCH_RISCV64)
        // Sv39 root index (issue #540): the x86 >>39 index names slot 511
        // for the canonical base, not the window's slot. Sv39's root index
        // is bits [38:30]; the canonical base keeps slot 320 on all archs.
        size_t pml4_idx = (priv_base >> 30) & 0x1FF;
#else
        size_t pml4_idx = (priv_base >> 39) & 0x1FF;
#endif
        auto *kpml4 = reinterpret_cast<const uint64_t *>(
            arch::HHDM_OFFSET + (kernel::VMM::get_kernel_pml4() & ~0xFFFULL));
        if (kpml4[pml4_idx] & 1ULL)
            panic("CONFIG_KERNEL_PRIV_DATA_BASE overlaps kernel PML4 entry");
    }

    // Map APIC MMIO pages and initialise the local/I/O APIC (x86_64 only;
    // AArch64/RISC-V use their interrupt controllers, initialised elsewhere).
#if defined(CONFIG_ARCH_X86_64)
    if (arch::APIC::is_apic_supported()) {
        // Issue #366 Q1a: fail open when the MMIO window cannot map
        // (map_mmio reports table-OOM instead of silently dropping) —
        // the legacy PIC path stays live, mirroring early_init.
        if (arch::APIC::map_mmio()) {
            arch::APIC::init();
            // Issue #25 (Phase A): record the BSP LAPIC ID in its PerCpu page.
            arch::per_cpu[0].lapic_id = arch::APIC::lapic_id();
        }
    }
    // Issue #25 (Phase B1): scan the MADT for enabled local APICs (log
    // only — AP bring-up lands in Phase B3; single-CPU runs list 1 CPU).
    {
        kernel::acpi::MadtInfo madt = kernel::acpi::scan_madt();
        debug_write("[BOOT] MADT: found=");
        debug_write(madt.found ? "yes" : "no");
        debug_write(" malformed=");
        debug_write(madt.malformed ? "yes" : "no");
        debug_write(" ncpus=");
        debug_write_hex(madt.ncpus);
        debug_write("\n");
    }
    // Issue #25 C1: cross-CPU scheduler wake vector (shared IDT serves
    // both CPUs; the handler drains the calling CPU's mailbox).
    arch::IDT::register_handler_raw(
        arch::APIC::SCHED_VECTOR, [](uint64_t, uint64_t, uint64_t) {
            kernel::Scheduler::sched_ipi_handler();
            arch::APIC::eoi();
        });
    // Issue #389: cross-CPU TLB-shootdown batch vector (shared IDT
    // serves BSP and APs — one registration covers every CPU).  The
    // apply side is lock-free (per-entry INVPCID/purge, no allocation),
    // so the hook's remote drain can never deadlock on a held lock.
    arch::IDT::register_handler_raw(
        arch::APIC::SHOOTDOWN_BATCH_VECTOR,
        [](uint64_t, uint64_t, uint64_t) {
            arch::ShootdownBatch::handle_cpu(arch::cpu_index());
            arch::APIC::eoi();
        });
#endif // CONFIG_ARCH_X86_64
#if defined(CONFIG_ARCH_AARCH64)
    // Issue #351 slice-2: cross-CPU scheduler wake SGI (the shared vector
    // table serves both CPUs; the handler drains the calling CPU's
    // mailbox).  No EOI in-handler — handle_gic_irq closes the SGI at
    // its tail (an early eoi() would trip the ownership guard).
    arch::IDT::register_handler_raw(
        arch::SMP_SCHED_SGI, [](uint64_t, uint64_t, uint64_t) {
            kernel::Scheduler::sched_ipi_handler();
        });
    // Issue #389: cross-CPU TLB-shootdown SGI (purge-on-receipt — the
    // SGI carries no payload, so the target self-purges via the
    // existing `tlb_flush_all` primitive; IS form explicitly not
    // required).  The shared vector table serves BSP and APs.  No EOI
    // in-handler — handle_gic_irq closes the SGI at its tail (an early
    // eoi() would trip the ownership guard as unmatched).
    arch::IDT::register_handler_raw(
        arch::SMP_SHOOTDOWN_SGI, [](uint64_t, uint64_t, uint64_t) {
            arch::ArchPageTable::tlb_flush_all();
            kernel::smp::note_shootdown_applied();
        });
#endif
    boot_mark(kernel::BootStage::ARCH_INIT);
    if (kernel::gs::boot_info().cmdline[0]) {
        kernel::BootParams::parse_cstr(kernel::gs::boot_info().cmdline);
    }
#if defined(CONFIG_ARCH_X86_64)
    kernel::BootParams::parse_multiboot_cmdline();

#endif

    {
        auto &bp = kernel::BootParams::instance();
        debug_write("[BOOT] timer_hz=");
        debug_write_hex(bp.timer_hz);
        debug_write(" preempt=");
        debug_write(bp.preempt_enabled ? "yes" : "no");
        debug_write(" max_tasks=");
        debug_write_hex(bp.max_tasks);
        debug_write("\n");
    }
    debug_write("[BOOT] Memory init done\n");

    debug_write("[BOOT] BEFORE STVEC\n");
    debug_write("[BOOT] AFTER STVEC\n");

    debug_write("[BOOT] Kernel init...\n");
    kernel::MemPool::init();
    initrd::init(_binary_initrd_cpio_start, _binary_initrd_cpio_end);
    kernel::vfs::init();
    kernel::vfs::mount(kernel::vfs::initrd_fs, "/");
    kernel::IPC::init();
    kernel::Syscall::init();
    // PfA-A: scheduler boot configuration flows down from kernel_init instead
    // of being hardcoded defaults reachable as globals.
    kernel::sched_context_init();
    kernel::Scheduler::init(kernel::SchedulerConfig{});
#if CONFIG_ADMISSION_SELFTEST
    // Issue #24: boot-time admission self-test — read-only probes of the
    // frozen gate math (no alloc, no table mutation, single BSP).  Logs
    // one line on success; errors are fail-closed diagnostics, boot
    // continues (a diagnostic must never wedge the boot it guards).
    if (!kernel::admission_boot_selftest()) {
        debug_write("[BOOT] admission self-test FAILED (see log above)\n");
    }
#endif

    // Init task (PID 1) — mounts fstab, runs /etc/rc, then blocks as reaper.
    // Priority 0 as background reaper; init_task_main raises itself to 10
    // (harness priority) when g_run_tests is active, and drops back to 0 in
    // the reap loop.  Spawned below by reboot_from_table() from g_task_defs.
#ifndef __clang__
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wanalyzer-null-argument"
#endif
    kernel::PMM::set_oom_handler([]() -> bool {
        kernel::TaskControlBlock *victim = nullptr;
        uint64_t victim_priority = ~0ULL;
        for (uint64_t i = 0; i < kernel::Scheduler::task_count(); ++i) {
            auto *t = kernel::Scheduler::task_at(i);
            if (!t || t == kernel::Scheduler::task_at(0))
                continue;
            if (t->state != kernel::TaskState::READY &&
                t->state != kernel::TaskState::RUNNING)
                continue;
            if (!t->is_user_)
                continue;
            if (t->priority < victim_priority) {
                victim = t;
                victim_priority = t->priority;
            }
        }
        if (!victim)
            return false;
        debug_write("[OOM] Killing task ");
        debug_write_hex(victim->id);
        debug_write(" priority=");
        debug_write_hex(victim->priority);
        debug_write("\n");
        // Issue #197: an AP-live victim cannot be freed — refuse and
        // retry on the next OOM tick instead of draining a live task.
        const kernel::errors::SchedulerError oom_err =
            kernel::Scheduler::terminate_err(*victim,
                static_cast<uint64_t>(-static_cast<int64_t>(9)),
                kernel::ipc::DeathCause::Kill);
        if (oom_err != kernel::errors::SCHED_ERR_OK) {
            return false;
        }
        kernel::Scheduler::drain_zombie_list();
        return true;
    });
#ifndef __clang__
#pragma GCC diagnostic pop
#endif
    kernel::DriverRegistry::init();
    debug_write("[BOOT] Kernel init done\n");
    // M4 (#563): the PMM freeze moved to the end of composition
    // (taskdefs reboot_from_table) — freezing here would assert under
    // CONFIG_STATIC_POOLS_ONLY while probes and task spawn still allocate.
    boot_mark(kernel::BootStage::MEMORY_INIT);

    // Issue #476 S2: console init captures display topology (discovery
    // only) and, with CONFIG_DRIVER_PD_FB=0, keeps the legacy in-kernel
    // Framebuffer/Terminal path unchanged.  Under PD ownership the
    // single console PD (userspace/console.c on PdRole::FB) owns all
    // device programming and render.
    kernel::console_client::init();

#if defined(CONFIG_ARCH_X86_64)
    init_pic();
#if !CONFIG_DRIVER_PD_KBD
    // Issue #48: with the kbd PD live, the PD owns the PS/2 port + IRQ.
    arch::Keyboard::init();
#endif
#endif

    kernel::vfs::devfs_init();
    kernel::vfs::mount(kernel::vfs::dev_fs, "/dev");
    kernel::vfs::mount(kernel::vfs::proc_fs, "/proc");
    kernel::vfs::mount(kernel::vfs::tmpfs_fs, "/tmp");

    // Issue #275: carve the 16 MiB ramdisk backing store here — after
    // PMM/VMM init and the boot reservations above, before driver probes
    // and DMA pools fragment the contiguous windows. Fail-closed
    // degraded (boot continues; the grant below is skipped).
    kernel::ramdiskd::boot_allocate();

    // Probe AHCI controller first, fall back to legacy ATA PIO.
    // Issue #48: with the block PD live, the PD owns AHCI/ATA probing.
    // Issue #47: same for the block-srv PD (mutually exclusive).
#if defined(CONFIG_ARCH_X86_64)
#if !CONFIG_DRIVER_PD_BLOCK && !CONFIG_BLOCK_SRV
    {
        auto *ahci = kernel::block::AhciDriver::probe();
        if (ahci) {
            debug_write("[BOOT] AHCI drive found\n");
            auto *part_mem = kernel::MemPool::alloc(sizeof(kernel::fat32::Fat32Partition));
            if (!part_mem) {
                debug_write("[BOOT] FAT32 OOM\n");
            } else {
                auto *part = new (part_mem) kernel::fat32::Fat32Partition(*ahci);
                if (part->mount()) {
                    debug_write("[BOOT] FAT32 partition mounted via AHCI\n");
                    kernel::gs::try_set_fat32_partition(part);
                    if (kernel::vfs::mount_fat32("/mnt") == 0) {
                        debug_write("[BOOT] FAT32 filesystem mounted at /mnt\n");
                    } else {
                        debug_write("[BOOT] mount_fat32 failed\n");
                    }
                } else {
                    debug_write("[BOOT] FAT32 partition mount failed\n");
                    part->~Fat32Partition();
                    kernel::MemPool::free(part);
                }
            }
        } else {
            debug_write("[BOOT] No AHCI drive found, trying legacy ATA PIO\n");
            auto *ata = kernel::block::AtaPioDriver::probe_first_drive();
            if (ata) {
                debug_write("[BOOT] ATA drive found\n");
                auto *part_mem = kernel::MemPool::alloc(sizeof(kernel::fat32::Fat32Partition));
                if (!part_mem) {
                    debug_write("[BOOT] FAT32 OOM\n");
                } else {
                    auto *part = new (part_mem) kernel::fat32::Fat32Partition(*ata);
                    if (part->mount()) {
                        debug_write("[BOOT] FAT32 partition mounted via PIO\n");
                        kernel::gs::try_set_fat32_partition(part);
                        if (kernel::vfs::mount_fat32("/mnt") == 0) {
                            debug_write("[BOOT] FAT32 filesystem mounted at /mnt\n");
                        } else {
                            debug_write("[BOOT] mount_fat32 failed\n");
                        }
                    } else {
                        debug_write("[BOOT] FAT32 partition mount failed\n");
                        part->~Fat32Partition();
                        kernel::MemPool::free(part);
                    }
                }
            } else {
                debug_write("[BOOT] No ATA drive found\n");
            }
        }
    }
#endif // !CONFIG_DRIVER_PD_BLOCK && !CONFIG_BLOCK_SRV (AHCI/ATA owned by the block PD)
#endif // CONFIG_ARCH_X86_64

    // Probe virtio-blk device (arch-independent, uses unified PCI HAL).
    // Issue #48: with the block PD live, the PD owns block probing.
    // Issue #47: same for the block-srv PD (mutually exclusive).
#if !CONFIG_DRIVER_PD_BLOCK && !CONFIG_BLOCK_SRV
    {
        auto *vblk = kernel::block::VirtioBlkDriver::probe();
        if (vblk) {
            debug_write("[BOOT] Virtio-blk drive found\n");
            auto *part_mem = kernel::MemPool::alloc(sizeof(kernel::fat32::Fat32Partition));
            if (!part_mem) {
                debug_write("[BOOT] FAT32 OOM\n");
            } else {
                auto *part = new (part_mem) kernel::fat32::Fat32Partition(*vblk);
                if (part->mount()) {
                    debug_write("[BOOT] FAT32 partition mounted via virtio-blk\n");
                    if (!kernel::gs::get_fat32_partition()) {
                        kernel::gs::try_set_fat32_partition(part);
                        if (kernel::vfs::mount_fat32("/mnt") == 0) {
                            debug_write(
                                "[BOOT] FAT32 filesystem mounted at /mnt\n");
                        } else {
                            debug_write("[BOOT] mount_fat32 failed\n");
                        }
                    }
                } else {
                    debug_write("[BOOT] FAT32 partition mount failed\n");
                    part->~Fat32Partition();
                    kernel::MemPool::free(part);
                }
            }
        } else {
            debug_write("[BOOT] No virtio-blk device found\n");
        }
    }
#endif // !CONFIG_DRIVER_PD_BLOCK && !CONFIG_BLOCK_SRV (virtio-blk owned by the block PD)

    // Probe virtio-net NIC and initialize network stack.
    // Issue #350: ungated — the MMIO finder serves aarch64/riscv64
    // (QEMU virtio-net-device); the PCI finder serves x86_64.
    // Issue #48: with the net PD live, the PD owns the NIC.
#if !CONFIG_DRIVER_PD_NET
    {
        static net::Nic g_boot_nic{};
        if (kernel::net::virtio_net_probe(g_boot_nic)) {
            net::net_init(g_boot_nic, g_boot_nic.mac,
                          net::Ipv4Addr{{10, 0, 2, 15}},
                          net::Ipv4Addr{{255, 255, 255, 0}},
                          net::Ipv4Addr{{10, 0, 2, 2}});
            debug_write("[BOOT] Virtio-net NIC probed, IP=10.0.2.15\n");
        } else {
            debug_write("[BOOT] No virtio-net NIC found\n");
        }
    }
#endif // !CONFIG_DRIVER_PD_NET (NIC owned by the net PD)
    boot_mark(kernel::BootStage::DRIVER_PROBE);

    // Initialize sampling profiler (must be before Timer::init() so record_sample is safe)
    kernel::profiling::Sampler::init();
    kernel::profiling::Sampler::set_sample_rate(10); // Sample every 10 ticks
    kernel::profiling::Sampler::set_enabled(true);

    arch::Timer::init(kernel::BootParams::instance().timer_hz);

    // Issue #352: activate context-ID tagging on aarch64/riscv64
    // (allocator flag only — task create/teardown and switch publish
    // pick up IDs from here on).  x86_64 activates via pcid_init()
    // above; early_irq_init() repeats it idempotently for test paths.
#if defined(CONFIG_ARCH_AARCH64) || defined(CONFIG_ARCH_RISCV64)
    arch::asid_init();
#endif
    // Issue #353: enable FP/SIMD early so user tasks can execute FP
    // from first dispatch (aarch64 NEON / riscv64 F/D; loud degraded
    // log when absent).  x86 keeps lazy #NM (no eager enable).
#if defined(CONFIG_ARCH_AARCH64) || defined(CONFIG_ARCH_RISCV64)
    arch::fpu_init();
#endif

    // Issue #25 (Phase B3): wake + park APs.  Single-CPU runs are a silent
    // no-op (MADT ncpus <= 1 or unusable trampoline block).
#if defined(CONFIG_ARCH_X86_64)
    kernel::smp::bring_up();
#endif
#if defined(CONFIG_ARCH_AARCH64)
    // Issue #351 slice-2: DTB-driven PSCI/spin-table bring-up (same
    // park-or-panic contract; single-CPU DTB is a silent no-op).
    kernel::smp::bring_up();
#endif
#if defined(CONFIG_ARCH_RISCV64)
    // Issue #351 slice-3: DTB-driven SBI HSM bring-up (same park-or-panic
    // contract; single-hart DTB is a silent no-op; no HSM = no APs).
    kernel::smp::bring_up();
#endif

    // Phase-2 (issue #9): probe for a live VT-d remapping unit via the ACPI
    // DMAR table.  Presence here only records the unit — DMA translation is
    // NOT enabled at boot (enable_translation() is explicit), so kernel DMA
    // (AHCI/virtio, raw physical) stays untouched on all boot paths.
#if defined(CONFIG_ARCH_X86_64)
    if (kernel::iommu::IoMmuManager::probe_hardware()) {
        debug_write("[BOOT] VT-d IOMMU present (MMIO base ");
        debug_write_hex(kernel::iommu::IoMmuManager::mmio_base());
        debug_write(")\n");
    }
#endif

#if CONFIG_IRQ_LATENCY_HISTOGRAM
    kernel::IrqLatencyHistogram::init();
#endif

    // #476 S1: one-time boot discovery/latch (all arches, incl. riscv DTB
    // Goldfish fallback) via rtc_client; runtime reads go through rtc-pd
    // when RTC PD owns the device (arch::RTC HAL exposes cache only then).
    kernel::time::rtc_client::boot_discover();
    kernel::gs::WriteContext bctx{kernel::gs::StatePhase::BOOT, 0};
    kernel::gs::try_set_boot_epoch(kernel::time::rtc_client::boot_seconds(),
                                   bctx);
    kernel::random_init();
    debug_write("[BOOT] Hardware init done\n");
    boot_mark(kernel::BootStage::TIMER_CALIBRATE);

    kernel::DriverRegistry::register_driver("keyboard", "PS/2 Tastaturtreiber",
                                            nullptr, nullptr, 1);
    kernel::DriverRegistry::register_driver("timer", "PIT Timer (1000 Hz)",
                                            nullptr, nullptr, 0);
    kernel::DriverRegistry::register_driver(
        "framebuffer", "Framebuffer Grafiktreiber", nullptr, nullptr, 0);
    kernel::DriverRegistry::register_driver("pcspkr", "PC Speaker Soundtreiber",
                                            nullptr, nullptr, 0);

    service::ProgramRegistry::init();

    kernel::BufferPool::init();
    kernel::daemon::init();

    // vfsd/iocd are NOT loaded here — reboot_from_table() below rebuilds the
    // system from g_task_defs (taskdefs.cpp), which is the single source of
    // truth for daemon priorities/periods.  Pre-reboot daemon loads were dead
    // weight (killed unconditionally by reboot_from_table).

    if (kernel::console_client::display_available()) {
        kernel::console_client::set_fb_enabled(false);
    }

    kernel::test::Registry::init();
    kernel::test::parse_test_config("./tests/test-config.txt");

    const char **classes = kernel::test::get_test_classes();
    size_t class_count = kernel::test::get_test_class_count();

    // "none" class means interactive mode — skip the test suite entirely
    bool skip_tests = (class_count == 1 && classes[0] != nullptr &&
                       strcmp(classes[0], "none") == 0);

    // "dump-counts" class — print per-class registration counts then exit
    bool dump_counts = (class_count == 1 && classes[0] != nullptr &&
                        strcmp(classes[0], "dump-counts") == 0);
    if (dump_counts) {
        kernel::test::dump_class_counts();
        arch::qemu_debug_exit(0);
    }

    if (!skip_tests && !dump_counts) {
        for (size_t i = 0; i < class_count; ++i) {
            kernel::test::register_class(classes[i]);
        }

        g_run_tests = true;
    }

    if (kernel::console_client::display_available()) {
        kernel::console_client::set_fb_enabled(true);
    }

    // Register shell commands before the shell task starts
    service::Shell::init();

    // Issue #96: snapshot the kernel-half template at end of bring-up —
    // all boot-time map_page work (drivers, kslot window) is done, and no
    // task exists yet.  Fork/exec converge toward the live root; drift
    // from this baseline is diagnosed, never fatal (paper §4 row 2).
    // Issue #376 (boot-text W^X): harden boot-established image
    // permissions (text RX / rodata RO+NX / data+bss RW+NX) BEFORE the
    // snapshot so the template and all later clones inherit them.
    kernel::VMM::harden_kernel_half();
    kernel::VMM::snapshot_kernel_template();
    boot_mark(kernel::BootStage::TABLE_REBUILD);
#if defined(CONFIG_DEBUG)
    {
        // Issue #45: bounded boot-stage table (DEBUG only, logging-only —
        // per-stage data never enters the ring, no new catalog codes).
        static const char *const k_boot_stage_names[] = {
            "arch_init", "memory_init", "driver_probe", "timer_calibrate",
            "table_rebuild"};
        for (size_t i = 0; i < kBootStageCount; ++i) {
            const kernel::BootDelta d = kernel::boot_stage_delta(
                static_cast<kernel::BootStage>(i));
            // Logger::debug is runtime-filtered below the default level;
            // boot milestones use info (other [BOOT] lines do the same).
            kernel::Logger::info("[BOOT] stage %s +%llu ns%s",
                                 k_boot_stage_names[i], d.ns,
                                 d.valid ? "" : " (no time source)");
        }
    }
#endif

    // Issue #45: deterministic boot budget gate + boot watchdog arm point.
    // Position: immediately before reboot_from_table() spawns the first
    // RT task — the watchdog is therefore armed before first RT
    // activation by construction. Issue #41 (SYS_WATCHDOG_CREATE) is
    // still OPEN with no production arm primitive (only the test-harness
    // kernel::test::watchdog_arm, which is test-only and x86-PIT-bound),
    // so this gate owns a boot-only latch (armed timestamp + overrun
    // flag below). Handoff note: when #41 lands, the arm call moves to
    // its primitive (SYS_WATCHDOG_CREATE with the budget as period).
    // Clock: raw hardware counter delta (entry stamp above → now),
    // converted with the calibrated frequency. A zero frequency (x86
    // calibration failed) fails closed to no-overrun with a diagnostic,
    // never a false overrun. No locks, no alloc, no reschedule here.
    // Owner policy: CONFIG-only budget (CONFIG_BOOT_BUDGET_MS); on
    // overrun, DEBUG builds warn + enter the ring and continue degraded
    // (shell still starts, mirroring the daemon-wait degraded mode);
    // release builds fail closed with panic (no degraded RT set).
    {
        const uint64_t boot_now_raw = arch::Timer::raw_counter();
        const uint64_t boot_budget_ns =
            (uint64_t)CONFIG_BOOT_BUDGET_MS * 1000000ULL;
        bool boot_overrun = false;
        bool boot_valid = false;
        uint64_t boot_elapsed_ms = 0;
        if (boot_budget_ns != 0) {
            const uint64_t elapsed_ns = boot_raw_delta_to_ns(
                s_boot_entry_raw_, boot_now_raw, boot_valid);
            boot_elapsed_ms = elapsed_ns / 1000000ULL;
            boot_overrun = boot_valid && (elapsed_ns > boot_budget_ns);
        }
        if (!boot_valid && boot_budget_ns != 0) {
            kernel::Logger::warn(
                "boot: no usable time source, budget gate skipped");
        }
        if (boot_overrun) {
            kernel::Logger::warn("boot: budget exceeded (%lu ms > %lu ms), "
                                 "watchdog armed late",
                                 boot_elapsed_ms,
                                 (uint64_t)CONFIG_BOOT_BUDGET_MS);
            kernel::log::dmesg_push_sev(
                kernel::log::ErrorSubsystem::TIMING,
                kernel::log::kDmesgBase_TIMING + 2,
                kernel::log::LogSeverity::ERROR, "boot budget",
                boot_elapsed_ms);
#if defined(CONFIG_DEBUG)
            // Debug/degraded-shell policy (owner call): continue to
            // reboot_from_table(); the shell below still starts so the
            // overrun is inspectable live.
#else
            panic("boot: boot budget exceeded");
#endif
        }
#if defined(CONFIG_DEBUG)
        debug_write("[BOOT] watchdog armed before first RT task\n");
#endif
    }

    // Kill all tasks and rebuild system from the task-definition table
    kernel::task::reboot_from_table();
}

extern "C" void panic(const char *msg) {
    cli();
    // Issue #234: the panic message enters the ring first (post-mortem
    // readable via GDB) — push is lock-free, no allocation, IRQ-safe.
    kernel::log::dmesg_push_sev(kernel::log::ErrorSubsystem::BASE,
                                kernel::log::kDmesgPanicCode,
                                kernel::log::LogSeverity::FATAL, msg, 0);
    // Issue #718: latch emergency direct output for THIS CPU only and reclaim
    // its queued console bytes before the panic line.  Other CPUs are not
    // halted and keep their normal deferral (their Logger stays non-blocking
    // under locks); no lock, no allocation here.
    kernel::log::begin_emergency();
    kernel::Logger::fatal("KERNEL PANIC: %s", msg);
    // Legacy OFF path draws the panic line on the in-kernel Terminal
    // (framebuffer); the PD-owned path keeps raw emergency output only.
    kernel::console_client::panic_line(msg);
    for (uint64_t _i = 0; _i < UINT64_MAX; ++_i) {
        arch::hlt();
    }
    __builtin_unreachable();
}

#if CONFIG_ARCH_X86_64
// Only caller is the CONFIG_USER_FAULT_VERBOSE user-fault path below;
// unused-function would otherwise fire -Werror in default configs.
__attribute__((unused)) static void dump_regs(uint64_t *regs) {
    if (!regs)
        return;

    using L = kernel::Logger;

    L::raw_write("  RAX: ");
    L::print_hex(regs[0]);
    L::raw_write("  RBX: ");
    L::print_hex(regs[1]);
    L::raw_write("\n");
    L::raw_write("  RCX: ");
    L::print_hex(regs[2]);
    L::raw_write("  RDI: ");
    L::print_hex(regs[5]);
    L::raw_write("\n");
    L::raw_write("  RDX: ");
    L::print_hex(regs[3]);
    L::raw_write("  RSI: ");
    L::print_hex(regs[4]);
    L::raw_write("\n");
    L::raw_write("  RBP: ");
    L::print_hex(regs[6]);
    L::raw_write("  RSP: ");
    L::print_hex(reinterpret_cast<uint64_t>(&regs));
    L::raw_write("\n");
    L::raw_write("  R8:  ");
    L::print_hex(regs[7]);
    L::raw_write("  R9:  ");
    L::print_hex(regs[8]);
    L::raw_write("\n");
    L::raw_write("  R10: ");
    L::print_hex(regs[9]);
    L::raw_write("  R11: ");
    L::print_hex(regs[10]);
    L::raw_write("\n");
    L::raw_write("  R12: ");
    L::print_hex(regs[11]);
    L::raw_write("  R13: ");
    L::print_hex(regs[12]);
#if defined(CONFIG_ARCH_X86_64)
    L::raw_write("\n");
    L::raw_write("  R14: ");
    L::print_hex(regs[13]);
    L::raw_write("\n");
    L::raw_write("  R15: ");
    L::print_hex(regs[14]);
    L::raw_write("\n");
    L::raw_write("  RIP: ");
    L::print_hex(regs[17]);
    L::raw_write("  CS:  ");
    L::print_hex(regs[18]);
    L::raw_write("\n");
    L::raw_write("  RFL: ");
    L::print_hex(regs[19]);
    L::raw_write("\n");

    uint64_t cr0 = read_cr0();
    uint64_t cr2 = read_cr2();
    uint64_t cr3 = read_cr3();
    uint64_t cr4 = read_cr4();

    L::raw_write("  CR0: ");
    L::print_hex(cr0);
    L::raw_write("\n");
    L::raw_write("  CR2: ");
    L::print_hex(cr2);
    L::raw_write("  CR3: ");
    L::print_hex(cr3);
    L::raw_write("\n");
    L::raw_write("  CR4: ");
    L::print_hex(cr4);
    L::raw_write("\n");

    L::raw_write("  Stack trace:\n");
    // NOLINTNEXTLINE(performance-no-int-to-ptr)
    uint64_t *rbp = reinterpret_cast<uint64_t *>(regs[6]);
    // MP-4 (SMAP): only walk the frame-pointer chain when it is a KERNEL
    // frame.  A user task's RBP (regs[6]) points into user memory; dereferencing
    // it from kernel mode with AC=0 is a SMAP fault (recursive panic in the
    // #PF handler).  Kernel stacks live in the kslot window / HHDM (>= the
    // kstack window base); user RBP is far below it.
    if (rbp && reinterpret_cast<uint64_t>(rbp) >= 0xFFFF900000000000ULL) {
        for (int i = 0; i < 8 && rbp && rbp[1]; ++i) {
            L::raw_write("    [");
            L::print_dec(i);
            L::raw_write("] ");
            L::print_hex(rbp[1]);
            L::raw_write("\n");
            // NOLINTNEXTLINE(performance-no-int-to-ptr)
            rbp = reinterpret_cast<uint64_t *>(rbp[0]);
        }
    } else {
        L::raw_write("    (user-mode fault — kernel stack trace unavailable)\n");
    }
#elif defined(CONFIG_ARCH_AARCH64)
    L::raw_write("  ELR: ");
    L::print_hex(regs[32]);
    L::raw_write("  SPSR: ");
    L::print_hex(regs[33]);
    L::raw_write("\n  Stack trace:\n");
    uint64_t *fp = reinterpret_cast<uint64_t *>(regs[29]);
    // MP-4 (PAN): only walk a KERNEL frame chain; a user FP deref would be a
    // PAN fault on aarch64.  Kernel stacks live in the kslot/HHDM region.
    if (fp && reinterpret_cast<uint64_t>(fp) >= 0xFFFF000000000000ULL) {
        for (int i = 0; i < 8 && fp && fp[1]; ++i) {
            L::raw_write("    [");
            L::print_dec(i);
            L::raw_write("] ");
            L::print_hex(fp[1]);
            L::raw_write("\n");
            fp = reinterpret_cast<uint64_t *>(fp[0]);
        }
    } else {
        L::raw_write("    (user-mode fault — kernel stack trace unavailable)\n");
    }
#endif
}

#endif // CONFIG_ARCH_X86_64

#if CONFIG_STACK_OVERFLOW_HOOK
// v0.4.0 MP-6.2 (bool contract, issue #308): weak default returns false
// with no logging — the caller raw-dumps + halts.  A strong override
// (test suites) returns true only when it recovers the faulting task;
// see the guard-page #PF handler in handle_interrupt_c.
__attribute__((weak)) bool stack_overflow_hook(
    kernel::TaskControlBlock &task,
    const kernel::debug::FirstChanceFrame &frame) {
    (void)task;
    (void)frame;
    return false;
}
#endif // CONFIG_STACK_OVERFLOW_HOOK

// exception-table-audit.md §3.3/§3.4 (issue #91): weak hooks mirroring the
// stack_overflow_hook pattern.  The production defaults preserve exact
// behavior (probe = no-op, reserved = fail-stop panic); strong test overrides
// latch instead of firing, and only when explicitly armed.
__attribute__((weak)) bool exception_dispatch_probe(uint64_t vector,
                                                    uint64_t error_code,
                                                    uint64_t rip,
                                                    uint64_t *regs) {
    (void)vector;
    (void)error_code;
    (void)rip;
    (void)regs;
    return false;
}

__attribute__((weak)) void reserved_exception_hook(uint64_t vector,
                                                   uint64_t error_code,
                                                   uint64_t rip,
                                                   uint64_t *regs) {
    (void)vector;
    (void)error_code;
    (void)rip;
    (void)regs;
    panic("reserved exception");
}

static const char *exception_name(uint64_t vector) __attribute__((unused));
static const char *exception_name(uint64_t vector) {
#if defined(CONFIG_ARCH_X86_64)
    switch (vector) {
    case 0:
        return "Division by Zero";
    case 1:
        return "Debug";
    case 2:
        return "NMI";
    case 3:
        return "Breakpoint";
    case 4:
        return "Overflow";
    case 5:
        return "Bound Range";
    case 6:
        return "Invalid Opcode";
    case 7:
        return "Device Not Available";
    case 8:
        return "Double Fault";
    case 10:
        return "Invalid TSS";
    case 11:
        return "Segment Not Present";
    case 12:
        return "Stack Segment Fault";
    case 13:
        return "General Protection Fault";
    case 14:
        return "Page Fault";
    case 16:
        return "x87 FPU Error";
    case 17:
        return "Alignment Check";
    case 18:
        return "Machine Check";
    case 19:
        return "SIMD FP Exception";
    case 20:
        return "SIMD FP Exception (#XM)";
    case 21:
        return "Control Protection (#CP/#VE)";
    case 28:
        return "Hypervisor Injection (#HV)";
    case 29:
        return "VMM Communication";
    case 30:
        return "Security Exception";
    default:
        return "Reserved";
    }
#elif defined(CONFIG_ARCH_AARCH64)
    switch (vector) {
    case 0:
        return "Synchronous EL1t";
    case 1:
        return "IRQ EL1t";
    case 2:
        return "FIQ EL1t";
    case 3:
        return "SError EL1t";
    case 4:
        return "Synchronous EL1h";
    case 5:
        return "IRQ EL1h";
    case 6:
        return "FIQ EL1h";
    case 7:
        return "SError EL1h";
    case 8:
        return "Synchronous EL0 64";
    case 9:
        return "IRQ EL0 64";
    case 10:
        return "FIQ EL0 64";
    case 11:
        return "SError EL0 64";
    case 12:
        return "Synchronous EL0 32";
    case 13:
        return "IRQ EL0 32";
    case 14:
        return "FIQ EL0 32";
    case 15:
        return "SError EL0 32";
    default:
        return "Reserved";
    }
#else
    (void)vector;
    return "Unknown";
#endif
}

extern "C" uint64_t syscall_handler(uint64_t number, uint64_t arg0,
                                    uint64_t arg1, uint64_t arg2, uint64_t arg3,
                                    uint64_t *regs);

/// @brief Delivers a signal to a user task by setting up a signal frame on the
/// user stack.
///        Modifies regs to return to the user's registered signal handler (or
///        terminates the task if no handler is registered and the default
///        action is to terminate).
/// @return true if signal was delivered (handler will run), false if task was
/// terminated.
/// @brief dmesg records for task-end reports (issue #234): clean exit vs
///        fault/signal death, canonical USER subsystem (kDmesgBase_USER).
///        Legacy 0xDC01/0xDC02 codes keep decoding via base_error_string.
constexpr uint64_t kTaskEndDmesgClean = kernel::log::kDmesgBase_USER + 1;
constexpr uint64_t kTaskEndDmesgFault = kernel::log::kDmesgBase_USER + 2;

/// @brief Stable message slots for task-end reports (dmesg stores the
///        pointer, so the text must outlive the call).  Four slots tolerate
///        a fault-death nesting inside another report; overwrites only
///        recycle the oldest line.
namespace {
char s_taskend_msg[4][160];
uint32_t s_taskend_idx = 0;
} // namespace

/// @brief One-line cause phrase for a CPU fault vector (x86 numbers; other
///        arches pass vector 0 and get the generic wording).
const char *task_fault_cause(uint64_t vector) {
    switch (vector) {
    case 0:
        return "divide error";
    case 6:
        return "invalid opcode";
    case 13:
        return "general protection";
    case 14:
        return "access violation";
    default:
        return "fault";
    }
}

void report_user_task_end(kernel::TaskControlBlock &task, bool clean,
                          uint64_t code_or_sig, uint64_t vector) {
    // Issue #271 P1: outcome tracking for rerun retention (runs before
    // the reporting gate below — tracking is not reporting). sys_exit
    // arrives clean=true+code; fault paths clean=false+sig; paths that
    // never report (integrity kills) stay UNKNOWN by design.
    kernel::elf::ElfLoader::note_task_end(task.id, clean, code_or_sig);
    // User tasks outside test mode only: kernel-task churn (daemons,
    // reapers, test fixtures by the hundreds) would flood the console.
    if (!task.is_user_ || kernel::Scheduler::is_test_active())
        return;
    char *slot = s_taskend_msg[__atomic_fetch_add(&s_taskend_idx, 1U,
                                                  __ATOMIC_RELAXED) %
                               4];
    int n = 0;
    auto append_str = [&slot, &n](const char *s) {
        while (*s && n < 159)
            slot[n++] = *s++;
    };
    auto append_dec = [&slot, &n](uint64_t v) {
        char tmp[24];
        int ti = 0;
        if (v == 0)
            tmp[ti++] = '0';
        while (v > 0 && ti < 23) {
            tmp[ti++] = static_cast<char>('0' + (v % 10));
            v /= 10;
        }
        while (ti > 0 && n < 159)
            slot[n++] = tmp[--ti];
    };
    append_str("Task #");
    append_dec(task.id);
    append_str(" '");
    for (size_t i = 0; i < CONFIG_TASK_NAME_LEN && task.name[i] != '\0';
         ++i) {
        if (n < 159)
            slot[n++] = task.name[i];
    }
    append_str("' ");
    if (clean) {
        append_str("exited (code ");
        append_dec(code_or_sig);
        append_str(")");
        slot[n] = '\0';
        kernel::log::dmesg_push_sev(kernel::log::ErrorSubsystem::USER,
                                    kTaskEndDmesgClean,
                                    kernel::log::LogSeverity::INFO, slot, 0);
        kernel::Logger::info("%s", slot);
    } else {
        append_str("faulted: ");
        append_str(task_fault_cause(vector));
        append_str(" (");
        if (vector != 0) {
            append_str(kernel::exception_to_signal(vector).name);
        } else {
            append_str("signal ");
            append_dec(code_or_sig);
        }
        append_str(")");
        slot[n] = '\0';
        kernel::log::dmesg_push_sev(kernel::log::ErrorSubsystem::USER,
                                    kTaskEndDmesgFault,
                                    kernel::log::LogSeverity::ERROR, slot, 0);
        kernel::Logger::error("%s", slot);
    }
    // Framebuffer console (user request): Logger serves serial/dmesg only.
    // write_fb renders pixels without touching serial (no duplicate lines)
    // or the shell capture buffer.
    kernel::console_client::write_fb(slot);
    kernel::console_client::write_fb("\n");
}

static bool deliver_signal_to_user(kernel::TaskControlBlock *task, uint64_t sig,
                                   uint64_t vector, uint64_t error_code,
                                   uint64_t rip, uint64_t *regs) {
    if (!task || !regs)
        return false;

    // SIGKILL is always fatal — cannot be caught or ignored
    if (kernel::signal_is_fatal(sig)) {
        kernel::Logger::error("Task %x: SIGKILL (fatal, no handler "
                              "allowed)",
                              task->id);
        // INV-5: terminate dequeues the task from the ready queue so it is
        // never left inrq=1 outside the physical queue (which corrupts the
        // ready-queue count_ and wedges the scheduler).
        // Issue #197: an AP-live target cannot be freed — leave it alive
        // (delivery deferred to the owning CPU's own exit path); do NOT
        // re-deliver in a tight loop (caller backs off).
        const kernel::errors::SchedulerError fatal_err =
            kernel::Scheduler::terminate_err(*task,
                static_cast<uint64_t>(-static_cast<int64_t>(sig)),
                kernel::signal_is_fault_class(sig)
                    ? kernel::ipc::DeathCause::Fault
                    : kernel::ipc::DeathCause::Kill);
        if (fatal_err != kernel::errors::SCHED_ERR_OK) {
            return false;
        }
        return false;
    }

#if defined(CONFIG_ARCH_X86_64)
    // If the task has a registered handler, invoke it
    if (task->has_signal_handler(sig)) {
        kernel::Logger::info(
            "Task %x: delivering signal %x to handler at %x", task->id, sig,
            reinterpret_cast<uint64_t>(task->get_signal_handler(sig)));

        uint64_t user_rsp = regs[20]; // current user RSP
        // Align stack: push SignalFrame
        user_rsp -= sizeof(kernel::SignalFrame);
        // Align to 16 bytes: (RSP + 8) % 16 == 0 at handler entry
        // After pushing SignalFrame, we adjust so that at handler entry:
        // RSP is 8 mod 16 (because call pushes return addr)
        user_rsp &= ~0xFULL;

        uint64_t frame_phys =
            kernel::VMM::virt_to_phys_in_pml4(user_rsp, task->get_page_table());
        // NOLINTNEXTLINE(performance-no-int-to-ptr)
        auto *frame = reinterpret_cast<kernel::SignalFrame *>(
            arch::HHDM_OFFSET + frame_phys);
        if (!frame) {
            // If we cannot write the signal frame (bad stack),
            // terminate. Issue #197: an AP-live target is left alive
            // instead (delivery deferred, no tight re-delivery loop).
            kernel::Logger::error("Task %x: cannot write signal frame, "
                                  "terminating",
                                  task->id);
            const kernel::errors::SchedulerError frame_err =
                kernel::Scheduler::terminate_err(
                    *task, static_cast<uint64_t>(-static_cast<int64_t>(sig)),
                    kernel::signal_is_fault_class(sig)
                        ? kernel::ipc::DeathCause::Fault
                        : kernel::ipc::DeathCause::Kill);
            (void)frame_err;
            return false;
        }

        *frame = kernel::SignalFrame{.sig = sig,
                                     .saved_rip = regs[17],
                                     .saved_rsp = regs[20],
                                     .saved_rflags = regs[19],
                                     .saved_cs = regs[18],
                                     .saved_ss = regs[21],
                                     .reserved = {0, 0}};

        // Modify return context to go to the signal handler
        regs[5] = sig; // RDI = signal number
        regs[17] = reinterpret_cast<uint64_t>(
            task->get_signal_handler(sig)); // RIP = handler
        regs[20] = user_rsp;                // RSP = adjusted user stack
        // Clear direction flag and RF
        regs[19] = arch::RFLAGS_DEFAULT; // RFLAGS with IF set

        return true;
    }

    // No handler registered — check default action
    auto action = kernel::default_signal_action(sig);
    if (action == kernel::SignalAction::IGNORE) {
        kernel::Logger::warn("Task %x: signal %x ignored (default)", task->id,
                             sig);
        return true; // ignored, resume execution
    }

    // Default is to terminate
    // ISSUE-270-USER-FAULT-VERBOSE: console dump of fault internals
    // (registers/CR2/stack trace). Undefined by default: the console
    // shows only the one-line summary below; detail stays reachable via
    // the remote debug stub (StopEvent + read_regs/read_mem).
#ifdef CONFIG_USER_FAULT_VERBOSE
    kernel::Logger::error("Task %x: unhandled signal %x "
                          "vector=%x rip=%x err=%x",
                          task->id, sig, vector, rip, error_code);
    if (vector == 14) {
        uint64_t cr2_val = read_cr2();
        kernel::Logger::error("  CR2=%x", cr2_val);
    }
    dump_regs(regs);
#else
    (void)rip;
    (void)error_code;
#endif
    // User task-end report (user request): one line with the cause on
    // dmesg + serial + framebuffer; always shown (issue #270).
    report_user_task_end(*task, false, sig, vector);
    // INV-5: terminate dequeues so the task is never left inrq=1 outside the
    // physical queue. Issue #197: an AP-live target is left alive instead
    // (the owning CPU's own exit path terminates it).
    const kernel::errors::SchedulerError default_err =
        kernel::Scheduler::terminate_err(
            *task, static_cast<uint64_t>(-static_cast<int64_t>(sig)),
            kernel::signal_is_fault_class(sig)
                ? kernel::ipc::DeathCause::Fault
                : kernel::ipc::DeathCause::Kill);
    (void)default_err;
    return false;
#elif defined(CONFIG_ARCH_AARCH64)
    (void)vector;
    (void)error_code;
    (void)rip;
    kernel::Logger::error("Task %x: signal %x (aarch64 stub, terminating)",
                          task->id, sig);
    report_user_task_end(*task, false, sig, 0);
    // M1/F6: funnel through terminate_err (was a direct TERMINATED mark
    // with no dequeue, no record latch, no waiter drain).  Fault-class
    // signals latch as Fault, plain kills as Kill.
    (void)kernel::Scheduler::terminate_err(
        *task, static_cast<uint64_t>(-static_cast<int64_t>(sig)),
        kernel::signal_is_fault_class(sig)
            ? kernel::ipc::DeathCause::Fault
            : kernel::ipc::DeathCause::Kill);
    return false;
#elif defined(CONFIG_ARCH_RISCV64)
    (void)vector;
    (void)error_code;
    (void)rip;
    kernel::Logger::error("Task %x: signal %x (riscv64 stub, terminating)",
                          task->id, sig);
    report_user_task_end(*task, false, sig, 0);
    // M1/F6: same funnel fix as the aarch64 stub above.
    (void)kernel::Scheduler::terminate_err(
        *task, static_cast<uint64_t>(-static_cast<int64_t>(sig)),
        kernel::signal_is_fault_class(sig)
            ? kernel::ipc::DeathCause::Fault
            : kernel::ipc::DeathCause::Kill);
    return false;
#endif
}

extern "C" void handle_interrupt_c(uint64_t vector, uint64_t error_code,
                                   uint64_t rip, uint64_t *regs,
                                   uint64_t entry_tsc) {
#if !CONFIG_IRQ_LATENCY_HISTOGRAM || !defined(CONFIG_ARCH_X86_64)
    (void)entry_tsc;
#endif
#if defined(CONFIG_ARCH_X86_64)
    // Issue #26: TPR self-heal.  The per-CPU shadow is the source of
    // truth; a mismatch (stale HW after snapshot restore on an AP, or a
    // non-guard raise) is re-asserted here.  tpr_clean lets the tail skip
    // its restore write on the hot path.  Never touches LAPIC HW when
    // the APIC is off (PIT fallback has no TPR register).
    bool tpr_clean = true;
    uint8_t tpr_want = arch::APIC::TPR_CLASS_ACCEPT_ALL;
    if (arch::APIC::is_enabled()) {
        tpr_want = static_cast<uint8_t>(
            arch::per_cpu_current()->tpr_shadow & 0xF0U);
        if (arch::APIC::get_tpr_class() != tpr_want) {
            arch::APIC::set_tpr_class(tpr_want);
            tpr_clean = false;
        }
    }
    // #NM (Device Not Available, vector 7) — lazy FPU/SSE context switch
    if (vector == 7) {
        auto *current = kernel::Scheduler::current_task();
        if (!current) {
            panic("#NM with no current task");
        }

        // Issue #93 INV-FPU2: the owner-swap must be non-interruptible.  #NM
        // enters via an interrupt gate (IF cleared by hardware) and the kernel
        // is -mgeneral-regs-only (kernel code can never raise #NM inside an
        // ISR), but the explicit cli makes the invariant SMP-proof and pins
        // it against a future trap-gate change.  iret restores the interrupted
        // RFLAGS, so no sti is needed.
        arch::cli();

        // Issue #151: the lazy-FPU protocol is per-CPU — every CPU arms
        // CR0.TS (ap_main below) and resolves ownership against its OWN
        // per_cpu[cpu].fpu_owner slot.  APs participate identically to the
        // BSP; the C1 tripwire is removed.

        // Clear CR0.TS first so FNINIT/FXSAVE/FXRSTOR don't recursively #NM
        uint64_t cr0 = arch::read_cr0();
        cr0 &= ~(1ULL << 3);
        arch::write_cr0(cr0);

        // Save previous owner's FPU state (only when it differs from current).
        // Issue #93 stale-restore fix: when prev == current, the registers
        // already hold current's LIVE state (TS was set by a published-but-
        // not-yet-applied deferred switch arm); fxrstor here would clobber
        // live registers with stale/zero TCB state.  Leave the registers
        // untouched and return.
        auto *prev_fpu_owner =
            __atomic_load_n(&kernel::fpu_owner_own(), __ATOMIC_ACQUIRE);
        if (prev_fpu_owner && prev_fpu_owner != current) {
            arch::fxsave(prev_fpu_owner->fpu_state);
            ++prev_fpu_owner->fpu_state_gen;
        }
        if (prev_fpu_owner == current) {
            __atomic_store_n(&kernel::fpu_owner_own(), current,
                             __ATOMIC_RELEASE);
            uint64_t depth = kernel::isr_nesting_own();
            if (depth > kernel::fpu_nm_depth_max)
                kernel::fpu_nm_depth_max = depth;
            return;
        }

        // Restore or initialize for current task
        if (current->fpu_used) {
            arch::fxrstor(current->fpu_state);
        } else {
            arch::fninit();
            uint32_t default_mxcsr = 0x1F80;
            arch::ldmxcsr(default_mxcsr);
            current->fpu_used = true;
        }

        __atomic_store_n(&kernel::fpu_owner_own(), current,
                         __ATOMIC_RELEASE);
        uint64_t depth = kernel::isr_nesting_own();
        if (depth > kernel::fpu_nm_depth_max)
            kernel::fpu_nm_depth_max = depth;
        return;
    }

    // exception-table-audit.md §4.2 (issue #91): test-mode dispatch probe.
    // Weak default returns false (production no-op); the exc_table strong
    // override latches synthetic frames and returns true only when armed.
    if (exception_dispatch_probe(vector, error_code, rip, regs)) {
        return;
    }
#endif

#if defined(CONFIG_ARCH_X86_64)
    // Fault recovery for safe_copy_from_user / safe_copy_to_user.  While a copy
    // is in progress, ANY page fault — taken in user OR kernel mode — must be
    // redirected to the recovery label so the copy returns false instead of
    // panicking the kernel.  This is checked before the from_user signal path
    // because the copy itself runs in kernel mode (CS=0x8), so a fault there
    // would otherwise be misclassified as a fatal kernel exception.  BUGS.md#020
    // root cause #3: the user-app write path dereferences a user VA that is out
    // of range / unmapped; with recovery honored the syscall returns -EFAULT.
    // Issue #252: gate on the #PF vector (14).  An un-gated check fires for
    // ANY vector — including a timer tick (0xE0) landing inside a guarded
    // copy — clobbering the ISR frame return RIP, disarming recovery, and
    // returning before the tail EOI, which wedges the APIC (ISR stuck) and
    // stops all ticks.  (aarch64/riscv64 route recovery from fault
    // dispatchers only; this aligns x86_64 with them.)
    if (vector == 14 && kernel::g_user_access_recover_ip && regs) {
        regs[17] = kernel::g_user_access_recover_ip;
        kernel::g_user_access_recover_ip = 0;
        return;
    }

    // exception-table-audit.md §3.4 (issue #91): reserved/vendor-specific
    // vectors (15, 22-26, 29, 31) must never reach generic user-recover or
    // signal handling — firing at all means something is deeply wrong, so
    // route them to a named fail-stop hook.  Weak default panics; test
    // overrides latch.  Excludes 14 (#PF guard page) and every other
    // user-recoverable vector.
    if (vector == 15 || (vector >= 22 && vector <= 26) || vector == 29 ||
        vector == 31) {
        kernel::Logger::fatal("RESERVED EXCEPTION: %s (vector=%x err=%x rip=%x)",
                              exception_name(vector), vector, error_code, rip);
        reserved_exception_hook(vector, error_code, rip, regs);
        return;
    }

    if (vector < 32) {
        auto *t = kernel::Scheduler::current_task();
        uint64_t cs = regs ? regs[18] : 0;
        bool from_user =
            (cs == arch::SEG_USER_CODE || cs == arch::SEG_USER_DATA);
        if (from_user && t) {
#if defined(CONFIG_ARCH_X86_64)
            // Issue #513 2.11: validate the attribution BEFORE any
            // kill/signal decision (mirrors the rv64/aarch64 trap hooks).
            // On PARK no live task could be attributed: drop the fault
            // instead of resuming the frame or blaming current.
            // Otherwise the trip repaired current to the faulting task
            // and the kill/delivery below runs against the right task.
            {
                const auto owner =
                    kernel::sched_verify::validate_trap_frame(
                        reinterpret_cast<uint64_t>(regs), "x86-fault");
                if (owner.foreign || owner.unresolved) {
                    using kernel::sched_verify::TrapOwnerDisposition;
                    if (kernel::sched_verify::trap_owner_trip(
                            owner, rip, vector, read_cr2(),
                            reinterpret_cast<uint64_t>(regs),
                            kernel::gs::TRAP_OWNER_SITE_X86_FAULT) ==
                        TrapOwnerDisposition::PARK) {
                        return;
                    }
                    t = kernel::Scheduler::current_task();
                }
            }
#endif
            auto mapping = kernel::exception_to_signal(vector);
            uint64_t sig = static_cast<uint64_t>(mapping.signal);
#ifdef CONFIG_USER_FAULT_VERBOSE
            // ISSUE-270-USER-FAULT-VERBOSE: console dump of fault
            // internals (see deliver path above for the policy).
            kernel::Logger::warn("Task %x: exception vector=%x (%s) "
                                 "→ signal %x",
                                 t->id, vector, mapping.name, sig);

            if (vector == 14) {
                kernel::Logger::error("  CR2=%x", read_cr2());
            }
#endif

            // Issue #107: user-mode #PF delegation to a designated pager.  The
            // classifier (paper §3.2 F1-F10) is checked BEFORE signal
            // delivery; if delegated, the client blocks inside this ISR and
            // resumes to retry the faulting instruction.  The #PF ISR
            // epilogue saves the exception frame (the block runs with no
            // lock held, §4.8).
            if (vector == 14 &&
                kernel::ipc::PagerRegistry::delegate_fault(
                    *t, error_code, regs, read_cr2())) {
                return;
            }

            // Issue #226: debugger stop routing (spec §4). Attached
            // targets park on a stop event instead of signal delivery;
            // unattached targets keep the disposition below unchanged.
            // #BP(3) reports a breakpoint (RIP advanced past int3, so the
            // shadow match uses RIP-1); #DB(1) reports step completion.
            if (__atomic_load_n(&t->debugger_id, __ATOMIC_ACQUIRE) != 0) {
                uint64_t stop_kind = static_cast<uint64_t>(
                    kernel::debug::StopKind::FAULT);
                uint64_t stop_num = vector;
                uint64_t stop_addr = (vector == 14) ? read_cr2() : rip;
                if (vector == 3) {
                    stop_kind = static_cast<uint64_t>(
                        kernel::debug::StopKind::BREAKPOINT);
                    stop_addr = rip - 1;
                } else if (vector == 1) {
                    stop_kind = static_cast<uint64_t>(
                        kernel::debug::StopKind::STEP);
                }
                if (kernel::debug::debug_route_fault(*t, stop_kind, stop_num,
                                                     stop_addr)) {
                    return;
                }
            }

            bool was_delivered =
                deliver_signal_to_user(t, sig, vector, error_code, rip, regs);
            if (!was_delivered && t->state == kernel::TaskState::TERMINATED) {
                // If task was terminated, reschedule on return
                kernel::Scheduler::reschedule();
            }
            return;
        }

        // ---- Guard-page check (kernel stack overflow) ----
        // #434 P3: range comparison factored into is_stack_guard_fault
        // (behavior-identical — the predicate IS the x86 contract).
        if (vector == 14 && t && t->kstack_slot_va_) {
            uint64_t cr2 = read_cr2();
            if (kernel::is_stack_guard_fault(*t, cr2)) {
#if CONFIG_STACK_OVERFLOW_HOOK
                // Issue #308: hook first — a recovering override returns
                // true (test-only, gated inside the override); otherwise
                // raw-dump + halt with no Logger formatting.
                auto frame = kernel::debug::make_x86_frame(
                    vector, error_code, rip,
                    kernel::debug::x86_fault_sp(regs), read_cr2(),
                    read_cr3());
                frame.cause =
                    kernel::debug::FirstChanceCause::STACK_OVERFLOW;
                if (stack_overflow_hook(*t, frame))
                    return;
                kernel::debug::first_chance_halt(frame);
                return;
#else
                panic("kernel stack overflow");
#endif
            }
        }

        // Issue #308: first-chance raw dump + halt. No Logger formatting
        // (Logger may be the casualty), no task/scheduler dumps, no
        // recovery — raw registers to UART, then cli/hlt. GDB
        // (make debug-test) is the post-mortem path.
        auto frame = kernel::debug::make_x86_frame(
            vector, error_code, rip,
            kernel::debug::x86_fault_sp(regs), read_cr2(), read_cr3());
        kernel::debug::first_chance_halt(frame);
        return;
    }
#elif defined(CONFIG_ARCH_AARCH64)
    if (vector < 32) {
        auto *t = kernel::Scheduler::current_task();
        (void)t;
        if (t && t->is_user_) {
            auto mapping = kernel::exception_to_signal(vector);
            uint64_t sig = static_cast<uint64_t>(mapping.signal);
            kernel::Logger::warn("Task %x: exception vector=%x (%s)", t->id,
                                 vector, mapping.name);
            bool was_delivered =
                deliver_signal_to_user(t, sig, vector, error_code, rip, regs);
            if (!was_delivered && t->state == kernel::TaskState::TERMINATED) {
                kernel::Scheduler::reschedule();
            }
            return;
        }
        // Issue #308: first-chance path (consistency with the live
        // vectors.S site): raw registers, no Logger, halt. save_all
        // layout: regs[31]=SP, regs[32]=ELR, regs[33]=SPSR.
        auto frame = kernel::debug::make_aarch64_frame(
            vector, error_code, regs[32], regs[31], arch::read_ttbr0_el1(),
            arch::read_ttbr1_el1());
        (void)rip;
        kernel::debug::first_chance_halt(frame);
        return;
    }
#endif

    // §1 sole live gate → §2 bridge: regs[0]=rax number,
    // regs[1..4]=rbx/rcx/rdx/rsi args (issues #67/#68, ABI v1 frozen).
    if (vector == 0x80) {
        regs[0] =
            syscall_handler(regs[0], regs[1], regs[2], regs[3], regs[4], regs);
        auto *task = kernel::Scheduler::current_task();

        // After syscall, check for pending signals on the current task
        if (task && task->pending_signals && task->is_user_) {
            // Find the highest-priority pending signal
            uint64_t sig = __builtin_ctzll(task->pending_signals);
            if (sig < 32) {
                kernel::Logger::debug("Task %x: pending signal %x "
                                      "after syscall",
                                      task->id, sig);
                deliver_signal_to_user(task, sig, 0, 0, regs[17], regs);
                task->pending_signals &= ~(1ULL << sig);
            }
        }

        if (task && (task->state == kernel::TaskState::TERMINATED ||
                     task->state == kernel::TaskState::BLOCKED)) {
            kernel::Scheduler::reschedule();
        }
        return;
    }

    // F8 #561 storm gate: a PIC line (33–47) re-dispatched more than
    // CONFIG_IRQ_STORM_LIMIT times within one tick is masked (PIC mirror +
    // live I/O APIC entry) and NOT dispatched. The tail EOI/TPR/histogram
    // below stays unconditional (INV-5, #252 wedge class). Off-x86 the flag
    // folds to false (no arch call); the timer exemption lives inside the
    // gate (32 PIT/HPET and 0xE0 xAPIC, by name).
    bool storm_tripped = false;
#if defined(CONFIG_ARCH_X86_64)
    storm_tripped = arch::storm_gate(vector, arch::Timer::ticks());
    if (storm_tripped) {
        arch::storm_mask_line(static_cast<uint8_t>(vector));
        kernel::log::dmesg_push_sev(kernel::log::ErrorSubsystem::BASE,
                                    kernel::log::kDmesgBase_BASE + 64,
                                    kernel::log::LogSeverity::ERROR,
                                    "irq storm masked", vector);
    }
#endif
    if (!storm_tripped) {
#if defined(CONFIG_ARCH_X86_64) && CONFIG_CAP_MAX_IRQ
        // User-space IRQ delivery (issue #2): an armed IrqCap slot consumes
        // the vector — EOI + pending-record + waiter wake — and returns
        // early so the tail EOI below does not double-fire.  Unarmed vectors
        // fall through to the generic handler.
        if (kernel::IrqDelivery::isr_entry(static_cast<uint8_t>(vector)))
            return;
#endif

#if CONFIG_THREADED_IRQS
        // Threaded IRQ dispatch: if this vector has an IrqThread, let the
        // handler task process it.  The ISR entry does ack + Notify and
        // returns.
        {
            auto *irqt =
                kernel::IrqThread::for_vector(static_cast<uint8_t>(vector));
            if (irqt) {
                kernel::IrqThread::isr_entry(static_cast<uint8_t>(vector),
                                             error_code, rip);
                return;
            }
        }
#endif

        arch::IDT::handle_interrupt(vector, error_code, rip);
    }

#if defined(CONFIG_ARCH_X86_64)
    // Send APIC EOI for every interrupt — the APIC requires EOI
    // for any vector it delivered, regardless of the source.
    if (arch::APIC::is_enabled()) {
        arch::APIC::eoi();
    }

    // Legacy PIC EOI for vectors routed through the PIC (IRQ0‑15 → 32‑47).
    // When the APIC is active, these interrupts still reach the PIC as well
    // (both controllers receive the same physical IRQ signal), so the PIC
    // must be acknowledged to keep its state machine consistent.
    if (vector >= 32 && vector < 48) {
        outb(arch::PIC1_CMD, 0x20);
        if (vector >= 40)
            outb(arch::PIC2_CMD, 0x20);
    }

    // Issue #26 INV-TPR7: EOI first (above), TPR restore second.  The
    // restore is skipped when the prologue found HW == shadow and no
    // handler raised outside a TprGuard (guards restore themselves).
    if (!tpr_clean) {
        arch::APIC::set_tpr_class(tpr_want);
    }

    // Record IRQ latency histogram for hardware IRQs (vectors 32-47).
#if CONFIG_IRQ_LATENCY_HISTOGRAM
    if (vector >= 32 && vector < 48) {
        kernel::IrqLatencyHistogram::record(entry_tsc);
    }
#endif
#endif
}

/// §2 C bridge (issues #67/#68, ABI v1 frozen): arch entry stubs map
/// user regs to (number, arg0..arg3, regs); return axiom per syscall.h
/// (§2 error convention: uint64_t two's-complement -errno on failure).
extern "C" uint64_t syscall_handler(uint64_t number, uint64_t arg0,
                                    uint64_t arg1, uint64_t arg2, uint64_t arg3,
                                    uint64_t *regs) {
    // M2 follow-up (#545 FIRE): mark the syscall-trap window so the
    // lock-park predicate can exempt genuine trap context (task present,
    // parkable) from the IsrContext deny (all three arches funnel here).
    // Issue #513 3.1: frame-consistency choke point. Every IPC handler's
    // syscall_task() keys off the published current — dispatching on a
    // misattributed current silently misbooks waits, queues and sender
    // ids (the face-B shape). On PARK fail closed; otherwise re-read the
    // (possibly repaired) current and validate it before dispatching.
    {
        const auto own = kernel::sched_verify::validate_trap_frame(
            reinterpret_cast<uint64_t>(regs), "syscall");
        if (own.foreign || own.unresolved) {
            using kernel::sched_verify::TrapOwnerDisposition;
            if (kernel::sched_verify::trap_owner_trip(
                    own, 0, number, 0, reinterpret_cast<uint64_t>(regs),
                    kernel::gs::TRAP_OWNER_SITE_SYSCALL) ==
                TrapOwnerDisposition::PARK) {
                return static_cast<uint64_t>(kernel::errors::SYS_ERR_GENERIC_FAIL);
            }
        }
        auto *cur0 = kernel::Scheduler::current_task();
        if (!kernel::sched_verify::validate_syscall_frame(cur0, regs)) {
            return static_cast<uint64_t>(kernel::errors::SYS_ERR_GENERIC_FAIL);
        }
    }
    // Instantiated after frame validation + repair (issue #644): tagging
    // pre-repair would disable the trap level for the whole trap when
    // trap_owner_trip re-attributes current mid-handler.
    arch::SyscallTrapScope trap_scope{};
    uint64_t ret =
        kernel::Syscall::handle(number, arg0, arg1, arg2, arg3, regs);
#if defined(CONFIG_ARCH_AARCH64)
    // Issue #212: synchronous deschedule-on-block.  A handler that blocks
    // its task (waitpid/IPC — state BLOCKED + dequeued, no arm published)
    // must not eret back to EL0: the task would synchronously consume the
    // -1 with tick-timing deciding whether it ever deschedules.  Reuse
    // switch_away_from_terminating's select+publish (it skips the
    // RUNNING-requeue branch for non-RUNNING callers, early-returns if
    // already armed, and never selects the BLOCKED caller itself); the
    // syscall_entry.S epilogue applies the arm via
    // irq_context_switch_common.  TERMINATED is owned by sys_exit's own
    // call — gate BLOCKED only.  x86 untouched (own epilogue contract).
    auto *cur = kernel::Scheduler::current_task();
    if (cur != nullptr && cur->state == kernel::TaskState::BLOCKED) {
        kernel::Scheduler::switch_away_from_terminating(*cur);
    }
#endif
    return ret;
}

// ── Boot-time clock capture ──────────────────────────────────────────────────
// ── Epoch-to-date conversion (no libc) ──────────────────────────────────────
static const uint16_t s_days_in_mon[12] = {31, 28, 31, 30, 31, 30,
                                           31, 31, 30, 31, 30, 31};

static bool is_leap(uint16_t y) {
    return (y % 4 == 0) && (y % 100 != 0 || y % 400 == 0);
}

/// @brief Convert wall-clock nanoseconds since epoch to a human-readable
///        date-time string: "YYYY-MM-DD hh:mm:ss:mmm".
/// @param buf    Output buffer (must be >= 24 bytes).
/// @param size   Buffer size.
/// @param wall_ns  Nanoseconds since 1970-01-01 00:00:00 UTC.
void format_datetime(char *buf, size_t size, uint64_t wall_ns) {
    if (!buf || size < 24)
        return;
    uint64_t total_sec = wall_ns / 1000000000ULL;
    uint32_t ms = static_cast<uint32_t>((wall_ns % 1000000000ULL) / 1000000ULL);

    // Break total_sec into date/time components
    // Days since epoch
    uint64_t d = total_sec / 86400ULL;
    uint64_t remaining_sec = total_sec % 86400ULL;
    uint16_t hh = static_cast<uint16_t>(remaining_sec / 3600ULL);
    uint16_t mm = static_cast<uint16_t>((remaining_sec % 3600ULL) / 60ULL);
    uint16_t ss = static_cast<uint16_t>(remaining_sec % 60ULL);

    // Year
    uint16_t year = 1970;
    while (true) {
        uint16_t days_this = is_leap(year) ? 366 : 365;
        if (d < days_this)
            break;
        d -= days_this;
        ++year;
    }

    // Month
    uint8_t mon = 0;
    for (; mon < 12; ++mon) {
        uint16_t dim = s_days_in_mon[mon];
        if (mon == 1 && is_leap(year))
            dim = 29;
        if (d < dim)
            break;
        d -= dim;
    }
    uint16_t day = static_cast<uint16_t>(d + 1); // 1-based

    // Format
    size_t pos = 0;
    auto put = [&](char c) {
        if (pos < size - 1)
            buf[pos++] = c;
    };
    auto putn = [&](uint64_t val, uint8_t digits) {
        char tmp[20];
        int ti = 0;
        if (val == 0)
            tmp[ti++] = '0';
        else {
            while (val > 0 && ti < 19) {
                tmp[ti++] = static_cast<char>('0' + (val % 10));
                val /= 10;
            }
        }
        while (ti < digits)
            tmp[ti++] = '0';
        for (int j = ti - 1; j >= 0; --j)
            put(tmp[j]);
    };
    putn(year, 4);
    put('-');
    putn(mon + 1, 2);
    put('-');
    putn(day, 2);
    put(' ');
    putn(hh, 2);
    put(':');
    putn(mm, 2);
    put(':');
    putn(ss, 2);
    put(':');
    putn(ms, 3);
    buf[pos] = '\0';
}

uint8_t kernel_stack[16_KiB] __attribute__((section(".boot_stack")));
