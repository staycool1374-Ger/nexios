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

/// @file net_client.hpp
/// @brief Kernel net-PD ring client (issue #476 S3): bounded packet
///        RX/TX SPSC rings + shared packet window, epoch validation, and
///        no register/device access.  Implementation lives in
///        src/kernel/ipc/ipc.cpp.
///
/// Wire mirror: userspace/driver_lib.h holds the byte-for-byte matching
/// C constants/structs (keep in sync).  The client only touches the SDF
/// SHM rings + DMA_REGION shared window through their HHDM aliases; the
/// net PD owns all virtio MMIO/queue programming.

#include <types.hpp>
#include <kernel/nexios_config.h>

namespace kernel {
namespace net_client {

/// @brief Maximum raw Ethernet frame bytes carried by one packet slot.
inline constexpr uint64_t kMaxPacketBytes = 2048;
/// @brief SHM packet-ring element size (NetPacketDesc is 8 bytes).
inline constexpr uint64_t kRingElemSize = 8;
/// @brief Packet slots per direction; also the bounded in-flight limit.
inline constexpr uint64_t kRingMaxInFlight = 8;
/// @brief Shared packet slot size (4096 B; holds virtio-net hdr + frame).
inline constexpr uint64_t kSlotBytes = 4096;
/// @brief Offset of the Ethernet frame inside one slot (after the 12 B
///        virtio-net header area).
inline constexpr uint64_t kFrameOffset = 12;

/// @brief Shared packet window layout (27 pages = 110592 B).
///        page 0          shared header/status
///        pages 1..8      virtio-net RX DMA buffers (8 slots)
///        pages 9..16     RX delivery slots consumed by the kernel
///        pages 17..24    TX slots (kernel -> net PD -> device)
///        page 25         RX virtqueue (desc/avail/used)
///        page 26         TX virtqueue (desc/avail/used)
inline constexpr uint64_t kWindowPages = 27;
inline constexpr uint64_t kWindowBytes = kWindowPages * 4096ULL;
inline constexpr uint64_t kWindowHeaderOffset = 0x0000ULL;
inline constexpr uint64_t kWindowRxDmaOffset = 0x1000ULL;
inline constexpr uint64_t kWindowRxDeliveryOffset = 0x9000ULL;
inline constexpr uint64_t kWindowTxOffset = 0x11000ULL;
inline constexpr uint64_t kWindowRxQueueOffset = 0x19000ULL;
inline constexpr uint64_t kWindowTxQueueOffset = 0x1A000ULL;

/// @brief Shared ring element shape (matches userspace/driver_lib.h
///        struct net_packet_desc byte-for-byte).
struct NetPacketDesc {
    uint16_t slot = 0;  ///< 0..kRingMaxInFlight-1 shared-window slot
    uint16_t len = 0;   ///< frame bytes (<= kMaxPacketBytes)
    uint32_t flags = 0; ///< reserved (zero)
};
static_assert(sizeof(NetPacketDesc) == kRingElemSize,
              "NetPacketDesc must fit the 8-byte SHM ring element");

/// @brief Shared window header/status (matches userspace/driver_lib.h
///        struct net_shared_header byte-for-byte).
struct NetSharedHeader {
    uint64_t magic = 0;
    uint64_t version = 0;
    uint64_t ready = 0;
    uint64_t flags = 0;
    uint8_t mac[6] = {};
    uint8_t pad[2] = {};
    uint64_t rx_packets = 0;
    uint64_t tx_packets = 0;
    uint64_t rx_dropped = 0;
    uint64_t tx_dropped = 0;
    uint64_t errors = 0;
};
static_assert(sizeof(NetSharedHeader) == 80,
              "NetSharedHeader wire size must stay 80 bytes");
inline constexpr uint64_t kWindowMagic = 0x4E455457494E444FULL;
inline constexpr uint64_t kWindowVersion = 1;

/// @brief Task-context bind/rebind of the net-PD tagged caps for the
///        current proxy epoch.  Validates all six NET caps and the live
///        ring/window headers; never programs a device register.
bool ensure_bound() noexcept;

/// @brief Enqueue one raw Ethernet frame for the net PD.  Bounded:
///        rejects oversized frames, fails closed past the in-flight
///        limit, never blocks.  Returns false when no live channel.
bool tx_send(const uint8_t *data, size_t len) noexcept;

/// @brief Dequeue one received frame from the RX delivery ring.
///        Returns false when the channel is unbound/empty/invalid.
bool rx_poll(uint8_t *buf, size_t &len) noexcept;

/// @brief Read the PD-published MAC address from the shared header.
bool mac(uint8_t out[6]) noexcept;

/// @brief True when the TX/RX ring channel is live for the epoch.
bool tx_live() noexcept;
bool rx_live() noexcept;

/// @brief Lifetime dropped-frame / epoch-reject counters.
uint64_t tx_dropped() noexcept;
uint64_t rx_dropped() noexcept;
uint64_t shm_epoch_rejects() noexcept;

} // namespace net_client
} // namespace kernel
