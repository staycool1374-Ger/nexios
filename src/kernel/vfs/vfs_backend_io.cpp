#include <kernel/vfs/vfs_backend_io.hpp>

#if CONFIG_VFS_SRV

/*
 * NexIOS RTOS — VFS backend staging/render (issue #517 Option C).
 * Whole TU is `#if CONFIG_VFS_SRV`-guarded (OFF emits no symbols).
 * Every helper writes into a caller-bounded destination (the shared
 * staging window or the kernel-private LOCAL stage) and fails closed on
 * cap overflow — no unbounded copy, no heap.
 */

#include <kernel/vfs/vfs_srv.hpp>
#include <kernel/vfs/vfs.hpp>
#include <kernel/vfs/fat32.hpp>
#include <kernel/vfs/ramdisk_fs.hpp>
#include <kernel/core/global_state.hpp>

extern "C" uint8_t _binary_initrd_cpio_start[];
extern "C" uint8_t _binary_initrd_cpio_end[];

namespace kernel::vfs_backend_io {

namespace {

/// @brief Compact cpio index record (PD parses this, never the raw image).
struct CpioIndexEntry {
    char name[48];
    uint32_t data_off;
    uint32_t size;
    uint32_t mode;
};

constexpr uint64_t kCpioIndexCap = 128;
CpioIndexEntry g_cpio_index[kCpioIndexCap] = {};
uint64_t g_cpio_index_count = 0;
uint32_t g_cpio_index_epoch = 0;
bool g_cpio_index_truncated = false;

bool dst_ok(const uint8_t *dst, uint64_t cap, uint64_t size) {
    return dst != nullptr && size <= cap;
}

// Build the compact index of the linked initrd image into the .bss
// cache (one walk per epoch; snapshot rewind triggers a lazy rebuild).
// Returns the entry count, or -1 when malformed/overflow (fail-closed).
int64_t build_cpio_cache() {
    const uint8_t *img = _binary_initrd_cpio_start;
    const uint64_t img_size = static_cast<uint64_t>(
        _binary_initrd_cpio_end - _binary_initrd_cpio_start);
    constexpr uint64_t kMaxEntries = 128;
    constexpr uint64_t kHdrLen = 110; // "070701" + 13x8 hex
    auto *table = g_cpio_index;
    const uint64_t cap = kMaxEntries;
    uint64_t off = 0;
    uint64_t count = 0;
    while (true) {
        if (off + kHdrLen > img_size) {
            return -1;
        }
        // Freestanding-safe magic compare (no memcmp libcall on rv64).
        if (img[off + 0] != '0' || img[off + 1] != '7' ||
            img[off + 2] != '0' || img[off + 3] != '7' ||
            img[off + 4] != '0' || img[off + 5] != '1') {
            return -1;
        }
        // Parse the 13 hex fields (mode @ field 1, filesize @ 6,
        // namesize @ 11). Bounded: fixed offsets, no scanning.
        auto hex8 = [&](uint64_t at, uint32_t &out) {
            uint32_t v = 0;
            for (uint64_t i = 0; i < 8; ++i) {
                const uint8_t c = img[off + at + i];
                uint32_t d = 0;
                if (c >= '0' && c <= '9') {
                    d = static_cast<uint32_t>(c - '0');
                } else if (c >= 'a' && c <= 'f') {
                    d = static_cast<uint32_t>(c - 'a' + 10);
                } else if (c >= 'A' && c <= 'F') {
                    d = static_cast<uint32_t>(c - 'A' + 10);
                } else {
                    return false;
                }
                v = (v << 4) | d;
            }
            out = v;
            return true;
        };
        uint32_t mode = 0;
        uint32_t filesize = 0;
        uint32_t namesize = 0;
        if (!hex8(6 + 8, mode) || !hex8(6 + 6 * 8, filesize) ||
            !hex8(6 + 11 * 8, namesize)) {
            return -1;
        }
        const uint64_t name_off = off + kHdrLen;
        if (namesize == 0 || namesize > 64 ||
            name_off + namesize > img_size) {
            return -1;
        }
        const uint64_t data_off =
            (name_off + namesize + 3) & ~static_cast<uint64_t>(3);
        if (data_off > img_size || filesize > img_size - data_off) {
            return -1;
        }
        char name[64] = {};
        __builtin_memcpy(name, img + name_off,
                         namesize < 64 ? namesize : 64);
        // Freestanding-safe trailer compare (no memcmp libcall).
        static const char kTrailer[10] = {'T', 'R', 'A', 'I', 'L', 'E',
                                          'R', '!', '!', '!'};
        bool is_trailer = true;
        for (uint64_t i = 0; i < 10; ++i) {
            if (name[i] != kTrailer[i]) {
                is_trailer = false;
                break;
            }
        }
        if (is_trailer) {
            break;
        }
        if (count >= cap) {
            return -1;
        }
        __builtin_memset(table[count].name, 0, sizeof(table[count].name));
        uint64_t nl = 0;
        while (nl + 1 < sizeof(table[count].name) && name[nl] != '\0') {
            table[count].name[nl] = name[nl];
            ++nl;
        }
        table[count].data_off = static_cast<uint32_t>(data_off);
        table[count].size = filesize;
        table[count].mode = mode;
        ++count;
        off = (data_off + filesize + 3) & ~static_cast<uint64_t>(3);
        if (off >= img_size) {
            return -1;
        }
    }
    g_cpio_index_count = count;
    g_cpio_index_truncated = false;
    g_cpio_index_epoch = vfs_srv::vfs_srv_epoch();
    return static_cast<int64_t>(count);
}

} // namespace

bool stage_initrd(uint64_t img_off, uint64_t size, uint8_t *dst,
                  uint64_t cap, uint64_t &out_len) {
    out_len = 0;
    const uint64_t img_size = static_cast<uint64_t>(
        _binary_initrd_cpio_end - _binary_initrd_cpio_start);
    if (!dst_ok(dst, cap, size) || img_off > img_size ||
        size > img_size - img_off) {
        return false;
    }
    if (size != 0) {
        __builtin_memcpy(dst, _binary_initrd_cpio_start + img_off, size);
    }
    __atomic_thread_fence(__ATOMIC_RELEASE);
    out_len = size;
    return true;
}

bool stage_fat32_dir(uint8_t *dst, uint64_t cap, uint64_t &out_len) {
    out_len = 0;
    constexpr uint64_t kSector = 512;
    auto *part = kernel::gs::get_fat32_partition();
    if (part == nullptr || !part->bpb().valid) {
        return false;
    }
    const uint64_t cluster_lba =
        part->cluster_to_lba(part->bpb().root_cluster);
    const uint64_t cluster_bytes =
        static_cast<uint64_t>(part->bpb().sectors_per_cluster) * kSector;
    if (kSector + cluster_bytes > cap ||
        cap > vfs_srv::kVfsDataSize) {
        return false;
    }
    if (!dst_ok(dst, cap, kSector + cluster_bytes)) {
        return false;
    }
    const uint64_t base = part->partition_lba();
    if (!part->device().read_sector(base, dst)) {
        return false;
    }
    const uint64_t nsec = cluster_bytes / kSector;
    for (uint64_t i = 0; i < nsec; ++i) {
        if (!part->device().read_sector(
                cluster_lba + i, dst + kSector + i * kSector)) {
            return false;
        }
    }
    __atomic_thread_fence(__ATOMIC_RELEASE);
    out_len = kSector + cluster_bytes;
    return true;
}

bool stage_fat32_chain(uint32_t start_cluster, uint64_t file_size,
                       uint64_t skip, uint64_t want, uint8_t *dst,
                       uint64_t cap, uint64_t &out_len) {
    out_len = 0;
    constexpr uint64_t kSector = 512;
    auto *part = kernel::gs::get_fat32_partition();
    if (part == nullptr || !part->bpb().valid || !dst_ok(dst, cap, want) ||
        skip > file_size || want > file_size - skip) {
        return false;
    }
    const uint64_t cluster_bytes =
        static_cast<uint64_t>(part->bpb().sectors_per_cluster) * kSector;
    uint32_t cluster = start_cluster;
    uint64_t file_off = 0;
    uint64_t staged = 0;
    uint64_t trips = 0;
    while (staged < want) {
        if (++trips > 64 || kernel::fat32::Fat32Partition::is_eof(cluster)) {
            return false;
        }
        const uint64_t cluster_lba = part->cluster_to_lba(cluster);
        const uint64_t nsec = cluster_bytes / kSector;
        for (uint64_t i = 0; i < nsec && staged < want; ++i) {
            uint8_t sec[kSector];
            if (!part->device().read_sector(cluster_lba + i, sec)) {
                return false;
            }
            for (uint64_t b = 0; b < kSector && staged < want; ++b) {
                if (file_off >= skip) {
                    dst[staged++] = sec[b];
                }
                ++file_off;
                if (file_off >= file_size) {
                    break;
                }
            }
        }
        if (file_off >= file_size) {
            break;
        }
        uint32_t next = 0;
        if (!part->read_fat_entry(cluster, next)) {
            return false;
        }
        cluster = next;
    }
    if (staged != want) {
        return false;
    }
    __atomic_thread_fence(__ATOMIC_RELEASE);
    out_len = staged;
    return true;
}

bool stage_ramdisk_span(uint64_t start_block, uint64_t file_size,
                        uint64_t offset, uint64_t size, uint8_t *dst,
                        uint64_t cap, uint64_t &out_len) {
    out_len = 0;
    if (!dst_ok(dst, cap, size) || offset > file_size ||
        size > file_size - offset) {
        return false;
    }
    uint64_t done = 0;
    uint64_t trips = 0;
    uint8_t sec[512];
    while (done < size) {
        if (++trips > 32) {
            return false; // bounded: 12 KiB needs ≤ 25 blocks
        }
        const uint64_t cur = offset + done;
        const uint64_t blk = start_block + cur / 512;
        const uint64_t blk_off = cur % 512;
        if (!kernel::vfs::ramdisk_fs_read_blocks(blk, 1, sec)) {
            return false;
        }
        uint64_t take = 512 - blk_off;
        if (take > size - done) {
            take = size - done;
        }
        __builtin_memcpy(dst + done, sec + blk_off, take);
        done += take;
    }
    __atomic_thread_fence(__ATOMIC_RELEASE);
    out_len = size;
    return true;
}

bool stage_ramdisk_dir(uint8_t *dst, uint64_t cap, uint64_t &out_len) {
    out_len = 0;
    constexpr uint64_t kDirBytes = 11 * 512;
    if (!dst_ok(dst, cap, kDirBytes)) {
        return false;
    }
    for (uint64_t b = 0; b <= 10; ++b) {
        if (!kernel::vfs::ramdisk_fs_read_blocks(b, 1, dst + b * 512)) {
            return false;
        }
    }
    __atomic_thread_fence(__ATOMIC_RELEASE);
    out_len = kDirBytes;
    return true;
}

bool stage_cpio_index(uint8_t *dst, uint64_t cap, uint64_t &out_len) {
    out_len = 0;
    if (g_cpio_index_epoch != vfs_srv::vfs_srv_epoch() ||
        g_cpio_index_truncated) {
        g_cpio_index_count = 0;
        g_cpio_index_truncated = false;
        if (build_cpio_cache() < 0) {
            g_cpio_index_truncated = true;
            return false;
        }
    }
    if (dst == nullptr || g_cpio_index_count == 0) {
        return false;
    }
    const uint64_t bytes = g_cpio_index_count * sizeof(CpioIndexEntry);
    if (bytes > cap) {
        return false;
    }
    __builtin_memcpy(dst, g_cpio_index, bytes);
    // Zero the staged tail so the PD's empty-name scan terminates even
    // if a previous op left a longer table staged.
    if (cap > bytes) {
        __builtin_memset(dst + bytes, 0, cap - bytes);
    }
    __atomic_thread_fence(__ATOMIC_RELEASE);
    out_len = bytes;
    return true;
}

bool stage_procfs_path(const char *path, uint8_t *dst, uint64_t cap,
                       uint64_t &out_len) {
    out_len = 0;
    if (dst == nullptr || path == nullptr || path[0] == '\0') {
        return false;
    }
    kernel::vfs::Vnode *vn = kernel::vfs::resolve(path);
    if (vn == nullptr || vn->ops == nullptr || vn->ops->read == nullptr) {
        if (vn != nullptr) {
            kernel::vfs::release(vn);
        }
        return false;
    }
    const int64_t got = vn->ops->read(*vn, dst, cap, 0);
    kernel::vfs::release(vn);
    if (got < 0 || static_cast<uint64_t>(got) > cap) {
        return false;
    }
    __atomic_thread_fence(__ATOMIC_RELEASE);
    out_len = static_cast<uint64_t>(got);
    return true;
}

bool stage_procfs_render(uint64_t idx, uint8_t *dst, uint64_t cap,
                         uint64_t &out_len) {
    static const char *const kProcFiles[] = {"/proc/meminfo", "/proc/stat"};
    if (idx >= 2) {
        return false;
    }
    return stage_procfs_path(kProcFiles[idx], dst, cap, out_len);
}

bool procfs_rendered_length(const char *path, uint64_t cap,
                            uint64_t &out_len) {
    // Render once into a bounded scratch area to obtain the exact
    // length. Caller's cap bounds the read; the buffer is kernel stack
    // (≤ 4 KiB) so no allocation is involved.
    uint8_t scratch[4096];
    uint64_t bound = cap < sizeof(scratch) ? cap : sizeof(scratch);
    if (!stage_procfs_path(path, scratch, bound, out_len)) {
        return false;
    }
    return out_len <= cap;
}

bool stage_dir_region(uint8_t backend, const char *path, uint8_t *dst,
                      uint64_t cap, uint64_t &out_len) {
    out_len = 0;
    switch (backend) {
    case 0: // INITRD
        return stage_cpio_index(dst, cap, out_len);
    case 1: // FAT32
        return stage_fat32_dir(dst, cap, out_len);
    case 5: // RAMDISK
        return stage_ramdisk_dir(dst, cap, out_len);
    case 2: // TMPFS
    case 3: // DEVFS
    case 4: // PIPE
        return true; // PD-owned/static: nothing to stage
    case 6: // PROCFS
        if (stage_procfs_path(path, dst, cap, out_len)) {
            return true;
        }
        // Unknown/non-readable /proc path: zero the render area so the PD
        // answers ENOENT/EIO (never a stale previous render).
        if (dst != nullptr && cap != 0) {
            __builtin_memset(dst, 0, cap);
        }
        out_len = 0;
        return true;
    default:
        break;
    }
    return false;
}

void snapshot_reset() {
    g_cpio_index_epoch = 0;
    g_cpio_index_count = 0;
    g_cpio_index_truncated = false;
}

} // namespace kernel::vfs_backend_io

#endif // CONFIG_VFS_SRV
