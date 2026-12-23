#pragma once

/*
 * NexIOS RTOS — Development Roadmap / Kernel Core
 * Copyright (C) 2026 Arnold Hasshold
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License, version 3, as
 * published by the Free Software Foundation.
 */

/// @file test_vfs_fixture.hpp
/// @brief Test-only VFSD-path fixture helpers (#476 S5-A): every helper
///        drives the retained S4 route/channel client against userspace
///        VFSD.  Default-OFF builds fail closed (no fake local fallback).

#include <types.hpp>
#include <kernel/nexios_config.h>
#include <kernel/cap/fd_table.hpp>
#include <kernel/ipc/vfs_types.hpp>
#include <kernel/ipc/vfs_channel_client.hpp>
#include <kernel/task/scheduler.hpp>
#include <kernel/task/task.hpp>
#include <test.hpp>
#include <kernel/test/test_isolate.hpp>

namespace kernel::test::fixture {

inline void mark() { kernel::test::mark_vfs_touched(); }

inline bool unlink(const char *path, bool rmdir = false) {
    mark();
#if CONFIG_VFS_SRV
    auto *task = Scheduler::current_task();
    if (task == nullptr) {
        return false;
    }
    return vfs_channel_client::unlink(*task, path, rmdir) == 0;
#else
    (void)path;
    (void)rmdir;
    return false;
#endif
}

inline bool mkdir(const char *path, uint16_t mode = 0755) {
    mark();
#if CONFIG_VFS_SRV
    auto *task = Scheduler::current_task();
    if (task == nullptr) {
        return false;
    }
    return vfs_channel_client::mkdir(*task, path, mode) == 0;
#else
    (void)path;
    (void)mode;
    return false;
#endif
}

inline bool exists(const char *path) {
    mark();
#if CONFIG_VFS_SRV
    auto *task = Scheduler::current_task();
    if (task == nullptr) {
        return false;
    }
    vfs::VfsStat st{};
    return vfs_channel_client::stat_path(*task, path, st) == 0;
#else
    (void)path;
    return false;
#endif
}

inline uint64_t write(const char *path, const uint8_t *data, uint64_t size) {
    mark();
#if CONFIG_VFS_SRV
    auto *task = Scheduler::current_task();
    if (task == nullptr) {
        return 0;
    }
    const int64_t fd =
        vfs_channel_client::open(*task, path,
                                 vfs::O_WRONLY | vfs::O_CREAT);
    if (fd < 0) {
        return 0;
    }
    auto *desc = task->fd_table.get(static_cast<int>(fd));
    uint64_t off = 0;
    if (desc != nullptr) {
        while (off < size) {
            uint64_t chunk = size - off;
            if (chunk > 4096) {
                chunk = 4096;
            }
            const int64_t n = vfs_channel_client::write(
                *desc, *task, data + off, chunk);
            if (n <= 0) {
                break;
            }
            off += static_cast<uint64_t>(n);
        }
    }
    task->fd_table.free(static_cast<int>(fd));
    return off == size ? size : 0;
#else
    (void)path;
    (void)data;
    (void)size;
    return 0;
#endif
}

inline int64_t read(const char *path, uint8_t *out, uint64_t cap) {
    mark();
#if CONFIG_VFS_SRV
    auto *task = Scheduler::current_task();
    if (task == nullptr) {
        return -1;
    }
    const int64_t fd =
        vfs_channel_client::open(*task, path, vfs::O_RDONLY);
    if (fd < 0) {
        return -1;
    }
    auto *desc = task->fd_table.get(static_cast<int>(fd));
    uint64_t off = 0;
    if (desc != nullptr) {
        while (off < cap) {
            uint64_t chunk = cap - off;
            if (chunk > 4096) {
                chunk = 4096;
            }
            const int64_t n = vfs_channel_client::read(
                *desc, *task, out + off, chunk);
            if (n <= 0) {
                break;
            }
            off += static_cast<uint64_t>(n);
        }
    }
    task->fd_table.free(static_cast<int>(fd));
    return static_cast<int64_t>(off);
#else
    (void)path;
    (void)out;
    (void)cap;
    return -1;
#endif
}

/// @brief Replace fd @p target in @p task with a fresh VFSD open of
///        @p path (used by loader std-fd repoint tests).  The original
///        target slot is released first.
inline bool open_into_task_fd(TaskControlBlock &task, int target,
                              const char *path, uint64_t flags) {
    mark();
#if CONFIG_VFS_SRV
    auto *caller = Scheduler::current_task();
    if (caller == nullptr) {
        return false;
    }
    const int64_t src_fd = vfs_channel_client::open(*caller, path, flags);
    if (src_fd < 0) {
        return false;
    }
    auto *src = caller->fd_table.get(static_cast<int>(src_fd));
    if (src == nullptr) {
        caller->fd_table.free(static_cast<int>(src_fd));
        return false;
    }
    task.fd_table.free(target);
    fd_share(*src, task.fd_table.fds[target]);
    task.fd_table.fds[target].used = true;
    caller->fd_table.free(static_cast<int>(src_fd));
    return true;
#else
    (void)task;
    (void)target;
    (void)path;
    (void)flags;
    return false;
#endif
}

} // namespace kernel::test::fixture
