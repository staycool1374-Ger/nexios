#include <kernel/vfs/vfs_srv.hpp>

#if CONFIG_VFS_SRV

/*
 * NexIOS RTOS — VFS server proxy (issue #47; #517 Option C completion).
 * Whole TU is `#if CONFIG_VFS_SRV`-guarded: the OFF build (`0`, shipped
 * default) yields an empty TU (no symbols), so the link is
 * byte-identical to the pre-#47 tree.
 *
 * Serialized control plane: one fail-fast `g_claim` around staging +
 * one bounded RPC. Per-open data channels live in vfs_chan.cpp; the
 * syscall routes/auth/TOCTOU live in vfs_route.cpp.
 */

#include <kernel/vfs/vfs_backend_io.hpp>
#include <kernel/vfs/vfs_chan.hpp>
#include <kernel/vfs/vfs_route.hpp>
#include <kernel/ipc/ipc.hpp>
#include <kernel/task/boot_sdf.hpp>
#include <kernel/task/scheduler.hpp>
#include <kernel/task/task.hpp>
#include <kernel/cap/cap.hpp>
#include <kernel/cap/cap_types.hpp>
#include <kernel/memory/address.hpp>
#include <kernel/core/global_state.hpp>
#include <kernel/ramdisk/ramdiskd.hpp>
#include <kernel/arch/io.hpp>
#include <kernel/sync/irq_spinlock_guard.hpp>

