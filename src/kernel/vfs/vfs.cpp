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

/// @file vfs.cpp
/// @brief VFS core implementation: path resolution, mounting, file/directory
/// ops.

#include <kernel/vfs/vfs.hpp>
#include <kernel/ipc/vfs_client.hpp>
#include <kernel/ipc/vfs_channel_client.hpp>
#include <kernel/ipc/pd_registry.hpp>
#include <kernel/vfs/pipe.hpp>
#include <kernel/cap/cwd.hpp>
#include <kernel/vfs/tmpfs.hpp>
#include <kernel/vfs/ramdisk_fs.hpp>
#include <kernel/vfs/devfs.hpp>
#include <kernel/vfs/procfs.hpp>
#include <kernel/vfs/initrd_fs.hpp>
#include <kernel/vfs/fat32_fs.hpp>
#include <kernel/task/scheduler.hpp>
#include <kernel/task/task.hpp>
#include <kernel/test/resource_tracker.hpp>
#ifdef CONFIG_TEST
#include <kernel/test/test_isolate.hpp>
#endif
#include <string.hpp>
#include <utils.hpp>
#include <kernel/vfs/vfs_errors.hpp>
#if CONFIG_VFS_SRV
#include <kernel/vfs/vfs_route.hpp>
#include <kernel/vfs/vfs_chan.hpp>
#include <kernel/vfs/vfs_srv.hpp>
#include <kernel/sync/irq_spinlock_guard.hpp>
#endif

using namespace kernel::errors;

