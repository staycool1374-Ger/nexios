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

/// @file fd_table.hpp
/// @brief Per-task file-descriptor table (issue #476 S4): fd kinds
///        (CHANNEL, PIPE_CHANNEL, DEV_*, TIMERFD), channel cap/gen/epoch/
///        owner/offset/refcount, and local lseek/fstat/fcntl/dup/fork.
///        No path resolution, backend dispatch or policy lives here — those
///        belong to VFSD (userspace/vfsd.c).  Implementation lives in
///        src/kernel/cap/cap.cpp.

#include <types.hpp>
#include <kernel/nexios_config.h>
#include <kernel/ipc/vfs_types.hpp>
#include <string.hpp>
#include <kernel/core/global_state.hpp>
#include <kernel/memory/checked_ptr.hpp>

namespace kernel {
namespace errors {
enum VfsError : uint64_t;
}
namespace vfs {
struct Vnode;
}
namespace cap {

/// @brief Capacity of one task's fd table (CONFIG_MAX_FDS = 32).
inline constexpr size_t kMaxFds = CONFIG_MAX_FDS;

/// @brief Descriptor kinds owned by the kernel fd table.
enum class FdKind : uint8_t {
    NONE = 0,         ///< unused/plain kernel-vnode fallback
    CHANNEL = 1,      ///< VFSD per-open channel (cap/gen/epoch/offset)
    PIPE_CHANNEL = 2, ///< anonymous pipe endpoint channel
    DEV_NULL = 3,     ///< /dev/null special fd
    DEV_TTY = 4,      ///< /dev/tty / stdio special fd
    DEV_CONSOLE = 5,  ///< /dev/console special fd
    DEV_KBD = 6,      ///< /dev/kbd special fd
    DEV_RANDOM = 7,   ///< /dev/random special fd
    TIMERFD = 8,      ///< POSIX timerfd special fd
};

/// @brief Per-channel fd metadata (VFSD channel capability binding).
struct ChannelFd {
    uint64_t cap = 0;      ///< channel capability handle (or PD handle)
    uint64_t offset = 0;   ///< shared read/write offset
    uint32_t gen = 0;      ///< channel generation
    uint32_t epoch = 0;    ///< channel epoch
    uint32_t owner_id = 0; ///< channel owner task id
    uint32_t owner_gen = 0;///< channel owner task generation
    uint32_t refcount = 0; ///< shared descriptor references
    uint32_t rsvd = 0;     ///< reserved (zero)
};

/// @brief One descriptor slot (32 bytes; layout pinned).
struct FileDescription {
    vfs::Vnode *vnode; ///< legacy kernel-local vnode (S5 removal)
    uint64_t offset;   ///< current read/write offset
    uint64_t flags;    ///< open flags (e.g. O_NONBLOCK)
    bool used;         ///< descriptor slot in use
    uint8_t kind;      ///< FdKind value
#if CONFIG_VFS_SRV
    /// @brief PD open-description pool id (1-based; 0 = none) at offset 28
    ///        in the existing padding. ON-only so the OFF layout is stable.
    uint32_t open_id;
#endif
};

static_assert(sizeof(FileDescription) == 32,
              "FileDescription layout must stay 32 bytes");
static_assert(__builtin_offsetof(FileDescription, used) == 24,
              "FileDescription::used must stay at offset 24");
static_assert(__builtin_offsetof(FileDescription, kind) == 25,
              "FileDescription::kind must stay at offset 25");
#if CONFIG_VFS_SRV
static_assert(__builtin_offsetof(FileDescription, open_id) == 28,
              "FileDescription::open_id must sit at offset 28 (padding)");
#endif

/// @brief fd field access helpers.
static inline vfs::Vnode *fd_vnode(const FileDescription &fd) noexcept {
    return fd.vnode;
}
static inline uint8_t fd_kind_of(const FileDescription &fd) noexcept {
    return fd.kind;
}
static inline void fd_set_kind(FileDescription &fd, FdKind kind) noexcept {
    fd.kind = static_cast<uint8_t>(kind);
}
static inline bool fd_is_kind(const FileDescription &fd, FdKind kind) noexcept {
    return fd.kind == static_cast<uint8_t>(kind);
}
static inline bool fd_is_channel(const FileDescription &fd) noexcept {
    return fd.kind == static_cast<uint8_t>(FdKind::CHANNEL) ||
           fd.kind == static_cast<uint8_t>(FdKind::PIPE_CHANNEL);
}
static inline bool fd_is_kernel_kind(const FileDescription &fd) noexcept {
    // Legacy kernel-vnode descriptors (devfs/timerfd/stdio/pipe) carry a
    // vnode until S5 re-homes them to FdKind special descriptors.
    return fd.vnode != nullptr || fd.kind != 0;
}

static inline void fd_set_local_node(FileDescription &fd, void *node) noexcept {
    fd.vnode = static_cast<vfs::Vnode *>(node);
}
static inline void *fd_local_node(const FileDescription &fd) noexcept {
    return fd.vnode;
}

/// @brief Per-task file-descriptor table.
struct FdTable {
    FileDescription fds[kMaxFds] = {}; ///< Fixed descriptor array.

    FdTable() { __builtin_memset(fds, 0, sizeof(fds)); }

    /// @brief Allocate a free fd slot.
    /// @return The fd index, or VFS_INVALID if full.
    int alloc();
    /// @brief Allocate a fd slot with error code.
    errors::VfsError alloc_err(int &out_fd);
    /// @brief Release a descriptor slot (close path; allows async IPC).
    void free(int file_descriptor);
    /// @brief Release a descriptor slot with error code.
    errors::VfsError free_err(int file_descriptor);
    /// @brief Look up a live descriptor by index.
    FileDescription *get(int file_descriptor);
    /// @brief Look up a live descriptor with error code.
    errors::VfsError get_err(int file_descriptor, FileDescription *&out_fd);
};

/// @brief Install a kernel-local vnode fd entry (open_id = 0).
void fd_install_kernel(FileDescription &desc, void *vnode, uint64_t flags);
/// @brief Share one descriptor (dup/fork/thread clone) with refcount bump.
void fd_share(const FileDescription &src, FileDescription &dst);
/// @brief Release one fd (PD-backed route close or kernel vnode close).
void fd_release(FdTable &table, int fd, bool allow_ipc);
/// @brief Loader cleanup: close the vnode op + tracker/fd clear WITHOUT a
///        vnode refcount decrement (std-fd shared /dev/tty discipline).
void fd_release_noref(FdTable &table, int fd);

/// @brief Copy every live descriptor from parent to child (fork/clone).
void fd_fork_copy(const FdTable &parent, FdTable &child);

/// @brief Local lseek (updates the descriptor offset; no backend RPC).
/// @return new offset >= 0, or negative -errno.
int64_t fd_local_lseek(FdTable &table, int fd, int64_t offset, int whence);
/// @brief Local fstat for special/plain descriptors (no backend RPC).
bool fd_local_fstat(const FdTable &table, int fd, vfs::VfsStat &out);
/// @brief Local fcntl (F_GETFL/F_SETFL subset).
/// @return >= 0 result, or negative -errno.
int64_t fd_local_fcntl(FdTable &table, int fd, uint64_t cmd, uint64_t arg);
/// @brief Local dup (shares descriptor, returns new fd or -EMFILE).
int fd_local_dup(FdTable &table, int old_fd);
/// @brief Local dup2 (target occupied is closed first; old == new no-op).
int fd_local_dup2(FdTable &table, int old_fd, int new_fd);

} // namespace cap
} // namespace kernel
