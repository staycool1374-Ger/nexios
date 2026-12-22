#include <kernel/vfs/vfs_route.hpp>
#include <kernel/ipc/vfs_channel_client.hpp>

#if CONFIG_VFS_SRV

/*
 * NexIOS RTOS — VFS microkernel route layer (issue #517 Option C).
 * Whole TU is `#if CONFIG_VFS_SRV`-guarded (OFF emits no symbols).
 *
 * Lock discipline: route ops hold no lock across IPC; the per-open
 * exclusive token lives in the OpenDescription pool (vfs.cpp); channel
 * locking is owned by vfs_chan.cpp. The shared staging claim (g_claim)
 * is taken only inside the vfs_srv.cpp control wrappers.
 */

#include <kernel/vfs/vfs_backend_io.hpp>
#include <kernel/vfs/vfs_chan.hpp>
#include <kernel/vfs/vfs_srv.hpp>
#include <kernel/vfs/vfsd.hpp>
#include <kernel/task/task.hpp>
#include <kernel/memory/checked_ptr.hpp>
#include <kernel/memory/address.hpp>
#include <kernel/arch/io.hpp>

namespace kernel::vfs_route {

namespace {

uint32_t g_bound_epoch = 0;
uint8_t g_backend_mask = 0;
uint64_t g_data_phys = 0;
uint64_t g_data_pages = 0;
vfs_srv::VfsRouteStats g_stats{};

void inc(uint64_t &v) {
    __atomic_fetch_add(&v, 1ULL, __ATOMIC_RELAXED);
}

bool starts_with_component(const char *path, const char *prefix) {
    if (path == nullptr || prefix == nullptr) {
        return false;
    }
    size_t i = 0;
    while (prefix[i] != '\0' && path[i] == prefix[i]) {
        ++i;
    }
    if (prefix[i] != '\0') {
        return false;
    }
    return path[i] == '\0' || path[i] == '/';
}

bool is_dev_path(const char *canon) {
    return starts_with_component(canon, "/dev");
}

bool str_eq(const char *a, const char *b) {
    while (*a != '\0' && *a == *b) {
        ++a;
        ++b;
    }
    return *a == *b;
}

bool is_mount_root_canon(const char *canon) {
    return str_eq(canon, "/") || str_eq(canon, "/tmp") ||
           str_eq(canon, "/proc") || str_eq(canon, "/mnt") ||
           str_eq(canon, "/mnt/ramdisk") || str_eq(canon, "/dev");
}

vfs_srv::VfsBackend backend_for(const char *canon) {
    if (starts_with_component(canon, "/tmp")) {
        return vfs_srv::VfsBackend::TMPFS;
    }
    if (starts_with_component(canon, "/proc")) {
        return vfs_srv::VfsBackend::PROCFS;
    }
    if (starts_with_component(canon, "/mnt/ramdisk")) {
        return vfs_srv::VfsBackend::RAMDISK;
    }
    if (starts_with_component(canon, "/mnt")) {
        return vfs_srv::VfsBackend::FAT32;
    }
    return vfs_srv::VfsBackend::INITRD;
}

bool append_component(char *out, size_t &len, const char *comp,
                      size_t comp_len, char out_cap) {
    (void)out_cap;
    const size_t need = (len > 1 ? 1 : 0) + comp_len;
    if (len + need >= 64) {
        return false;
    }
    if (len > 1) {
        out[len++] = '/';
    }
    for (size_t i = 0; i < comp_len; ++i) {
        out[len++] = comp[i];
    }
    out[len] = '\0';
    return true;
}

/// @brief Canonicalize an absolute/relative path with cwd, collapsing
///        '.'/'..' and enforcing the 63 B wire bound.
/// @return 0 on success, -ENAMETOOLONG on overflow, -EINVAL on bad input.
int canonicalize(TaskControlBlock &task, const char *path, char *out) {
    if (path == nullptr || path[0] == '\0') {
        return -static_cast<int>(vfs_srv::kVfsErrnoEINVAL);
    }
    char raw[320];
    size_t raw_len = 0;
    if (path[0] != '/') {
        const char *cwd = task.cwd.path;
        if (cwd[0] != '/') {
            raw[raw_len++] = '/';
        }
        size_t ci = 0;
        while (cwd[ci] != '\0' && raw_len + 1 < sizeof(raw)) {
            raw[raw_len++] = cwd[ci++];
        }
        if (raw_len == 0 || raw[raw_len - 1] != '/') {
            if (raw_len + 1 < sizeof(raw)) {
                raw[raw_len++] = '/';
            }
        }
    }
    for (size_t i = 0; path[i] != '\0' && raw_len + 1 < sizeof(raw); ++i) {
        raw[raw_len++] = path[i];
    }
    raw[raw_len] = '\0';

    out[0] = '/';
    out[1] = '\0';
    size_t out_len = 1;
    size_t i = 0;
    while (i < raw_len) {
        while (i < raw_len && raw[i] == '/') {
            ++i;
        }
        if (i >= raw_len) {
            break;
        }
        const size_t start = i;
        while (i < raw_len && raw[i] != '/') {
            ++i;
        }
        const size_t comp_len = i - start;
        if (comp_len == 1 && raw[start] == '.') {
            continue;
        }
        if (comp_len == 2 && raw[start] == '.' && raw[start + 1] == '.') {
            if (out_len > 1) {
                // Pop the last component.
                size_t pop = out_len;
                while (pop > 1 && out[pop - 1] != '/') {
                    --pop;
                }
                if (pop > 1) {
                    out_len = pop - 1;
                } else {
                    out_len = 1;
                }
                out[out_len] = '\0';
            }
            continue;
        }
        if (!append_component(out, out_len, raw + start, comp_len, 64)) {
            return -static_cast<int>(vfs_srv::kVfsErrnoENAMETOOLONG);
        }
    }
    out[out_len] = '\0';
    return 0;
}

void parent_of(const char *canon, char *out) {
    size_t len = 0;
    while (canon[len] != '\0' && len < 63) {
        out[len] = canon[len];
        ++len;
    }
    out[len] = '\0';
    size_t slash = len;
    while (slash > 0 && out[slash - 1] != '/') {
        --slash;
    }
    if (slash <= 1) {
        out[0] = '/';
        out[1] = '\0';
        return;
    }
    out[slash - 1] = '\0';
    if (out[0] == '\0') {
        out[0] = '/';
        out[1] = '\0';
    }
}

int64_t authorize(uint64_t op, uint64_t pid, const char *path, uint64_t ino) {
    if (!vfs_channel_client::authorize(op, pid, path, ino)) {
        return -static_cast<int64_t>(vfs_srv::kVfsErrnoEACCES);
    }
    return 0;
}

bool copy_out(TaskControlBlock &task, uint8_t *out, const uint8_t *src,
              uint64_t len) {
    if (len == 0) {
        return true;
    }
    if (task.is_user_) {
        return safe_copy_to_user(out, src, len);
    }
    __builtin_memcpy(out, src, len);
    return true;
}

bool copy_in(TaskControlBlock &task, uint8_t *dst, const uint8_t *in,
             uint64_t len) {
    if (len == 0) {
        return true;
    }
    if (task.is_user_) {
        return safe_copy_from_user(dst, in, len);
    }
    __builtin_memcpy(dst, in, len);
    return true;
}

/// @brief Stage one LOCAL chunk into dst (bounded) based on the PD OPEN
///        handle packing (backend << 56 | locator24 << 32 | size32).
int64_t stage_local_chunk(uint8_t backend, uint64_t pd_handle,
                          uint64_t offset, uint32_t want, uint8_t *dst,
                          uint64_t cap, uint32_t &out_len) {
    out_len = 0;
    const uint64_t base = pd_handle & 0x00FFFFFFFFFFFFFFULL;
    uint64_t len = 0;
    if (backend == static_cast<uint8_t>(vfs_srv::VfsBackend::INITRD)) {
        const uint64_t data_off = (base >> 32) & 0xFFFFFFULL;
        if (!vfs_backend_io::stage_initrd(data_off + offset, want, dst, cap,
                                          len) ||
            len != want) {
            return -static_cast<int64_t>(vfs_srv::kVfsErrnoEIO);
        }
        out_len = want;
        return 0;
    }
    if (backend == static_cast<uint8_t>(vfs_srv::VfsBackend::FAT32)) {
        const uint32_t start_cluster =
            static_cast<uint32_t>((base >> 32) & 0xFFFFFFULL);
        const uint64_t file_size = base & 0xFFFFFFFFULL;
        if (!vfs_backend_io::stage_fat32_chain(start_cluster, file_size,
                                               offset, want, dst, cap,
                                               len) ||
            len != want) {
            return -static_cast<int64_t>(vfs_srv::kVfsErrnoEIO);
        }
        out_len = want;
        return 0;
    }
    if (backend == static_cast<uint8_t>(vfs_srv::VfsBackend::RAMDISK)) {
        const uint64_t start_block = (base >> 32) & 0xFFFFFFULL;
        const uint64_t file_size = base & 0xFFFFFFFFULL;
        if (!vfs_backend_io::stage_ramdisk_span(start_block, file_size,
                                                offset, want, dst, cap,
                                                len) ||
            len != want) {
            return -static_cast<int64_t>(vfs_srv::kVfsErrnoEIO);
        }
        out_len = want;
        return 0;
    }
    return -static_cast<int64_t>(vfs_srv::kVfsErrnoEROFS);
}

} // namespace

// ---------------------------------------------------------------------------
// Bound cache / staging window
// ---------------------------------------------------------------------------

bool vfs_srv_bound_or_rebind() {
    if (__atomic_load_n(&g_bound_epoch, __ATOMIC_ACQUIRE) ==
        vfs_srv::vfs_srv_epoch()) {
        return __atomic_load_n(&g_data_phys, __ATOMIC_ACQUIRE) != 0;
    }
    vfs_srv_bound_clear();
    return vfs_srv::vfs_srv_bind();
}

void vfs_srv_record_bound(uint64_t phys, uint64_t pages, uint8_t mask,
                          uint32_t epoch) {
    __atomic_store_n(&g_data_phys, phys, __ATOMIC_RELEASE);
    __atomic_store_n(&g_data_pages, pages, __ATOMIC_RELAXED);
    __atomic_store_n(&g_backend_mask, mask, __ATOMIC_RELEASE);
    __atomic_store_n(&g_bound_epoch, epoch, __ATOMIC_RELEASE);
}

uint8_t vfs_srv_bound_mask(uint32_t epoch) {
    if (__atomic_load_n(&g_bound_epoch, __ATOMIC_ACQUIRE) != epoch) {
        return 0;
    }
    return __atomic_load_n(&g_backend_mask, __ATOMIC_ACQUIRE);
}

uint64_t vfs_srv_bound_phys() {
    if (__atomic_load_n(&g_bound_epoch, __ATOMIC_ACQUIRE) !=
        vfs_srv::vfs_srv_epoch()) {
        return 0;
    }
    return __atomic_load_n(&g_data_phys, __ATOMIC_ACQUIRE);
}

uint8_t *vfs_srv_window_base() {
    const uint64_t phys = __atomic_load_n(&g_data_phys, __ATOMIC_RELAXED);
    if (phys == 0) {
        return nullptr;
    }
    return reinterpret_cast<uint8_t *>(arch::HHDM_OFFSET + phys);
}

void vfs_srv_bound_clear() {
    __atomic_store_n(&g_data_phys, 0ULL, __ATOMIC_RELAXED);
    __atomic_store_n(&g_data_pages, 0ULL, __ATOMIC_RELAXED);
    __atomic_store_n(&g_backend_mask, 0U, __ATOMIC_RELAXED);
    __atomic_store_n(&g_bound_epoch, 0U, __ATOMIC_RELEASE);
}

// ---------------------------------------------------------------------------
// Stats / snapshot / task death
// ---------------------------------------------------------------------------

vfs_srv::VfsRouteStats vfs_route_stats() {
    vfs_srv::VfsRouteStats out{};
    __builtin_memcpy(&out, &g_stats, sizeof(out));
    return out;
}

void vfs_route_stats_reset() {
    __builtin_memset(&g_stats, 0, sizeof(g_stats));
}

void vfs_route_note_auth() {
    inc(g_stats.auth_calls);
}

void vfs_route_note_dup() {
    inc(g_stats.dup_shares);
}

void vfs_route_note_rpc() {
    inc(g_stats.vfs_rpcs);
}

void vfs_route_note_channel_wait() {
    inc(g_stats.channel_waits);
}

void vfs_route_note_notify() {
    inc(g_stats.notifies);
}

void vfs_route_note_block_call() {
    inc(g_stats.block_calls);
}

void vfs_route_note_rollback() {
    inc(g_stats.rollbacks);
}

void vfs_route_snapshot_reset() {
    vfs::open_desc_snapshot_reset();
    vfs_srv_bound_clear();
    __builtin_memset(&g_stats, 0, sizeof(g_stats));
}

void vfs_route_finish_close(const vfs::OpenDescRelease &rel, bool allow_ipc) {
    if (rel.chan_slot < vfs_srv::kVfsMaxChannels && rel.chan_gen != 0) {
        (void)vfs_chan::vfs_chan_release(rel.chan_slot, rel.chan_gen);
    }
    if (rel.pd_handle != 0) {
        if (allow_ipc) {
            (void)vfs_srv::vfs_srv_close_async_task(rel.pd_handle);
        } else {
            vfs_srv::vfs_srv_close_enqueue_teardown(rel.pd_handle);
        }
    }
    inc(g_stats.closes);
}

void vfs_route_task_died(TaskControlBlock &task, uint64_t task_id,
                         uint32_t generation) {
    (void)task;
    vfs::OpenDescRelease rel{};
    for (;;) {
        if (!vfs::open_desc_task_died(task_id, generation, rel)) {
            break;
        }
        if (rel.last) {
            if (rel.chan_slot < vfs_srv::kVfsMaxChannels &&
                rel.chan_gen != 0) {
                (void)vfs_chan::vfs_chan_release(rel.chan_slot,
                                                 rel.chan_gen);
            }
            if (rel.pd_handle != 0) {
                vfs_srv::vfs_srv_close_enqueue_teardown(rel.pd_handle);
            }
            inc(g_stats.closes);
        }
    }
}

// ---------------------------------------------------------------------------
// Path operations
// ---------------------------------------------------------------------------

int64_t vfs_route_open(TaskControlBlock &task, const char *path,
                       uint64_t flags) {
    char canon[64];
    const int cr = canonicalize(task, path, canon);
    if (cr < 0) {
        inc(g_stats.open_failures);
        return static_cast<int64_t>(cr);
    }
    if (is_dev_path(canon)) {
        return kRouteKernelLocal;
    }
    const auto backend = backend_for(canon);
    vfs_srv::VfsResolveResult res{};
    int64_t rc = vfs_srv::vfs_srv_resolve(backend, canon, res);
    bool is_create = false;
    uint32_t expected_parent = 0;
    uint32_t expected_object = 0;
    uint16_t type_bits = vfs::S_IFREG;
    if (rc == 0) {
        expected_parent = res.parent_ino;
        expected_object = res.object_ino;
        type_bits = static_cast<uint16_t>(res.mode & 0xF000U);
        if (type_bits == 0) {
            type_bits = vfs::S_IFREG;
        }
        rc = authorize(vfsd::VFS_OPEN, task.id, canon, res.object_ino);
        if (rc < 0) {
            inc(g_stats.open_failures);
            return rc;
        }
    } else if (rc == -static_cast<int64_t>(vfs_srv::kVfsErrnoENOENT) &&
               (flags & vfs::O_CREAT) != 0) {
        if (backend != vfs_srv::VfsBackend::TMPFS) {
            inc(g_stats.open_failures);
            return -static_cast<int64_t>(vfs_srv::kVfsErrnoEROFS);
        }
        char parent[64];
        parent_of(canon, parent);
        vfs_srv::VfsResolveResult pres{};
        const int64_t prc =
            vfs_srv::vfs_srv_resolve(backend, parent, pres);
        if (prc != 0) {
            inc(g_stats.open_failures);
            return prc;
        }
        if ((pres.mode & vfs::S_IFDIR) == 0) {
            inc(g_stats.open_failures);
            return -static_cast<int64_t>(vfs_srv::kVfsErrnoENOTDIR);
        }
        rc = authorize(vfsd::VFS_OPEN_CREATE, task.id, canon,
                       pres.object_ino);
        if (rc < 0) {
            inc(g_stats.open_failures);
            return rc;
        }
        expected_parent = pres.object_ino;
        expected_object = 0;
        type_bits = vfs::S_IFREG;
        is_create = true;
    } else {
        inc(g_stats.open_failures);
        return rc;
    }

    vfs_srv::VfsOpenMeta meta{};
    rc = vfs_srv::vfs_srv_open_meta(backend, canon, flags, is_create,
                                    expected_parent, expected_object,
                                    meta);
    if (rc != 0) {
        inc(g_stats.open_failures);
        return rc;
    }
    const bool remote =
        backend == vfs_srv::VfsBackend::TMPFS &&
        type_bits != static_cast<uint16_t>(vfs::S_IFDIR);
    uint32_t slot = 0;
    uint32_t gen = 0;
    uint64_t phys = 0;
    uint8_t *stage = nullptr;
    if (remote) {
        rc = vfs_chan::vfs_chan_mint_remote(meta.handle, meta.size,
                                            meta.perms, slot, gen, phys);
        if (rc == 0) {
            rc = vfs_chan::vfs_chan_bind_remote(slot, gen);
        }
    } else {
        rc = vfs_chan::vfs_chan_open_local(
            static_cast<uint8_t>(backend), slot, gen, stage);
    }
    if (rc != 0) {
        if (meta.handle != 0) {
            vfs_route_note_rollback();
            (void)vfs_srv::vfs_srv_close_async_task(meta.handle);
        }
        inc(g_stats.open_failures);
        return rc;
    }
    const uint32_t mode =
        static_cast<uint32_t>(type_bits) | (meta.perms & 07777U) |
        (is_create ? static_cast<uint32_t>(vfs::S_IFREG) : 0U);
    const uint32_t oid = vfs::open_desc_alloc(
        remote ? static_cast<uint8_t>(vfs::OpenKind::REMOTE)
               : static_cast<uint8_t>(vfs::OpenKind::LOCAL),
        static_cast<uint8_t>(backend), meta.object_ino, meta.size, mode,
        flags, meta.handle, slot, gen, canon);
    if (oid == 0) {
        vfs_route_note_rollback();
        (void)vfs_chan::vfs_chan_release(slot, gen);
        (void)vfs_srv::vfs_srv_close_async_task(meta.handle);
        inc(g_stats.open_failures);
        return -static_cast<int64_t>(vfs_srv::kVfsErrnoENFILE);
    }
    const int fd = task.fd_table.alloc();
    if (fd < 0) {
        const vfs::OpenDescRelease rel = vfs::open_desc_fd_unref(oid);
        if (rel.last) {
            vfs_route_finish_close(rel, true);
        }
        inc(g_stats.open_failures);
        return -static_cast<int64_t>(vfs_srv::kVfsErrnoENFILE);
    }
    auto &desc = task.fd_table.fds[fd];
    desc.vnode = nullptr;
    desc.offset = 0;
    desc.flags = flags;
    desc.used = true;
    desc.open_id = oid;
    inc(g_stats.opens);
    if (remote) {
        inc(g_stats.opens_remote);
    } else {
        inc(g_stats.opens_local);
    }
    if (is_create) {
        inc(g_stats.opens_create);
    }
    return fd;
}

int64_t vfs_route_stat(TaskControlBlock &task, const char *path,
                       vfs::VfsStat &out) {
    char canon[64];
    const int cr = canonicalize(task, path, canon);
    if (cr < 0) {
        return static_cast<int64_t>(cr);
    }
    if (is_dev_path(canon)) {
        return kRouteKernelLocal;
    }
    const auto backend = backend_for(canon);
    vfs_srv::VfsResolveResult res{};
    int64_t rc = vfs_srv::vfs_srv_resolve(backend, canon, res);
    if (rc != 0) {
        return rc;
    }
    rc = authorize(vfsd::VFS_STAT, task.id, canon, res.object_ino);
    if (rc < 0) {
        return rc;
    }
    vfs_srv::VfsStatMeta sm{};
    rc = vfs_srv::vfs_srv_stat_meta(backend, canon, res.object_ino, sm);
    if (rc != 0) {
        return rc;
    }
    uint16_t type_bits = static_cast<uint16_t>(res.mode & 0xF000U);
    if (type_bits == 0) {
        type_bits = vfs::S_IFREG;
    }
    out.st_size = sm.size;
    out.st_mode = static_cast<uint16_t>(type_bits |
                                        (sm.mode & 07777U));
    inc(g_stats.stats);
    return 0;
}

int64_t vfs_route_readdir(TaskControlBlock &task, int fd, uint64_t &pos,
                          vfs::Dirent &dent) {
    auto *f = task.fd_table.get(fd);
    if (!f) {
        return -static_cast<int64_t>(vfs_srv::kVfsErrnoENOENT);
    }
    if (!vfs_route_is_pd_fd(*f)) {
        return kRouteKernelLocal;
    }
    vfs::OpenDescription *d = vfs::open_desc_get(f->open_id);
    if (!d) {
        return -static_cast<int64_t>(vfs_srv::kVfsErrnoENOENT);
    }
    const auto backend =
        static_cast<vfs_srv::VfsBackend>(d->backend);
    char name[vfs_srv::kVfsMaxName];
    __builtin_memset(name, 0, sizeof(name));
    int64_t rc = vfs_srv::vfs_srv_readdir_meta(backend, d->path, pos, name);
    if (rc == 1) {
        return 1;
    }
    if (rc != 0) {
        return rc;
    }
    size_t i = 0;
    while (i + 1 < sizeof(dent.d_name) && name[i] != '\0') {
        dent.d_name[i] = name[i];
        ++i;
    }
    dent.d_name[i] = '\0';
    dent.d_ino = pos;
    inc(g_stats.readdirs);
    return 0;
}

int64_t vfs_route_mkdir(TaskControlBlock &task, const char *path,
                        uint16_t mode) {
    char canon[64];
    const int cr = canonicalize(task, path, canon);
    if (cr < 0) {
        return static_cast<int64_t>(cr);
    }
    if (is_mount_root_canon(canon)) {
        return -static_cast<int64_t>(vfs_srv::kVfsErrnoEEXIST);
    }
    if (is_dev_path(canon)) {
        return kRouteKernelLocal;
    }
    const auto backend = backend_for(canon);
    if (backend != vfs_srv::VfsBackend::TMPFS) {
        return -static_cast<int64_t>(vfs_srv::kVfsErrnoEROFS);
    }
    char parent[64];
    parent_of(canon, parent);
    vfs_srv::VfsResolveResult pres{};
    int64_t rc = vfs_srv::vfs_srv_resolve(backend, parent, pres);
    if (rc != 0) {
        return rc;
    }
    rc = authorize(vfsd::VFS_MKDIR, task.id, canon, pres.object_ino);
    if (rc < 0) {
        return rc;
    }
    vfs_srv::VfsMutateResult out{};
    rc = vfs_srv::vfs_srv_mkdir(backend, canon, mode, pres.object_ino, 0,
                                out);
    if (rc == 0) {
        inc(g_stats.mkdirs);
    }
    return rc;
}

int64_t vfs_route_unlink(TaskControlBlock &task, const char *path,
                         bool rmdir) {
    char canon[64];
    const int cr = canonicalize(task, path, canon);
    if (cr < 0) {
        return static_cast<int64_t>(cr);
    }
    if (is_mount_root_canon(canon)) {
        return -static_cast<int64_t>(vfs_srv::kVfsErrnoEBUSY);
    }
    if (is_dev_path(canon)) {
        return kRouteKernelLocal;
    }
    const auto backend = backend_for(canon);
    if (backend != vfs_srv::VfsBackend::TMPFS) {
        return -static_cast<int64_t>(vfs_srv::kVfsErrnoEROFS);
    }
    vfs_srv::VfsResolveResult res{};
    int64_t rc = vfs_srv::vfs_srv_resolve(backend, canon, res);
    if (rc != 0) {
        return rc;
    }
    rc = authorize(rmdir ? vfsd::VFS_RMDIR : vfsd::VFS_UNLINK, task.id,
                   canon, res.parent_ino);
    if (rc < 0) {
        return rc;
    }
    vfs_srv::VfsMutateResult out{};
    rc = rmdir ? vfs_srv::vfs_srv_rmdir(backend, canon, res.parent_ino,
                                        res.object_ino, out)
               : vfs_srv::vfs_srv_unlink_meta(backend, canon,
                                              res.parent_ino,
                                              res.object_ino, out);
    if (rc == 0) {
        if (rmdir) {
            inc(g_stats.rmdirs);
        } else {
            inc(g_stats.unlinks);
        }
    }
    return rc;
}

// ---------------------------------------------------------------------------
// Per-fd data operations (exclusive token; LOCAL/REMOTE)
// ---------------------------------------------------------------------------

bool vfs_route_is_pd_fd(const vfs::FileDescription &f) {
    return f.vnode == nullptr && f.open_id != 0;
}

int64_t vfs_route_read(vfs::FileDescription &f, TaskControlBlock &task,
                       uint8_t *out, uint64_t count) {
    if (!vfs_route_is_pd_fd(f)) {
        return kRouteKernelLocal;
    }
    vfs::OpenDescription *d = vfs::open_desc_get(f.open_id);
    if (!d) {
        return -static_cast<int64_t>(vfs_srv::kVfsErrnoENOENT);
    }
    if (!vfs::open_desc_op_enter(f.open_id, task.id, task.generation)) {
        return -static_cast<int64_t>(vfs_srv::kVfsErrnoEAGAIN);
    }
    const uint8_t kind = d->kind;
    const uint8_t backend = d->backend;
    const uint64_t pd_handle = d->pd_handle;
    const uint32_t slot = d->chan_slot;
    const uint32_t gen = d->chan_gen;
    uint64_t offset = __atomic_load_n(&d->offset, __ATOMIC_ACQUIRE);
    uint64_t file_size = __atomic_load_n(&d->file_size, __ATOMIC_ACQUIRE);
    const uint64_t kMaxTotal = 1ULL << 20;
    const uint64_t limit = count < kMaxTotal ? count : kMaxTotal;
    int64_t result = 0;
    uint64_t done = 0;
    if (limit == 0) {
        result = 0;
        goto exit;
    }
    if (kind == static_cast<uint8_t>(vfs::OpenKind::LOCAL)) {
        uint8_t *stage = vfs_chan::vfs_chan_local_buffer(slot, gen);
        if (stage == nullptr) {
            result = -static_cast<int64_t>(vfs_srv::kVfsErrnoEIO);
            goto exit;
        }
        if (backend == static_cast<uint8_t>(vfs_srv::VfsBackend::PROCFS)) {
            uint64_t rendered = 0;
            if (!vfs_backend_io::stage_procfs_render(
                    pd_handle & 0x00FFFFFFFFFFFFFFULL, stage,
                    vfs_srv::kVfsChanDataSize, rendered)) {
                result = -static_cast<int64_t>(vfs_srv::kVfsErrnoEIO);
                goto exit;
            }
            if (offset >= rendered) {
                result = 0;
                goto exit;
            }
            const uint64_t avail = rendered - offset;
            const uint64_t want = limit < avail ? limit : avail;
            uint64_t pos = 0;
            while (pos < want) {
                uint64_t chunk = want - pos;
                if (chunk > vfs_srv::kVfsChanDataSize) {
                    chunk = vfs_srv::kVfsChanDataSize;
                }
                if (!copy_out(task, out + done,
                              stage + offset + pos, chunk)) {
                    result = done == 0
                                 ? -static_cast<int64_t>(
                                       vfs_srv::kVfsErrnoEIO)
                                 : static_cast<int64_t>(done);
                    goto exit;
                }
                pos += chunk;
                done += chunk;
            }
            offset += done;
            __atomic_store_n(&d->offset, offset, __ATOMIC_RELEASE);
            result = static_cast<int64_t>(done);
            goto exit;
        }
        while (done < limit) {
            if (offset >= file_size) {
                break; // EOF clamp
            }
            uint64_t chunk = limit - done;
            if (chunk > vfs_srv::kVfsChanDataSize) {
                chunk = vfs_srv::kVfsChanDataSize;
            }
            if (chunk > file_size - offset) {
                chunk = file_size - offset;
            }
            uint32_t staged = 0;
            const int64_t sr = stage_local_chunk(
                backend, pd_handle, offset, static_cast<uint32_t>(chunk),
                stage, vfs_srv::kVfsChanDataSize, staged);
            if (sr != 0) {
                result = done == 0 ? sr : static_cast<int64_t>(done);
                goto exit;
            }
            if (!copy_out(task, out + done, stage, staged)) {
                result = done == 0
                             ? -static_cast<int64_t>(
                                   vfs_srv::kVfsErrnoEIO)
                             : static_cast<int64_t>(done);
                goto exit;
            }
            offset += staged;
            done += staged;
            if (staged < chunk) {
                break;
            }
        }
        __atomic_store_n(&d->offset, offset, __ATOMIC_RELEASE);
        result = static_cast<int64_t>(done);
        goto exit;
    }
    // REMOTE TMPFS ring chunks: local EOF short-circuit matches LOCAL (no
    // zero-length ring op / PD wake when the offset is already at EOF).
    if (offset >= file_size) {
        result = 0;
        goto exit;
    }
    while (done < limit) {
        uint64_t want = limit - done;
        if (want > vfs_srv::kVfsChanDataSize) {
            want = vfs_srv::kVfsChanDataSize;
        }
        uint8_t *scratch = vfs_chan::vfs_chan_scratch_buffer(slot);
        if (scratch == nullptr) {
            result = done == 0
                         ? -static_cast<int64_t>(vfs_srv::kVfsErrnoEIO)
                         : static_cast<int64_t>(done);
            goto exit;
        }
        uint32_t got = 0;
        uint64_t new_size = file_size;
        const int64_t rr = vfs_chan::vfs_chan_remote_io(
            slot, gen, false, offset, scratch, static_cast<uint32_t>(want),
            got, new_size);
        if (rr < 0) {
            result = done == 0 ? rr : static_cast<int64_t>(done);
            break;
        }
        if (got == 0) {
            break;
        }
        if (!copy_out(task, out + done, scratch, got)) {
            result = done == 0
                         ? -static_cast<int64_t>(vfs_srv::kVfsErrnoEIO)
                         : static_cast<int64_t>(done);
            break;
        }
        offset += got;
        done += got;
        file_size = new_size;
        if (got < want) {
            break; // short transfer
        }
    }
    __atomic_store_n(&d->offset, offset, __ATOMIC_RELEASE);
    if (done > 0 || result > 0) {
        __atomic_store_n(&d->file_size, file_size, __ATOMIC_RELEASE);
    }
    if (result == 0) {
        result = static_cast<int64_t>(done);
    }

exit: {
    const vfs::OpenDescRelease rel =
        vfs::open_desc_op_exit(f.open_id, task.id, task.generation);
    if (rel.last) {
        vfs_route_finish_close(rel, true);
    }
}
    if (result > 0) {
        inc(g_stats.reads);
    }
    return result;
}

int64_t vfs_route_write(vfs::FileDescription &f, TaskControlBlock &task,
                        const uint8_t *in, uint64_t count) {
    if (!vfs_route_is_pd_fd(f)) {
        return kRouteKernelLocal;
    }
    vfs::OpenDescription *d = vfs::open_desc_get(f.open_id);
    if (!d) {
        return -static_cast<int64_t>(vfs_srv::kVfsErrnoENOENT);
    }
    if (!vfs::open_desc_op_enter(f.open_id, task.id, task.generation)) {
        return -static_cast<int64_t>(vfs_srv::kVfsErrnoEAGAIN);
    }
    const uint8_t kind = d->kind;
    const uint32_t slot = d->chan_slot;
    const uint32_t gen = d->chan_gen;
    uint64_t offset = __atomic_load_n(&d->offset, __ATOMIC_ACQUIRE);
    uint64_t file_size = __atomic_load_n(&d->file_size, __ATOMIC_ACQUIRE);
    const uint64_t kMaxTotal = 1ULL << 20;
    const uint64_t limit = count < kMaxTotal ? count : kMaxTotal;
    int64_t result = 0;
    uint64_t done = 0;
    if (kind != static_cast<uint8_t>(vfs::OpenKind::REMOTE)) {
        result = -static_cast<int64_t>(vfs_srv::kVfsErrnoEROFS);
        goto exit;
    }
    if (limit == 0) {
        result = 0;
        goto exit;
    }
    while (done < limit) {
        uint64_t want = limit - done;
        if (want > vfs_srv::kVfsChanDataSize) {
            want = vfs_srv::kVfsChanDataSize;
        }
        uint8_t *scratch = vfs_chan::vfs_chan_scratch_buffer(slot);
        if (scratch == nullptr) {
            result = done == 0
                         ? -static_cast<int64_t>(vfs_srv::kVfsErrnoEIO)
                         : static_cast<int64_t>(done);
            goto exit;
        }
        if (!copy_in(task, scratch, in + done, want)) {
            result = done == 0
                         ? -static_cast<int64_t>(vfs_srv::kVfsErrnoEIO)
                         : static_cast<int64_t>(done);
            goto exit;
        }
        uint32_t written = 0;
        uint64_t new_size = file_size;
        const int64_t wr = vfs_chan::vfs_chan_remote_io(
            slot, gen, true, offset, scratch, static_cast<uint32_t>(want),
            written, new_size);
        if (wr < 0) {
            result = done == 0 ? wr : static_cast<int64_t>(done);
            break;
        }
        if (written == 0) {
            break;
        }
        offset += written;
        done += written;
        file_size = new_size;
        if (written < want) {
            break;
        }
    }
    __atomic_store_n(&d->offset, offset, __ATOMIC_RELEASE);
    __atomic_store_n(&d->file_size, file_size, __ATOMIC_RELEASE);
    if (result == 0) {
        result = static_cast<int64_t>(done);
    }

exit: {
    const vfs::OpenDescRelease rel =
        vfs::open_desc_op_exit(f.open_id, task.id, task.generation);
    if (rel.last) {
        vfs_route_finish_close(rel, true);
    }
}
    if (result > 0) {
        inc(g_stats.writes);
    }
    return result;
}

int64_t vfs_route_lseek(vfs::FileDescription &f, int64_t offset, int whence,
                        uint64_t &out_pos) {
    if (!vfs_route_is_pd_fd(f)) {
        return kRouteKernelLocal;
    }
    vfs::OpenDescription *d = vfs::open_desc_get(f.open_id);
    if (!d) {
        return -static_cast<int64_t>(vfs_srv::kVfsErrnoENOENT);
    }
    const uint64_t cur = __atomic_load_n(&d->offset, __ATOMIC_ACQUIRE);
    const uint64_t size = __atomic_load_n(&d->file_size, __ATOMIC_ACQUIRE);
    int64_t base = 0;
    if (whence == vfs::SEEK_SET) {
        base = 0;
    } else if (whence == vfs::SEEK_CUR) {
        base = static_cast<int64_t>(cur);
    } else if (whence == vfs::SEEK_END) {
        base = static_cast<int64_t>(size);
    } else {
        return -static_cast<int64_t>(vfs_srv::kVfsErrnoEINVAL);
    }
    const int64_t next = base + offset;
    if (next < 0) {
        return -static_cast<int64_t>(vfs_srv::kVfsErrnoEINVAL);
    }
    __atomic_store_n(&d->offset, static_cast<uint64_t>(next),
                     __ATOMIC_RELEASE);
    out_pos = static_cast<uint64_t>(next);
    inc(g_stats.lseeks);
    return next;
}

bool vfs_route_fstat(const vfs::FileDescription &f, vfs::VfsStat &out) {
    if (!vfs_route_is_pd_fd(f)) {
        return false;
    }
    vfs::OpenDescription *d = vfs::open_desc_get(f.open_id);
    if (!d) {
        return false;
    }
    out.st_size = __atomic_load_n(&d->file_size, __ATOMIC_ACQUIRE);
    out.st_mode = static_cast<uint16_t>(d->mode);
    inc(g_stats.fstats);
    return true;
}

} // namespace kernel::vfs_route

#endif // CONFIG_VFS_SRV
