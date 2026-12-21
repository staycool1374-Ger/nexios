#include <kernel/vfs/vfs_chan.hpp>
#include <kernel/vfs/vfs_route.hpp>

#if CONFIG_VFS_SRV

/*
 * NexIOS RTOS — Per-open VFS channels (issue #517 Option C).
 * Whole TU is `#if CONFIG_VFS_SRV`-guarded: the OFF build emits nothing.
 *
 * Locking/IRQ discipline (plan §INVARIANTS):
 *  - g_chan_lock is a leaf IrqSpinLockGuard: copy/validate/transition,
 *    release, then next/outside — never nested with another leaf lock.
 *  - No IrqSpinLockGuard/IrqGuard is held across IPC::send*, CNode
 *    install/remove_if, Notify::*, PMM/VMM, fc->release/revoke/create,
 *    TimerWheel or ResourceTracker/derivation locks.
 *  - KernelObject::acquire() is a lock-free atomic and may run under the
 *    leaf lock with its result checked.
 */

#include <kernel/ipc/ipc.hpp>
#include <kernel/ipc/shm_ring.hpp>
#include <kernel/task/scheduler.hpp>
#include <kernel/task/task.hpp>
#include <kernel/cap/cap.hpp>
#include <kernel/cap/cap_types.hpp>
#include <kernel/cap/frame.hpp>
#include <kernel/memory/address.hpp>
#include <kernel/memory/pmm.hpp>
#include <kernel/sync/irq_spinlock_guard.hpp>
#include <kernel/sync/notify.hpp>
#include <kernel/arch/hal/irq_guard.hpp>
#include <kernel/arch/io.hpp>
#include <kernel/task/tick_watchdog.hpp>

inline void *operator new(unsigned long, void *placement) noexcept {
    return placement;
}