namespace kernel::vfs_srv {

namespace {

uint64_t g_vfs_srv_pid = 0;
uint32_t g_pd_gen = 0;
uint32_t g_vfs_srv_epoch = 1;

struct Tombstone {
    uint32_t owner_id;
    uint32_t owner_gen;
};

Tombstone g_tombstones[16] = {};
uint64_t g_tombstone_count = 0;

/// @brief Bounded wait budget for one server RPC (coarse ticks).
constexpr uint64_t kRpcGuardTicks = 5000;

// Single in-flight RPC claim: fail-fast (-EAGAIN), never spun on.
uint8_t g_claim = 0;
uint64_t g_claim_busy = 0;

// Pending-close ring (32): teardown enqueue-only, task-context drain.
constexpr uint32_t kCloseRingCap = 32;
struct CloseEntry {
    uint64_t handle;
    uint32_t epoch;
    uint32_t rsvd;
};
CloseEntry g_close_ring[kCloseRingCap] = {};
uint32_t g_close_head = 0;
uint32_t g_close_tail = 0;
uint32_t g_close_count = 0;
sync::SpinLock g_close_lock{};
uint64_t g_close_drops = 0;
uint64_t g_close_drain_sends = 0;

} // namespace

void set_vfs_srv_pid(uint64_t pid) {
    __atomic_store_n(&g_vfs_srv_pid, pid, __ATOMIC_RELAXED);
    auto *srv = pid != 0 ? Scheduler::find_task(pid) : nullptr;
    __atomic_store_n(&g_pd_gen,
                     (srv != nullptr && TaskControlBlock::is_valid(srv))
                         ? srv->generation
                         : 0U,
                     __ATOMIC_RELEASE);
}

uint64_t get_vfs_srv_pid() {
    return __atomic_load_n(&g_vfs_srv_pid, __ATOMIC_RELAXED);
}

bool vfs_srv_alive() {
    const uint64_t pid = get_vfs_srv_pid();
    if (pid == 0) {
        return false;
    }
    auto *srv = Scheduler::find_task(pid);
    if (srv == nullptr || !TaskControlBlock::is_valid(srv)) {
        return false;
    }
    if (srv->state == TaskState::TERMINATED ||
        srv->state == TaskState::REAPED) {
        return false;
    }
    const uint32_t want_gen = __atomic_load_n(&g_pd_gen, __ATOMIC_ACQUIRE);
    if (want_gen != 0 && srv->generation != want_gen) {
        return false;
    }
    return true;
}

uint32_t vfs_srv_epoch() {
    return __atomic_load_n(&g_vfs_srv_epoch, __ATOMIC_ACQUIRE);
}

void vfs_srv_bump_epoch() {
    // Epoch CAS loop skips 0 (never rewind to 0 / unmanaged sentinel).
    uint32_t cur = __atomic_load_n(&g_vfs_srv_epoch, __ATOMIC_RELAXED);
    for (;;) {
        uint32_t next = cur + 1;
        if (next == 0) {
            next = 1;
        }
        if (__atomic_compare_exchange_n(&g_vfs_srv_epoch, &cur, next, false,
                                        __ATOMIC_ACQ_REL,
                                        __ATOMIC_RELAXED)) {
            break;
        }
    }
    __atomic_store_n(&g_tombstone_count, 0, __ATOMIC_RELAXED);
}

void vfs_srv_record_pd_identity(uint64_t pid, uint32_t gen, uint32_t epoch) {
    __atomic_store_n(&g_vfs_srv_pid, pid, __ATOMIC_RELAXED);
    __atomic_store_n(&g_pd_gen, gen, __ATOMIC_RELEASE);
    if (epoch != 0) {
        __atomic_store_n(&g_vfs_srv_epoch, epoch, __ATOMIC_RELEASE);
    }
}

VfsSrvIdentity vfs_srv_capture_identity() {
    VfsSrvIdentity id{};
    id.pid = __atomic_load_n(&g_vfs_srv_pid, __ATOMIC_ACQUIRE);
    id.gen = __atomic_load_n(&g_pd_gen, __ATOMIC_ACQUIRE);
    id.epoch = __atomic_load_n(&g_vfs_srv_epoch, __ATOMIC_ACQUIRE);
    return id;
}

void vfs_srv_restore_identity(const VfsSrvIdentity &identity) {
    __atomic_store_n(&g_vfs_srv_pid, identity.pid, __ATOMIC_RELEASE);
    __atomic_store_n(&g_pd_gen, identity.gen, __ATOMIC_RELEASE);
    uint32_t ep = identity.epoch != 0 ? identity.epoch : 1;
    __atomic_store_n(&g_vfs_srv_epoch, ep, __ATOMIC_RELEASE);
    vfs_route::vfs_srv_bound_clear();
}

void vfs_srv_on_restart(uint64_t pid) {
    const VfsSrvIdentity old = vfs_srv_capture_identity();
    if (old.pid != 0 && old.gen != 0) {
        vfs_chan::vfs_chan_on_pd_death(old.pid, old.gen);
    }
    set_vfs_srv_pid(pid);
    vfs_srv_bump_epoch();
    __atomic_store_n(&g_vfs_srv_epoch, vfs_srv_epoch(), __ATOMIC_RELEASE);
}

void vfs_srv_on_pd_death(uint64_t pid, uint32_t gen) {
    const VfsSrvIdentity id = vfs_srv_capture_identity();
    if (id.pid == 0 || id.pid != pid ||
        (id.gen != 0 && id.gen != gen)) {
        return;
    }
    vfs_chan::vfs_chan_on_pd_death(pid, gen);
    __atomic_store_n(&g_pd_gen, 0U, __ATOMIC_RELEASE);
}

void vfs_srv_note_dead_owner(uint32_t owner_id, uint32_t owner_gen) {
    // Lock-free ring write (teardown context: no locks, no IPC).
    const uint64_t count =
        __atomic_load_n(&g_tombstone_count, __ATOMIC_RELAXED);
    if (count >= 16) {
        return; // bounded residual drop (documented, ≤ table size)
    }
    g_tombstones[count].owner_id = owner_id;
    g_tombstones[count].owner_gen = owner_gen;
    __atomic_store_n(&g_tombstone_count, count + 1, __ATOMIC_RELEASE);
}

bool vfs_srv_rpc(const VfsRpc &req, VfsRpc &reply) {
    vfs_route::vfs_route_note_rpc();
    const uint64_t pid = get_vfs_srv_pid();
    if (pid == 0 || !vfs_srv_alive()) {
        return false;
    }
    auto *cur = Scheduler::current_task();
    if (cur == nullptr) {
        return false;
    }
    Message msg{};
    msg.type = static_cast<uint64_t>(req.op);
    msg.priority = cur->priority;
    msg.sender_id = cur->id;
    __builtin_memcpy(msg.data, &req, sizeof(req));
    msg.data_size = sizeof(req);
    Message raw{};
    if (!IPC::send_sync_bounded(pid, msg, raw, kRpcGuardTicks)) {
        return false;
    }
    if (raw.data_size != sizeof(reply)) {
        return false;
    }
    __builtin_memcpy(&reply, raw.data, sizeof(reply));
    // Reply identity: server, epoch, owner (id+gen), op/status_op table.
    if (raw.sender_id != pid || reply.epoch != vfs_srv_epoch() ||
        reply.owner_id != req.owner_id ||
        reply.owner_gen != req.owner_gen || reply.op != req.op ||
        reply.status_op != vfs_reply_status_op(req.op, req.status_op)) {
        return false;
    }
    return true;
}

bool vfs_srv_claim_or_busy(int64_t &rc) {
    if (__atomic_test_and_set(&g_claim, __ATOMIC_ACQUIRE) != 0) {
        __atomic_fetch_add(&g_claim_busy, 1ULL, __ATOMIC_RELAXED);
        vfs_chan::vfs_chan_note_rpc_claim_busy();
        rc = -static_cast<int64_t>(kVfsErrnoEAGAIN);
        return false;
    }
    rc = 0;
    return true;
}

void vfs_srv_release_claim() {
    __atomic_clear(&g_claim, __ATOMIC_RELEASE);
}

namespace {

bool claim_acquire(int64_t &busy) {
    return vfs_srv_claim_or_busy(busy);
}

void claim_release() {
    vfs_srv_release_claim();
}

void fill_identity(VfsRpc &req) {
    auto *cur = Scheduler::current_task();
    if (cur != nullptr) {
        req.owner_id = static_cast<uint32_t>(cur->id);
        req.owner_gen = cur->generation;
    }
    req.epoch = vfs_srv_epoch();
}

uint64_t encode_row_handle(TaskControlBlock &srv, uint64_t idx,
                           const sdf::CapSpec &spec) {
    int slot = -1;
    uint32_t gen = 0;
    if (!sdf::sdf_role_cap(sdf::PdRole::VFS_SRV, idx, slot, gen)) {
        return 0;
    }
    auto *space = srv.get_cspace();
    if (space == nullptr) {
        return 0;
    }
    const uint64_t handle =
        cap::encode_user_handle(space->cspace_id, slot, gen);
    if (handle == static_cast<uint64_t>(-1)) {
        return 0;
    }
    if (spec.kind == sdf::CapKind::DMA_REGION) {
        uint64_t phys = 0;
        uint64_t pages = 0;
        if (!sdf::sdf_role_frame(sdf::PdRole::VFS_SRV, idx, phys, pages) ||
            phys == 0 || pages == 0) {
            return 0;
        }
    }
    return handle;
}

} // namespace

// Window accessors (legacy proxy staging window).
namespace {

uint8_t *window_base() {
    return vfs_route::vfs_srv_window_base();
}

bool stage_name(const char *path) {
    if (path == nullptr) {
        return false;
    }
    uint64_t len = 0;
    while (len < kVfsMaxName && path[len] != '\0') {
        ++len;
    }
    if (len >= kVfsMaxName) {
        return false;
    }
    auto *win = window_base();
    if (win == nullptr) {
        return false;
    }
    __builtin_memcpy(win + kVfsNameOffset, path, len + 1);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    return true;
}

bool stage_bytes_in(const uint8_t *in, uint64_t size) {
    if (size > kVfsDataSize) {
        return false;
    }
    auto *win = window_base();
    if (win == nullptr || (size != 0 && in == nullptr)) {
        return false;
    }
    if (size != 0) {
        __builtin_memcpy(win + kVfsDataOffset, in, size);
    }
    __atomic_thread_fence(__ATOMIC_RELEASE);
    return true;
}

bool fetch_bytes_out(uint8_t *out, uint64_t size) {
    if (size > kVfsDataSize) {
        return false;
    }
    auto *win = window_base();
    if (win == nullptr || (size != 0 && out == nullptr)) {
        return false;
    }
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    if (size != 0) {
        __builtin_memcpy(out, win + kVfsDataOffset, size);
    }
    return true;
}

bool fetch_name_out(char *name_out) {
    auto *win = window_base();
    if (win == nullptr || name_out == nullptr) {
        return false;
    }
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    uint64_t len = 0;
    while (len < kVfsMaxName - 1 && win[kVfsDataOffset + len] != '\0') {
        ++len;
    }
    if (win[kVfsDataOffset + len] != '\0') {
        return false;
    }
    __builtin_memcpy(name_out, win + kVfsDataOffset, len + 1);
    return true;
}

bool stage_dir_region(VfsBackend backend, const char *path) {
    auto *win = window_base();
    if (win == nullptr) {
        return false;
    }
    uint64_t len = 0;
    return vfs_backend_io::stage_dir_region(static_cast<uint8_t>(backend),
                                            path, win + kVfsDataOffset,
                                            kVfsDataSize, len);
}

bool rpc_once(VfsRpc &req, VfsRpc &rep) {
    fill_identity(req);
    return vfs_srv_rpc(req, rep);
}

int64_t send_noreply_close_locked(uint64_t handle) {
    auto *cur = Scheduler::current_task();
    if (cur == nullptr) {
        return -static_cast<int64_t>(kVfsErrnoEIO);
    }
    VfsRpc req{};
    req.op = static_cast<uint8_t>(VfsSrvOp::CLOSE);
    req.flags = kVfsFlagNoReply;
    req.owner_id = static_cast<uint32_t>(cur->id);
    req.owner_gen = cur->generation;
    req.epoch = vfs_srv_epoch();
    req.ino = handle;
    Message msg{};
    msg.type = req.op;
    msg.priority = cur->priority;
    msg.sender_id = cur->id;
    msg.data_size = sizeof(req);
    __builtin_memcpy(msg.data, &req, sizeof(req));
    const uint64_t pid = get_vfs_srv_pid();
    if (pid == 0 || !vfs_srv_alive()) {
        return -static_cast<int64_t>(kVfsErrnoEIO);
    }
    return IPC::send(pid, msg, IpcFlags::NONBLOCK)
               ? 0
               : -static_cast<int64_t>(kVfsErrnoEAGAIN);
}

bool enqueue_close_entry(uint64_t handle) {
    sync::IrqSpinLockGuard guard(g_close_lock);
    if (g_close_count >= kCloseRingCap) {
        __atomic_fetch_add(&g_close_drops, 1ULL, __ATOMIC_RELAXED);
        return false;
    }
    g_close_ring[g_close_tail].handle = handle;
    g_close_ring[g_close_tail].epoch = vfs_srv_epoch();
    g_close_ring[g_close_tail].rsvd = 0;
    g_close_tail = (g_close_tail + 1) % kCloseRingCap;
    g_close_count++;
    return true;
}

// Open-meta rollback close: nonblocking send first, ring fallback when the
// PD queue is full so a failed OPEN never leaks the PD-side handle.
void rollback_close_handle(uint64_t handle) {
    if (handle == 0) {
        return;
    }
    vfs_route::vfs_route_note_rollback();
    if (send_noreply_close_locked(handle) != 0) {
        (void)enqueue_close_entry(handle);
    }
}

} // namespace

bool vfs_srv_bind() {
    const uint64_t pid = get_vfs_srv_pid();
    if (pid == 0 || !vfs_srv_alive()) {
        return false;
    }
    auto *srv = Scheduler::find_task(pid);
    if (srv == nullptr) {
        return false;
    }
    auto *cur = Scheduler::current_task();
    if (cur == nullptr) {
        return false;
    }
    vfs_srv_record_pd_identity(pid, srv->generation, vfs_srv_epoch());
    sdf::CapSpec specs[sdf::kMaxCapsPerRole] = {};
    const uint64_t count = sdf::sdf_row(sdf::PdRole::VFS_SRV, specs);
    if (count > sdf::kMaxCapsPerRole) {
        return false;
    }
    for (uint64_t attempt = 0;; ++attempt) {
        bool ok = true;
        for (uint64_t i = 0; i < count && ok; ++i) {
            const uint64_t handle = encode_row_handle(*srv, i, specs[i]);
            if (handle == 0) {
                ok = false;
                break;
            }
            uint64_t cap_phys = specs[i].addr;
            uint64_t cap_size = specs[i].size;
            if (specs[i].kind == sdf::CapKind::DMA_REGION) {
                if (!sdf::sdf_role_frame(sdf::PdRole::VFS_SRV, i, cap_phys,
                                         cap_size) ||
                    cap_phys == 0 || cap_size == 0) {
                    return false;
                }
                cap_size *= arch::PAGE_SIZE;
                // S4: index 0 is the 4-page control window; index 1.. are
                // initrd chunk caps (each <= 2 MiB, at least one page).
                if (specs[i].tag == sdf::CapTag::VFS_CONTROL &&
                    cap_size < kVfsRegionPages * arch::PAGE_SIZE) {
                    return false;
                }
            }
            VfsRpc get{};
            get.op = static_cast<uint8_t>(VfsSrvOp::CAP_GET);
            get.owner_id = static_cast<uint32_t>(cur->id);
            get.owner_gen = cur->generation;
            get.epoch = vfs_srv_epoch();
            get.ino = cap_phys;
            get.offset = cap_size;
            get.size = handle;
            get.flags = static_cast<uint8_t>(specs[i].kind);
            get.status_op = static_cast<uint16_t>(i);
            VfsRpc got{};
            if (!vfs_srv_rpc(get, got)) {
                return false;
            }
            if (got.status != 0 || got.ino != get.ino ||
                got.offset != get.offset || got.size != get.size ||
                got.flags != get.flags ||
                got.status_op != get.status_op) {
                return false;
            }
        }
        if (ok) {
            break;
        }
        if (attempt > 0 || !sdf::sdf_rebind(*srv, sdf::PdRole::VFS_SRV)) {
            return false;
        }
    }
    VfsRpc req{};
    req.op = static_cast<uint8_t>(VfsSrvOp::BIND);
    req.owner_id = static_cast<uint32_t>(cur->id);
    req.owner_gen = cur->generation;
    req.epoch = vfs_srv_epoch();
    req.offset = count;
    VfsRpc reply{};
    if (!vfs_srv_rpc(req, reply)) {
        return false;
    }
    if (reply.status != 0 || reply.offset != count) {
        return false;
    }
    uint64_t data_phys = 0;
    uint64_t data_pages = 0;
    for (uint64_t i = 0; i < count; ++i) {
        if (specs[i].kind == sdf::CapKind::DMA_REGION &&
            specs[i].tag == sdf::CapTag::VFS_CONTROL) {
            if (!sdf::sdf_role_frame(sdf::PdRole::VFS_SRV, i, data_phys,
                                     data_pages)) {
                return false;
            }
            break;
        }
    }
    if (data_phys == 0) {
        return false;
    }
    uint8_t live = static_cast<uint8_t>(reply.size & 0x7FU);
    if (kernel::gs::get_fat32_partition() == nullptr) {
        live &= static_cast<uint8_t>(
            ~(1U << static_cast<uint8_t>(VfsBackend::FAT32)));
    }
    if (kernel::ramdiskd::get_ramdiskd_pid() == 0) {
        live &= static_cast<uint8_t>(
            ~(1U << static_cast<uint8_t>(VfsBackend::RAMDISK)));
    }
    vfs_route::vfs_srv_record_bound(data_phys, data_pages, live,
                                    vfs_srv_epoch());
    return true;
}

uint8_t vfs_srv_backend_mask() {
    return vfs_route::vfs_srv_bound_mask(vfs_srv_epoch());
}

bool vfs_srv_backend_available(VfsBackend backend) {
    const uint8_t bit =
        static_cast<uint8_t>(1U << static_cast<uint8_t>(backend));
    return (vfs_srv_backend_mask() & bit) != 0;
}

// ---------------------------------------------------------------------------
// Pending-close ring (teardown enqueue-only; task-context drain)
// ---------------------------------------------------------------------------

void vfs_srv_close_enqueue_teardown(uint64_t pd_handle) {
    (void)enqueue_close_entry(pd_handle);
}

void vfs_srv_drain_pending_close() {
    // Runs under g_claim in task context. Pop ≤2 entries under the leaf
    // lock, then send outside the lock; epoch/dead entries drop+count.
    for (uint32_t budget = 0; budget < 2; ++budget) {
        uint64_t handle = 0;
        bool have = false;
        {
            sync::IrqSpinLockGuard guard(g_close_lock);
            if (g_close_count == 0) {
                return;
            }
            CloseEntry e = g_close_ring[g_close_head];
            g_close_head = (g_close_head + 1) % kCloseRingCap;
            g_close_count--;
            if (e.epoch != vfs_srv_epoch() || !vfs_srv_alive()) {
                __atomic_fetch_add(&g_close_drops, 1ULL, __ATOMIC_RELAXED);
            } else {
                handle = e.handle;
                have = true;
            }
        }
        if (!have) {
            continue;
        }
        const int64_t rc = send_noreply_close_locked(handle);
        if (rc == 0) {
            __atomic_fetch_add(&g_close_drain_sends, 1ULL,
                               __ATOMIC_RELAXED);
        } else if (!enqueue_close_entry(handle)) {
            return; // ring full: close_drops++ already counted, stop
        }
    }
}

int64_t vfs_srv_close_async_task(uint64_t pd_handle) {
    auto *cur = Scheduler::current_task();
    if (cur == nullptr) {
        vfs_srv_close_enqueue_teardown(pd_handle);
        return 0;
    }
    int64_t busy = 0;
    const bool claimed = claim_acquire(busy);
    if (claimed) {
        vfs_srv_drain_pending_close();
    }
    const int64_t rc = send_noreply_close_locked(pd_handle);
    if (rc == 0) {
        if (claimed) {
            claim_release();
        }
        return 0;
    }
    if (enqueue_close_entry(pd_handle)) {
        if (claimed) {
            claim_release();
        }
        return 0;
    }
    if (claimed) {
        claim_release();
    }
    // Ring full: task-context bounded sync CLOSE fallback (outside locks).
    return vfs_srv_close(pd_handle);
}

// ---------------------------------------------------------------------------
// Legacy proxy ops (parity / diagnostics)
// ---------------------------------------------------------------------------

int64_t vfs_srv_fault_corrupt() {
    auto *cur = Scheduler::current_task();
    if (cur == nullptr) {
        return -static_cast<int64_t>(kVfsErrnoENOSYS);
    }
    int64_t busy = 0;
    if (!claim_acquire(busy)) {
        return busy;
    }
    int64_t rc = -static_cast<int64_t>(kVfsErrnoENOSYS);
    do {
        vfs_srv_drain_pending_close();
        VfsRpc req{};
        req.op = static_cast<uint8_t>(VfsSrvOp::INJECT_CORRUPT);
        req.owner_id = static_cast<uint32_t>(cur->id);
        req.owner_gen = cur->generation;
        req.epoch = vfs_srv_epoch();
        VfsRpc reply{};
        if (!vfs_srv_rpc(req, reply)) {
            break;
        }
        rc = static_cast<int64_t>(static_cast<int16_t>(reply.status));
    } while (false);
    claim_release();
    return rc;
}

int64_t vfs_srv_open(VfsBackend backend, const char *path, uint64_t flags,
                     uint64_t &handle) {
    handle = 0;
    int64_t busy = 0;
    if (!claim_acquire(busy)) {
        return busy;
    }
    int64_t rc = -static_cast<int64_t>(kVfsErrnoENOSYS);
    do {
        vfs_srv_drain_pending_close();
        if (!vfs_route::vfs_srv_bound_or_rebind() || !stage_name(path) ||
            !stage_dir_region(backend, path)) {
            rc = -static_cast<int64_t>(kVfsErrnoENOSYS);
            break;
        }
        VfsRpc req{};
        req.op = static_cast<uint8_t>(VfsSrvOp::OPEN);
        req.offset = static_cast<uint64_t>(backend);
        req.size = flags;
        req.status_op = 0;
        VfsRpc reply{};
        if (!rpc_once(req, reply)) {
            rc = -static_cast<int64_t>(kVfsErrnoENOSYS);
            break;
        }
        rc = static_cast<int64_t>(static_cast<int16_t>(reply.status));
        if (rc == 0) {
            handle = reply.ino;
        }
    } while (false);
    claim_release();
    return rc;
}

int64_t vfs_srv_close(uint64_t handle) {
    int64_t busy = 0;
    if (!claim_acquire(busy)) {
        return busy;
    }
    int64_t rc = -static_cast<int64_t>(kVfsErrnoENOSYS);
    do {
        vfs_srv_drain_pending_close();
        if (!vfs_route::vfs_srv_bound_or_rebind()) {
            break;
        }
        VfsRpc req{};
        req.op = static_cast<uint8_t>(VfsSrvOp::CLOSE);
        req.ino = handle;
        VfsRpc reply{};
        if (!rpc_once(req, reply)) {
            break;
        }
        rc = static_cast<int64_t>(static_cast<int16_t>(reply.status));
    } while (false);
    claim_release();
    return rc;
}

int64_t vfs_srv_read(uint64_t handle, uint64_t offset, uint8_t *out,
                     uint64_t size) {
    if (size == 0) {
        return 0;
    }
    int64_t busy = 0;
    if (!claim_acquire(busy)) {
        return busy;
    }
    int64_t rc = -static_cast<int64_t>(kVfsErrnoENOSYS);
    do {
        vfs_srv_drain_pending_close();
        if (!vfs_route::vfs_srv_bound_or_rebind() || out == nullptr ||
            size > kVfsDataSize) {
            break;
        }
        auto *win = window_base();
        if (win == nullptr) {
            break;
        }
        const uint64_t locator = handle;
        const auto backend =
            static_cast<VfsBackend>((locator >> 56) & 0x7FU);
        const uint64_t base = locator & 0x00FFFFFFFFFFFFFFULL;
        uint64_t want = size;
        if (backend == VfsBackend::INITRD ||
            backend == VfsBackend::FAT32 ||
            backend == VfsBackend::RAMDISK) {
            const uint64_t file_size = base & 0xFFFFFFFFULL;
            if (offset >= file_size) {
                rc = 0;
                break;
            }
            if (want > file_size - offset) {
                want = file_size - offset;
            }
        }
        if (want == 0 || want > kVfsDataSize) {
            rc = want == 0 ? 0 : -static_cast<int64_t>(kVfsErrnoENOSYS);
            break;
        }
        bool staged = false;
        uint64_t staged_len = 0;
        uint8_t *dst = win + kVfsDataOffset;
        if (backend == VfsBackend::INITRD) {
            const uint64_t data_off = (base >> 32) & 0xFFFFFFULL;
            staged = vfs_backend_io::stage_initrd(data_off + offset, want,
                                                  dst, kVfsDataSize,
                                                  staged_len);
        } else if (backend == VfsBackend::FAT32) {
            const uint32_t start_cluster =
                static_cast<uint32_t>((base >> 32) & 0xFFFFFFULL);
            const uint64_t file_size = base & 0xFFFFFFFFULL;
            staged = vfs_backend_io::stage_fat32_chain(
                start_cluster, file_size, offset, want, dst, kVfsDataSize,
                staged_len);
        } else if (backend == VfsBackend::RAMDISK) {
            const uint64_t start_block = (base >> 32) & 0xFFFFFFULL;
            const uint64_t file_size = base & 0xFFFFFFFFULL;
            staged = vfs_backend_io::stage_ramdisk_span(
                start_block, file_size, offset, want, dst, kVfsDataSize,
                staged_len);
        } else if (backend == VfsBackend::PROCFS) {
            staged = vfs_backend_io::stage_procfs_render(
                base, dst, kVfsDataSize, staged_len);
        } else {
            staged = true;
            staged_len = want;
        }
        if (!staged ||
            (backend != VfsBackend::PROCFS && staged_len != want) ||
            (backend == VfsBackend::PROCFS && staged_len == 0)) {
            rc = -static_cast<int64_t>(kVfsErrnoEIO);
            break;
        }
        VfsRpc req{};
        req.op = static_cast<uint8_t>(VfsSrvOp::READ);
        req.ino = locator;
        req.offset = offset;
        req.size = want;
        VfsRpc reply{};
        if (!rpc_once(req, reply)) {
            break;
        }
        rc = static_cast<int64_t>(static_cast<int16_t>(reply.status));
        if (rc < 0) {
            break;
        }
        const uint64_t got = reply.size;
        if (got > want) {
            rc = -static_cast<int64_t>(kVfsErrnoEIO);
            break;
        }
        if (!fetch_bytes_out(out, got)) {
            rc = -static_cast<int64_t>(kVfsErrnoEIO);
            break;
        }
        rc = static_cast<int64_t>(got);
    } while (false);
    claim_release();
    return rc;
}

int64_t vfs_srv_write(uint64_t handle, uint64_t offset, const uint8_t *in,
                      uint64_t size) {
    int64_t busy = 0;
    if (!claim_acquire(busy)) {
        return busy;
    }
    int64_t rc = -static_cast<int64_t>(kVfsErrnoENOSYS);
    do {
        vfs_srv_drain_pending_close();
        if (!vfs_route::vfs_srv_bound_or_rebind() ||
            !stage_bytes_in(in, size)) {
            break;
        }
        VfsRpc req{};
        req.op = static_cast<uint8_t>(VfsSrvOp::WRITE);
        req.ino = handle;
        req.offset = offset;
        req.size = size;
        VfsRpc reply{};
        if (!rpc_once(req, reply)) {
            break;
        }
        rc = static_cast<int64_t>(static_cast<int16_t>(reply.status));
        if (rc == 0) {
            if (reply.size > size) {
                rc = -static_cast<int64_t>(kVfsErrnoEIO);
            } else {
                rc = static_cast<int64_t>(reply.size);
            }
        }
    } while (false);
    claim_release();
    return rc;
}

int64_t vfs_srv_stat(VfsBackend backend, const char *path,
                     uint64_t &st_size, uint64_t &st_mode) {
    st_size = 0;
    st_mode = 0;
    int64_t busy = 0;
    if (!claim_acquire(busy)) {
        return busy;
    }
    int64_t rc = -static_cast<int64_t>(kVfsErrnoENOSYS);
    do {
        vfs_srv_drain_pending_close();
        if (!vfs_route::vfs_srv_bound_or_rebind() || !stage_name(path) ||
            !stage_dir_region(backend, path)) {
            break;
        }
        VfsRpc req{};
        req.op = static_cast<uint8_t>(VfsSrvOp::STAT);
        req.offset = static_cast<uint64_t>(backend);
        VfsRpc reply{};
        if (!rpc_once(req, reply)) {
            break;
        }
        rc = static_cast<int64_t>(static_cast<int16_t>(reply.status));
        if (rc == 0) {
            st_size = reply.offset;
            st_mode = reply.size;
        }
    } while (false);
    claim_release();
    return rc;
}

int64_t vfs_srv_readdir(VfsBackend backend, const char *path,
                        uint64_t &next_ino, char *name_out) {
    int64_t busy = 0;
    if (!claim_acquire(busy)) {
        return busy;
    }
    int64_t rc = -static_cast<int64_t>(kVfsErrnoENOSYS);
    do {
        vfs_srv_drain_pending_close();
        if (!vfs_route::vfs_srv_bound_or_rebind() || !stage_name(path) ||
            !stage_dir_region(backend, path)) {
            break;
        }
        VfsRpc req{};
        req.op = static_cast<uint8_t>(VfsSrvOp::READDIR);
        req.offset = static_cast<uint64_t>(backend);
        req.ino = next_ino;
        VfsRpc reply{};
        if (!rpc_once(req, reply)) {
            break;
        }
        rc = static_cast<int64_t>(static_cast<int16_t>(reply.status));
        if (rc == 0) {
            if (reply.size == 1) {
                rc = 1;
                break;
            }
            if (name_out == nullptr || !fetch_name_out(name_out)) {
                rc = -static_cast<int64_t>(kVfsErrnoEIO);
                break;
            }
            next_ino = reply.ino;
        }
    } while (false);
    claim_release();
    return rc;
}

int64_t vfs_srv_create(VfsBackend backend, const char *path,
                       uint64_t mode) {
    int64_t busy = 0;
    if (!claim_acquire(busy)) {
        return busy;
    }
    int64_t rc = -static_cast<int64_t>(kVfsErrnoENOSYS);
    do {
        vfs_srv_drain_pending_close();
        if (!vfs_route::vfs_srv_bound_or_rebind() || !stage_name(path)) {
            break;
        }
        VfsRpc req{};
        req.op = static_cast<uint8_t>(VfsSrvOp::CREATE);
        req.offset = static_cast<uint64_t>(backend);
        req.size = mode;
        VfsRpc reply{};
        if (!rpc_once(req, reply)) {
            break;
        }
        rc = static_cast<int64_t>(static_cast<int16_t>(reply.status));
    } while (false);
    claim_release();
    return rc;
}

int64_t vfs_srv_unlink(VfsBackend backend, const char *path) {
    int64_t busy = 0;
    if (!claim_acquire(busy)) {
        return busy;
    }
    int64_t rc = -static_cast<int64_t>(kVfsErrnoENOSYS);
    do {
        vfs_srv_drain_pending_close();
        if (!vfs_route::vfs_srv_bound_or_rebind() || !stage_name(path)) {
            break;
        }
        VfsRpc req{};
        req.op = static_cast<uint8_t>(VfsSrvOp::UNLINK);
        req.offset = static_cast<uint64_t>(backend);
        VfsRpc reply{};
        if (!rpc_once(req, reply)) {
            break;
        }
        rc = static_cast<int64_t>(static_cast<int16_t>(reply.status));
    } while (false);
    claim_release();
    return rc;
}

bool vfs_srv_backend_status(VfsBackend backend, VfsBackendStatus &out) {
    __builtin_memset(&out, 0, sizeof(out));
    int64_t busy = 0;
    if (!claim_acquire(busy)) {
        return false;
    }
    bool ok = false;
    do {
        vfs_srv_drain_pending_close();
        if (!vfs_route::vfs_srv_bound_or_rebind()) {
            break;
        }
        const uint64_t phys = vfs_route::vfs_srv_bound_phys();
        if (phys == 0) {
            break;
        }
        VfsRpc req{};
        req.op = static_cast<uint8_t>(VfsSrvOp::BACKEND_STATUS);
        req.offset = static_cast<uint64_t>(backend);
        VfsRpc reply{};
        if (!rpc_once(req, reply) || reply.status != 0) {
            break;
        }
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        const auto *slot = reinterpret_cast<const VfsBackendStatus *>(
            arch::HHDM_OFFSET + phys + kVfsStatsOffset);
        VfsBackendStatus local{};
        __builtin_memcpy(&local, slot, sizeof(local));
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        if (local.magic != kVfsBackendStatusMagic ||
            local.version != kVfsBackendStatusVersion) {
            break;
        }
        out = local;
        ok = true;
    } while (false);
    claim_release();
    return ok;
}

int64_t vfs_srv_fault_backend(VfsBackend backend) {
    int64_t busy = 0;
    if (!claim_acquire(busy)) {
        return busy;
    }
    int64_t rc = -static_cast<int64_t>(kVfsErrnoENOSYS);
    do {
        vfs_srv_drain_pending_close();
        if (!vfs_route::vfs_srv_bound_or_rebind()) {
            break;
        }
        VfsRpc req{};
        req.op = static_cast<uint8_t>(VfsSrvOp::INJECT_BACKEND_FAULT);
        req.offset = static_cast<uint64_t>(backend);
        VfsRpc reply{};
        if (!rpc_once(req, reply)) {
            break;
        }
        rc = static_cast<int64_t>(static_cast<int16_t>(reply.status));
    } while (false);
    claim_release();
    return rc;
}

// ---------------------------------------------------------------------------
// #517 Option C control-plane wrappers (claim + bounded one-RPC)
// ---------------------------------------------------------------------------

namespace {

int64_t status_of(const VfsRpc &reply) {
    return static_cast<int64_t>(static_cast<int16_t>(reply.status));
}

bool stage_control_path(VfsBackend backend, const char *path) {
    if (!stage_name(path)) {
        return false;
    }
    // The PROCFS mount root is a virtual directory: no render to stage.
    if (backend == VfsBackend::PROCFS && path != nullptr) {
        const char *p = path;
        if (p[0] == '/') {
            ++p;
        }
        if (p[0] == 'p' && p[1] == 'r' && p[2] == 'o' && p[3] == 'c' &&
            p[4] == '\0') {
            return true;
        }
    }
    return stage_dir_region(backend, path);
}

} // namespace

int64_t vfs_srv_resolve(VfsBackend backend, const char *path,
                        VfsResolveResult &out) {
    __builtin_memset(&out, 0, sizeof(out));
    int64_t busy = 0;
    if (!claim_acquire(busy)) {
        return busy;
    }
    int64_t rc = -static_cast<int64_t>(kVfsErrnoENOSYS);
    do {
        vfs_srv_drain_pending_close();
        if (!vfs_route::vfs_srv_bound_or_rebind()) {
            break;
        }
        if (!stage_control_path(backend, path)) {
            rc = -static_cast<int64_t>(kVfsErrnoENAMETOOLONG);
            break;
        }
        VfsRpc req{};
        req.op = static_cast<uint8_t>(VfsSrvOp::RESOLVE);
        req.offset = static_cast<uint64_t>(backend);
        VfsRpc reply{};
        if (!rpc_once(req, reply)) {
            break;
        }
        rc = status_of(reply);
        if (rc == 0) {
            if ((reply.ino >> 32) != 0 ||
                reply.flags != static_cast<uint8_t>(backend)) {
                rc = -static_cast<int64_t>(kVfsErrnoEIO);
                break;
            }
            out.object_ino = static_cast<uint32_t>(reply.ino);
            out.parent_ino = reply.rsvd2;
            out.size = reply.offset;
            out.mode = static_cast<uint16_t>(reply.size);
            out.backend = reply.flags;
        }
    } while (false);
    claim_release();
    return rc;
}

int64_t vfs_srv_open_meta(VfsBackend backend, const char *path,
                          uint64_t flags, bool create,
                          uint32_t expected_parent_ino,
                          uint32_t expected_object_ino, VfsOpenMeta &out) {
    __builtin_memset(&out, 0, sizeof(out));
    int64_t busy = 0;
    if (!claim_acquire(busy)) {
        return busy;
    }
    int64_t rc = -static_cast<int64_t>(kVfsErrnoENOSYS);
    do {
        vfs_srv_drain_pending_close();
        if (!vfs_route::vfs_srv_bound_or_rebind()) {
            break;
        }
        if (!stage_control_path(backend, path)) {
            rc = -static_cast<int64_t>(kVfsErrnoENAMETOOLONG);
            break;
        }
        VfsRpc req{};
        req.op = static_cast<uint8_t>(VfsSrvOp::OPEN);
        req.offset = static_cast<uint64_t>(backend);
        req.size = flags;
        if (create) {
            req.flags |= kVfsFlagOpenCreate;
        }
        req.ino = expected_parent_ino;
        req.rsvd2 = expected_object_ino;
        req.status_op = 0;
        VfsRpc reply{};
        if (!rpc_once(req, reply)) {
            break;
        }
        rc = status_of(reply);
        if (rc != 0) {
            break;
        }
        if (reply.flags != static_cast<uint8_t>(backend)) {
            rollback_close_handle(reply.ino);
            rc = -static_cast<int64_t>(kVfsErrnoEIO);
            break;
        }
        out.handle = reply.ino;
        out.object_ino = reply.rsvd2;
        out.perms = static_cast<uint32_t>(reply.size);
        out.size = reply.offset;
        out.backend = reply.flags;
        if (expected_object_ino != 0 &&
            out.object_ino != expected_object_ino) {
            rollback_close_handle(out.handle);
            out.handle = 0;
            rc = -static_cast<int64_t>(kVfsErrnoEAGAIN);
        }
    } while (false);
    claim_release();
    return rc;
}

int64_t vfs_srv_stat_meta(VfsBackend backend, const char *path,
                          uint32_t expected_ino, VfsStatMeta &out) {
    __builtin_memset(&out, 0, sizeof(out));
    int64_t busy = 0;
    if (!claim_acquire(busy)) {
        return busy;
    }
    int64_t rc = -static_cast<int64_t>(kVfsErrnoENOSYS);
    do {
        vfs_srv_drain_pending_close();
        if (!vfs_route::vfs_srv_bound_or_rebind()) {
            break;
        }
        if (!stage_control_path(backend, path)) {
            rc = -static_cast<int64_t>(kVfsErrnoENAMETOOLONG);
            break;
        }
        VfsRpc req{};
        req.op = static_cast<uint8_t>(VfsSrvOp::STAT);
        req.offset = static_cast<uint64_t>(backend);
        req.ino = expected_ino;
        VfsRpc reply{};
        if (!rpc_once(req, reply)) {
            break;
        }
        rc = status_of(reply);
        if (rc == 0) {
            if (reply.flags != static_cast<uint8_t>(backend)) {
                rc = -static_cast<int64_t>(kVfsErrnoEIO);
                break;
            }
            out.size = reply.offset;
            out.mode = static_cast<uint32_t>(reply.size);
            out.ino = reply.rsvd2;
            out.backend = reply.flags;
            if (expected_ino != 0 && out.ino != expected_ino) {
                rc = -static_cast<int64_t>(kVfsErrnoEAGAIN);
            }
        }
    } while (false);
    claim_release();
    return rc;
}

int64_t vfs_srv_readdir_meta(VfsBackend backend, const char *path,
                             uint64_t &next_ino, char *name_out) {
    int64_t busy = 0;
    if (!claim_acquire(busy)) {
        return busy;
    }
    int64_t rc = -static_cast<int64_t>(kVfsErrnoENOSYS);
    do {
        vfs_srv_drain_pending_close();
        if (!vfs_route::vfs_srv_bound_or_rebind()) {
            break;
        }
        if (!stage_control_path(backend, path)) {
            rc = -static_cast<int64_t>(kVfsErrnoENAMETOOLONG);
            break;
        }
        VfsRpc req{};
        req.op = static_cast<uint8_t>(VfsSrvOp::READDIR);
        req.offset = static_cast<uint64_t>(backend);
        req.ino = next_ino;
        VfsRpc reply{};
        if (!rpc_once(req, reply)) {
            break;
        }
        rc = status_of(reply);
        if (rc == 0) {
            if (reply.flags != static_cast<uint8_t>(backend)) {
                rc = -static_cast<int64_t>(kVfsErrnoEIO);
                break;
            }
            if (reply.size == 1) {
                rc = 1;
                break;
            }
            if (name_out == nullptr || !fetch_name_out(name_out)) {
                rc = -static_cast<int64_t>(kVfsErrnoEIO);
                break;
            }
            next_ino = reply.ino;
        }
    } while (false);
    claim_release();
    return rc;
}

namespace {

int64_t mutate_meta(VfsSrvOp op, VfsBackend backend, const char *path,
                    uint32_t mode, uint32_t expected_parent_ino,
                    uint32_t expected_object_ino, VfsMutateResult &out) {
    __builtin_memset(&out, 0, sizeof(out));
    int64_t busy = 0;
    if (!claim_acquire(busy)) {
        return busy;
    }
    int64_t rc = -static_cast<int64_t>(kVfsErrnoENOSYS);
    do {
        vfs_srv_drain_pending_close();
        if (!vfs_route::vfs_srv_bound_or_rebind()) {
            break;
        }
        if (!stage_name(path)) {
            rc = -static_cast<int64_t>(kVfsErrnoENAMETOOLONG);
            break;
        }
        if (op == VfsSrvOp::UNLINK || op == VfsSrvOp::RMDIR) {
            auto *win = window_base();
            uint64_t len = 0;
            if (win == nullptr ||
                !vfs_backend_io::stage_dir_region(
                    static_cast<uint8_t>(backend), path,
                    win + kVfsDataOffset, kVfsDataSize, len)) {
                rc = -static_cast<int64_t>(kVfsErrnoEIO);
                break;
            }
        }
        VfsRpc req{};
        req.op = static_cast<uint8_t>(op);
        req.offset = static_cast<uint64_t>(backend);
        req.size = mode;
        req.ino = expected_object_ino;
        req.rsvd2 = expected_parent_ino;
        VfsRpc reply{};
        if (!rpc_once(req, reply)) {
            break;
        }
        rc = status_of(reply);
        if (rc != 0) {
            break;
        }
        if ((reply.ino >> 32) != 0) {
            rc = -static_cast<int64_t>(kVfsErrnoEIO);
            break;
        }
        out.ino = static_cast<uint32_t>(reply.ino);
        out.observed_parent_ino = reply.rsvd2;
        if ((expected_object_ino != 0 &&
             out.ino != expected_object_ino) ||
            (expected_parent_ino != 0 &&
             out.observed_parent_ino != expected_parent_ino)) {
            rc = -static_cast<int64_t>(kVfsErrnoEAGAIN);
        }
    } while (false);
    claim_release();
    return rc;
}

} // namespace

int64_t vfs_srv_mkdir(VfsBackend backend, const char *path, uint32_t mode,
                      uint32_t expected_parent_ino,
                      uint32_t expected_object_ino,
                      VfsMutateResult &out) {
    return mutate_meta(VfsSrvOp::MKDIR, backend, path, mode,
                       expected_parent_ino, expected_object_ino, out);
}

int64_t vfs_srv_rmdir(VfsBackend backend, const char *path,
                      uint32_t expected_parent_ino,
                      uint32_t expected_object_ino,
                      VfsMutateResult &out) {
    return mutate_meta(VfsSrvOp::RMDIR, backend, path, 0,
                       expected_parent_ino, expected_object_ino, out);
}

int64_t vfs_srv_unlink_meta(VfsBackend backend, const char *path,
                            uint32_t expected_parent_ino,
                            uint32_t expected_object_ino,
                            VfsMutateResult &out) {
    return mutate_meta(VfsSrvOp::UNLINK, backend, path, 0,
                       expected_parent_ino, expected_object_ino, out);
}

int64_t vfs_srv_channel_bind(uint32_t slot, uint64_t phys,
                             uint64_t frame_handle, uint32_t chan_gen) {
    int64_t busy = 0;
    if (!claim_acquire(busy)) {
        return busy;
    }
    int64_t rc = -static_cast<int64_t>(kVfsErrnoENOSYS);
    do {
        vfs_srv_drain_pending_close();
        if (!vfs_route::vfs_srv_bound_or_rebind()) {
            break;
        }
        VfsRpc req{};
        req.op = static_cast<uint8_t>(VfsSrvOp::CHANNEL_BIND);
        // #476 S4: 16-channel budget (CONFIG_VFS_MAX_CHANNELS <= 16) uses
        // the full 4-bit wake-tag slot field; a 2-bit mask aliased 4..15.
        req.flags = static_cast<uint8_t>(slot & 0xFU);
        req.status_op = 0;
        req.rsvd = 0;
        req.ino = phys;
        req.offset = kVfsChanSize;
        req.size = frame_handle;
        req.rsvd2 = chan_gen;
        VfsRpc reply{};
        if (!rpc_once(req, reply)) {
            break;
        }
        rc = status_of(reply);
        if (rc == 0) {
            if (reply.flags != req.flags || reply.ino != req.ino ||
                reply.offset != req.offset || reply.size != req.size ||
                reply.rsvd != req.rsvd || reply.rsvd2 != req.rsvd2) {
                rc = -static_cast<int64_t>(kVfsErrnoEIO);
            }
        }
    } while (false);
    claim_release();
    return rc;
}

bool vfs_srv_test_drop_pd_window() {
    int64_t busy = 0;
    if (!claim_acquire(busy)) {
        return false;
    }
    bool ok = false;
    do {
        vfs_srv_drain_pending_close();
        if (!vfs_route::vfs_srv_bound_or_rebind()) {
            break;
        }
        VfsRpc req{};
        req.op = static_cast<uint8_t>(VfsSrvOp::TEST_WINDOW_DROP);
        VfsRpc reply{};
        if (!rpc_once(req, reply)) {
            break;
        }
        ok = status_of(reply) == 0;
    } while (false);
    claim_release();
    return ok;
}

void vfs_srv_snapshot_reset() {
    vfs_route::vfs_route_snapshot_reset();
    vfs_chan::vfs_chan_snapshot_reset();
    vfs_backend_io::snapshot_reset();
    {
        sync::IrqSpinLockGuard guard(g_close_lock);
        g_close_head = 0;
        g_close_tail = 0;
        g_close_count = 0;
        __builtin_memset(g_close_ring, 0, sizeof(g_close_ring));
    }
    __atomic_store_n(&g_close_drops, 0ULL, __ATOMIC_RELAXED);
    __atomic_store_n(&g_close_drain_sends, 0ULL, __ATOMIC_RELAXED);
    __atomic_store_n(&g_claim_busy, 0ULL, __ATOMIC_RELAXED);
    vfs_route::vfs_srv_bound_clear();
}

VfsRouteStats vfs_srv_route_stats() {
    VfsRouteStats out = vfs_route::vfs_route_stats();
    out.claim_busy = __atomic_load_n(&g_claim_busy, __ATOMIC_RELAXED);
    out.close_drops = __atomic_load_n(&g_close_drops, __ATOMIC_RELAXED);
    out.close_drain_sends =
        __atomic_load_n(&g_close_drain_sends, __ATOMIC_RELAXED);
    return out;
}

void vfs_srv_route_stats_reset() {
    vfs_route::vfs_route_stats_reset();
    __atomic_store_n(&g_close_drops, 0ULL, __ATOMIC_RELAXED);
    __atomic_store_n(&g_close_drain_sends, 0ULL, __ATOMIC_RELAXED);
    __atomic_store_n(&g_claim_busy, 0ULL, __ATOMIC_RELAXED);
}

} // namespace kernel::vfs_srv

#endif // CONFIG_VFS_SRV