namespace kernel {
namespace vfs {

static Mount mount_table[MAX_MOUNTS];
static size_t mount_count = 0;
static Vnode *root_vnode_global = nullptr;

/// @brief Get the global root vnode.
Vnode *get_root_vnode() {
    return root_vnode_global;
}

/// @brief Set the global root vnode.
void set_root_vnode(Vnode &vnode) {
    root_vnode_global = &vnode;
}

/// @brief Resolve an absolute or relative path to a vnode.
/// @return The vnode, or nullptr if not found.
Vnode *resolve(const char *path) {
#ifdef CONFIG_TEST
    kernel::test::mark_vfs_touched();
#endif
    if (!path || !*path)
        return nullptr;

    TaskControlBlock *task = Scheduler::current_task();

    bool is_absolute = (path[0] == '/');
    const char *search = path;
    Vnode *current = nullptr;
    // Issue #268: ownership of `current`.  The initial node (mount root /
    // cwd / global root) is BORROWED; every adopted `lookup()` result is
    // OWNED and must be released before reassignment or on failure.  The
    // final return is always OWNED (borrowed finals are inc'd on exit).
    bool owned = false;

    if (is_absolute) {
        Mount *best = nullptr;
        size_t best_len = 0;
        for (size_t i = 0; i < mount_count; ++i) {
            if (!mount_table[i].used)
                continue;
            const char *mp = mount_table[i].mount_point;
            size_t mplen = strlen(mp);
            if (strncmp(path, mp, mplen) == 0) {
                // Live-session finding (#77 report): the root mount "/"
                // (mplen 1) must match every absolute path — requiring
                // path[1] to be '/' or NUL meant no direct child of /
                // ("/hey.c.elf", "/etc/rc") ever resolved, while submount
                // paths ("/tmp/x", "/dev/tty") worked. The separator
                // guard still applies to longer mount points ("/devXYZ"
                // must not match "/dev").
                if (mplen == 1 || path[mplen] == '/' ||
                    path[mplen] == '\0') {
                    if (mplen > best_len) {
                        best = &mount_table[i];
                        best_len = mplen;
                    }
                }
            }
        }
        if (!best)
            return nullptr;
        current = best->root_vnode;
        search = path + best_len;
        while (*search == '/')
            ++search;
    } else {
        current =
            (task && cap::cwd_legacy_vnode(task->cwd)) ? static_cast<Vnode *>(cap::cwd_legacy_vnode(task->cwd)) : root_vnode_global;
    }

    if (!current)
        return nullptr;

    char comp[MAX_PATH];
    while (*search) {
        while (*search == '/')
            ++search;
        if (!*search)
            break;

        size_t i = 0;
        while (*search && *search != '/' && i < MAX_PATH - 1) {
            comp[i++] = *search++;
        }
        comp[i] = '\0';

        if (comp[0] == '.' && comp[1] == '\0')
            continue;

        if (comp[0] == '.' && comp[1] == '.' && comp[2] == '\0') {
            if (current->parent) {
                // Parent links are borrowed: drop an owned `current`
                // first, then adopt borrowed (owned = false).
                if (owned) {
                    release(current);
                    owned = false;
                }
                current = current->parent;
                continue;
            }
            for (size_t i = 0; i < mount_count; ++i) {
                if (!mount_table[i].used)
                    continue;
                if (mount_table[i].root_vnode != current)
                    continue;
                const char *mp = mount_table[i].mount_point;
                const char *last_slash = nullptr;
                for (const char *p = mp; *p; ++p) {
                    if (*p == '/')
                        last_slash = p;
                }
                if (last_slash && last_slash > mp) {
                    size_t len = static_cast<size_t>(last_slash - mp);
                    if (len >= MAX_PATH)
                        len = MAX_PATH - 1;
                    char parent_path[MAX_PATH];
                    __builtin_memcpy(parent_path, mp, len);
                    parent_path[len] = '\0';
                    if (owned) {
                        release(current);
                        owned = false;
                    }
                    current = resolve(parent_path);
                    owned = true;
                } else if (last_slash == mp) {
                    if (owned) {
                        release(current);
                        owned = false;
                    }
                    current = resolve("/");
                    owned = true;
                }
                if (!current)
                    return nullptr; // inner resolve failed: nothing owned
                break;
            }
            continue;
        }

        Vnode *child = nullptr;
        bool child_from_mount = false;
        for (size_t i = 0; i < mount_count; ++i) {
            if (!mount_table[i].used)
                continue;
            const char *mp = mount_table[i].mount_point;
            const char *name_start = mp;
            for (const char *p = mp; *p; ++p) {
                if (*p == '/')
                    name_start = p + 1;
            }
            if (strcmp(name_start, comp) == 0) {
                child = mount_table[i].root_vnode;
                child_from_mount = true;
                break;
            }
        }
        if (!child) {
            child =
                current->ops ? current->ops->lookup(*current, comp) : nullptr;
        }
        if (!child) {
            if (owned)
                release(current);
            return nullptr;
        }
        if (owned)
            release(current);
        // Mount roots are borrowed (owned = false); lookup results are
        // callee-owned (owned = true) — borrowed ones (tmpfs cache,
        // devfs statics) are refcount-0, so release() no-ops on them.
        owned = !child_from_mount;
        current = child;
    }

    if (current && !owned) {
        // Uniform OWNED return: the initial node (mount root / cwd /
        // global root) is borrowed during traversal — take the caller's
        // reference here so every resolve() result releases exactly once.
        vnode_ref_inc(current);
    }
    return current;
}

/// @brief Mount a filesystem at a mount point.
/// @return 0 on success, VFS_INVALID on failure.
int mount(Filesystem &filesystem, const char *mount_point) {
#ifdef CONFIG_TEST
    kernel::test::mark_vfs_touched();
#endif
    if (!filesystem.get_root || mount_count >= MAX_MOUNTS)
        return VFS_INVALID;

    Vnode *root = filesystem.get_root();
    if (!root)
        return VFS_INVALID;

    mount_table[mount_count].mount_point = mount_point;
    mount_table[mount_count].fs = &filesystem;
    mount_table[mount_count].root_vnode = root;
    mount_table[mount_count].used = true;
    ++mount_count;

    if (mount_count == 1) {
        root_vnode_global = root;
    }

    return 0;
}

/// @brief Maximum underlying names remembered for mount dedup (#346).
/// Bounds the phase-2 re-walk name table. Entries beyond the cap are
/// still counted for the phase boundary but skipped for dedup: a mount
/// colliding with an over-cap entry then double-lists instead of hiding
/// (fail-visible; resolve() shadowing already defines that ambiguity).
static constexpr size_t VFS_MERGED_MAX_SEEN = 64;

/// @brief Leaf component of a mount path ("" for "/" itself).
static const char *mount_leaf_name(const char *mount_point) {
    const char *leaf_name = mount_point;
    for (const char *scan = mount_point; *scan != '\0'; ++scan) {
        if (*scan == '/')
            leaf_name = scan + 1;
    }
    return leaf_name;
}

/// @brief Parent path of a mount point into out_parent.
/// @return false for "/" itself, non-absolute paths, or truncation.
static bool mount_parent_path(const char *mount_point, char *out_parent,
                              size_t parent_size) {
    if (mount_point == nullptr || mount_point[0] != '/' ||
        mount_point[1] == '\0' || parent_size == 0) {
        return false;
    }
    const char *last_slash = nullptr;
    for (const char *scan = mount_point + 1; *scan != '\0'; ++scan) {
        if (*scan == '/')
            last_slash = scan;
    }
    if (last_slash == nullptr) {
        // Direct child of root ("/mnt"): parent is "/".
        if (parent_size < 2)
            return false;
        out_parent[0] = '/';
        out_parent[1] = '\0';
        return true;
    }
    const size_t parent_len = static_cast<size_t>(last_slash - mount_point);
    if (parent_len + 1 > parent_size)
        return false;
    for (size_t idx = 0; idx < parent_len; ++idx)
        out_parent[idx] = mount_point[idx];
    out_parent[parent_len] = '\0';
    return true;
}

/// @brief Read a directory entry, overlaying child mount points (#346).
int readdir_merged(Vnode &dir_vnode, uint64_t &pos, Dirent &dent) {
#ifdef CONFIG_TEST
    kernel::test::mark_vfs_touched();
#endif
    // Phase 1: the filesystem's own entries. A missing ops table or
    // readdir hook (test fakes) means an empty underlying phase. The
    // hooks own the cursor units (initrd: raw cpio index; fat32: raw dir
    // slot — both advance past skipped entries), so pos passes through
    // untouched into the phase boundary below.
    const VnodeOps *ops = dir_vnode.ops;
    if (ops != nullptr && ops->readdir != nullptr) {
        if (ops->readdir(dir_vnode, pos, dent) == 0)
            return 0;
    }
    // Phase 2: mount-table overlay. Re-walk the underlying entries to
    // learn the phase boundary as an EOF CURSOR (not a yielded count —
    // issue #358: raw-slot strides inflate pos past yielded counts, so a
    // yielded-count boundary skips overlay candidates) and the names
    // already yielded (exact-match dedup). Walk-until-EOF matches the
    // cmd_ls loop shape; the stuck-hook break keeps it terminating.
    // Deterministic hooks re-walk to the caller's EOF cursor, making the
    // first overlay index 0; concurrent mutation fails closed below.
    uint64_t underlying_eof = 0;
    char seen_names[VFS_MERGED_MAX_SEEN][sizeof(Dirent::d_name)];
    size_t seen_count = 0;
    if (ops != nullptr && ops->readdir != nullptr) {
        uint64_t walk_pos = 0;
        Dirent walk_dent{};
        while (true) {
            const uint64_t before_pos = walk_pos;
            if (ops->readdir(dir_vnode, walk_pos, walk_dent) != 0)
                break;
            if (walk_pos <= before_pos)
                break; // stuck hook: fail closed with what we learned
            if (seen_count < VFS_MERGED_MAX_SEEN) {
                size_t name_idx = 0;
                while (walk_dent.d_name[name_idx] != '\0' &&
                       name_idx < sizeof(seen_names[0]) - 1) {
                    seen_names[seen_count][name_idx] =
                        walk_dent.d_name[name_idx];
                    ++name_idx;
                }
                seen_names[seen_count][name_idx] = '\0';
                ++seen_count;
            }
        }
        underlying_eof = walk_pos;
    }
    if (pos < underlying_eof)
        return VFS_INVALID; // shrunk mid-listing: fail closed, no guess
    const uint64_t mount_index = pos - underlying_eof;
    // Holds no locks: per-call ops locking only, mount_table is read
    // unlocked under the UP assumption (same as resolve(), spec §1.4).
    uint64_t candidate_index = 0;
    for (size_t mount_idx = 0; mount_idx < mount_count; ++mount_idx) {
        if (!mount_table[mount_idx].used)
            continue;
        const char *mount_point = mount_table[mount_idx].mount_point;
        if (mount_point == nullptr)
            continue;
        const char *leaf_name = mount_leaf_name(mount_point);
        if (leaf_name[0] == '\0')
            continue; // "/" itself is never a child entry
        char parent_path[MAX_PATH];
        parent_path[0] = '\0';
        if (!mount_parent_path(mount_point, parent_path, sizeof(parent_path)))
            continue;
        Vnode *parent_vnode = resolve(parent_path);
        if (parent_vnode == nullptr)
            continue;
        const bool is_child = vnode_identity_match(&dir_vnode, parent_vnode,
                                                   dir_vnode.ino);
        release(parent_vnode); // issue #268: owned resolve result
        if (!is_child)
            continue;
        bool already_listed = false;
        for (size_t seen_idx = 0; seen_idx < seen_count; ++seen_idx) {
            if (strcmp(seen_names[seen_idx], leaf_name) == 0) {
                already_listed = true;
                break;
            }
        }
        if (already_listed)
            continue;
        if (candidate_index != mount_index) {
            ++candidate_index;
            continue;
        }
        size_t name_idx = 0;
        while (leaf_name[name_idx] != '\0' &&
               name_idx < sizeof(dent.d_name) - 1) {
            dent.d_name[name_idx] = leaf_name[name_idx];
            ++name_idx;
        }
        dent.d_name[name_idx] = '\0';
        const Vnode *child_root = mount_table[mount_idx].root_vnode;
        dent.d_ino = (child_root != nullptr) ? child_root->ino : 0;
        ++pos;
        return 0;
    }
    return VFS_INVALID;
}

/// @brief Initialize the VFS subsystem (clear mount table).
void init() {
#if CONFIG_VFS_SRV
    open_desc_snapshot_reset();
    vfs_chan::vfs_chan_init();
#endif
    mount_count = 0;
    for (size_t i = 0; i < MAX_MOUNTS; ++i) {
        mount_table[i].used = false;
        mount_table[i].mount_point = nullptr;
        mount_table[i].fs = nullptr;
        mount_table[i].root_vnode = nullptr;
    }
}

/// @brief Reset VFS globals and re-mount standard filesystems.
void reset_and_remount() {
#ifdef CONFIG_TEST
    kernel::test::mark_vfs_touched();
#endif
    // Clear stale mount-table entries and root-vnode pointers from
    // prior test execution.  The underlying MemPool blocks have been
    // restored by this point, but mount_table entries still point to
    // pre-restore vnode addresses that now contain snapshot-era data.
    mount_count = 0;
    root_vnode_global = nullptr;
    for (size_t i = 0; i < MAX_MOUNTS; ++i) {
        mount_table[i].used = false;
        mount_table[i].mount_point = nullptr;
        mount_table[i].fs = nullptr;
        mount_table[i].root_vnode = nullptr;
    }

    // Re-mount standard filesystems.  get_root() allocates fresh
    // vnodes from MemPool, which is now in snapshot-era state.
    mount(initrd_fs, "/");
    mount(dev_fs, "/dev");
    mount(proc_fs, "/proc");
    mount(tmpfs_fs, "/tmp");
    // Issue #314: best-effort ramdisk mount (fail-closed when ungranted —
    // boot and tests never block on it; absence just means /mnt/ramdisk
    // does not resolve).
    ramdisk_fs_try_mount();
    // Re-mount the live FAT32 partition (issue #47 step-b3): boot mounts
    // it at /mnt, but the snapshot rewind drops it (like every mount)
    // and only the mounts below are restored. Without this, no test
    // can resolve through /mnt. Fail-closed when the drive is absent.
    mount_fat32("/mnt");
}

/// @brief Find a mounted filesystem by name.
/// @return The filesystem, or nullptr if not found.
Filesystem *find_fs(const char *name) {
    for (size_t i = 0; i < mount_count; ++i) {
        if (mount_table[i].fs && mount_table[i].fs->name &&
            strcmp(mount_table[i].fs->name, name) == 0) {
            return mount_table[i].fs;
        }
    }
    return nullptr;
}

/// @brief Resolve the parent vnode and leaf name from a path.
/// Handles both absolute ("/foo/bar") and relative ("bar") paths by
/// delegating sub-path resolution to resolve(), which already handles
/// CWD, mount points, .., . etc.
/// @param path  The full path to parse.
/// @param[out] out_name  Set to the final path component (leaf name).
/// @return The parent vnode, or nullptr if it cannot be resolved.
Vnode *resolve_parent(const char *path, const char *&out_name) {
    const char *slash = nullptr;
    for (const char *p = path; *p; ++p) {
        if (*p == '/')
            slash = p;
    }

    if (slash) {
        size_t parent_len = static_cast<size_t>(slash - path);
        char parent_buf[MAX_PATH];
        for (size_t i = 0; i < parent_len && i < MAX_PATH - 1; ++i)
            parent_buf[i] = path[i];
        parent_buf[parent_len] = '\0';
        out_name = slash + 1;
        if (!*out_name)
            return nullptr;
        return resolve(parent_buf);
    }

    out_name = path;
    if (!*out_name)
        return nullptr;
    auto *task = Scheduler::current_task();
    Vnode *cwd =
        (task && cap::cwd_legacy_vnode(task->cwd)) ? static_cast<Vnode *>(cap::cwd_legacy_vnode(task->cwd)) : root_vnode_global;
    // Uniform OWNED return (issue #268): take the caller's reference on
    // the borrowed cwd/global root; slash-case resolve() is already owned.
    if (cwd)
        vnode_ref_inc(cwd);
    return cwd;
}

/// @brief Create a subdirectory at the given path.
/// @return 0 on success, VFS_INVALID on failure.
int mkdir(const char *path, uint16_t mode) {
#ifdef CONFIG_TEST
    kernel::test::mark_vfs_touched();
#endif
    const char *name = nullptr;
    Vnode *parent = resolve_parent(path, name);
    if (!parent || !(parent->mode & S_IFDIR)) {
        release(parent);
        return VFS_INVALID;
    }
    if (!parent->ops || !parent->ops->mkdir) {
        release(parent);
        return VFS_INVALID;
    }
    int rc = parent->ops->mkdir(*parent, name, mode);
    release(parent);
    return rc;
}

/// @brief Remove a file or empty directory at the given path.
/// @return 0 on success, VFS_INVALID on failure.
int unlink(const char *path) {
#ifdef CONFIG_TEST
    kernel::test::mark_vfs_touched();
#endif
    const char *name = nullptr;
    Vnode *parent = resolve_parent(path, name);
    if (!parent || !(parent->mode & S_IFDIR)) {
        release(parent);
        return VFS_INVALID;
    }
    if (!parent->ops || !parent->ops->unlink) {
        release(parent);
        return VFS_INVALID;
    }
    int rc = parent->ops->unlink(*parent, name);
    release(parent);
    return rc;
}

/// @brief Create a regular file at the given path.
/// @return 0 on success, VFS_INVALID on failure.
int create(const char *path, uint16_t mode) {
    const char *name = nullptr;
    Vnode *parent = resolve_parent(path, name);
    if (!parent || !(parent->mode & S_IFDIR)) {
        release(parent);
        return VFS_INVALID;
    }
    if (!parent->ops || !parent->ops->create) {
        release(parent);
        return VFS_INVALID;
    }
    int rc = parent->ops->create(*parent, name, mode);
    release(parent);
    return rc;
}

/// @brief Mount a filesystem with error handling.
/// @return VfsError code.
VfsError mount_err(Filesystem &filesystem, const char *mount_point) {
    if (!filesystem.get_root || mount_count >= MAX_MOUNTS) {
        return VFS_ERR_INVALID_ARGS;
    }

    Vnode *root = filesystem.get_root();
    if (!root) {
        return VFS_ERR_NO_DEVICE;
    }

    mount_table[mount_count].mount_point = mount_point;
    mount_table[mount_count].fs = &filesystem;
    mount_table[mount_count].root_vnode = root;
    mount_table[mount_count].used = true;
    ++mount_count;

    if (mount_count == 1) {
        root_vnode_global = root;
    }

    return VFS_ERR_OK;
}

/// @brief Initialize the VFS subsystem with error code return.
/// @return VfsError code.
VfsError init_err() {
    mount_count = 0;
    for (size_t i = 0; i < MAX_MOUNTS; ++i) {
        mount_table[i].used = false;
        mount_table[i].mount_point = nullptr;
        mount_table[i].fs = nullptr;
        mount_table[i].root_vnode = nullptr;
    }
    root_vnode_global = nullptr;
    return VFS_ERR_OK;
}

/// @brief Find a mounted filesystem by name with error code return.
/// @return VfsError code.
VfsError find_fs_err(const char *name, Filesystem *&out_fs) {
    if (!name) {
        return VFS_ERR_INVALID_ARGS;
    }
    for (size_t i = 0; i < mount_count; ++i) {
        if (mount_table[i].fs && mount_table[i].fs->name &&
            strcmp(mount_table[i].fs->name, name) == 0) {
            out_fs = mount_table[i].fs;
            return VFS_ERR_OK;
        }
    }
    return VFS_ERR_NO_SUCH_FS;
}

/// @brief Set the global root vnode with error code return.
/// @return VfsError code.
VfsError set_root_vnode_err(Vnode &vnode) {
    root_vnode_global = &vnode;
    return VFS_ERR_OK;
}

/// @brief Resolve an absolute path to a vnode with error code return.
/// @return VfsError code.
VfsError resolve_err(const char *path, Vnode *&out_vnode) {
    Vnode *result = resolve(path);
    if (!result) {
        return VFS_ERR_NOT_FOUND;
    }
    out_vnode = result;
    return VFS_ERR_OK;
}

/// @brief Create a subdirectory with error code return.
/// @return VfsError code.
VfsError mkdir_err(const char *path, uint16_t mode) {
    const char *name = nullptr;
    Vnode *parent = resolve_parent(path, name);
    if (!parent)
        return VFS_ERR_NOT_FOUND;
    if (!(parent->mode & S_IFDIR)) {
        release(parent); // issue #268
        return VFS_ERR_NOT_DIR;
    }
    if (!parent->ops || !parent->ops->mkdir) {
        release(parent); // issue #268
        return VFS_ERR_NOT_SUPPORTED;
    }
    int result = parent->ops->mkdir(*parent, name, mode);
    release(parent); // issue #268
    if (result == 0)
        return VFS_ERR_OK;
    // Positive codes are specific VfsError values (e.g. VFS_ERR_EXISTS);
    // negative sentinels (VFS_INVALID) fall back to a generic I/O error.
    if (result > 0)
        return static_cast<VfsError>(result);
    return VFS_ERR_IO_ERROR;
}

/// @brief Create a regular file with error code return.
/// @return VfsError code.
VfsError create_err(const char *path, uint16_t mode) {
    const char *name = nullptr;
    Vnode *parent = resolve_parent(path, name);
    if (!parent)
        return VFS_ERR_NOT_FOUND;
    if (!(parent->mode & S_IFDIR)) {
        release(parent); // issue #268
        return VFS_ERR_NOT_DIR;
    }
    if (!parent->ops || !parent->ops->create) {
        release(parent); // issue #268
        return VFS_ERR_NOT_SUPPORTED;
    }
    int result = parent->ops->create(*parent, name, mode);
    release(parent); // issue #268
    return result == 0 ? VFS_ERR_OK : VFS_ERR_IO_ERROR;
}

/// @brief Remove a file or empty directory with error code return.
/// @return VfsError code.
VfsError unlink_err(const char *path) {
    const char *name = nullptr;
    Vnode *parent = resolve_parent(path, name);
    if (!parent)
        return VFS_ERR_NOT_FOUND;
    if (!(parent->mode & S_IFDIR)) {
        release(parent); // issue #268
        return VFS_ERR_NOT_DIR;
    }
    if (!parent->ops || !parent->ops->unlink) {
        release(parent); // issue #268
        return VFS_ERR_NOT_SUPPORTED;
    }
    int result = parent->ops->unlink(*parent, name);
    release(parent); // issue #268
    return result == 0 ? VFS_ERR_OK : VFS_ERR_IO_ERROR;
}


} // namespace vfs
} // namespace kernel