namespace kernel::vfs_chan {

namespace {

enum class SlotState : uint8_t {
    FREE = 0,
    MINTING = 1,
    MINTED = 2,
    BINDING = 3,
    BINDING_RPC = 4,
    OPEN = 5,
    CLOSING = 6,
    REVOKED = 7,
    RECLAIMING = 8,
};

constexpr uint8_t kModeNone = 0;
constexpr uint8_t kModeLocal = 1;
constexpr uint8_t kModeRemote = 2;
constexpr uint8_t kBackendTmpfs = 2;

constexpr uint32_t kChanFrames = 4;
constexpr uint64_t kChanElemSize = 32;

struct Slot {
    SlotState state;
    uint8_t mode;
    uint8_t backend;
    uint8_t bind_pin;
    uint8_t fc_op_pin;
    uint8_t revoke_requested;
    uint8_t deferred;
    uint8_t cap_installed;
    uint8_t reserved0;
    uint32_t chan_gen;
    uint32_t op_refs;
    uint32_t op_owner_id;
    uint32_t op_owner_gen;
    uint32_t waiter_id;
    uint32_t waiter_gen;
    uint32_t waiter_seq;
    uint32_t cap_idx;
    uint32_t cap_gen;
    uint64_t pd_pid;
    uint32_t pd_gen;
    uint32_t pd_epoch;
    uint32_t seq_next;
    uint32_t unacked;
    uint32_t pending_wake_needed;
    uint32_t req_seq;
    uint32_t req_len;
    uint64_t req_offset;
    uint8_t req_is_write;
    uint8_t wait_pending;
    uint16_t reserved1;
    uint64_t phys;
    uint64_t shadow_req_head;
    uint64_t shadow_cpl_tail;
    cap::FrameCap *fc;
};

Slot g_slots[vfs_srv::kVfsMaxChannels];
alignas(sync::Notify) uint8_t
    g_notify_storage[vfs_srv::kVfsMaxChannels][sizeof(sync::Notify)] = {};

sync::Notify &notify_of(uint32_t slot) {
    return *reinterpret_cast<sync::Notify *>(g_notify_storage[slot]);
}

sync::SpinLock g_chan_lock{};
uint8_t g_local_stage[vfs_srv::kVfsMaxChannels][vfs_srv::kVfsChanDataSize];
uint32_t g_gen_counter = 0;
vfs_srv::VfsChanStats g_stats{};

/// @brief Issue #517 QE fault-injection seam state (reset on snapshot/init).
struct ChanTestSeam {
    uint32_t stall_service;
    uint32_t send_fail_remaining;
};
ChanTestSeam g_seam{};

struct PdIdent {
    uint64_t pid;
    uint32_t gen;
    uint32_t epoch;
};

void inc(uint64_t &counter) {
    __atomic_fetch_add(&counter, 1ULL, __ATOMIC_RELAXED);
}

uint32_t next_channel_gen() {
    uint32_t gen = ++g_gen_counter;
    if (gen == 0) {
        gen = ++g_gen_counter;
    }
    return gen;
}

bool identity_now(PdIdent &out) {
    const vfs_srv::VfsSrvIdentity id =
        vfs_srv::vfs_srv_capture_identity();
    if (id.pid == 0 || id.gen == 0 || id.epoch == 0) {
        return false;
    }
    out.pid = id.pid;
    out.gen = id.gen;
    out.epoch = id.epoch;
    return true;
}

/// @brief Pin the recorded PD's CSpace with only a short lock-free
///        IrqGuard (find_task + identity + get_cspace + acquire).
bool pin_pd_cspace(const PdIdent &id, cap::CNode *&out_cs) {
    out_cs = nullptr;
    cap::CNode *cs = nullptr;
    {
        arch::IrqGuard irq_guard{};
        TaskControlBlock *srv = Scheduler::find_task(id.pid);
        if (srv == nullptr || !TaskControlBlock::is_valid(srv)) {
            return false;
        }
        if (srv->generation != id.gen) {
            return false;
        }
        if (srv->state == TaskState::TERMINATED ||
            srv->state == TaskState::REAPED) {
            return false;
        }
        cs = srv->get_cspace();
        if (cs == nullptr) {
            return false;
        }
        if (!cs->acquire()) {
            return false;
        }
    }
    // Revalidate recorded identity/epoch after the pin: mismatch/dead/
    // epoch change releases the pin outside locks and skips CNode access.
    PdIdent now{};
    if (!identity_now(now) || now.pid != id.pid || now.gen != id.gen ||
        now.epoch != id.epoch) {
        cs->release();
        return false;
    }
    if (cs->revoked()) {
        cs->release();
        return false;
    }
    out_cs = cs;
    return true;
}

uint8_t *frame_base(uint64_t phys) {
    return reinterpret_cast<uint8_t *>(arch::HHDM_OFFSET + phys);
}

shm::SharedRingHeader *req_hdr_of(uint8_t *base) {
    return reinterpret_cast<shm::SharedRingHeader *>(
        base + vfs_srv::kVfsChanReqHdrOffset);
}

shm::SharedRingHeader *cpl_hdr_of(uint8_t *base) {
    return reinterpret_cast<shm::SharedRingHeader *>(
        base + vfs_srv::kVfsChanCplHdrOffset);
}

vfs_srv::VfsChannelHeader *chan_hdr_of(uint8_t *base) {
    return reinterpret_cast<vfs_srv::VfsChannelHeader *>(
        base + vfs_srv::kVfsChanHdrOffset);
}

bool ring_header_ok(const shm::SharedRingHeader *h, uint32_t epoch) {
    if (h == nullptr) {
        return false;
    }
    if (__atomic_load_n(&h->magic, __ATOMIC_ACQUIRE) !=
        shm::SHM_RING_MAGIC) {
        return false;
    }
    if (__atomic_load_n(&h->version, __ATOMIC_ACQUIRE) !=
        shm::SHM_RING_VERSION) {
        return false;
    }
    if (__atomic_load_n(&h->capacity, __ATOMIC_ACQUIRE) !=
        vfs_srv::kVfsChanRingCapacity) {
        return false;
    }
    if (__atomic_load_n(&h->element_size, __ATOMIC_ACQUIRE) !=
        kChanElemSize) {
        return false;
    }
    if (__atomic_load_n(&h->drain_hold, __ATOMIC_ACQUIRE) != 0) {
        return false;
    }
    return shm::shm_ring_epoch_ok(h, epoch);
}

bool chan_header_ok(const vfs_srv::VfsChannelHeader *h, uint32_t epoch,
                    uint32_t chan_gen, uint8_t want_state) {
    if (h == nullptr) {
        return false;
    }
    if (__atomic_load_n(&h->magic, __ATOMIC_ACQUIRE) !=
        vfs_srv::kVfsChannelMagic) {
        return false;
    }
    if (__atomic_load_n(&h->version, __ATOMIC_ACQUIRE) !=
        vfs_srv::kVfsChannelVersion) {
        return false;
    }
    if (__atomic_load_n(&h->epoch, __ATOMIC_ACQUIRE) != epoch) {
        return false;
    }
    if (__atomic_load_n(&h->chan_gen, __ATOMIC_ACQUIRE) != chan_gen) {
        return false;
    }
    if (__atomic_load_n(&h->backend, __ATOMIC_ACQUIRE) != kBackendTmpfs) {
        return false;
    }
    return __atomic_load_n(&h->state, __ATOMIC_ACQUIRE) == want_state;
}

bool rings_ok(uint8_t *base, uint32_t epoch) {
    return ring_header_ok(req_hdr_of(base), epoch) &&
           ring_header_ok(cpl_hdr_of(base), epoch);
}

void zero_chan_frame(uint8_t *base) {
    __builtin_memset(base, 0, vfs_srv::kVfsChanSize);
}

void init_ring_headers(uint8_t *base, uint32_t epoch) {
    shm::shm_ring_init(req_hdr_of(base), 2, kChanElemSize);
    shm::shm_ring_init(cpl_hdr_of(base), 2, kChanElemSize);
    (void)shm::shm_ring_set_epoch(req_hdr_of(base), epoch);
    (void)shm::shm_ring_set_epoch(cpl_hdr_of(base), epoch);
}

void write_chan_header(uint8_t *base, uint32_t epoch, uint64_t pd_handle,
                       uint64_t file_size, uint32_t mode, uint32_t chan_gen) {
    auto *h = chan_hdr_of(base);
    __builtin_memset(h, 0, sizeof(*h));
    __atomic_store_n(&h->magic, vfs_srv::kVfsChannelMagic, __ATOMIC_RELAXED);
    __atomic_store_n(&h->version, vfs_srv::kVfsChannelVersion,
                     __ATOMIC_RELAXED);
    __atomic_store_n(&h->epoch, epoch, __ATOMIC_RELAXED);
    __atomic_store_n(&h->pd_handle, pd_handle, __ATOMIC_RELAXED);
    __atomic_store_n(&h->file_size, file_size, __ATOMIC_RELAXED);
    __atomic_store_n(&h->mode, mode, __ATOMIC_RELAXED);
    __atomic_store_n(&h->backend, kBackendTmpfs, __ATOMIC_RELAXED);
    __atomic_store_n(&h->chan_gen, chan_gen, __ATOMIC_RELAXED);
    __atomic_store_n(&h->seq_next, 0U, __ATOMIC_RELAXED);
    __atomic_store_n(&h->pd_ack, 0U, __ATOMIC_RELAXED);
    __atomic_store_n(&h->state, vfs_srv::kVfsChanStateOpen,
                     __ATOMIC_RELEASE);
}

void slot_clear_fields(Slot &s) {
    s.state = SlotState::FREE;
    s.mode = kModeNone;
    s.backend = 0;
    s.bind_pin = 0;
    s.fc_op_pin = 0;
    s.revoke_requested = 0;
    s.deferred = 0;
    s.cap_installed = 0;
    s.chan_gen = 0;
    s.op_refs = 0;
    s.op_owner_id = 0;
    s.op_owner_gen = 0;
    s.waiter_id = 0;
    s.waiter_gen = 0;
    s.waiter_seq = 0;
    s.cap_idx = 0;
    s.cap_gen = 0;
    s.pd_pid = 0;
    s.pd_gen = 0;
    s.pd_epoch = 0;
    s.seq_next = 0;
    s.unacked = 0;
    s.pending_wake_needed = 0;
    s.req_seq = 0;
    s.req_len = 0;
    s.req_offset = 0;
    s.req_is_write = 0;
    s.wait_pending = 0;
    s.phys = 0;
    s.shadow_req_head = 0;
    s.shadow_cpl_tail = 0;
    s.fc = nullptr;
}

/// @brief Reclaim a REMOTE slot outside the channel lock: CNode remove_if
///        via a freshly pinned CSpace when the recorded PD identity is
///        still live/matched (skip on dead/mismatch), then revoke and
///        release the registry/bind FrameCap references exactly once.
void reclaim_remote_locked_capture(
    uint32_t slot, uint32_t chan_gen, cap::FrameCap *fc, bool bind_pin,
    uint8_t cap_installed, uint32_t cap_idx, uint32_t cap_gen, uint64_t pd_pid,
    uint32_t pd_gen, uint32_t pd_epoch, bool do_remove) {
    if (fc == nullptr) {
        return;
    }
    uint8_t *base = slot < vfs_srv::kVfsMaxChannels && g_slots[slot].phys != 0
                        ? frame_base(g_slots[slot].phys)
                        : nullptr;
    (void)chan_gen;
    if (base != nullptr) {
        auto *h = chan_hdr_of(base);
        __atomic_store_n(&h->state, vfs_srv::kVfsChanStateClosing,
                         __ATOMIC_RELEASE);
    }
    if (cap_installed && do_remove) {
        PdIdent id{pd_pid, pd_gen, pd_epoch};
        cap::CNode *cs = nullptr;
        if (pin_pd_cspace(id, cs)) {
            (void)cs->remove_if(cap_idx, cap_gen);
            cs->release();
        }
    }
    fc->revoke();
    if (bind_pin) {
        fc->release();
    }
    fc->release();
}

/// @brief Remove one remote slot fully (caller has already transitioned
///        state to RECLAIMING / captured fields under the lock).
void finish_reclaim(uint32_t slot_idx, cap::FrameCap *fc, bool bind_pin,
                    uint8_t cap_installed, uint32_t cap_idx,
                    uint32_t cap_gen, uint64_t pd_pid, uint32_t pd_gen,
                    uint32_t pd_epoch, uint32_t chan_gen, bool do_remove) {
    if (fc != nullptr) {
        reclaim_remote_locked_capture(slot_idx, chan_gen, fc, bind_pin,
                                      cap_installed, cap_idx, cap_gen,
                                      pd_pid, pd_gen, pd_epoch, do_remove);
    }
    // Clear the slot and re-init the Notify outside any lock.
    {
        sync::IrqSpinLockGuard guard(g_chan_lock);
        Slot &s = g_slots[slot_idx];
        const uint32_t next_gen = s.chan_gen;
        slot_clear_fields(s);
        s.chan_gen = next_gen;
        if (s.chan_gen != 0) {
            s.chan_gen = next_gen + 1;
        }
    }
    notify_of(slot_idx).init();
    inc(g_stats.reclaimed);
}

/// @brief Roll back a bind that failed/revoked: consume the bind pin and
///        registry ref uniquely, remove_if via pinned CSpace if alive.
void rollback_bind(uint32_t slot_idx, uint32_t gen) {
    cap::FrameCap *fc = nullptr;
    bool bind_pin = false;
    uint8_t cap_installed = 0;
    uint32_t cap_idx = 0;
    uint32_t cap_gen = 0;
    uint64_t pd_pid = 0;
    uint32_t pd_gen = 0;
    uint32_t pd_epoch = 0;
    uint32_t chan_gen = 0;
    {
        sync::IrqSpinLockGuard guard(g_chan_lock);
        Slot &s = g_slots[slot_idx];
        if (s.state == SlotState::FREE || s.chan_gen != gen) {
            return;
        }
        s.state = SlotState::RECLAIMING;
        fc = s.fc;
        bind_pin = s.bind_pin != 0;
        cap_installed = s.cap_installed;
        cap_idx = s.cap_idx;
        cap_gen = s.cap_gen;
        pd_pid = s.pd_pid;
        pd_gen = s.pd_gen;
        pd_epoch = s.pd_epoch;
        chan_gen = s.chan_gen;
        s.fc = nullptr;
        s.bind_pin = 0;
        s.cap_installed = 0;
    }
    finish_reclaim(slot_idx, fc, bind_pin, cap_installed, cap_idx, cap_gen,
                   pd_pid, pd_gen, pd_epoch, chan_gen, true);
}

bool publish_req_to_ring(uint32_t slot_idx, uint32_t gen, uint8_t is_write,
                         uint64_t offset, const uint8_t *data, uint32_t len,
                         uint32_t &out_seq) {
    Slot &s = g_slots[slot_idx];
    if (s.phys == 0) {
        return false;
    }
    uint8_t *base = frame_base(s.phys);
    const uint32_t epoch = vfs_srv::vfs_srv_epoch();
    if (epoch == 0 || !rings_ok(base, epoch)) {
        return false;
    }
    auto *hdr = chan_hdr_of(base);
    if (!chan_header_ok(hdr, epoch, gen, vfs_srv::kVfsChanStateOpen)) {
        return false;
    }
    auto *req_h = req_hdr_of(base);
    const uint64_t head = __atomic_load_n(&req_h->head, __ATOMIC_ACQUIRE);
    const uint64_t tail = __atomic_load_n(&req_h->tail, __ATOMIC_ACQUIRE);
    if (head != s.shadow_req_head || (tail % kChanElemSize) != 0 ||
        head < tail || (head - tail) > vfs_srv::kVfsChanRingCapacity) {
        return false;
    }
    // Data first (write), then the 32 B request element, then release-
    // store the producer head — never under a lock.
    if (is_write != 0 && len != 0) {
        __builtin_memcpy(base + vfs_srv::kVfsChanDataOffset, data, len);
    }
    uint32_t seq = 0;
    {
        sync::IrqSpinLockGuard guard(g_chan_lock);
        Slot &ls = g_slots[slot_idx];
        if (ls.state != SlotState::OPEN || ls.chan_gen != gen ||
            ls.unacked != 0) {
            return false;
        }
        seq = ls.seq_next;
        if (seq == 0) {
            seq = 1; // never use 0 (reserved for no-op)
        }
        ls.seq_next = seq + 1;
        if (ls.seq_next == 0) {
            ls.seq_next = 1;
        }
        ls.req_seq = seq;
        ls.req_len = len;
        ls.req_offset = offset;
        ls.req_is_write = is_write;
        ls.unacked = 1;
    }
    vfs_srv::VfsChanReq req{};
    req.seq = seq;
    req.op = is_write != 0 ? vfs_srv::kVfsChanOpWrite
                           : vfs_srv::kVfsChanOpRead;
    req.flags = 0;
    req.rsvd = 0;
    req.offset = offset;
    req.len = len;
    req.rsvd2 = 0;
    req.rsvd3 = 0;
    const uint64_t elem_off =
        s.shadow_req_head & (vfs_srv::kVfsChanRingCapacity - 1);
    __builtin_memcpy(base + vfs_srv::kVfsChanReqDataOffset + elem_off, &req,
                     sizeof(req));
    __atomic_thread_fence(__ATOMIC_RELEASE);
    const uint64_t new_head = s.shadow_req_head + kChanElemSize;
    __atomic_store_n(&req_h->head, new_head, __ATOMIC_RELEASE);
    {
        sync::IrqSpinLockGuard guard(g_chan_lock);
        Slot &ls = g_slots[slot_idx];
        if (ls.state == SlotState::OPEN && ls.chan_gen == gen) {
            ls.shadow_req_head = new_head;
            __atomic_store_n(&hdr->seq_next, ls.seq_next, __ATOMIC_RELEASE);
        }
    }
    out_seq = seq;
    return true;
}

/// @brief Consume one completion under the channel lock if present.
/// @return 0 when consumed (out_ready true), 1 when none pending, or a
///         negative errno on malformed/future/mismatch (sets revoke).
int64_t try_consume_cpl_locked(uint32_t slot_idx, uint32_t gen,
                               vfs_srv::VfsChanCpl &out_cpl, bool &got) {
    got = false;
    Slot &s = g_slots[slot_idx];
    if (s.state != SlotState::OPEN || s.chan_gen != gen || s.phys == 0) {
        return 0;
    }
    uint8_t *base = frame_base(s.phys);
    const uint32_t epoch = s.pd_epoch != 0 ? s.pd_epoch
                                           : vfs_srv::vfs_srv_epoch();
    if (!rings_ok(base, epoch)) {
        inc(g_stats.malformed_cpl);
        s.revoke_requested = 1;
        return -vfs_srv::kVfsErrnoEIO;
    }
    auto *cpl_h = cpl_hdr_of(base);
    const uint64_t tail = __atomic_load_n(&cpl_h->tail, __ATOMIC_ACQUIRE);
    const uint64_t head = __atomic_load_n(&cpl_h->head, __ATOMIC_ACQUIRE);
    if (tail != s.shadow_cpl_tail) {
        inc(g_stats.malformed_cpl);
        s.revoke_requested = 1;
        return -vfs_srv::kVfsErrnoEIO;
    }
    if ((head % kChanElemSize) != 0 || head < tail ||
        (head - tail) > vfs_srv::kVfsChanRingCapacity) {
        inc(g_stats.malformed_cpl);
        s.revoke_requested = 1;
        return -vfs_srv::kVfsErrnoEIO;
    }
    if (head == tail) {
        return 0; // nothing posted
    }
    const uint64_t elem_off = tail & (vfs_srv::kVfsChanRingCapacity - 1);
    vfs_srv::VfsChanCpl cpl{};
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    __builtin_memcpy(&cpl, base + vfs_srv::kVfsChanCplDataOffset + elem_off,
                     sizeof(cpl));
    // Always consume the element (tail advance) once inspected.
    const uint64_t new_tail = tail + kChanElemSize;
    __atomic_store_n(&cpl_h->tail, new_tail, __ATOMIC_RELEASE);
    s.shadow_cpl_tail = new_tail;

    const uint32_t cur_seq = s.req_seq;
    if (cpl.seq != cur_seq) {
        const uint32_t diff = cur_seq - cpl.seq;
        if (diff != 0 && diff < 0x80000000U) {
            // Stale older completion: consume/discard, never apply its
            // payload to the current request.
            inc(g_stats.stale_cpl_discards);
            if (s.unacked != 0) {
                s.unacked--;
            }
            return 0;
        }
        inc(g_stats.future_cpl);
        s.revoke_requested = 1;
        return -vfs_srv::kVfsErrnoEIO;
    }
    if (cpl.flags != 0 || cpl.status > 0 ||
        (cpl.status < 0 &&
         (cpl.status < -static_cast<int16_t>(vfs_srv::kVfsErrnoENOTEMPTY))) ||
        cpl.len > s.req_len || cpl.len > vfs_srv::kVfsChanDataSize) {
        inc(g_stats.malformed_cpl);
        s.revoke_requested = 1;
        return -vfs_srv::kVfsErrnoEIO;
    }
    s.unacked = 0;
    out_cpl = cpl;
    got = true;
    return 0;
}

/// @brief Send a CHANNEL_SERVICE NONBLOCK wake to the recorded PD (never
///        under any lock). Returns true when IPC accepted the message.
bool send_service_wake(uint32_t slot_idx, uint32_t chan_gen, uint32_t seq,
                       uint32_t epoch, uint32_t req_op) {
    // (called outside locks)
    const uint64_t pd_pid = vfs_srv::get_vfs_srv_pid();
    if (pd_pid == 0 || !vfs_srv::vfs_srv_alive()) {
        return false;
    }
    auto *cur = Scheduler::current_task();
    if (cur == nullptr) {
        return false;
    }
    Slot &s = g_slots[slot_idx];
    // Issue #517 QE seam: IPC send-failure injection (NEXT count wakes).
    uint32_t fail_left = __atomic_load_n(&g_seam.send_fail_remaining,
                                         __ATOMIC_ACQUIRE);
    while (fail_left != 0) {
        if (__atomic_compare_exchange_n(&g_seam.send_fail_remaining,
                                        &fail_left, fail_left - 1, false,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            inc(g_stats.wake_send_failures);
            inc(g_stats.pending_wakes);
            __atomic_store_n(&s.pending_wake_needed, 1, __ATOMIC_RELAXED);
            return false;
        }
    }
    // Issue #517 QE seam: stall PD service (no IPC delivered; caller waits
    // until timeout; pending_wake_needed forces flush on the next op).
    if (__atomic_load_n(&g_seam.stall_service, __ATOMIC_ACQUIRE) != 0) {
        inc(g_stats.wake_sends);
        inc(g_stats.service_calls);
        inc(g_stats.pending_wakes);
        __atomic_store_n(&s.pending_wake_needed, 1, __ATOMIC_RELAXED);
        return true;
    }
    vfs_srv::VfsRpc rpc{};
    rpc.op = static_cast<uint8_t>(vfs_srv::VfsSrvOp::CHANNEL_SERVICE);
    rpc.flags = vfs_srv::kVfsFlagNoReply;
    rpc.epoch = epoch;
    rpc.owner_id = static_cast<uint32_t>(cur->id);
    rpc.owner_gen = cur->generation;
    rpc.ino = slot_idx;
    rpc.offset = chan_gen;
    rpc.size = seq;
    rpc.status_op = 0;
    rpc.status = 0;
    rpc.rsvd2 = 0; // pinned CHANNEL_SERVICE ABI: rsvd2 is reserved (0)
    (void)req_op;
    Message msg{};
    msg.type = static_cast<uint64_t>(vfs_srv::VfsSrvOp::CHANNEL_SERVICE);
    msg.priority = cur->priority;
    msg.sender_id = cur->id;
    msg.data_size = sizeof(rpc);
    __builtin_memcpy(msg.data, &rpc, sizeof(rpc));
    const bool ok = IPC::send(pd_pid, msg, IpcFlags::NONBLOCK);
    if (ok) {
        inc(g_stats.wake_sends);
        inc(g_stats.service_calls);
        __atomic_store_n(&s.pending_wake_needed, 0, __ATOMIC_RELAXED);
    } else {
        inc(g_stats.wake_send_failures);
        inc(g_stats.pending_wakes);
        __atomic_store_n(&s.pending_wake_needed, 1, __ATOMIC_RELAXED);
    }
    return ok;
}

/// @brief Wait for the current published request's completion with a
///        bounded timeout (kVfsChanWaitTicks), strict waiter tuple and
///        cleanup on every exit.
/// @return 0 on completion (out_cpl filled), negative errno otherwise.
int64_t wait_for_cpl(uint32_t slot_idx, uint32_t gen, uint32_t expect_seq,
                     vfs_srv::VfsChanCpl &out_cpl) {
    auto *cur = Scheduler::current_task();
    if (cur == nullptr) {
        return -static_cast<int64_t>(vfs_srv::kVfsErrnoEIO);
    }
    vfs_route::vfs_route_note_channel_wait();
    const bool irq_on_entry = arch::interrupts_enabled();
    if (!IPC::recv_wait_arm(*cur, vfs_srv::kVfsChanWaitTicks)) {
        inc(g_stats.wait_errors);
        return -static_cast<int64_t>(vfs_srv::kVfsErrnoEIO);
    }
    bool early_bad = false;
    {
        sync::IrqSpinLockGuard guard(g_chan_lock);
        Slot &s = g_slots[slot_idx];
        if (s.state != SlotState::OPEN || s.chan_gen != gen ||
            s.unacked == 0 || s.req_seq != expect_seq) {
            early_bad = true;
        } else {
            s.waiter_id = static_cast<uint32_t>(cur->id);
            s.waiter_gen = cur->generation;
            s.waiter_seq = expect_seq;
        }
    }
    if (early_bad) {
        IPC::recv_wait_cancel(*cur);
        if (cur->in_ready_queue_) {
            Scheduler::dequeue_ready(*cur);
        }
        cur->state = TaskState::RUNNING;
        cur->remaining_ticks = cur->period_ticks;
        if (irq_on_entry && !arch::interrupts_enabled()) {
            arch::sti();
        }
        return -static_cast<int64_t>(vfs_srv::kVfsErrnoEIO);
    }
    bool got = false;
    int64_t rc = 0;
    for (;;) {
        {
            sync::IrqSpinLockGuard guard(g_chan_lock);
            got = false;
            rc = try_consume_cpl_locked(slot_idx, gen, out_cpl, got);
            if (rc < 0) {
                Slot &s = g_slots[slot_idx];
                s.revoke_requested = 1;
                break;
            }
            if (got) {
                break;
            }
            Slot &s = g_slots[slot_idx];
            if (s.state != SlotState::OPEN || s.chan_gen != gen ||
                s.revoke_requested != 0) {
                rc = -static_cast<int64_t>(vfs_srv::kVfsErrnoEIO);
                break;
            }
        }
        if (__atomic_load_n(&cur->recv_timed_out, __ATOMIC_ACQUIRE)) {
            inc(g_stats.wait_timeouts);
            rc = -static_cast<int64_t>(vfs_srv::kVfsErrnoEIO);
            break;
        }
        PdIdent now{};
        if (!identity_now(now)) {
            rc = -static_cast<int64_t>(vfs_srv::kVfsErrnoEIO);
            break;
        }
        uint64_t value = notify_of(slot_idx).wait();
        (void)notify_of(slot_idx).remove_waiter(*cur);
        (void)value;
    }
    // All exits: cancel timeout outside locks, clear waiter tuple,
    // dequeue-if-queued, RUNNING + remaining_ticks restore.
    IPC::recv_wait_cancel(*cur);
    {
        sync::IrqSpinLockGuard guard(g_chan_lock);
        Slot &s = g_slots[slot_idx];
        if (s.waiter_id == static_cast<uint32_t>(cur->id) &&
            s.waiter_gen == cur->generation &&
            s.waiter_seq == expect_seq) {
            s.waiter_id = 0;
            s.waiter_gen = 0;
            s.waiter_seq = 0;
        }
    }
    (void)notify_of(slot_idx).remove_waiter(*cur);
    if (cur->in_ready_queue_) {
        Scheduler::dequeue_ready(*cur);
    }
    cur->state = TaskState::RUNNING;
    cur->remaining_ticks = cur->period_ticks;
    if (irq_on_entry && !arch::interrupts_enabled()) {
        arch::sti();
    }
    if (!got) {
        return rc < 0 ? rc : -static_cast<int64_t>(vfs_srv::kVfsErrnoEIO);
    }
    return 0;
}

} // namespace

void vfs_chan_init() {
    g_chan_lock.reset();
    for (uint32_t i = 0; i < vfs_srv::kVfsMaxChannels; ++i) {
        new (g_notify_storage[i]) sync::Notify();
        slot_clear_fields(g_slots[i]);
        notify_of(i).init();
    }
    g_gen_counter = 0;
    __builtin_memset(&g_stats, 0, sizeof(g_stats));
    __builtin_memset(&g_seam, 0, sizeof(g_seam));
}

vfs_srv::VfsChanStats vfs_chan_stats() {
    vfs_srv::VfsChanStats out{};
    __builtin_memcpy(&out, &g_stats, sizeof(out));
    return out;
}

void vfs_chan_stats_reset() {
    __builtin_memset(&g_stats, 0, sizeof(g_stats));
}

size_t vfs_chan_live_count() {
    size_t count = 0;
    sync::IrqSpinLockGuard guard(g_chan_lock);
    for (uint32_t i = 0; i < vfs_srv::kVfsMaxChannels; ++i) {
        if (g_slots[i].state != SlotState::FREE) {
            ++count;
        }
    }
    return count;
}

int64_t vfs_chan_open_local(uint8_t backend, uint32_t &out_slot,
                            uint32_t &out_gen, uint8_t *&out_stage) {
    out_slot = 0;
    out_gen = 0;
    out_stage = nullptr;
    int32_t chosen = -1;
    uint32_t gen = 0;
    {
        sync::IrqSpinLockGuard guard(g_chan_lock);
        for (uint32_t i = 0; i < vfs_srv::kVfsMaxChannels; ++i) {
            if (g_slots[i].state == SlotState::FREE) {
                chosen = static_cast<int32_t>(i);
                gen = next_channel_gen();
                g_slots[i].state = SlotState::MINTING;
                g_slots[i].mode = kModeLocal;
                g_slots[i].backend = backend;
                g_slots[i].chan_gen = gen;
                g_slots[i].op_refs = 0;
                g_slots[i].unacked = 0;
                g_slots[i].revoke_requested = 0;
                g_slots[i].deferred = 0;
                break;
            }
        }
    }
    if (chosen < 0) {
        inc(g_stats.mint_failures);
        return -static_cast<int64_t>(vfs_srv::kVfsErrnoENFILE);
    }
    auto idx = static_cast<uint32_t>(chosen);
    // notify.init() outside the lock (new local slot, no waiter).
    notify_of(idx).init();
    __builtin_memset(g_local_stage[idx], 0, vfs_srv::kVfsChanDataSize);
    {
        sync::IrqSpinLockGuard guard(g_chan_lock);
        Slot &s = g_slots[idx];
        if (s.state == SlotState::MINTING && s.chan_gen == gen) {
            s.state = SlotState::OPEN;
        }
    }
    inc(g_stats.opens);
    out_slot = idx;
    out_gen = gen;
    out_stage = g_local_stage[idx];
    return 0;
}

int64_t vfs_chan_mint_remote(uint64_t pd_handle, uint64_t file_size,
                             uint32_t mode, uint32_t &out_slot,
                             uint32_t &out_gen, uint64_t &out_phys) {
    out_slot = 0;
    out_gen = 0;
    out_phys = 0;
    PdIdent id{};
    if (!identity_now(id)) {
        inc(g_stats.mint_failures);
        return -static_cast<int64_t>(vfs_srv::kVfsErrnoEIO);
    }
    int32_t chosen = -1;
    uint32_t gen = 0;
    {
        sync::IrqSpinLockGuard guard(g_chan_lock);
        for (uint32_t i = 0; i < vfs_srv::kVfsMaxChannels; ++i) {
            if (g_slots[i].state == SlotState::FREE) {
                chosen = static_cast<int32_t>(i);
                gen = next_channel_gen();
                g_slots[i].state = SlotState::MINTING;
                g_slots[i].mode = kModeRemote;
                g_slots[i].backend = kBackendTmpfs;
                g_slots[i].chan_gen = gen;
                g_slots[i].op_refs = 0;
                g_slots[i].unacked = 0;
                g_slots[i].seq_next = 0;
                g_slots[i].shadow_req_head = 0;
                g_slots[i].shadow_cpl_tail = 0;
                g_slots[i].revoke_requested = 0;
                g_slots[i].deferred = 0;
                g_slots[i].bind_pin = 0;
                g_slots[i].cap_installed = 0;
                g_slots[i].pd_pid = id.pid;
                g_slots[i].pd_gen = id.gen;
                g_slots[i].pd_epoch = id.epoch;
                break;
            }
        }
    }
    if (chosen < 0) {
        inc(g_stats.mint_failures);
        return -static_cast<int64_t>(vfs_srv::kVfsErrnoENFILE);
    }
    auto idx = static_cast<uint32_t>(chosen);
    notify_of(idx).init();
    const uint64_t phys = PMM::alloc_user_contiguous(kChanFrames);
    if (phys == 0) {
        inc(g_stats.mint_failures);
        finish_reclaim(idx, nullptr, false, 0, 0, 0, 0, 0, 0, gen, false);
        return -static_cast<int64_t>(vfs_srv::kVfsErrnoENOSPC);
    }
    // All four frames must be user-owned; otherwise free all four.
    for (uint32_t i = 0; i < kChanFrames; ++i) {
        if (!PMM::is_user_page(phys + static_cast<uint64_t>(i) *
                                         arch::PAGE_SIZE)) {
            for (uint32_t j = 0; j < kChanFrames; ++j) {
                PMM::free_page(phys + static_cast<uint64_t>(j) *
                                         arch::PAGE_SIZE);
            }
            inc(g_stats.mint_failures);
            finish_reclaim(idx, nullptr, false, 0, 0, 0, 0, 0, 0, gen, false);
            return -static_cast<int64_t>(vfs_srv::kVfsErrnoEIO);
        }
    }
    uint8_t *base = frame_base(phys);
    zero_chan_frame(base);
    init_ring_headers(base, id.epoch);
    write_chan_header(base, id.epoch, pd_handle, file_size, mode, gen);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    cap::FrameCap *fc = cap::FrameCap::create(phys, kChanFrames, true);
    if (fc == nullptr) {
        for (uint32_t i = 0; i < kChanFrames; ++i) {
            PMM::free_page(phys + static_cast<uint64_t>(i) *
                                     arch::PAGE_SIZE);
        }
        inc(g_stats.mint_failures);
        finish_reclaim(idx, nullptr, false, 0, 0, 0, 0, 0, 0, gen, false);
        return -static_cast<int64_t>(vfs_srv::kVfsErrnoENOSPC);
    }
    inc(g_stats.minted);
    {
        sync::IrqSpinLockGuard guard(g_chan_lock);
        Slot &s = g_slots[idx];
        if (s.state != SlotState::MINTING || s.chan_gen != gen) {
            // Slot invalidated concurrently: unwind outside the lock.
            s.state = SlotState::RECLAIMING;
        } else {
            s.phys = phys;
            s.fc = fc;
            s.state = SlotState::MINTED;
        }
    }
    if (g_slots[idx].state == SlotState::RECLAIMING) {
        finish_reclaim(idx, fc, false, 0, 0, 0, 0, 0, 0, gen, false);
        return -static_cast<int64_t>(vfs_srv::kVfsErrnoEIO);
    }
    out_slot = idx;
    out_gen = gen;
    out_phys = phys;
    return 0;
}

int64_t vfs_chan_bind_remote(uint32_t slot, uint32_t gen) {
    if (slot >= vfs_srv::kVfsMaxChannels) {
        return -static_cast<int64_t>(vfs_srv::kVfsErrnoEINVAL);
    }
    cap::FrameCap *fc = nullptr;
    uint64_t phys = 0;
    PdIdent id{};
    uint32_t chan_gen = 0;
    {
        sync::IrqSpinLockGuard guard(g_chan_lock);
        Slot &s = g_slots[slot];
        if (s.state != SlotState::MINTED || s.chan_gen != gen ||
            s.mode != kModeRemote || s.fc == nullptr) {
            return -static_cast<int64_t>(vfs_srv::kVfsErrnoEINVAL);
        }
        if (!identity_now(id) || s.pd_pid != id.pid || s.pd_gen != id.gen ||
            s.pd_epoch != id.epoch) {
            s.revoke_requested = 1;
        } else if (!s.fc->acquire()) {
            s.revoke_requested = 1;
        } else {
            s.bind_pin = 1;
            s.state = SlotState::BINDING;
            fc = s.fc;
            phys = s.phys;
            chan_gen = s.chan_gen;
        }
    }
    if (fc == nullptr) {
        rollback_bind(slot, gen);
        inc(g_stats.bind_failures);
        return -static_cast<int64_t>(vfs_srv::kVfsErrnoEIO);
    }
    cap::CNode *cs = nullptr;
    if (!pin_pd_cspace(id, cs)) {
        inc(g_stats.bind_failures);
        rollback_bind(slot, gen);
        return -static_cast<int64_t>(vfs_srv::kVfsErrnoEIO);
    }
    uint32_t cap_gen = 0;
    const int cap_idx =
        cs->install(fc, cap::CapType::Frame,
                    cap::CapRights::READ | cap::CapRights::WRITE, &cap_gen);
    if (cap_idx < 0) {
        cs->release();
        inc(g_stats.bind_failures);
        rollback_bind(slot, gen);
        return -static_cast<int64_t>(vfs_srv::kVfsErrnoENOSPC);
    }
    const uint64_t frame_handle =
        cap::encode_user_handle(cs->cspace_id, cap_idx, cap_gen);
    cs->release();
    if (frame_handle == static_cast<uint64_t>(-1)) {
        inc(g_stats.bind_failures);
        // Remove the slot we just installed via rollback's pinned reclaim.
        {
            sync::IrqSpinLockGuard guard(g_chan_lock);
            Slot &s = g_slots[slot];
            if (s.state == SlotState::BINDING && s.chan_gen == gen) {
                s.cap_installed = 1;
                s.cap_idx = static_cast<uint32_t>(cap_idx);
                s.cap_gen = cap_gen;
                s.revoke_requested = 1;
            }
        }
        rollback_bind(slot, gen);
        return -static_cast<int64_t>(vfs_srv::kVfsErrnoEIO);
    }
    {
        sync::IrqSpinLockGuard guard(g_chan_lock);
        Slot &s = g_slots[slot];
        if (s.state != SlotState::BINDING || s.chan_gen != gen ||
            s.revoke_requested != 0) {
            // Still record the installed cap so rollback removes it.
            if (s.state == SlotState::BINDING && s.chan_gen == gen) {
                s.cap_installed = 1;
                s.cap_idx = static_cast<uint32_t>(cap_idx);
                s.cap_gen = cap_gen;
            }
        } else {
            s.cap_installed = 1;
            s.cap_idx = static_cast<uint32_t>(cap_idx);
            s.cap_gen = cap_gen;
            s.state = SlotState::BINDING_RPC;
        }
    }
    if (g_slots[slot].state != SlotState::BINDING_RPC ||
        g_slots[slot].chan_gen != gen) {
        inc(g_stats.bind_failures);
        rollback_bind(slot, gen);
        return -static_cast<int64_t>(vfs_srv::kVfsErrnoEIO);
    }
    const int64_t rpc_rc =
        vfs_srv::vfs_srv_channel_bind(slot, phys, frame_handle, chan_gen);
    bool ok = false;
    bool drop_bind = false;
    if (rpc_rc == 0) {
        sync::IrqSpinLockGuard guard(g_chan_lock);
        Slot &s = g_slots[slot];
        PdIdent now{};
        if (s.state == SlotState::BINDING_RPC && s.chan_gen == gen &&
            s.revoke_requested == 0 && identity_now(now) &&
            now.pid == s.pd_pid && now.gen == s.pd_gen &&
            now.epoch == s.pd_epoch && vfs_srv::vfs_srv_alive()) {
            s.state = SlotState::OPEN;
            s.bind_pin = 0;
            drop_bind = true;
            ok = true;
        }
    }
    if (ok) {
        inc(g_stats.binds);
        if (drop_bind) {
            fc->release(); // drop the bind pin (CNode + registry remain)
        }
        return 0;
    }
    inc(g_stats.bind_failures);
    rollback_bind(slot, gen);
    return rpc_rc < 0 ? rpc_rc
                      : -static_cast<int64_t>(vfs_srv::kVfsErrnoEIO);
}

uint8_t *vfs_chan_local_buffer(uint32_t slot, uint32_t gen) {
    if (slot >= vfs_srv::kVfsMaxChannels) {
        return nullptr;
    }
    sync::IrqSpinLockGuard guard(g_chan_lock);
    Slot &s = g_slots[slot];
    if (s.state != SlotState::OPEN || s.mode != kModeLocal ||
        s.chan_gen != gen) {
        return nullptr;
    }
    return g_local_stage[slot];
}

uint8_t *vfs_chan_scratch_buffer(uint32_t slot) {
    if (slot >= vfs_srv::kVfsMaxChannels) {
        return nullptr;
    }
    return g_local_stage[slot];
}

int64_t vfs_chan_remote_io(uint32_t slot, uint32_t gen, bool is_write,
                           uint64_t offset, uint8_t *buf, uint32_t len,
                           uint32_t &out_len, uint64_t &out_file_size) {
    out_len = 0;
    out_file_size = 0;
    if (slot >= vfs_srv::kVfsMaxChannels || len > vfs_srv::kVfsChanDataSize ||
        (len != 0 && buf == nullptr)) {
        return -static_cast<int64_t>(vfs_srv::kVfsErrnoEINVAL);
    }
    auto *cur = Scheduler::current_task();
    if (cur == nullptr) {
        return -static_cast<int64_t>(vfs_srv::kVfsErrnoEIO);
    }
    cap::FrameCap *fc = nullptr;
    uint64_t phys = 0;
    PdIdent id{};
    uint32_t chan_gen = 0;
    {
        sync::IrqSpinLockGuard guard(g_chan_lock);
        Slot &s = g_slots[slot];
        if (s.state != SlotState::OPEN || s.mode != kModeRemote ||
            s.chan_gen != gen || s.fc == nullptr) {
            return -static_cast<int64_t>(vfs_srv::kVfsErrnoEIO);
        }
        if (s.op_refs != 0) {
            return -static_cast<int64_t>(vfs_srv::kVfsErrnoEAGAIN);
        }
        if (!identity_now(id) || s.pd_pid != id.pid || s.pd_gen != id.gen ||
            s.pd_epoch != id.epoch || s.pd_epoch != vfs_srv::vfs_srv_epoch() ||
            !s.fc->acquire()) {
            s.revoke_requested = 1;
            return -static_cast<int64_t>(vfs_srv::kVfsErrnoEIO);
        }
        s.op_refs = 1;
        s.op_owner_id = static_cast<uint32_t>(cur->id);
        s.op_owner_gen = cur->generation;
        s.fc_op_pin = 1;
        fc = s.fc;
        phys = s.phys;
        chan_gen = s.chan_gen;
    }
    int64_t rc = 0;
    bool revoke_now = false;
    if (phys == 0) {
        rc = -static_cast<int64_t>(vfs_srv::kVfsErrnoEIO);
    } else {
        uint8_t *base = frame_base(phys);
        // Flush phase: a previously published request must complete
        // before a new REMOTE op can be issued (unacked gate).
        bool need_flush = false;
        uint32_t pending_seq = 0;
        uint32_t pending_epoch = 0;
        {
            sync::IrqSpinLockGuard guard(g_chan_lock);
            Slot &s = g_slots[slot];
            need_flush = s.unacked != 0;
            pending_seq = s.req_seq;
            pending_epoch = s.pd_epoch;
        }
        if (need_flush) {
            if (g_slots[slot].pending_wake_needed != 0) {
                (void)send_service_wake(slot, chan_gen, pending_seq,
                                        pending_epoch, 0);
            }
            vfs_srv::VfsChanCpl cpl{};
            const int64_t wrc =
                wait_for_cpl(slot, gen, pending_seq, cpl);
            if (wrc < 0) {
                rc = wrc;
                if (g_slots[slot].revoke_requested != 0) {
                    revoke_now = true;
                }
            }
        }
        if (rc == 0 && g_slots[slot].revoke_requested == 0) {
            const uint32_t epoch = vfs_srv::vfs_srv_epoch();
            if (epoch == 0 || !rings_ok(base, epoch) ||
                !chan_header_ok(chan_hdr_of(base), epoch, gen,
                                vfs_srv::kVfsChanStateOpen)) {
                rc = -static_cast<int64_t>(vfs_srv::kVfsErrnoEIO);
                revoke_now = true;
            } else if (!is_write && len != 0) {
                // For READ the payload arrives in the shared data region.
            } else if (is_write && len != 0) {
                __builtin_memcpy(base + vfs_srv::kVfsChanDataOffset, buf,
                                 len);
            }
            if (rc == 0) {
                uint32_t seq = 0;
                if (!publish_req_to_ring(slot, gen, is_write ? 1 : 0,
                                         offset, buf, len, seq)) {
                    rc = -static_cast<int64_t>(vfs_srv::kVfsErrnoEIO);
                } else {
                    const bool sent = send_service_wake(
                        slot, chan_gen, seq, epoch,
                        is_write ? vfs_srv::kVfsChanOpWrite
                                 : vfs_srv::kVfsChanOpRead);
                    vfs_srv::VfsChanCpl cpl{};
                    if (!sent) {
                        // Nonblocking check: the PD may have already
                        // posted the completion despite wake failure.
                        bool got = false;
                        {
                            sync::IrqSpinLockGuard guard(g_chan_lock);
                            got = false;
                            const int64_t crc = try_consume_cpl_locked(
                                slot, gen, cpl, got);
                            if (crc < 0) {
                                rc = crc;
                                revoke_now = true;
                            }
                        }
                        if (rc == 0 && !got) {
                            rc = -static_cast<int64_t>(
                                vfs_srv::kVfsErrnoEAGAIN);
                        }
                    } else {
                        const int64_t wrc =
                            wait_for_cpl(slot, gen, seq, cpl);
                        if (wrc < 0) {
                            rc = wrc;
                        } else if (cpl.status < 0) {
                            rc = static_cast<int64_t>(cpl.status);
                        } else {
                            uint32_t got_len = cpl.len;
                            if (got_len > len) {
                                rc = -static_cast<int64_t>(
                                    vfs_srv::kVfsErrnoEIO);
                                revoke_now = true;
                            } else if (!is_write) {
                                if (got_len != 0) {
                                    __atomic_thread_fence(
                                        __ATOMIC_ACQUIRE);
                                    __builtin_memcpy(
                                        buf,
                                        base + vfs_srv::kVfsChanDataOffset,
                                        got_len);
                                }
                                out_len = got_len;
                                out_file_size = cpl.file_size;
                                inc(g_stats.ops_read);
                                rc = static_cast<int64_t>(got_len);
                            } else {
                                out_len = got_len;
                                out_file_size = cpl.file_size;
                                inc(g_stats.ops_write);
                                rc = static_cast<int64_t>(got_len);
                            }
                        }
                    }
                }
            }
        }
        if (revoke_now || (rc < 0 && g_slots[slot].revoke_requested != 0)) {
            // Malformed/future/revoked channel: revoke the FrameCap
            // outside locks (mapping invalidation) and mark slot state.
            {
                sync::IrqSpinLockGuard guard(g_chan_lock);
                Slot &s = g_slots[slot];
                if (s.chan_gen == gen) {
                    s.revoke_requested = 1;
                    if (s.state == SlotState::OPEN) {
                        s.state = SlotState::REVOKED;
                        inc(g_stats.revoked);
                    }
                }
            }
        }
    }
    // Release the op pin / refcount outside locks; deferred reclaim if
    // the slot is now REVOKED/CLOSING with no active op.
    bool reclaim_deferred = false;
    {
        sync::IrqSpinLockGuard guard(g_chan_lock);
        Slot &s = g_slots[slot];
        if (s.chan_gen == gen) {
            s.op_refs = 0;
            s.op_owner_id = 0;
            s.op_owner_gen = 0;
            s.fc_op_pin = 0;
            if ((s.state == SlotState::CLOSING ||
                 s.state == SlotState::REVOKED) &&
                s.op_refs == 0) {
                s.deferred = 1;
                reclaim_deferred = true;
            }
        }
    }
    if (reclaim_deferred) {
        notify_of(slot).notify(1ULL);
    }
    if (fc != nullptr) {
        fc->release();
    }
    if (reclaim_deferred) {
        (void)vfs_chan_release(slot, gen);
    }
    return rc;
}

void vfs_chan_notify_pulse(TaskControlBlock &caller, uint64_t target_id,
                           uint64_t value) {
    if (!vfs_srv::vfs_wake_is_chan(value)) {
        return;
    }
    PdIdent id{};
    if (!identity_now(id) || caller.id != id.pid ||
        caller.generation != id.gen ||
        caller.state == TaskState::TERMINATED ||
        caller.state == TaskState::REAPED || !vfs_srv::vfs_srv_alive()) {
        inc(g_stats.forged_pulses_dropped);
        return;
    }
    const uint32_t slot = vfs_srv::vfs_wake_slot(value);
    const uint32_t seq = vfs_srv::vfs_wake_seq(value);
    const uint32_t gen_lo = vfs_srv::vfs_wake_gen(value);
    if (slot >= vfs_srv::kVfsMaxChannels) {
        inc(g_stats.forged_pulses_dropped);
        return;
    }
    sync::Notify *notify_obj = nullptr;
    uint32_t expect_gen = 0;
    {
        sync::IrqSpinLockGuard guard(g_chan_lock);
        Slot &s = g_slots[slot];
        const bool ok = s.state == SlotState::OPEN &&
                        s.chan_gen != 0 &&
                        (s.chan_gen & 0xFFFULL) == gen_lo &&
                        s.waiter_id == static_cast<uint32_t>(target_id) &&
                        s.waiter_gen != 0 && s.waiter_seq == seq;
        if (!ok) {
            inc(g_stats.forged_pulses_dropped);
            return;
        }
        notify_obj = &notify_of(slot);
        expect_gen = s.waiter_gen;
    }
    TaskControlBlock *target = Scheduler::find_task(target_id);
    if (target == nullptr || !TaskControlBlock::is_valid(target) ||
        target->generation != expect_gen) {
        inc(g_stats.forged_pulses_dropped);
        return;
    }
    inc(g_stats.notify_pulses);
    vfs_route::vfs_route_note_notify();
    notify_obj->notify(value);
}

void vfs_chan_task_died(TaskControlBlock &task, uint64_t task_id,
                        uint32_t generation) {
    cap::FrameCap *release_ops[vfs_srv::kVfsMaxChannels] = {};
    sync::Notify *notify_list[vfs_srv::kVfsMaxChannels] = {};
    uint32_t release_count = 0;
    uint32_t notify_count = 0;
    {
        sync::IrqSpinLockGuard guard(g_chan_lock);
        for (uint32_t i = 0; i < vfs_srv::kVfsMaxChannels; ++i) {
            Slot &s = g_slots[i];
            if (s.state == SlotState::FREE) {
                continue;
            }
            const bool waiter_match =
                s.waiter_id == static_cast<uint32_t>(task_id) &&
                s.waiter_gen == generation;
            const bool op_match =
                s.op_refs != 0 &&
                s.op_owner_id == static_cast<uint32_t>(task_id) &&
                s.op_owner_gen == generation;
            if (!waiter_match && !op_match) {
                continue;
            }
            if (waiter_match) {
                notify_list[notify_count++] = &notify_of(i);
                s.waiter_id = 0;
                s.waiter_gen = 0;
                s.waiter_seq = 0;
            }
            if (op_match) {
                s.op_refs = 0;
                s.op_owner_id = 0;
                s.op_owner_gen = 0;
                if (s.fc_op_pin != 0 && s.fc != nullptr) {
                    release_ops[release_count++] = s.fc;
                    s.fc_op_pin = 0;
                }
                if ((s.state == SlotState::CLOSING ||
                     s.state == SlotState::REVOKED) &&
                    s.op_refs == 0) {
                    s.deferred = 1;
                }
            }
        }
    }
    // Outside locks: cancel the wheel arm, wake detached waiters, detach
    // the task from each notify, release op pins.
    IPC::recv_wait_cancel(task);
    for (uint32_t i = 0; i < notify_count; ++i) {
        notify_list[i]->notify(1ULL);
        (void)notify_list[i]->remove_waiter(task);
    }
    for (uint32_t i = 0; i < release_count; ++i) {
        if (release_ops[i] != nullptr) {
            release_ops[i]->release();
        }
    }
    if (notify_count != 0 || release_count != 0) {
        inc(g_stats.task_died);
    }
}

void vfs_chan_on_pd_death(uint64_t pid, uint32_t gen) {
    sync::Notify *notify_list[vfs_srv::kVfsMaxChannels] = {};
    uint32_t notify_count = 0;
    cap::FrameCap *revoke_list[vfs_srv::kVfsMaxChannels] = {};
    uint32_t revoke_count = 0;
    bool matched = false;
    {
        sync::IrqSpinLockGuard guard(g_chan_lock);
        for (uint32_t i = 0; i < vfs_srv::kVfsMaxChannels; ++i) {
            Slot &s = g_slots[i];
            if (s.state == SlotState::FREE || s.pd_pid == 0 ||
                s.pd_pid != pid || s.pd_gen != gen) {
                continue;
            }
            matched = true;
            s.revoke_requested = 1;
            if (s.mode == kModeRemote) {
                if (s.state == SlotState::OPEN) {
                    if (s.op_refs != 0) {
                        s.deferred = 1;
                        inc(g_stats.deferred_reclaims);
                    }
                    s.state = SlotState::REVOKED;
                }
                if (s.fc != nullptr) {
                    revoke_list[revoke_count++] = s.fc;
                }
                if (s.waiter_id != 0) {
                    notify_list[notify_count++] = &notify_of(i);
                }
            }
        }
    }
    if (matched) {
        inc(g_stats.pd_deaths);
    }
    for (uint32_t i = 0; i < revoke_count; ++i) {
        if (revoke_list[i] != nullptr) {
            revoke_list[i]->revoke();
        }
    }
    for (uint32_t i = 0; i < notify_count; ++i) {
        notify_list[i]->notify(1ULL);
    }
}

int64_t vfs_chan_release(uint32_t slot, uint32_t gen) {
    if (slot >= vfs_srv::kVfsMaxChannels) {
        return -static_cast<int64_t>(vfs_srv::kVfsErrnoEINVAL);
    }
    bool is_local = false;
    bool deferred = false;
    cap::FrameCap *fc = nullptr;
    bool bind_pin = false;
    uint8_t cap_installed = 0;
    uint32_t cap_idx = 0;
    uint32_t cap_gen = 0;
    uint64_t pd_pid = 0;
    uint32_t pd_gen = 0;
    uint32_t pd_epoch = 0;
    uint32_t chan_gen = 0;
    sync::Notify *notify_obj = nullptr;
    {
        sync::IrqSpinLockGuard guard(g_chan_lock);
        Slot &s = g_slots[slot];
        if (s.state == SlotState::FREE || s.chan_gen != gen) {
            return -static_cast<int64_t>(vfs_srv::kVfsErrnoEINVAL);
        }
        if (s.op_refs != 0) {
            // Defer free/stage zeroing while an op holds a ref.
            if (s.state == SlotState::OPEN) {
                s.state = SlotState::CLOSING;
            }
            s.deferred = 1;
            deferred = true;
        } else {
            is_local = s.mode == kModeLocal;
            if (s.state == SlotState::OPEN) {
                s.state = SlotState::CLOSING;
            }
            s.state = SlotState::RECLAIMING;
            if (s.mode == kModeRemote && s.fc != nullptr) {
                fc = s.fc;
                bind_pin = s.bind_pin != 0;
                cap_installed = s.cap_installed;
                cap_idx = s.cap_idx;
                cap_gen = s.cap_gen;
                pd_pid = s.pd_pid;
                pd_gen = s.pd_gen;
                pd_epoch = s.pd_epoch;
                chan_gen = s.chan_gen;
                s.fc = nullptr;
                s.bind_pin = 0;
                s.cap_installed = 0;
            }
            notify_obj = &notify_of(slot);
        }
    }
    if (deferred) {
        inc(g_stats.deferred_reclaims);
        return 0;
    }
    if (is_local) {
        __builtin_memset(g_local_stage[slot], 0, vfs_srv::kVfsChanDataSize);
    }
    if (fc != nullptr) {
        finish_reclaim(slot, fc, bind_pin, cap_installed, cap_idx, cap_gen,
                       pd_pid, pd_gen, pd_epoch, chan_gen, true);
    } else {
        {
            sync::IrqSpinLockGuard guard(g_chan_lock);
            Slot &s = g_slots[slot];
            if (s.state == SlotState::RECLAIMING && s.chan_gen == gen) {
                const uint32_t next_gen = gen + 1;
                slot_clear_fields(s);
                s.chan_gen = next_gen;
            }
        }
        if (notify_obj != nullptr) {
            notify_obj->init();
        }
        inc(g_stats.reclaimed);
    }
    inc(g_stats.closes);
    return 0;
}

void vfs_chan_snapshot_reset() {
    for (uint32_t i = 0; i < vfs_srv::kVfsMaxChannels; ++i) {
        cap::FrameCap *fc = nullptr;
        bool bind_pin = false;
        uint8_t cap_installed = 0;
        uint32_t cap_idx = 0;
        uint32_t cap_gen = 0;
        uint64_t pd_pid = 0;
        uint32_t pd_gen = 0;
        uint32_t pd_epoch = 0;
        uint32_t chan_gen = 0;
        bool is_remote = false;
        {
            sync::IrqSpinLockGuard guard(g_chan_lock);
            Slot &s = g_slots[i];
            if (s.state == SlotState::FREE) {
                continue;
            }
            is_remote = s.mode == kModeRemote;
            fc = s.fc;
            bind_pin = s.bind_pin != 0;
            cap_installed = s.cap_installed;
            cap_idx = s.cap_idx;
            cap_gen = s.cap_gen;
            pd_pid = s.pd_pid;
            pd_gen = s.pd_gen;
            pd_epoch = s.pd_epoch;
            chan_gen = s.chan_gen;
            s.fc = nullptr;
            s.bind_pin = 0;
            s.cap_installed = 0;
            s.state = SlotState::RECLAIMING;
        }
        if (is_remote) {
            finish_reclaim(i, fc, bind_pin, cap_installed, cap_idx, cap_gen,
                           pd_pid, pd_gen, pd_epoch, chan_gen, true);
        } else {
            __builtin_memset(g_local_stage[i], 0,
                             vfs_srv::kVfsChanDataSize);
            {
                sync::IrqSpinLockGuard guard(g_chan_lock);
                Slot &s = g_slots[i];
                const uint32_t next_gen = s.chan_gen + 1;
                slot_clear_fields(s);
                s.chan_gen = next_gen;
            }
            notify_of(i).init();
        }
    }
    __builtin_memset(g_local_stage, 0, sizeof(g_local_stage));
    __builtin_memset(&g_stats, 0, sizeof(g_stats));
    __builtin_memset(&g_seam, 0, sizeof(g_seam));
    inc(g_stats.snapshot_resets);
}

void vfs_chan_test_stall_service(bool on) noexcept {
    __atomic_store_n(&g_seam.stall_service, on ? 1U : 0U, __ATOMIC_RELEASE);
}

void vfs_chan_test_inject_send_failure(uint32_t count) noexcept {
    __atomic_store_n(&g_seam.send_fail_remaining, count, __ATOMIC_RELEASE);
}

bool vfs_chan_test_inject_stale_cpl(uint32_t slot, uint32_t gen) noexcept {
    if (slot >= vfs_srv::kVfsMaxChannels) {
        return false;
    }
    uint64_t phys = 0;
    uint32_t req_seq = 0;
    uint32_t epoch = 0;
    {
        sync::IrqSpinLockGuard guard(g_chan_lock);
        Slot &s = g_slots[slot];
        if (s.state != SlotState::OPEN || s.mode != kModeRemote ||
            s.chan_gen != gen || s.phys == 0) {
            return false;
        }
        phys = s.phys;
        req_seq = s.req_seq;
        epoch = s.pd_epoch != 0 ? s.pd_epoch : vfs_srv::vfs_srv_epoch();
    }
    if (epoch == 0) {
        return false;
    }
    uint8_t *base = frame_base(phys);
    if (!rings_ok(base, epoch) ||
        !chan_header_ok(chan_hdr_of(base), epoch, gen,
                        vfs_srv::kVfsChanStateOpen)) {
        return false;
    }
    auto *cpl_h = cpl_hdr_of(base);
    const uint64_t head = __atomic_load_n(&cpl_h->head, __ATOMIC_ACQUIRE);
    const uint64_t tail = __atomic_load_n(&cpl_h->tail, __ATOMIC_ACQUIRE);
    if ((head % kChanElemSize) != 0 || (tail % kChanElemSize) != 0 ||
        head < tail ||
        (head - tail) + kChanElemSize > vfs_srv::kVfsChanRingCapacity) {
        return false;
    }
    vfs_srv::VfsChanCpl cpl{};
    cpl.seq = req_seq > 0 ? req_seq - 1 : 0;
    cpl.status = 0;
    cpl.flags = 0;
    cpl.len = 0;
    cpl.rsvd = 0;
    cpl.file_size = 0;
    cpl.rsvd2 = 0;
    const uint64_t elem_off = head & (vfs_srv::kVfsChanRingCapacity - 1);
    __builtin_memcpy(base + vfs_srv::kVfsChanCplDataOffset + elem_off, &cpl,
                     sizeof(cpl));
    __atomic_thread_fence(__ATOMIC_RELEASE);
    __atomic_store_n(&cpl_h->head, head + kChanElemSize, __ATOMIC_RELEASE);
    return true;
}

bool vfs_chan_test_waiter_present(uint32_t slot, uint32_t gen) noexcept {
    if (slot >= vfs_srv::kVfsMaxChannels) {
        return false;
    }
    sync::IrqSpinLockGuard guard(g_chan_lock);
    const Slot &s = g_slots[slot];
    return s.state == SlotState::OPEN && s.chan_gen == gen &&
           s.waiter_id != 0;
}

void vfs_chan_note_rpc_claim_busy() noexcept {
    inc(g_stats.rpc_claim_busy);
}

} // namespace kernel::vfs_chan

#endif // CONFIG_VFS_SRV
