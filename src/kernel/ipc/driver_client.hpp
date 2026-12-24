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

/// @file driver_client.hpp
/// @brief Driver PD role table (issue #48): per-role PID cell, epoch,
///        liveness, tombstone drain, and the validated server RPC.
///        Single bounded table (one entry per PdRole); no per-role copies
///        of epoch/validation logic. Role-table bodies live in driver_pds.cpp;
///        boot/driver-registry helpers live in driver/driver.cpp and
///        driver/virtio_net.cpp until S5.

#include <types.hpp>
#include <kernel/nexios_config.h>
#include <kernel/task/boot_sdf.hpp>

namespace kernel {
namespace driver_client {

/// @brief 48 B wire budget shared with the driver PDs (mirrors the
/// timer-srv TimerRpc budget; see userspace/driver_pd.h).
struct DriverRpc {
    uint8_t op;
    uint8_t flags;
    uint16_t rsvd;
    uint32_t epoch;
    uint32_t owner_id;
    uint32_t owner_gen;
    uint64_t arg0;
    uint64_t arg1;
    uint64_t arg2;
    uint16_t status_op;
    uint16_t status;
    uint32_t rsvd2;
};

static_assert(sizeof(DriverRpc) <= 48,
              "DriverRpc must fit the 48 B fast IPC payload");

/// @brief Bounded wait budget for one kernel→PD RPC (coarse ticks).
/// Fail-closed -EAGAIN past this; never parks a kernel task forever.
inline constexpr uint64_t kRpcGuardTicks = 5000;

/// @brief Driver RPC ops shared with userspace/driver_pd.h (issue #51
///        step-c: kernel→PD BIND carries cap handles, WRITE carries TX;
///        step-c-prime: MAP_SHM carries the TX-ring FrameCap handle).
///        Named constants only — no raw op numbers at call sites.
enum class DrvOp : uint8_t {
    BIND = 0,
    READ = 1,
    WRITE = 2,
    POLL = 3,
    MODE_SET = 4,
    PRESENT = 5,
    MAP_SHM = 6,
    MAP_STATUS = 7,
    CONSOLE_MODE = 8,
    BIND_FRAME = 9,
    RTC_EPOCH = 10, ///< rtc-pd→timer-srv epoch feed rendezvous (issue #194)
    RTC_READ = 11,  ///< polled wall-clock read (rtc-pd serves, issue #194)
    BIND_CAP = 12,  ///< tagged multi-cap descriptor conveyance (#476 S1)
    FLUSH = 13,     ///< bounded TX-ring drain/ack (#476 S1)
};

/// @brief Tagged multi-cap BIND_CAP descriptor (issue #476 S1): carries
///        index/tag/kind/handle/phys/size/vector/pci_bdf/msix_entry plus
///        the validated-RPC header.  Mirrored byte-for-byte in
///        userspace/driver_pd.h.
struct DriverCapDesc {
    uint8_t op = 0;          ///< DRV_OP_BIND_CAP
    uint8_t index = 0;       ///< row index in the SDF row
    uint8_t tag = 0;         ///< CapTag value
    uint8_t kind = 0;        ///< CapKind value
    uint16_t vector = 0;     ///< IRQ vector / MSI-X entry
    uint16_t rsvd = 0;       ///< reserved (zero)
    uint32_t epoch = 0;      ///< proxy epoch
    uint32_t owner_id = 0;   ///< requester task id
    uint32_t owner_gen = 0;  ///< requester generation
    uint32_t pci_bdf = 0;    ///< packed PCI BDF
    uint16_t msix_entry = 0; ///< MSI-X table entry index
    uint16_t rsvd2 = 0;      ///< reserved (zero)
    uint64_t handle = 0;     ///< encoded user cap handle
    uint64_t phys = 0;       ///< MMIO base / SHM-DMA phys (0 if n/a)
    uint64_t size = 0;       ///< byte size (ring bytes / window size)
};

static_assert(sizeof(DriverCapDesc) <= CONFIG_IPC_MAX_MSG_SIZE,
              "DriverCapDesc must fit the IPC message payload");

/// @brief Per-pass render budget enforced by the console PD (mirrors
///        userspace/driver_pd.h CONSOLE_CELLS_PER_PASS).
inline constexpr uint64_t kConsoleCellsPerPass = 320;

/// @brief Console PD render counters (issue #51): mirrors
///        userspace/driver_pd.h `struct console_status` byte-for-byte.
///        The kernel reads the PD-published page through the HHDM alias.
struct ConsoleStatus {
    uint64_t rendered_cells;
    uint64_t pass_max_cells;
    uint64_t passes;
    uint64_t rejected;
    uint64_t dropped_full;
    uint64_t mode_w;
    uint64_t mode_h;
    uint64_t pitch;
    uint64_t bpp;
    uint64_t cols;
    uint64_t rows;
    uint64_t cursor_row;
    uint64_t scanout_mapped;
    uint64_t status_mapped;
    uint64_t ring_mapped;
};

/// @brief Empty→nonempty TX-ring notify value (issue #51 step-c-prime):
/// the kernel producer signals the serial PD after pushing into an empty
/// ring. Kept as the legacy non-recv Notify poke; the bounded idle-wait
/// backstop is the liveness guarantee (#750).
inline constexpr uint64_t kSerialTxNotify = 0x5458;

/// @brief Zero-payload driver-PD wake message type (#750): posted from
/// task context on ring empty->nonempty so an idle PD wakes promptly;
/// bounded idle timeout remains the liveness backstop.
inline constexpr uint64_t kPdWakeMessage = 0x40000010ULL;

/// @brief Record the PID of a driver PD role.
void set_pd_pid(sdf::PdRole role, uint64_t pid);
/// @brief Get the recorded PID (0 when unset).
uint64_t get_pd_pid(sdf::PdRole role);
/// @brief True when a wake may be posted from the current context (#750):
///        current task != null, IF=1, not in ISR, scheduler lock not held,
///        no spinlock held.  Mirrors the serial client context predicate.
bool wake_allowed() noexcept;
/// @brief Post the fixed zero-payload wake message to @p role's PD from
///        task context (validates role_pid/role_alive/task identity and
///        sets priority = current task priority).  Never blocks; sends
///        via IPC::send NONBLOCK.  Returns true when accepted.
bool pd_wake(sdf::PdRole role) noexcept;
/// @brief Lifetime wake-message counters (#750 diagnostics).
uint64_t wake_sent() noexcept;
uint64_t wake_failed() noexcept;
/// @brief True when the role's PD is live (present, not TERMINATED/REAPED).
bool pd_alive(sdf::PdRole role);
/// @brief Proxy epoch (bumped on restart / snapshot reset / boot table).
uint32_t pd_epoch();
/// @brief Bump the epoch and purge tombstones (restart path).
void pd_bump_epoch();
/// @brief Supervisor hook: record a restart (store pid, bump epoch).
void pd_on_restart(sdf::PdRole role, uint64_t pid);
/// @brief Teardown hook: latch a dead owner's id+generation (lock-free).
void pd_note_dead_owner(uint32_t owner_id, uint32_t owner_gen);
/// @brief Validated RPC to a driver PD: epoch/owner-validated reply.
/// @return true with *reply filled on a validated reply, false fail-closed.
[[nodiscard]] bool pd_rpc(sdf::PdRole role, const DriverRpc &req,
                          DriverRpc &reply);

/// @brief BIND a driver PD, conveying all composed tagged caps via
///        bounded BIND_CAP descriptors (#476 S1; index/tag/kind/handle/
///        phys/size/vector/pci_bdf/msix_entry).  Task context only.
/// @return true when every descriptor was acknowledged, false fail-closed.
[[nodiscard]] bool pd_bind_caps(sdf::PdRole role);

/// @brief BIND a driver PD, conveying its composed cap handles (issue #51
///        step-c).  #476 S1: forwards to pd_bind_caps (tag-based).  The
///        legacy single-cap BIND wire remains for fb-pd/old PDs accessed
///        through their dedicated binds.
/// @return true on a validated BIND reply, false fail-closed (PD keeps
///         BIND-only behavior; kernel keeps the raw path).
[[nodiscard]] bool pd_bind(sdf::PdRole role);

/// @brief BIND the RTC PD, conveying the timer-srv rendezvous (issue #194):
/// BIND args carry the composed cap handle (arg0), the timer-srv PID
/// (arg1, 0 = server absent — PD stays in RTC_NEVER degrade), and the
/// timer wire version (arg2). After BIND, rtc-pd pushes DRV_OP_RTC_EPOCH
/// to the server PID and serves DRV_OP_RTC_READ; idempotent per epoch,
/// fail-closed false when the role is dead (kernel keeps its RTC path).
/// @return true on a validated BIND reply.
[[nodiscard]] bool pd_bind_rtc();
/// @brief Command the RTC PD to (re-)push its epoch feed (issue #194):
/// sends DRV_OP_RTC_EPOCH to the rtc-pd role (bounded, fail-closed).
/// The PD answers by pushing a TimerRpc ANCHOR_PUSH feed to the timer-srv
/// PID from its last BIND. Task context only (never the tick path —
/// restart_stale_daemons runs in scheduler_tick).
/// @return true when the PD acknowledged.
[[nodiscard]] bool pd_rtc_push_epoch();

/// @brief Convey the SDF-composed SHM TX-ring FrameCap to a driver PD
/// (issue #51 step-c-prime): MAP_SHM request args carry the ring handle
/// (arg0 = encoded FrameCap handle, arg1 = page count, arg2 = element
/// size) so the PD can SYS_FRAME_MAP it once (idempotent re-MAP on
/// restart re-derives; a changed handle unmaps first, fail-closed).
/// Requires the role row to carry an SHM spec at index 1 (knob-gated).
/// @return true on a validated MAP_SHM reply, false fail-closed.
[[nodiscard]] bool pd_bind_shm(sdf::PdRole role);

#if CONFIG_SERIAL_TX_SHM
/// @brief Push console bytes into the serial TX SHM ring (issue #51
///        step-c-prime): packs 7 bytes per 8 B element, drops (counted)
///        past a full ring — the print path never blocks — and NOTIFYs
///        the PD on empty→nonempty (the PD's 1-tick poll is the liveness
///        backstop, so a lost notify costs latency only).
/// @return true when the ring channel is live (caller skips the raw
///         path, even when bytes dropped — duplication would garble,
///         counted loss is the documented backpressure); false when no
///         live ring (knob off / uncomposed / PD dead) so the caller
///         falls back to the 51c/raw path.
bool serial_tx_write(const char *data, uint64_t len);
/// @brief Lifetime dropped-byte counter (backpressure evidence).
uint64_t serial_tx_dropped();
/// @brief Lifetime ring-epoch reject counter (issue #567, F14 D5 peer
/// rebind): batches refused because the header epoch moved past the
/// bound epoch, forcing exactly one re-resolve. Shared serial + console
/// counter (diagnostics only, never an invariant input).
uint64_t shm_epoch_rejects();
/// @brief Quiesce hook for exact producer tests (issue #51 QE finding):
///        sets/clears the live ring's drain_hold word so the PD skips
///        pops while held — drop accounting is then exact.  Fail-closed
///        false when no live ring (same resolve as the write path).
///        Test-only: never called on the print path.
/// @param hold nonzero holds the drain, zero releases it.
/// @return true when the hold word was written.
bool serial_tx_test_hold(bool hold);
/// @brief Producer-resolved ring phys (issue #51): the phys backing the
///        last successful serial_tx_resolve, 0 when unusable.  Test-only:
///        lets exact tests address the SAME ring the producer writes,
///        even when the SDF record moved (e.g. an in-test compose on a
///        fixture task republishes the record without touching the
///        producer's epoch-pinned cache).
/// @return ring phys or 0.
uint64_t serial_tx_test_phys();
#endif

#if CONFIG_DRIVER_PD_FB
/// @brief Bind the console PD (issue #476 S2): BIND_CAP conveys every
///        tagged FB cap (CONSOLE_RING, CONSOLE_STATUS, SCANOUT chunks,
///        arch transport caps); CONSOLE_MODE finalizes the bind with
///        topology geometry (or zeros for PD-probed virtio-gpu).
///        Idempotent per epoch; fail-closed false when the role is dead,
///        the row lacks scanout caps, or the PD answers a typed error.
/// @return true when the console channel is live.
[[nodiscard]] bool pd_bind_console();
/// @brief Push console text into the PD ring (delegates to
///        console_client): packs 7 bytes per 8 B element and drops
///        (counted) past a full ring — never blocks.
///        Requires a successful pd_bind_console() for this epoch.
/// @param data Text bytes.
/// @param len  Byte count.
/// @return Bytes accepted (<= len); 0 when no live channel.
uint64_t console_write(const char *data, uint64_t len);
/// @brief Copy the PD-published render counters (HHDM alias read).
/// @param out Receives the counters.
/// @return true when the status page is mapped (channel live).
bool console_status(ConsoleStatus &out);
/// @brief Quiesce hook for exact bounded-render tests (mirrors the serial
///        hook): nonzero holds the PD drain, zero releases it.
/// @param hold Nonzero holds.
/// @return true when the hold word was written.
bool console_test_hold(bool hold);
/// @brief Console ring phys actually bound by the client (0 unusable).
/// @return Ring physical base or 0.
uint64_t console_test_ring_phys();
/// @brief Force one PD loop pass (PRESENT RPC): the PD drains the ring
///        before serving a request, so a successful reply means at least
///        one bounded render pass ran. Test-only pacing primitive.
/// @return true when the PD acknowledged.
bool console_test_pump();
#endif


/// @brief Boot helper: initialise + register the legacy built-in driver
///        entries (keeps the shell modlist/modprobe and legacy tests).
void boot_init_driver_registry();
/// @brief Boot helper: probe AHCI/ATA/virtio-blk and mount FAT32 at @p mp.
/// @return true when a FAT32 filesystem was mounted.
bool boot_probe_block_and_mount_fat32(const char *mount_point);
/// @brief Boot helper: probe the legacy virtio-net NIC and init the stack.
bool boot_probe_virtio_net();
/// @brief Shell/modlist helper accessors (clean DriverRegistry facade).
size_t driver_count() noexcept;
const char *driver_name(size_t index) noexcept;
const char *driver_description(size_t index) noexcept;
int driver_state(size_t index) noexcept;
bool driver_load(const char *name) noexcept;
const char *driver_loaded_name(const char *fallback) noexcept;

} // namespace driver_client
} // namespace kernel