namespace kernel {
// ---------------------------------------------------------------------------
// VFSD / per-open channel client homes (issue #476 S4).  The #517 Option C
// implementation lives in the retained kernel/vfs TUs until S5; these
// clients expose the S4 contract from ipc/ without callers including
// kernel/vfs headers.
// ---------------------------------------------------------------------------
namespace vfs_client {

void set_pid(uint64_t pid) noexcept {
#if CONFIG_VFS_SRV
    vfs_srv::set_vfs_srv_pid(pid);
#else
    pd_registry::set_role_pid(sdf::PdRole::VFS_SRV, pid);
#endif
}

uint64_t get_pid() noexcept {
#if CONFIG_VFS_SRV
    return vfs_srv::get_vfs_srv_pid();
#else
    return pd_registry::role_pid(sdf::PdRole::VFS_SRV);
#endif
}

bool alive() noexcept {
#if CONFIG_VFS_SRV
    return vfs_srv::vfs_srv_alive();
#else
    return pd_registry::role_alive(sdf::PdRole::VFS_SRV);
#endif
}

uint32_t epoch() noexcept {
#if CONFIG_VFS_SRV
    return vfs_srv::vfs_srv_epoch();
#else
    return pd_registry::epoch();
#endif
}

void bump_epoch() noexcept {
#if CONFIG_VFS_SRV
    vfs_srv::vfs_srv_bump_epoch();
#else
    pd_registry::bump_epoch();
#endif
}

void on_restart(uint64_t pid) {
#if CONFIG_VFS_SRV
    vfs_srv::vfs_srv_on_restart(pid);
#else
    pd_registry::set_role_pid(sdf::PdRole::VFS_SRV, pid);
    pd_registry::bump_epoch();
#endif
}

void on_pd_death(uint64_t pid, uint32_t gen) {
#if CONFIG_VFS_SRV
    vfs_srv::vfs_srv_on_pd_death(pid, gen);
#else
    (void)pid;
    (void)gen;
#endif
}

void note_dead_owner(uint32_t owner_id, uint32_t owner_gen) {
#if CONFIG_VFS_SRV
    vfs_srv::vfs_srv_note_dead_owner(owner_id, owner_gen);
#else
    pd_registry::note_dead_owner(owner_id, owner_gen);
#endif
}

bool bind() {
#if CONFIG_VFS_SRV
    return vfs_srv::vfs_srv_bind();
#else
    return false;
#endif
}

uint8_t backend_mask() {
#if CONFIG_VFS_SRV
    return vfs_srv::vfs_srv_backend_mask();
#else
    return 0;
#endif
}

bool backend_available(vfs_srv::VfsBackend backend) {
#if CONFIG_VFS_SRV
    return vfs_srv::vfs_srv_backend_available(backend);
#else
    (void)backend;
    return false;
#endif
}

bool rpc(const vfs_srv::VfsRpc &req, vfs_srv::VfsRpc &reply) {
#if CONFIG_VFS_SRV
    return vfs_srv::vfs_srv_rpc(req, reply);
#else
    (void)req;
    (void)reply;
    return false;
#endif
}

int64_t fault_corrupt() {
#if CONFIG_VFS_SRV
    return vfs_srv::vfs_srv_fault_corrupt();
#else
    return -38; // -ENOSYS
#endif
}

vfs_srv::VfsSrvIdentity capture_identity() noexcept {
    vfs_srv::VfsSrvIdentity id{};
#if CONFIG_VFS_SRV
    id = vfs_srv::vfs_srv_capture_identity();
#else
    id.pid = pd_registry::role_pid(sdf::PdRole::VFS_SRV);
    id.gen = 0;
    id.epoch = pd_registry::epoch();
#endif
    return id;
}

void restore_identity(const vfs_srv::VfsSrvIdentity &identity) {
#if CONFIG_VFS_SRV
    vfs_srv::vfs_srv_restore_identity(identity);
#else
    pd_registry::set_role_pid(sdf::PdRole::VFS_SRV, identity.pid);
#endif
}

void snapshot_reset() {
#if CONFIG_VFS_SRV
    vfs_srv::vfs_srv_snapshot_reset();
#else
    pd_registry::reset_for_test();
#endif
}

vfs_srv::VfsRouteStats route_stats() {
#if CONFIG_VFS_SRV
    return vfs_srv::vfs_srv_route_stats();
#else
    return vfs_srv::VfsRouteStats{};
#endif
}

void route_stats_reset() {
#if CONFIG_VFS_SRV
    vfs_srv::vfs_srv_route_stats_reset();
#endif
}

bool test_drop_pd_window() {
#if CONFIG_VFS_SRV
    return vfs_srv::vfs_srv_test_drop_pd_window();
#else
    return false;
#endif
}

} // namespace vfs_client

namespace vfs_channel_client {

#if CONFIG_VFS_SRV
namespace {
inline int64_t route_rc(int64_t rc) noexcept { return rc; }
} // namespace
#endif

int64_t open(TaskControlBlock &task, const char *path, uint64_t flags) {
#if CONFIG_VFS_SRV
    return vfs_route::vfs_route_open(task, path, flags);
#else
    (void)task;
    (void)path;
    (void)flags;
    return kRouteKernelLocal;
#endif
}

int64_t stat_path(TaskControlBlock &task, const char *path,
                  vfs::VfsStat &out) {
#if CONFIG_VFS_SRV
    return vfs_route::vfs_route_stat(task, path, out);
#else
    (void)task;
    (void)path;
    (void)out;
    return kRouteKernelLocal;
#endif
}

int64_t readdir(TaskControlBlock &task, int fd, uint64_t &pos,
                vfs::Dirent &dent) {
#if CONFIG_VFS_SRV
    return vfs_route::vfs_route_readdir(task, fd, pos, dent);
#else
    (void)task;
    (void)fd;
    (void)pos;
    (void)dent;
    return kRouteKernelLocal;
#endif
}

int64_t mkdir(TaskControlBlock &task, const char *path, uint16_t mode) {
#if CONFIG_VFS_SRV
    return vfs_route::vfs_route_mkdir(task, path, mode);
#else
    (void)task;
    (void)path;
    (void)mode;
    return kRouteKernelLocal;
#endif
}

int64_t unlink(TaskControlBlock &task, const char *path, bool rmdir) {
#if CONFIG_VFS_SRV
    return vfs_route::vfs_route_unlink(task, path, rmdir);
#else
    (void)task;
    (void)path;
    (void)rmdir;
    return kRouteKernelLocal;
#endif
}

int64_t read(cap::FileDescription &f, TaskControlBlock &task, uint8_t *out,
             uint64_t count) {
#if CONFIG_VFS_SRV
    return vfs_route::vfs_route_read(f, task, out, count);
#else
    (void)f;
    (void)task;
    (void)out;
    (void)count;
    return -38;
#endif
}

int64_t write(cap::FileDescription &f, TaskControlBlock &task,
              const uint8_t *in, uint64_t count) {
#if CONFIG_VFS_SRV
    return vfs_route::vfs_route_write(f, task, in, count);
#else
    (void)f;
    (void)task;
    (void)in;
    (void)count;
    return -38;
#endif
}

int64_t lseek(cap::FileDescription &f, int64_t offset, int whence,
              uint64_t &out_pos) {
#if CONFIG_VFS_SRV
    return vfs_route::vfs_route_lseek(f, offset, whence, out_pos);
#else
    (void)f;
    (void)offset;
    (void)whence;
    (void)out_pos;
    return -38;
#endif
}

bool fstat(const cap::FileDescription &f, vfs::VfsStat &out) {
#if CONFIG_VFS_SRV
    return vfs_route::vfs_route_fstat(f, out);
#else
    (void)f;
    (void)out;
    return false;
#endif
}

bool is_pd_fd(const cap::FileDescription &f) {
#if CONFIG_VFS_SRV
    return vfs_route::vfs_route_is_pd_fd(f);
#else
    (void)f;
    return false;
#endif
}

void finish_close(const vfs_srv::OpenDescRelease &rel, bool allow_ipc) {
#if CONFIG_VFS_SRV
    vfs_route::vfs_route_finish_close(rel, allow_ipc);
#else
    (void)rel;
    (void)allow_ipc;
#endif
}

void task_died(TaskControlBlock &task, uint64_t task_id,
               uint32_t generation) {
#if CONFIG_VFS_SRV
    vfs_route::vfs_route_task_died(task, task_id, generation);
#else
    (void)task;
    (void)task_id;
    (void)generation;
#endif
}

void snapshot_reset() {
#if CONFIG_VFS_SRV
    vfs_route::vfs_route_snapshot_reset();
    vfs_chan::vfs_chan_snapshot_reset();
#else
    (void)0;
#endif
}

bool route_authorize(uint64_t op, uint64_t pid, const char *path,
                     uint64_t ino) {
    return authorize(op, pid, path, ino);
}

void note_auth() {
#if CONFIG_VFS_SRV
    vfs_route::vfs_route_note_auth();
#endif
}

void note_dup() {
#if CONFIG_VFS_SRV
    vfs_route::vfs_route_note_dup();
#endif
}

void note_rpc() {
#if CONFIG_VFS_SRV
    vfs_route::vfs_route_note_rpc();
#endif
}

void note_channel_wait() {
#if CONFIG_VFS_SRV
    vfs_route::vfs_route_note_channel_wait();
#endif
}

void note_notify() {
#if CONFIG_VFS_SRV
    vfs_route::vfs_route_note_notify();
#endif
}

void note_block_call() {
#if CONFIG_VFS_SRV
    vfs_route::vfs_route_note_block_call();
#endif
}

void note_rollback() {
#if CONFIG_VFS_SRV
    vfs_route::vfs_route_note_rollback();
#endif
}

vfs_srv::VfsRouteStats route_stats() {
#if CONFIG_VFS_SRV
    return vfs_route::vfs_route_stats();
#else
    return vfs_srv::VfsRouteStats{};
#endif
}

void route_stats_reset() {
#if CONFIG_VFS_SRV
    vfs_route::vfs_route_stats_reset();
#endif
}

void chan_init() {
#if CONFIG_VFS_SRV
    vfs_chan::vfs_chan_init();
#endif
}

vfs_srv::VfsChanStats chan_stats() {
#if CONFIG_VFS_SRV
    return vfs_chan::vfs_chan_stats();
#else
    return vfs_srv::VfsChanStats{};
#endif
}

void chan_stats_reset() {
#if CONFIG_VFS_SRV
    vfs_chan::vfs_chan_stats_reset();
#endif
}

size_t chan_live_count() {
#if CONFIG_VFS_SRV
    return vfs_chan::vfs_chan_live_count();
#else
    return 0;
#endif
}

void notify_pulse(TaskControlBlock &caller, uint64_t target_id,
                  uint64_t value) {
#if CONFIG_VFS_SRV
    vfs_chan::vfs_chan_notify_pulse(caller, target_id, value);
#else
    (void)caller;
    (void)target_id;
    (void)value;
#endif
}

void chan_task_died(TaskControlBlock &task, uint64_t task_id,
                    uint32_t generation) {
#if CONFIG_VFS_SRV
    vfs_chan::vfs_chan_task_died(task, task_id, generation);
#else
    (void)task;
    (void)task_id;
    (void)generation;
#endif
}

void chan_on_pd_death(uint64_t pid, uint32_t gen) {
#if CONFIG_VFS_SRV
    vfs_chan::vfs_chan_on_pd_death(pid, gen);
#else
    (void)pid;
    (void)gen;
#endif
}

void chan_snapshot_reset() {
#if CONFIG_VFS_SRV
    vfs_chan::vfs_chan_snapshot_reset();
#endif
}

void chan_note_rpc_claim_busy() noexcept {
#if CONFIG_VFS_SRV
    vfs_chan::vfs_chan_note_rpc_claim_busy();
#endif
}

int64_t open_local(uint8_t backend, uint32_t &out_slot,
                   uint32_t &out_gen, uint8_t *&out_stage) {
#if CONFIG_VFS_SRV
    return vfs_chan::vfs_chan_open_local(backend, out_slot, out_gen,
                                         out_stage);
#else
    (void)backend;
    out_slot = 0;
    out_gen = 0;
    out_stage = nullptr;
    return -38;
#endif
}

int64_t mint_remote(uint64_t pd_handle, uint64_t file_size, uint32_t mode,
                    uint32_t &out_slot, uint32_t &out_gen,
                    uint64_t &out_phys) {
#if CONFIG_VFS_SRV
    return vfs_chan::vfs_chan_mint_remote(pd_handle, file_size, mode,
                                          out_slot, out_gen, out_phys);
#else
    (void)pd_handle;
    (void)file_size;
    (void)mode;
    out_slot = 0;
    out_gen = 0;
    out_phys = 0;
    return -38;
#endif
}

int64_t bind_remote(uint32_t slot, uint32_t gen) {
#if CONFIG_VFS_SRV
    return vfs_chan::vfs_chan_bind_remote(slot, gen);
#else
    (void)slot;
    (void)gen;
    return -38;
#endif
}

uint8_t *local_buffer(uint32_t slot, uint32_t gen) {
#if CONFIG_VFS_SRV
    return vfs_chan::vfs_chan_local_buffer(slot, gen);
#else
    (void)slot;
    (void)gen;
    return nullptr;
#endif
}

uint8_t *scratch_buffer(uint32_t slot) {
#if CONFIG_VFS_SRV
    return vfs_chan::vfs_chan_scratch_buffer(slot);
#else
    (void)slot;
    return nullptr;
#endif
}

int64_t remote_io(uint32_t slot, uint32_t gen, bool is_write,
                  uint64_t offset, uint8_t *buf, uint32_t len,
                  uint32_t &out_len, uint64_t &out_file_size) {
#if CONFIG_VFS_SRV
    return vfs_chan::vfs_chan_remote_io(slot, gen, is_write, offset, buf,
                                        len, out_len, out_file_size);
#else
    (void)slot;
    (void)gen;
    (void)is_write;
    (void)offset;
    (void)buf;
    (void)len;
    out_len = 0;
    out_file_size = 0;
    return -38;
#endif
}

int64_t release(uint32_t slot, uint32_t gen) {
#if CONFIG_VFS_SRV
    return vfs_chan::vfs_chan_release(slot, gen);
#else
    (void)slot;
    (void)gen;
    return -38;
#endif
}

bool bound_or_rebind() {
#if CONFIG_VFS_SRV
    return vfs_route::vfs_srv_bound_or_rebind();
#else
    return false;
#endif
}

void record_bound(uint64_t phys, uint64_t pages, uint8_t mask,
                  uint32_t epoch) {
#if CONFIG_VFS_SRV
    vfs_route::vfs_srv_record_bound(phys, pages, mask, epoch);
#else
    (void)phys;
    (void)pages;
    (void)mask;
    (void)epoch;
#endif
}

uint8_t bound_mask(uint32_t epoch) {
#if CONFIG_VFS_SRV
    return vfs_route::vfs_srv_bound_mask(epoch);
#else
    (void)epoch;
    return 0;
#endif
}

uint64_t bound_phys() {
#if CONFIG_VFS_SRV
    return vfs_route::vfs_srv_bound_phys();
#else
    return 0;
#endif
}

uint8_t *window_base() {
#if CONFIG_VFS_SRV
    return vfs_route::vfs_srv_window_base();
#else
    return nullptr;
#endif
}

void bound_clear() {
#if CONFIG_VFS_SRV
    vfs_route::vfs_srv_bound_clear();
#endif
}

void test_stall_service(bool on) noexcept {
#if CONFIG_VFS_SRV
    vfs_chan::vfs_chan_test_stall_service(on);
#else
    (void)on;
#endif
}

void test_inject_send_failure(uint32_t count) noexcept {
#if CONFIG_VFS_SRV
    vfs_chan::vfs_chan_test_inject_send_failure(count);
#else
    (void)count;
#endif
}

bool test_inject_stale_cpl(uint32_t slot, uint32_t gen) noexcept {
#if CONFIG_VFS_SRV
    return vfs_chan::vfs_chan_test_inject_stale_cpl(slot, gen);
#else
    (void)slot;
    (void)gen;
    return false;
#endif
}

bool test_waiter_present(uint32_t slot, uint32_t gen) noexcept {
#if CONFIG_VFS_SRV
    return vfs_chan::vfs_chan_test_waiter_present(slot, gen);
#else
    (void)slot;
    (void)gen;
    return false;
#endif
}

} // namespace vfs_channel_client


} // namespace kernel

