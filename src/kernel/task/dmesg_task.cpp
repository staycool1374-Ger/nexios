/*
 * NexIOS RTOS — Kernel Log Consumer Task
 * Asynchronously drains dmesg ring buffer to UART with structured formatting.
 */

/// @file dmesg_task.cpp
/// @brief Dmesg consumer task: drains ring-buffer log entries to UART.

#include <kernel/task/dmesg_task.hpp>
#include <kernel/log/dmesg.hpp>
#include <kernel/nexios_config.h>
#include <kernel/arch/serial.hpp>
#include <kernel/log/console_client.hpp>
#include <kernel/task/scheduler.hpp>
#include <kernel/sync/sync_errors.hpp>
#include <kernel/vfs/vfs_errors.hpp>
#include <kernel/memory/mempool_errors.hpp>
#include <kernel/task/scheduler_errors.hpp>
#include <kernel/ipc/ipc_errors.hpp>
#include <kernel/syscall/syscall_errors.hpp>
#include <kernel/log/console_tx.hpp> // issue #718 background safe point
#include <string.hpp>
#if CONFIG_LOG_SRV
#include <kernel/log/log_srv.hpp>
#endif

namespace kernel::task {

void dmesg_task_main() {
    log::LogEntry entry{};
    char buf[log::DMESG_RENDER_CAP];

    while (true) {
        // Issue #718: background safe point - drain deferred console bytes
        // (no locks held in task context; no-op when empty or unsafe).
        log::console_flush_safe_point();
        arch::pause();
        while (log::DmesgService::instance().pop(entry)) {
            // Canonical issue-#234 line format via the single renderer.
            log::format_dmesg_entry(buf, sizeof(buf), entry);
            console_client::wire_write(buf, strlen(buf));
#if CONFIG_LOG_SRV
            // F16 (#569): one-way NONBLOCK sink forward - a counted drop,
            // never a block (S7); counters only, no dmesg push from here
            // (S8). The ring content is consumed by this loop exactly as
            // before; the forward is a mirror, not a second consumer.
            (void)log_srv::push_record(entry);
#endif

            for (int i = 0; i < 100; ++i)
                arch::pause();
        }

        kernel::Scheduler::reschedule();
    }
}

} // namespace kernel::task