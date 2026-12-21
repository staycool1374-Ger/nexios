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

/// @file vfs_backend_io.hpp
/// @brief Bounded VFS backend staging/render (issue #517 Option C).
///        Kernel-side RAW byte transport into a caller-supplied bounded
///        destination (shared staging window or kernel-private LOCAL
///        stage): initrd cpio index slices, FAT32 dir/chain, ramdisk
///        dir/span, procfs render with exact length. Everything is
///        `#if CONFIG_VFS_SRV` (OFF emits no symbols).

#include <types.hpp>
#include <kernel/nexios_config.h>

namespace kernel::vfs_srv {
enum class VfsBackend : uint8_t;
}

namespace kernel::vfs_backend_io {

#if CONFIG_VFS_SRV

/// @brief Stage an immutable initrd image slice into dst (bounded).
/// @return true with out_len == size on success.
bool stage_initrd(uint64_t img_off, uint64_t size, uint8_t *dst,
                  uint64_t cap, uint64_t &out_len);

/// @brief Stage BPB + first root-dir cluster for FAT32.
bool stage_fat32_dir(uint8_t *dst, uint64_t cap, uint64_t &out_len);

/// @brief Stage a FAT32 cluster chain slice contiguously (mechanical
///        walk; PD validates length against its dirent).
bool stage_fat32_chain(uint32_t start_cluster, uint64_t file_size,
                       uint64_t skip, uint64_t want, uint8_t *dst,
                       uint64_t cap, uint64_t &out_len);

/// @brief Stage a ramdisk byte span contiguously at dst head.
bool stage_ramdisk_span(uint64_t start_block, uint64_t file_size,
                        uint64_t offset, uint64_t size, uint8_t *dst,
                        uint64_t cap, uint64_t &out_len);

/// @brief Stage the ramdisk superblock + directory region (blocks 0..10).
bool stage_ramdisk_dir(uint8_t *dst, uint64_t cap, uint64_t &out_len);

/// @brief Stage the compact cpio index (cached once per epoch) into dst.
bool stage_cpio_index(uint8_t *dst, uint64_t cap, uint64_t &out_len);

/// @brief Stage a /proc render via kernel VnodeOps into dst; out_len is
///        the exact rendered length (bounded by cap; fail-closed when the
///        render exceeds cap).
bool stage_procfs_path(const char *path, uint8_t *dst, uint64_t cap,
                       uint64_t &out_len);

/// @brief Stage a /proc render by shared index (VFS_PROC_*).
bool stage_procfs_render(uint64_t idx, uint8_t *dst, uint64_t cap,
                         uint64_t &out_len);

/// @brief Exact rendered length of a /proc path (bounded by cap).
bool procfs_rendered_length(const char *path, uint64_t cap,
                            uint64_t &out_len);

/// @brief Backend-namespace staging for a path-based control op:
///        INITRD → cpio index, FAT32 → dir, RAMDISK → dir, PROCFS →
///        render(path), TMPFS/DEVFS/PIPE → nothing to stage (out_len 0).
/// @param backend Backend (see vfs_srv::VfsBackend values).
/// @param path    Path/name (used by PROCFS and for bounded validation).
bool stage_dir_region(uint8_t backend, const char *path, uint8_t *dst,
                      uint64_t cap, uint64_t &out_len);

/// @brief Drop the per-epoch cpio index cache (snapshot reset).
void snapshot_reset();

#endif // CONFIG_VFS_SRV

} // namespace kernel::vfs_backend_io
