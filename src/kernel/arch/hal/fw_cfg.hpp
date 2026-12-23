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

/// @file fw_cfg.hpp (clean S4 home)
/// @brief QEMU fw_cfg boot-discovery probe (issue #394 Slice B; retained
/// home #476 S5-A `arch/boot_discovery.cpp`). Read-only signature and
/// file-directory discovery for `etc/ramfb`; no device programming or DMA
/// (console PD owns fw_cfg writes).

#include <types.hpp>
#include <kernel/nexios_config.h>

#if !defined(CONFIG_ARCH_X86_64)

#include <kernel/memory/address.hpp>

namespace arch {

// QEMU virt fw_cfg MMIO base: per-arch (DTB-proven — the aarch64 and
// riscv64 virt machines place it differently).
// aarch64 `virt`: fw-cfg@9020000. riscv64 `virt`: fw-cfg@10100000,
// inside the UART's 2MB Device leaf (no extra boot leaf needed).
#if defined(CONFIG_ARCH_AARCH64)
inline constexpr uint64_t FW_CFG_MMIO_BASE = 0x09020000ULL;
#else
inline constexpr uint64_t FW_CFG_MMIO_BASE = 0x10100000ULL;
#endif
// Register offsets (MMIO layout).
inline constexpr uint64_t FW_CFG_DATA = 0x00;     // u8 PIO data (advances)
inline constexpr uint64_t FW_CFG_SELECTOR = 0x08; // u16 BE file selector
inline constexpr uint64_t FW_CFG_DMA = 0x10;      // u64 BE DMA address
// Well-known selectors.
inline constexpr uint16_t FW_CFG_SIG = 0x0000;      // "QEMU" (4 bytes)
inline constexpr uint16_t FW_CFG_FILE_DIR = 0x0019; // file directory
// Bounds.
inline constexpr uint32_t FW_CFG_MAX_DIR_FILES = 128;

/// @brief fw_cfg MMIO virtual base (HHDM alias / identity, same convention
/// as virtio_mmio_virt()).
inline uint64_t fw_cfg_virt() {
#if defined(CONFIG_ARCH_AARCH64)
    return kernel::HHDM_OFFSET + FW_CFG_MMIO_BASE;
#elif defined(CONFIG_ARCH_RISCV64)
    return FW_CFG_MMIO_BASE; // identity L0[0] window covers MMIO
#else
    return 0;
#endif
}

/// @brief Byte-swap helpers to big-endian wire order (constexpr-safe).
inline constexpr uint16_t fw_cfg_be16(uint16_t v) {
    return static_cast<uint16_t>(((v & 0xFFU) << 8) | ((v >> 8) & 0xFFU));
}
inline constexpr uint32_t fw_cfg_be32(uint32_t v) {
    return __builtin_bswap32(v);
}
inline constexpr uint64_t fw_cfg_be64(uint64_t v) {
    return __builtin_bswap64(v);
}

} // namespace arch

namespace kernel::fwcfg {

/// @brief Probe for QEMU fw_cfg ("QEMU" signature read-back).
/// @return true when the device answers.
bool fw_cfg_probe();

/// @brief Find a file in the fw_cfg directory by exact name.
/// @param name NUL-terminated file name (matched exactly, bounded).
/// @param selector Receives the file selector on success.
/// @return true on success.
bool fw_cfg_find_file(const char *name, uint16_t &selector);

/// @brief True when fw_cfg advertises the `etc/ramfb` file (read-only).
bool discovery_ramfb_present();


} // namespace kernel::fwcfg

#endif // !CONFIG_ARCH_X86_64