namespace kernel {
namespace vfs_client {

namespace {
inline vfs::Vnode *vn_of(LocalNode *node) {
    return reinterpret_cast<vfs::Vnode *>(node);
}
inline const vfs::Vnode *vn_of(const LocalNode *node) {
    return reinterpret_cast<const vfs::Vnode *>(node);
}
} // namespace

void local_init() { vfs::init(); }

bool local_mount_initrd_root() {
    return vfs::mount(vfs::initrd_fs, "/") == 0;
}

bool local_mount_devfs() {
    vfs::devfs_init();
    return vfs::mount(vfs::dev_fs, "/dev") == 0;
}

bool local_mount_procfs() {
    return vfs::mount(vfs::proc_fs, "/proc") == 0;
}

bool local_mount_tmpfs() {
    return vfs::mount(vfs::tmpfs_fs, "/tmp") == 0;
}

bool local_mount_fat32(const char *mount_point) {
    return vfs::mount_fat32(mount_point) == 0;
}

void local_mount_ramdisk() { (void)vfs::ramdisk_fs_try_mount(); }

bool local_mount_named(const char *fs_name, const char *mount_point) {
    auto *fs = vfs::find_fs(fs_name);
    return fs != nullptr && vfs::mount(*fs, mount_point) == 0;
}

LocalNode *local_resolve(const char *path) {
    return reinterpret_cast<LocalNode *>(vfs::resolve(path));
}

LocalNode *local_resolve_parent(const char *path, const char *&out_name) {
    const char *name = nullptr;
    vfs::Vnode *parent = vfs::resolve_parent(path, name);
    out_name = name;
    return reinterpret_cast<LocalNode *>(parent);
}

void local_release(LocalNode *node) {
    vfs::release(vn_of(node));
}

bool local_identity_match(const LocalNode *before, const LocalNode *after,
                          uint64_t ino_before) {
    return vfs::vnode_identity_match(vn_of(before), vn_of(after), ino_before);
}

uint64_t local_ino(const LocalNode *node) {
    const auto *vn = vn_of(node);
    return vn != nullptr ? vn->ino : 0;
}

uint64_t local_size(const LocalNode *node) {
    const auto *vn = vn_of(node);
    return vn != nullptr ? vn->size : 0;
}

uint16_t local_mode(const LocalNode *node) {
    const auto *vn = vn_of(node);
    return vn != nullptr ? vn->mode : 0;
}

bool local_is_dir(const LocalNode *node) {
    return (local_mode(node) & vfs::S_IFDIR) != 0;
}

bool local_is_reg(const LocalNode *node) {
    return (local_mode(node) & vfs::S_IFREG) != 0;
}

bool local_has_read(const LocalNode *node) {
    const auto *vn = vn_of(node);
    return vn != nullptr && vn->ops != nullptr && vn->ops->read != nullptr;
}

bool local_has_write(const LocalNode *node) {
    const auto *vn = vn_of(node);
    return vn != nullptr && vn->ops != nullptr && vn->ops->write != nullptr;
}

bool local_has_lseek(const LocalNode *node) {
    const auto *vn = vn_of(node);
    return vn != nullptr && vn->ops != nullptr && vn->ops->lseek != nullptr;
}

bool local_has_fstat(const LocalNode *node) {
    const auto *vn = vn_of(node);
    return vn != nullptr && vn->ops != nullptr && vn->ops->fstat != nullptr;
}

bool local_has_ioctl(const LocalNode *node) {
    const auto *vn = vn_of(node);
    return vn != nullptr && vn->ops != nullptr && vn->ops->ioctl != nullptr;
}

int64_t local_read(LocalNode *node, uint8_t *buffer, uint64_t count,
                   uint64_t offset) {
    auto *vn = vn_of(node);
    if (vn == nullptr || vn->ops == nullptr || vn->ops->read == nullptr) {
        return vfs::VFS_INVALID;
    }
    return vn->ops->read(*vn, buffer, count, offset);
}

int64_t local_write(LocalNode *node, const uint8_t *buffer, uint64_t count,
                    uint64_t offset) {
    auto *vn = vn_of(node);
    if (vn == nullptr || vn->ops == nullptr || vn->ops->write == nullptr) {
        return vfs::VFS_INVALID;
    }
    return vn->ops->write(*vn, buffer, count, offset);
}

int64_t local_lseek(LocalNode *node, int64_t offset, int whence,
                    uint64_t *out_pos) {
    auto *vn = vn_of(node);
    if (vn == nullptr || vn->ops == nullptr || vn->ops->lseek == nullptr) {
        return vfs::VFS_INVALID;
    }
    return vn->ops->lseek(*vn, offset, whence, out_pos);
}

int local_fstat(LocalNode *node, vfs::VfsStat &st) {
    auto *vn = vn_of(node);
    if (vn == nullptr || vn->ops == nullptr || vn->ops->fstat == nullptr) {
        return -1;
    }
    return vn->ops->fstat(*vn, st);
}

int local_ioctl(LocalNode *node, uint64_t request,
                kernel::CheckedPtr<uint8_t> arg) {
    auto *vn = vn_of(node);
    if (vn == nullptr || vn->ops == nullptr || vn->ops->ioctl == nullptr) {
        return -1;
    }
    return vn->ops->ioctl(*vn, request, arg);
}

bool local_readdir_merged(LocalNode *node, uint64_t &pos,
                          vfs::Dirent &dent) {
    auto *vn = vn_of(node);
    if (vn == nullptr) {
        return false;
    }
    return vfs::readdir_merged(*vn, pos, dent) == 0;
}

LocalNode *local_lookup_child(LocalNode *node, const char *name) {
    auto *vn = vn_of(node);
    if (vn == nullptr || vn->ops == nullptr || vn->ops->lookup == nullptr) {
        return nullptr;
    }
    return reinterpret_cast<LocalNode *>(vn->ops->lookup(*vn, name));
}

int local_create_child(LocalNode *parent, const char *name, uint16_t mode) {
    auto *vn = vn_of(parent);
    if (vn == nullptr || vn->ops == nullptr || vn->ops->create == nullptr) {
        return -1;
    }
    return vn->ops->create(*vn, name, mode);
}

int local_mkdir_child(LocalNode *parent, const char *name, uint16_t mode) {
    auto *vn = vn_of(parent);
    if (vn == nullptr || vn->ops == nullptr || vn->ops->mkdir == nullptr) {
        return -1;
    }
    return vn->ops->mkdir(*vn, name, mode);
}

int local_unlink_child(LocalNode *parent, const char *name) {
    auto *vn = vn_of(parent);
    if (vn == nullptr || vn->ops == nullptr || vn->ops->unlink == nullptr) {
        return -1;
    }
    return vn->ops->unlink(*vn, name);
}

errors::VfsError local_mkdir_err(const char *path, uint16_t mode) {
    return vfs::mkdir_err(path, mode);
}

errors::VfsError local_unlink_err(const char *path) {
    return vfs::unlink_err(path);
}

errors::VfsError local_create_err(const char *path, uint16_t mode) {
    return vfs::create_err(path, mode);
}

int local_create_pipe(int fds[2]) { return vfs::create_pipe(fds); }

LocalNode *local_root_vnode() {
    return reinterpret_cast<LocalNode *>(vfs::get_root_vnode());
}

void local_node_open(LocalNode *node, uint64_t flags) {
    auto *vn = vn_of(node);
    if (vn != nullptr && vn->ops != nullptr && vn->ops->open != nullptr) {
        (void)vn->ops->open(*vn, flags);
    }
}

void local_node_hold(LocalNode *node) {
    vfs::vnode_ref_inc(vn_of(node));
}

bool local_node_drop(LocalNode *node) {
    return vfs::vnode_ref_dec(vn_of(node));
}

void local_node_drop_maybe_close(LocalNode *node) {
    auto *vn = vn_of(node);
    if (vn != nullptr && vfs::vnode_ref_dec(vn) && vn->ops != nullptr &&
        vn->ops->close != nullptr) {
        vn->ops->close(*vn);
    }
}

void local_node_release_ref(LocalNode *node) { vfs::release(vn_of(node)); }

void local_fd_release_node(LocalNode *node, bool allow_ipc) {
    auto *vn = vn_of(node);
    if (vn == nullptr) {
        return;
    }
    const bool dec = vfs::vnode_ref_dec(vn);
    if (dec || (!allow_ipc && vn->refcount == 0)) {
        if (vn->ops != nullptr && vn->ops->close != nullptr) {
            vn->ops->close(*vn);
        }
    }
}

void local_fd_release_noref(LocalNode *node) {
    auto *vn = vn_of(node);
    if (vn != nullptr && vn->ops != nullptr && vn->ops->close != nullptr) {
        vn->ops->close(*vn);
    }
}

void local_open_std_fds(TaskControlBlock &tcb) {
    vfs::Vnode *tty = vfs::resolve("/dev/tty");
    if (!tty) {
        return;
    }
    for (int std_fd = 0; std_fd < 3; ++std_fd) {
        int fd = tcb.fd_table.alloc();
        if (fd == std_fd) {
            vfs::fd_install_kernel(tcb.fd_table.fds[fd], tty, 0);
            vfs::vnode_ref_inc(tty);
            if (tty->ops && tty->ops->open) {
                tty->ops->open(*tty, 0);
            }
        }
    }
    vfs::release(tty);
}

void local_prepare_exec_std_fds(TaskControlBlock &tcb) {
    vfs::Vnode *tty = vfs::resolve("/dev/tty");
    auto *fd0 = tcb.fd_table.get(0);
    const bool keep = tty != nullptr && fd0 != nullptr &&
                      static_cast<vfs::Vnode *>(cap::fd_local_node(*fd0)) ==
                          tty;
    vfs::release(tty);
    if (keep) {
        return;
    }
    for (int std_fd = 0; std_fd < 3; ++std_fd) {
        if (tcb.fd_table.get(std_fd) != nullptr) {
            tcb.fd_table.free(std_fd);
        }
    }
    vfs::Vnode *tty2 = vfs::resolve("/dev/tty");
    if (!tty2) {
        return;
    }
    for (int std_fd = 0; std_fd < 3; ++std_fd) {
        int fd = tcb.fd_table.alloc();
        if (fd == std_fd) {
            vfs::fd_install_kernel(tcb.fd_table.fds[fd], tty2, 0);
            vfs::vnode_ref_inc(tty2);
            if (tty2->ops && tty2->ops->open) {
                tty2->ops->open(*tty2, 0);
            }
        }
    }
    vfs::release(tty2);
}

} // namespace vfs_client
} // namespace kernel
