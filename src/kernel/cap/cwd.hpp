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

/// @file cwd.hpp
/// @brief Per-task working-directory state (issue #476 S4): cached
///        canonical path + packed VFSD handle/epoch.  VFSD owns path
///        resolution/policy; no kernel-VFS vnode state exists.

#include <types.hpp>
#include <kernel/nexios_config.h>

namespace kernel {
namespace cap {

/// @brief Packed working-directory handle/epoch: low 48 bits inode,
///        top 16 bits epoch (0 epoch = invalid/root-unset).
struct CwdState {
    char path[CONFIG_VFS_MAX_PATH]; ///< cached canonical path
    uint64_t handle;                ///< (epoch << 48) | (ino & 0xFFFF...)
};

inline uint64_t cwd_handle_ino(const CwdState &s) noexcept {
    return s.handle & 0x0000FFFFFFFFFFFFULL;
}
inline uint32_t cwd_handle_epoch(const CwdState &s) noexcept {
    return static_cast<uint32_t>((s.handle >> 48) & 0xFFFFULL);
}
inline void cwd_pack_handle(CwdState &s, uint64_t ino, uint32_t epoch) noexcept {
    s.handle = ((static_cast<uint64_t>(epoch) & 0xFFFFULL) << 48) |
               (ino & 0x0000FFFFFFFFFFFFULL);
}

/// @brief Initialise a task's cwd to "/".
void cwd_init(CwdState &state) noexcept;
/// @brief Copy cwd state (fork/clone).
void cwd_copy(const CwdState &src, CwdState &dst) noexcept;
/// @brief Clear cwd state.
void cwd_clear(CwdState &state) noexcept;
/// @brief Update the cached path + handle/epoch.
void cwd_set_handle(CwdState &state, const char *path,
                    uint64_t ino, uint32_t epoch) noexcept;

} // namespace cap
} // namespace kernel
