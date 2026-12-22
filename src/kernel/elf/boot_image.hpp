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

/// @file boot_image.hpp
/// @brief Linked boot-image access (issue #476 S4): uniform linker symbols
///        `_binary_initrd_cpio_start/_end` (objcopy from src/meson.build,
///        no arch C++ hooks), bounded initrd lookup/copy for ELF/VFSD
///        handoff, and fail-closed rejection above the configured budget.
///        Implementation lives in src/kernel/elf/elf_loader.cpp.

#include <types.hpp>
#include <kernel/nexios_config.h>

namespace kernel {
namespace boot_image {

/// @brief Pointer to the linked initrd image start (may be non-null with
///        zero size on an empty image).
const uint8_t *initrd_start() noexcept;
/// @brief Pointer one byte past the linked initrd image end.
const uint8_t *initrd_end() noexcept;
/// @brief Linked initrd byte size.
uint64_t initrd_size() noexcept;
/// @brief True when the linked image exceeds CONFIG_VFS_INITRD_MAX_BYTES
///        (fail-closed: no chunks handed to VFSD/ELF).
bool initrd_oversize() noexcept;
/// @brief Number of 2 MiB chunks needed (0 when empty/oversize).
uint64_t initrd_chunk_count() noexcept;
/// @brief Byte size of chunk @p index (pages not rounded here), or 0.
uint64_t initrd_chunk_size(uint64_t index) noexcept;
/// @brief Copy [@p offset, @p offset+@p len) from the initrd image into
///        @p dst.  Fail-closed on oversize/out-of-range/null dst.
bool copy_initrd(uint64_t offset, uint8_t *dst, uint64_t len) noexcept;

} // namespace boot_image
} // namespace kernel
