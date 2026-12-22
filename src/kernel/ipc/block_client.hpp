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

/// @file block_client.hpp
/// @brief Kernel block-srv client home (issue #476 S4): declares the
///        48 B BlockRpc channel/geometry/transfer surface.  The S4
///        implementation remains in src/kernel/driver/block_srv.cpp until
///        the S5 closure; migrated callers include this header only.

#include <types.hpp>
#include <kernel/nexios_config.h>

namespace kernel::block_srv {

#if CONFIG_BLOCK_SRV

enum class BlockSrvOp : uint8_t {
    BIND = 0,
    GEOMETRY = 1,
    READ_BLOCK = 2,
    WRITE_BLOCK = 3,
    FLUSH = 4,
    DMA_MAP = 5,
    DMA_UNMAP = 6,
    LOOPBACK = 7,
    INJECT_MID_TRANSFER = 8,
    CAP_GET = 9,
    INJECT_IRQ_SKIP = 10,
};

enum class BlkBackend : uint8_t {
    NONE = 0,
    ATA_PIO = 1,
    VIRTIO_MMIO = 2,
};

struct BlockRpc {
    uint8_t op;
    uint8_t flags;
    uint16_t rsvd;
    uint32_t epoch;
    uint32_t owner_id;
    uint32_t owner_gen;
    uint64_t lba;
    uint64_t arg;
    uint32_t handle;
    uint16_t status_op;
    uint16_t status;
    uint64_t aux;
};

static_assert(sizeof(BlockRpc) == 48,
              "BlockRpc must be exactly the 48 B fast IPC payload");

inline constexpr uint64_t kBlockRegionPages = 4;
inline constexpr uint64_t kBlockQueueBytes = 0x1000;
inline constexpr uint64_t kBlockDataOffset = 0x1000;
inline constexpr uint64_t kBlockHdrOffset = 0x1200;
inline constexpr uint64_t kBlockStatusOffset = 0x1300;
inline constexpr uint64_t kBlockSectorSize = 512;
inline constexpr uint64_t kBlockLoopbackBytes = 512;
inline constexpr uint64_t kBlockIrqStatsOffset = 0x1400;
inline constexpr uint64_t kBlockIrqStatsMagic = 0x424C4B4952515354ULL;
inline constexpr uint64_t kBlockIrqStatsVersion = 1;

struct BlockIrqStats {
    uint64_t magic;
    uint64_t version;
    uint64_t irq_waits;
    uint64_t irq_completions;
    uint64_t irq_timeouts;
    uint64_t poll_fallbacks;
};

static_assert(sizeof(BlockIrqStats) == 48,
              "BlockIrqStats must fit the stats window");

void set_block_srv_pid(uint64_t pid);
uint64_t get_block_srv_pid();
bool block_srv_alive();
uint32_t block_srv_epoch();
void block_srv_bump_epoch();
void block_srv_on_restart(uint64_t pid);
void block_srv_note_dead_owner(uint32_t owner_id, uint32_t owner_gen);
[[nodiscard]] bool block_srv_rpc(const BlockRpc &req, BlockRpc &reply);
int64_t block_srv_fault_loopback();
int64_t block_srv_fault_nodomain();
int64_t block_srv_fault_irq_skip();
[[nodiscard]] bool block_srv_irq_stats(BlockIrqStats &out);
bool block_srv_bind();
uint64_t block_srv_sector_count();
uint64_t block_srv_sector_size();
BlkBackend block_srv_backend();
int64_t block_srv_read_sector(uint64_t lba, uint8_t *buffer);
int64_t block_srv_write_sector(uint64_t lba, const uint8_t *buffer);

#endif // CONFIG_BLOCK_SRV

} // namespace kernel::block_srv

namespace kernel {
namespace block_client = block_srv;
} // namespace kernel
