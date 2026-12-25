/*
 * NexIOS RTOS — Development Roadmap / Kernel Core
 * Copyright (C) 2026 Arnold Hasshold
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License, version 3, as
 * published by the Free Software Foundation.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <https://www.gnu.org/licenses/>.
 */

/// @file test_vfsd_live.cpp
/// @brief #476 S5-A VFSD live tests (class `vfsd_live`) plus
///        `s5a_devfs_special_fd_semantics`, `s5a_pipe_channel_fd`,
///        `s5a_procfs_render`, `s5a_console_async_queue` replacements.
///        ON-build backed by S4 clients + userspace VFSD; OFF builds keep
///        compile/link green and assert fail-closed sentinels where run.

#include <test.hpp>
#include <logger.hpp>
#include <kernel/ipc/vfs_types.hpp>
#include <kernel/ipc/vfs_client.hpp>
#include <kernel/ipc/vfs_channel_client.hpp>
#include <kernel/cap/fd_table.hpp>
#include <kernel/proc/proc_svc.hpp>
#include <kernel/task/scheduler.hpp>
#include <kernel/task/task.hpp>
#include <kernel/task/boot_sdf.hpp>
#include <kernel/ipc/block_client.hpp>
#include <kernel/ipc/pd_registry.hpp>
#include <kernel/ipc/ipc.hpp>
#include <kernel/ramdisk/ramdiskd.hpp>
#include <kernel/syscall/syscall_helpers.hpp>
#include <kernel/memory/address.hpp>
#include <kernel/log/console_client.hpp>
#include <kernel/ipc/serial_client.hpp>
#include <kernel/test/test_sched_helpers.hpp>
#include <kernel/arch/timer.hpp>
#include <kernel/arch/keyboard.hpp>
#include <string.hpp>

using namespace kernel;

namespace {

#if CONFIG_VFS_SRV
constexpr uint64_t kFnvOffset = 14695981039346656037ULL;
constexpr uint64_t kWindowChunk = 0x3000;
uint64_t vfs_fnv1a(const uint8_t *data, uint64_t len, uint64_t hash) {
    for (uint64_t i = 0; i < len; ++i) {
        hash ^= static_cast<uint64_t>(data[i]);
        hash *= 1099511628211ULL;
    }
    return hash;
}

int64_t backend_resolve_ino(vfs_srv::VfsBackend backend, const char *path,
                            uint32_t &object_ino, uint32_t &parent_ino) {
    vfs_srv::VfsResolveResult res{};
    const int64_t rc = vfs_srv::vfs_srv_resolve(backend, path, res);
    object_ino = res.object_ino;
    parent_ino = res.parent_ino;
    return rc;
}

#if CONFIG_BLOCK_SRV
uint16_t rd_le16(const uint8_t *p) {
    return static_cast<uint16_t>(p[0]) |
           static_cast<uint16_t>(static_cast<uint16_t>(p[1]) << 8);
}
uint32_t rd_le32(const uint8_t *p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}
void wr_le32(uint8_t *p, uint32_t v) {
    p[0] = static_cast<uint8_t>(v & 0xFF);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xFF);
    p[2] = static_cast<uint8_t>((v >> 16) & 0xFF);
    p[3] = static_cast<uint8_t>((v >> 24) & 0xFF);
}

struct FatGeom {
    uint64_t part_lba = 0;
    uint32_t spc = 0;
    uint32_t reserved = 0;
    uint32_t nfats = 0;
    uint32_t fatsz = 0;
    uint32_t rootclus = 0;
    uint32_t total = 0;
};

bool fat_geom_load(FatGeom &g) {
    if (!block_srv::block_srv_bind()) {
        return false;
    }
    uint8_t sec[512];
    if (block_srv::block_srv_read_sector(0, sec) != 0) {
        return false;
    }
    bool bpb_here = sec[510] == 0x55 && sec[511] == 0xAA &&
                    rd_le16(sec + 11) == 512 && sec[13] != 0 &&
                    rd_le16(sec + 14) != 0 && sec[16] != 0 &&
                    rd_le32(sec + 36) != 0;
    g.part_lba = 0;
    if (!bpb_here) {
        bool found = false;
        for (unsigned i = 0; i < 4; ++i) {
            const uint8_t *e = sec + 446 + i * 16;
            const unsigned type = e[4];
            const uint32_t start = rd_le32(e + 8);
            const uint32_t count = rd_le32(e + 12);
            if ((type == 0x0B || type == 0x0C) && start != 0 &&
                count != 0) {
                g.part_lba = start;
                found = true;
                break;
            }
        }
        if (!found) {
            return false;
        }
    }
    if (block_srv::block_srv_read_sector(g.part_lba, sec) != 0) {
        return false;
    }
    if (sec[510] != 0x55 || sec[511] != 0xAA) {
        return false;
    }
    g.spc = sec[13];
    g.reserved = rd_le16(sec + 14);
    g.nfats = sec[16];
    g.total = rd_le32(sec + 32);
    g.fatsz = rd_le32(sec + 36);
    g.rootclus = rd_le32(sec + 44);
    return g.spc != 0 && g.reserved != 0 && g.nfats != 0 &&
           g.fatsz != 0 && g.rootclus >= 2;
}

bool fat_find_entry(const FatGeom &g, const char shortname[12],
                    uint64_t &ent_lba, uint32_t &ent_off, uint32_t &cluster,
                    uint32_t &size) {
    const uint64_t root_lba =
        g.part_lba + g.reserved +
        static_cast<uint64_t>(g.nfats) * g.fatsz +
        static_cast<uint64_t>(g.rootclus - 2) * g.spc;
    uint8_t sec[512];
    for (uint32_t s = 0; s < g.spc; ++s) {
        if (block_srv::block_srv_read_sector(root_lba + s, sec) != 0) {
            return false;
        }
        for (unsigned i = 0; i < 16; ++i) {
            const uint8_t *e = sec + i * 32;
            if (e[0] == 0x00) {
                return false;
            }
            if (e[0] == 0xE5) {
                continue;
            }
            bool match = true;
            for (unsigned k = 0; k < 11; ++k) {
                if (e[k] != static_cast<uint8_t>(shortname[k])) {
                    match = false;
                    break;
                }
            }
            if (!match) {
                continue;
            }
            ent_lba = root_lba + s;
            ent_off = static_cast<uint32_t>(i * 32);
            const uint32_t lo = rd_le16(e + 26);
            const uint32_t hi = rd_le16(e + 20);
            cluster = lo | (hi << 16);
            size = rd_le32(e + 28);
            return true;
        }
    }
    return false;
}

bool fat32_stat_ok(uint64_t &size) {
    vfs_client::bump_epoch();
    uint64_t mode = 0;
    return vfs_srv::vfs_srv_stat(vfs_srv::VfsBackend::FAT32,
                                 "/HELLO.TXT", size, mode) == 0;
}

int64_t fat32_read_file(const char *path, uint64_t want) {
    uint64_t handle = 0;
    const int64_t orc = vfs_srv::vfs_srv_open(
        vfs_srv::VfsBackend::FAT32, path, 0, handle);
    if (orc != 0) {
        return orc;
    }
    uint8_t *buf = nullptr;
    (void)buf;
    static uint8_t rd_buf[4096];
    const uint64_t n = want > sizeof(rd_buf) ? sizeof(rd_buf) : want;
    const int64_t r = vfs_srv::vfs_srv_read(handle, 0, rd_buf, n);
    (void)vfs_srv::vfs_srv_close(handle);
    return r;
}

#endif // CONFIG_BLOCK_SRV

uint8_t *initrd_chunk_ptr(uint64_t want_chunk, uint64_t &bytes_out) {
    sdf::CapSpec specs[sdf::kMaxCapsPerRole] = {};
    const uint64_t n = sdf::sdf_row(sdf::PdRole::VFS_SRV, specs);
    uint64_t seen = 0;
    for (uint64_t i = 0; i < n && i < sdf::kMaxCapsPerRole; ++i) {
        if (specs[i].tag != sdf::CapTag::VFS_INITRD_CHUNK) {
            continue;
        }
        if (seen == want_chunk) {
            uint64_t phys = 0;
            uint64_t pages = 0;
            if (!sdf::sdf_role_frame(sdf::PdRole::VFS_SRV, i, phys,
                                     pages) ||
                phys == 0 || pages == 0) {
                return nullptr;
            }
            bytes_out = pages * arch::PAGE_SIZE;
            return reinterpret_cast<uint8_t *>(arch::HHDM_OFFSET + phys);
        }
        ++seen;
    }
    return nullptr;
}

bool read_control_header(vfs_srv::VfsControlHeader &out) {
    sdf::CapSpec specs[sdf::kMaxCapsPerRole] = {};
    const uint64_t n = sdf::sdf_row(sdf::PdRole::VFS_SRV, specs);
    uint64_t idx = 0;
    bool found = false;
    for (uint64_t i = 0; i < n && i < sdf::kMaxCapsPerRole; ++i) {
        if (specs[i].tag == sdf::CapTag::VFS_CONTROL) {
            idx = i;
            found = true;
            break;
        }
    }
    if (!found) {
        return false;
    }
    uint64_t phys = 0;
    uint64_t pages = 0;
    if (!sdf::sdf_role_frame(sdf::PdRole::VFS_SRV, idx, phys, pages) ||
        phys == 0) {
        return false;
    }
    auto *hdr = reinterpret_cast<const vfs_srv::VfsControlHeader *>(
        arch::HHDM_OFFSET + phys + vfs_srv::kVfsHdrOffset);
    out = *hdr;
    return true;
}
#endif

} // namespace

// Runmode: kernel
// Testidea: VFSD binds and answers an INITRD resolve (S5-A live smoke).
// Input: vfs_client::bind() + vfs_srv_resolve(INITRD, "/hey.c.elf").
// Expect: bind true, resolve 0 with non-zero inos; OFF fails closed.
// Depends: ipc/vfs_client.hpp, userspace VFSD
JARVIS_TEST(vfsd_live_bind_initrd_resolve, "PRE: vfsd PD live | POST: none") {
    kernel::gs::mark_vfs_touched(true);
#if CONFIG_VFS_SRV
    JARVIS_ASSERT(vfs_client::bind());
    uint32_t obj = 0;
    uint32_t par = 0;
    JARVIS_ASSERT_EQ(0LL, backend_resolve_ino(
                              vfs_srv::VfsBackend::INITRD, "/hey.c.elf",
                              obj, par));
    JARVIS_ASSERT(obj != 0);
    JARVIS_ASSERT(par != 0);
#else
    JARVIS_ASSERT_EQ(vfs_channel_client::kRouteKernelLocal,
                     vfs_channel_client::open(*Scheduler::current_task(),
                                              "/hey.c.elf", 0));
#endif
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: VFSD INITRD read yields the ELF magic bytes.
// Input: vfs_srv_open + vfs_srv_read(16) on /hey.c.elf then close.
// Expect: read returns 16, starts with 0x7F 'E' 'L' 'F'.
// Depends: ipc/vfs_client.hpp, userspace VFSD INITRD backend
JARVIS_TEST(vfsd_live_initrd_read_digest,
            "PRE: vfsd PD live | POST: none") {
    kernel::gs::mark_vfs_touched(true);
#if CONFIG_VFS_SRV
    uint64_t handle = 0;
    JARVIS_ASSERT_EQ(0LL, vfs_srv::vfs_srv_open(
                              vfs_srv::VfsBackend::INITRD, "/hey.c.elf",
                              vfs::O_RDONLY, handle));
    uint8_t buf[16] = {};
    const int64_t rd =
        vfs_srv::vfs_srv_read(handle, 0, buf, sizeof(buf));
    JARVIS_ASSERT_EQ(0LL, vfs_srv::vfs_srv_close(handle));
    JARVIS_ASSERT_EQ(16LL, rd);
    JARVIS_ASSERT_EQ(0x7F, buf[0]);
    JARVIS_ASSERT_EQ('E', buf[1]);
    JARVIS_ASSERT_EQ('L', buf[2]);
    JARVIS_ASSERT_EQ('F', buf[3]);
#else
    JARVIS_TEST_PASS();
#endif
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: VFSD PROCFS renderer validation accepts /proc/meminfo and
// /proc/stat staged by the kernel and returns the staged bytes.
// Input: vfs_srv_stat(INITRD "/hey.c.elf") plus procfs renderer path.
// Expect: stat size > 0; renderer yields meminfo/cpu content.
// Depends: proc_svc renderer, userspace VFSD
JARVIS_TEST(vfsd_live_procfs_meminfo_format,
            "PRE: vfsd PD live | POST: none") {
    kernel::gs::mark_vfs_touched(true);
    uint8_t buf[256] = {};
    uint64_t len = 0;
    JARVIS_ASSERT(proc::procfs_render_path("/proc/meminfo", buf,
                                           sizeof(buf), len));
    JARVIS_ASSERT(len > 8);
    JARVIS_ASSERT(buf[0] == 'M' && buf[1] == 'e' && buf[2] == 'm');
    uint64_t slen = 0;
    JARVIS_ASSERT(proc::procfs_render_path("/proc/stat", buf, sizeof(buf),
                                           slen));
    JARVIS_ASSERT(slen > 4);
    JARVIS_ASSERT(buf[0] == 'c' && buf[1] == 'p' && buf[2] == 'u');
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: s5a_procfs_render — Vnode-free procfs renderer basic contracts.
// Input: procfs_lookup("/"), readdir, meminfo, pci, self/stat, unknown.
// Expect: root dir, static readdir entries, content format, unknown absent.
// Depends: kernel/proc/proc_svc.hpp
JARVIS_TEST(s5a_procfs_render_contracts,
            "PRE: none | POST: none") {
    kernel::gs::mark_vfs_touched(true);
    proc::ProcfsNode root{};
    JARVIS_ASSERT(proc::procfs_lookup("/proc", root));
    JARVIS_ASSERT(root.is_dir != 0);
    JARVIS_ASSERT((root.mode & vfs::S_IFDIR) != 0);
    vfs::Dirent dent{};
    uint64_t pos = 0;
    JARVIS_ASSERT(proc::procfs_readdir(pos, dent));
    bool saw_meminfo = false;
    for (uint64_t i = 0; i < 4; ++i) {
        if (i != 0) {
            if (!proc::procfs_readdir(pos, dent))
                break;
        }
        if (strcmp(dent.d_name, "meminfo") == 0)
            saw_meminfo = true;
    }
    JARVIS_ASSERT(saw_meminfo);
    uint8_t buf[256] = {};
    uint64_t len = 0;
    JARVIS_ASSERT(proc::procfs_render_path("/proc/meminfo", buf,
                                           sizeof(buf), len));
    JARVIS_ASSERT(len > 0);
    JARVIS_ASSERT(proc::procfs_render_path("/proc/self/stat", buf,
                                           sizeof(buf), len));
    JARVIS_ASSERT(len > 0);
    JARVIS_ASSERT(!proc::procfs_lookup("/proc/no-such-node", root));
    JARVIS_ASSERT(!proc::procfs_render_path("/proc", buf, sizeof(buf),
                                            len));
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: s5a_devfs_special_fd_semantics — /dev special descriptors
// behave per FdKind (null sink, console write-only, tty, kbd, random).
// Input: fd_install_special + fd_special_read/write/fstat for each kind.
// Expect: null sink read 0 / write count; S_IFCHR; kbd read-only failure;
//         random non-deterministic fill; no Vnode involved.
// Depends: cap/fd_table.hpp special-fd semantics
JARVIS_TEST(s5a_devfs_special_fd_semantics,
            "PRE: none | POST: none") {
    kernel::gs::mark_vfs_touched(true);
    cap::FdTable table;
    const int null_fd = table.alloc();
    JARVIS_ASSERT(null_fd >= 0);
    cap::fd_install_special(table.fds[null_fd], cap::FdKind::DEV_NULL, 0);
    uint8_t buf[8] = {1, 2, 3, 4, 5, 6, 7, 8};
    JARVIS_ASSERT_EQ(0LL, cap::fd_special_read(table.fds[null_fd], buf,
                                               sizeof(buf)));
    JARVIS_ASSERT_EQ(8LL, cap::fd_special_write(table.fds[null_fd], buf,
                                                sizeof(buf)));
    vfs::VfsStat st{};
    JARVIS_ASSERT(cap::fd_local_fstat(table, null_fd, st));
    JARVIS_ASSERT((st.st_mode & vfs::S_IFCHR) != 0);
    table.free_err(null_fd);

    const int kbd_fd = table.alloc();
    JARVIS_ASSERT(kbd_fd >= 0);
    cap::fd_install_special(table.fds[kbd_fd], cap::FdKind::DEV_KBD, 0);
    JARVIS_ASSERT(cap::fd_special_write(table.fds[kbd_fd], buf,
                                        sizeof(buf)) < 0);
    table.free_err(kbd_fd);

    const int rnd_fd = table.alloc();
    JARVIS_ASSERT(rnd_fd >= 0);
    cap::fd_install_special(table.fds[rnd_fd], cap::FdKind::DEV_RANDOM, 0);
    uint8_t rnd[16] = {};
    JARVIS_ASSERT_EQ(16LL, cap::fd_special_read(table.fds[rnd_fd], rnd,
                                                sizeof(rnd)));
    table.free_err(rnd_fd);
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: s5a_pipe_channel_fd — PIPE_CHANNEL roundtrip, bounded full
// write, EOF after writer close, and EPIPE after reader close.
// Input: fd_pipe_create + fd_special_read/write on PIPE_CHANNEL ends.
// Expect: FIFO bytes, full ring write 0, closed writer read 0, closed
//         reader write VFS_INVALID.
// Depends: cap/fd_table.hpp PIPE_CHANNEL
JARVIS_TEST(s5a_pipe_channel_fd, "PRE: none | POST: none") {
    kernel::gs::mark_vfs_touched(true);
    auto *task = Scheduler::current_task();
    JARVIS_ASSERT(task != nullptr);
    cap::FdTable &table = task->fd_table;
    int fds[2] = {-1, -1};
    JARVIS_ASSERT_EQ(0, cap::fd_pipe_create(table, fds));
    const uint8_t msg[5] = {'h', 'e', 'l', 'l', 'o'};
    JARVIS_ASSERT_EQ(5LL, cap::fd_special_write(table.fds[fds[1]], msg, 5));
    uint8_t out[8] = {};
    JARVIS_ASSERT_EQ(5LL, cap::fd_special_read(table.fds[fds[0]], out, 8));
    JARVIS_ASSERT(memcmp(out, "hello", 5) == 0);
    uint8_t fill[4096];
    memset(fill, 0x5A, sizeof(fill));
    JARVIS_ASSERT_EQ(4096LL, cap::fd_special_write(table.fds[fds[1]], fill,
                                                   sizeof(fill)));
    uint8_t extra = 0x5A;
    JARVIS_ASSERT_EQ(0LL, cap::fd_special_write(table.fds[fds[1]], &extra,
                                                1));
    table.free(fds[1]);
    // One buffered byte remains after writer close; drain it, then EOF.
    JARVIS_ASSERT_EQ(1LL, cap::fd_special_read(table.fds[fds[0]], out, 1));
    JARVIS_ASSERT_EQ(0x5A, out[0]);
    table.free(fds[0]);

    int eof_fds[2] = {-1, -1};
    JARVIS_ASSERT_EQ(0, cap::fd_pipe_create(table, eof_fds));
    table.free(eof_fds[1]);
    JARVIS_ASSERT_EQ(0LL, cap::fd_special_read(table.fds[eof_fds[0]], out, 1));
    table.free(eof_fds[0]);

    int fds2[2] = {-1, -1};
    JARVIS_ASSERT_EQ(0, cap::fd_pipe_create(table, fds2));
    table.free(fds2[0]);
    JARVIS_ASSERT_EQ(vfs::VFS_INVALID,
                     cap::fd_special_write(table.fds[fds2[1]], &extra, 1));
    table.free(fds2[1]);
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: s5a_console_async_queue — console capture observes kernel TX
// output through console_client (legacy Terminal/Framebuffer retired).
// Input: console_client::capture_begin + write + capture_end.
// Expect: capture buffer receives the written marker.
// Depends: kernel/log/console_client.hpp, console_tx
JARVIS_TEST(s5a_console_async_queue, "PRE: none | POST: none") {
    kernel::gs::mark_vfs_touched(true);
    char capture[128] = {};
    kernel::console_client::capture_begin(capture, sizeof(capture));
    kernel::console_client::write("s5a-console-marker");
    kernel::console_client::capture_end();
    bool found = false;
    for (size_t i = 0; capture[i] != '\0'; ++i) {
        const char *want = "s5a-console-marker";
        size_t j = 0;
        for (; want[j] != '\0' && capture[i + j] == want[j]; ++j) {
        }
        if (want[j] == '\0') {
            found = true;
            break;
        }
    }
    JARVIS_ASSERT(found);
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: PD binds with all seven backends live.
// Input: vfs_srv_bind() against the live vfs-srv PD.
// Expect: bind true; every backend bit set in the bound mask.
// Depends: vfs_srv_bind, SDF VFS_SRV row, PD CAP_GET/BIND handlers
JARVIS_TEST(vfsd_live_bind_mask, "PRE: vfs-srv PD live | POST: bound") {
#if CONFIG_VFS_SRV
    JARVIS_ASSERT(vfs_client::bind());
    JARVIS_ASSERT(vfs_client::backend_available(
        vfs_srv::VfsBackend::INITRD));
    JARVIS_ASSERT(vfs_client::backend_available(
        vfs_srv::VfsBackend::TMPFS));
    JARVIS_ASSERT(vfs_client::backend_available(
        vfs_srv::VfsBackend::DEVFS));
    JARVIS_ASSERT(vfs_client::backend_available(
        vfs_srv::VfsBackend::PIPE));
    JARVIS_ASSERT(vfs_client::backend_available(
        vfs_srv::VfsBackend::PROCFS));
#if !CONFIG_BLOCK_SRV
    JARVIS_ASSERT(!vfs_client::backend_available(
        vfs_srv::VfsBackend::FAT32));
#endif
    JARVIS_TEST_PASS();
#else
    JARVIS_TEST_PASS();
#endif
}

// Runmode: kernel
// Testidea: Initrd stat/open resolve the ELF through the cpio index.
// Input: vfs_srv_stat/open(INITRD, "/hey.c.elf").
// Expect: size > 0, mode 0444-ish; handle tagged backend 0, nonzero.
// Depends: vfs_srv_stat/open, PD resolve_initrd, staged cpio index
JARVIS_TEST(vfsd_live_initrd_open_stat, "PRE: bound | POST: closed") {
#if CONFIG_VFS_SRV
    JARVIS_ASSERT(vfs_client::bind());
    uint64_t size = 0;
    uint64_t mode = 0;
    JARVIS_ASSERT_EQ(0, vfs_srv::vfs_srv_stat(vfs_srv::VfsBackend::INITRD,
                                              "/hey.c.elf", size, mode));
    JARVIS_ASSERT(size > 0);
    uint64_t handle = 0;
    JARVIS_ASSERT_EQ(0, vfs_srv::vfs_srv_open(vfs_srv::VfsBackend::INITRD,
                                              "/hey.c.elf", 0, handle));
    JARVIS_ASSERT(handle != 0);
    JARVIS_ASSERT_EQ(0ULL, (handle >> 56));
    JARVIS_ASSERT_EQ(0, vfs_srv::vfs_srv_close(handle));
    // Missing entry is a typed error, not a silent ok.
    JARVIS_ASSERT_EQ(-2, vfs_srv::vfs_srv_open(vfs_srv::VfsBackend::INITRD,
                                               "/no-such-file", 0,
                                               handle));
    JARVIS_ASSERT_EQ(-2, vfs_srv::vfs_srv_stat(vfs_srv::VfsBackend::INITRD,
                                               "/no-such-file", size,
                                               mode));
    JARVIS_TEST_PASS();
#else
    JARVIS_TEST_PASS();
#endif
}

// Runmode: kernel
// Testidea: Whole-file initrd read is stable; digest feeds the oracle.
// Input: chunked reads of /hey.c.elf, FNV-1a over both passes.
// Expect: identical digests; S VFS initrd digest line printed.
// Depends: vfs_srv_read, kernel stage_initrd, PD range accept
JARVIS_TEST(vfsd_live_initrd_digest, "PRE: bound | POST: closed") {
#if CONFIG_VFS_SRV
    JARVIS_ASSERT(vfs_client::bind());
    uint64_t size = 0;
    uint64_t mode = 0;
    JARVIS_ASSERT_EQ(0, vfs_srv::vfs_srv_stat(vfs_srv::VfsBackend::INITRD,
                                              "/hey.c.elf", size, mode));
    uint64_t handle = 0;
    JARVIS_ASSERT_EQ(0, vfs_srv::vfs_srv_open(vfs_srv::VfsBackend::INITRD,
                                              "/hey.c.elf", 0, handle));
    uint8_t chunk[kWindowChunk];
    uint64_t first = kFnvOffset;
    uint64_t off = 0;
    while (off < size) {
        uint64_t want = size - off;
        if (want > kWindowChunk) {
            want = kWindowChunk;
        }
        int64_t got =
            vfs_srv::vfs_srv_read(handle, off, chunk, want);
        JARVIS_ASSERT_EQ(static_cast<int64_t>(want), got);
        first = vfs_fnv1a(chunk, want, first);
        off += want;
    }
    uint64_t second = kFnvOffset;
    off = 0;
    while (off < size) {
        uint64_t want = size - off;
        if (want > kWindowChunk) {
            want = kWindowChunk;
        }
        int64_t got =
            vfs_srv::vfs_srv_read(handle, off, chunk, want);
        JARVIS_ASSERT_EQ(static_cast<int64_t>(want), got);
        second = vfs_fnv1a(chunk, want, second);
        off += want;
    }
    JARVIS_ASSERT_EQ(first, second);
    JARVIS_ASSERT(first != kFnvOffset);
    Logger::info("S VFS initrd digest=%lx size=%lu", first, size);
    JARVIS_ASSERT_EQ(0, vfs_srv::vfs_srv_close(handle));
    JARVIS_TEST_PASS();
#else
    JARVIS_TEST_PASS();
#endif
}

// Runmode: kernel
// Testidea: FAT32 HELLO.TXT reads through the staged BPB+rootdir.
// Input: stat/open/chunked-read of /HELLO.TXT.
// Expect: bytes stable; S VFS fat32 digest line printed.
// Depends: vfs_srv open/read, kernel stage_fat32_dir/chain
JARVIS_TEST(vfsd_live_fat32_digest, "PRE: bound | POST: closed") {
#if CONFIG_VFS_SRV
    JARVIS_ASSERT(vfs_client::bind());
    if (!vfs_client::backend_available(vfs_srv::VfsBackend::FAT32)) {
        uint64_t sz = 0, md = 0, h = 0;
        JARVIS_ASSERT(vfs_srv::vfs_srv_stat(vfs_srv::VfsBackend::FAT32,
                                           "/HELLO.TXT", sz, md) < 0);
        JARVIS_ASSERT(vfs_srv::vfs_srv_open(vfs_srv::VfsBackend::FAT32,
                                           "/HELLO.TXT", 0, h) < 0);
        JARVIS_TEST_PASS();
        return;
    }
    uint64_t size = 0;
    uint64_t mode = 0;
    JARVIS_ASSERT_EQ(0, vfs_srv::vfs_srv_stat(vfs_srv::VfsBackend::FAT32,
                                              "/HELLO.TXT", size, mode));
    JARVIS_ASSERT(size > 0);
    uint64_t handle = 0;
    JARVIS_ASSERT_EQ(0, vfs_srv::vfs_srv_open(vfs_srv::VfsBackend::FAT32,
                                              "/HELLO.TXT", 0, handle));
    JARVIS_ASSERT_EQ(1ULL, (handle >> 56));
    uint8_t chunk[kWindowChunk];
    uint64_t first = kFnvOffset;
    uint64_t off = 0;
    while (off < size) {
        uint64_t want = size - off;
        if (want > kWindowChunk) {
            want = kWindowChunk;
        }
        int64_t got =
            vfs_srv::vfs_srv_read(handle, off, chunk, want);
        JARVIS_ASSERT_EQ(static_cast<int64_t>(want), got);
        first = vfs_fnv1a(chunk, want, first);
        off += want;
    }
    JARVIS_ASSERT_EQ(0x7E86DB086D253BAULL, first);
    Logger::info("S VFS fat32 digest=%lx size=%lu", first, size);
    JARVIS_ASSERT_EQ(0, vfs_srv::vfs_srv_close(handle));
    JARVIS_TEST_PASS();
#else
    JARVIS_TEST_PASS();
#endif
}

// Runmode: kernel
// Testidea: Second FAT32 file reads through a different start cluster.
// Input: stat/open/chunked-read of /MULTI.TXT (350 B test payload).
// Expect: full size served; S VFS fat32m digest line printed.
// Depends: kernel stage_fat32_chain mechanical walk, PD dirent check
JARVIS_TEST(vfsd_live_fat32m_digest, "PRE: bound | POST: closed") {
#if CONFIG_VFS_SRV
    JARVIS_ASSERT(vfs_client::bind());
    if (!vfs_client::backend_available(vfs_srv::VfsBackend::FAT32)) {
        uint64_t sz = 0, md = 0, h = 0;
        JARVIS_ASSERT(vfs_srv::vfs_srv_stat(vfs_srv::VfsBackend::FAT32,
                                           "/HELLO.TXT", sz, md) < 0);
        JARVIS_ASSERT(vfs_srv::vfs_srv_open(vfs_srv::VfsBackend::FAT32,
                                           "/HELLO.TXT", 0, h) < 0);
        JARVIS_TEST_PASS();
        return;
    }
    uint64_t size = 0;
    uint64_t mode = 0;
    JARVIS_ASSERT_EQ(0, vfs_srv::vfs_srv_stat(vfs_srv::VfsBackend::FAT32,
                                              "/MULTI.TXT", size, mode));
    JARVIS_ASSERT(size > 0);
    uint64_t handle = 0;
    JARVIS_ASSERT_EQ(0, vfs_srv::vfs_srv_open(vfs_srv::VfsBackend::FAT32,
                                              "/MULTI.TXT", 0, handle));
    uint8_t chunk[kWindowChunk];
    uint64_t digest = kFnvOffset;
    uint64_t off = 0;
    while (off < size) {
        uint64_t want = size - off;
        if (want > kWindowChunk) {
            want = kWindowChunk;
        }
        int64_t got =
            vfs_srv::vfs_srv_read(handle, off, chunk, want);
        JARVIS_ASSERT_EQ(static_cast<int64_t>(want), got);
        digest = vfs_fnv1a(chunk, want, digest);
        off += want;
    }
    JARVIS_ASSERT_EQ(0xF1AAA600AEEF31E5ULL, digest);
    Logger::info("S VFS fat32m digest=%lx size=%lu", digest, size);
    JARVIS_ASSERT_EQ(0, vfs_srv::vfs_srv_close(handle));
    JARVIS_TEST_PASS();
#else
    JARVIS_TEST_PASS();
#endif
}

// Runmode: kernel
// Testidea: Procfs render validates through the PD (D6 validator).
// Input: open/read /proc/meminfo via vfs-srv.
// Expect: "MemTotal:" prefix; S VFS procfs digest line printed.
// Depends: kernel stage_procfs render, PD validate_procfs
JARVIS_TEST(vfsd_live_procfs_digest, "PRE: bound | POST: closed") {
#if CONFIG_VFS_SRV
    JARVIS_ASSERT(vfs_client::bind());
    uint64_t handle = 0;
    JARVIS_ASSERT_EQ(0, vfs_srv::vfs_srv_open(vfs_srv::VfsBackend::PROCFS,
                                              "/proc/meminfo", 0,
                                              handle));
    JARVIS_ASSERT_EQ(6ULL, (handle >> 56));
    uint8_t buf[512] = {};
    int64_t got = vfs_srv::vfs_srv_read(handle, 0, buf, sizeof(buf));
    JARVIS_ASSERT(got > 9);
    JARVIS_ASSERT(buf[0] == 'M' && buf[1] == 'e' && buf[2] == 'm');
    uint64_t digest =
        vfs_fnv1a(buf, static_cast<uint64_t>(got), kFnvOffset);
    Logger::info("S VFS procfs digest=%lx size=%ld", digest, got);
    JARVIS_ASSERT_EQ(0, vfs_srv::vfs_srv_close(handle));
    JARVIS_TEST_PASS();
#else
    JARVIS_TEST_PASS();
#endif
}

// Runmode: kernel
// Testidea: Tmpfs create/write/read/stat/unlink round-trip, PD-owned.
// Input: unique file; write pattern; stat size; read back; unlink.
// Expect: byte-exact; EEXIST on re-create; ENOENT after unlink.
// Depends: PD tmpfs arena, CREATE/UNLINK typed errors
JARVIS_TEST(vfsd_live_tmpfs_roundtrip, "PRE: bound | POST: unlinked") {
#if CONFIG_VFS_SRV
    JARVIS_ASSERT(vfs_client::bind());
    const char *path = "vfs-srv-tmpfs-t8";
    JARVIS_ASSERT_EQ(0, vfs_srv::vfs_srv_create(vfs_srv::VfsBackend::TMPFS,
                                                path, 0644));
    JARVIS_ASSERT_EQ(-17, vfs_srv::vfs_srv_create(
                              vfs_srv::VfsBackend::TMPFS, path, 0644));
    uint64_t handle = 0;
    JARVIS_ASSERT_EQ(0, vfs_srv::vfs_srv_open(vfs_srv::VfsBackend::TMPFS,
                                              path, 0, handle));
    JARVIS_ASSERT_EQ(2ULL, (handle >> 56));
    uint8_t pattern[256];
    for (uint64_t i = 0; i < sizeof(pattern); ++i) {
        pattern[i] = static_cast<uint8_t>((i * 5 + 1) & 0xFF);
    }
    JARVIS_ASSERT_EQ(static_cast<int64_t>(sizeof(pattern)),
                     vfs_srv::vfs_srv_write(handle, 0, pattern,
                                            sizeof(pattern)));
    uint64_t size = 0;
    uint64_t mode = 0;
    JARVIS_ASSERT_EQ(0, vfs_srv::vfs_srv_stat(vfs_srv::VfsBackend::TMPFS,
                                              path, size, mode));
    JARVIS_ASSERT_EQ(sizeof(pattern), size);
    uint8_t back[256] = {};
    JARVIS_ASSERT_EQ(static_cast<int64_t>(sizeof(back)),
                     vfs_srv::vfs_srv_read(handle, 0, back,
                                           sizeof(back)));
    JARVIS_ASSERT(memcmp(pattern, back, sizeof(pattern)) == 0);
    JARVIS_ASSERT_EQ(0, vfs_srv::vfs_srv_close(handle));
    JARVIS_ASSERT_EQ(0, vfs_srv::vfs_srv_unlink(vfs_srv::VfsBackend::TMPFS,
                                                path));
    JARVIS_ASSERT_EQ(-2, vfs_srv::vfs_srv_open(vfs_srv::VfsBackend::TMPFS,
                                               path, 0, handle));
    JARVIS_TEST_PASS();
#else
    JARVIS_TEST_PASS();
#endif
}

// Runmode: kernel
// Testidea: Pipe ring is FIFO, PD-owned; empty reads are EOF-shaped.
// Input: create pipe; write 100 B; read 40 + rest; read empty.
// Expect: order preserved; empty read returns 0, never blocks.
// Depends: PD pipe ring head/count, WRITE/READ paths
JARVIS_TEST(vfsd_live_pipe_fifo, "PRE: bound | POST: unlinked") {
#if CONFIG_VFS_SRV
    JARVIS_ASSERT(vfs_client::bind());
    const char *path = "vfs-srv-pipe-t9";
    JARVIS_ASSERT_EQ(0, vfs_srv::vfs_srv_create(vfs_srv::VfsBackend::PIPE,
                                                path, 0600));
    uint64_t handle = 0;
    JARVIS_ASSERT_EQ(0, vfs_srv::vfs_srv_open(vfs_srv::VfsBackend::PIPE,
                                              path, 0, handle));
    JARVIS_ASSERT_EQ(4ULL, (handle >> 56));
    uint8_t pattern[100];
    for (uint64_t i = 0; i < sizeof(pattern); ++i) {
        pattern[i] = static_cast<uint8_t>(i & 0xFF);
    }
    JARVIS_ASSERT_EQ(static_cast<int64_t>(sizeof(pattern)),
                     vfs_srv::vfs_srv_write(handle, 0, pattern,
                                            sizeof(pattern)));
    uint8_t head[40] = {};
    JARVIS_ASSERT_EQ(static_cast<int64_t>(sizeof(head)),
                     vfs_srv::vfs_srv_read(handle, 0, head,
                                           sizeof(head)));
    JARVIS_ASSERT(memcmp(pattern, head, sizeof(head)) == 0);
    uint8_t tail[60] = {};
    JARVIS_ASSERT_EQ(static_cast<int64_t>(sizeof(tail)),
                     vfs_srv::vfs_srv_read(handle, 0, tail,
                                           sizeof(tail)));
    JARVIS_ASSERT(memcmp(pattern + 40, tail, sizeof(tail)) == 0);
    uint8_t probe[8] = {};
    JARVIS_ASSERT_EQ(0, vfs_srv::vfs_srv_read(handle, 0, probe,
                                              sizeof(probe)));
    JARVIS_ASSERT_EQ(0, vfs_srv::vfs_srv_close(handle));
    JARVIS_ASSERT_EQ(0, vfs_srv::vfs_srv_unlink(vfs_srv::VfsBackend::PIPE,
                                                path));
    JARVIS_TEST_PASS();
#else
    JARVIS_TEST_PASS();
#endif
}

// Runmode: kernel
// Testidea: Devfs is metadata-only (D3): stat/readdir work, data -ENOSYS.
// Input: stat /dev/null; open+read it; readdir /dev to end.
// Expect: mode 0666; read -ENOSYS; 4 entries then end-of-dir.
// Depends: PD devfs table, readdir chaining via next_ino
JARVIS_TEST(vfsd_live_devfs_metadata, "PRE: bound | POST: closed") {
#if CONFIG_VFS_SRV
    JARVIS_ASSERT(vfs_client::bind());
    uint64_t size = 0;
    uint64_t mode = 0;
    JARVIS_ASSERT_EQ(0, vfs_srv::vfs_srv_stat(vfs_srv::VfsBackend::DEVFS,
                                              "/dev/null", size, mode));
    JARVIS_ASSERT_EQ(0666ULL, mode);
    uint64_t handle = 0;
    JARVIS_ASSERT_EQ(0, vfs_srv::vfs_srv_open(vfs_srv::VfsBackend::DEVFS,
                                              "/dev/null", 0, handle));
    uint8_t buf[16] = {};
    JARVIS_ASSERT_EQ(-38, vfs_srv::vfs_srv_read(handle, 0, buf,
                                                sizeof(buf)));
    JARVIS_ASSERT_EQ(0, vfs_srv::vfs_srv_close(handle));
    uint64_t next = 0;
    char name[64] = {};
    uint64_t entries = 0;
    for (;;) {
        int64_t rc = vfs_srv::vfs_srv_readdir(vfs_srv::VfsBackend::DEVFS,
                                              "/dev", next, name);
        if (rc == 1) {
            break;
        }
        JARVIS_ASSERT_EQ(0, rc);
        JARVIS_ASSERT(name[0] != '\0');
        ++entries;
        JARVIS_ASSERT(entries <= 4);
    }
    JARVIS_ASSERT_EQ(4ULL, entries);
    JARVIS_TEST_PASS();
#else
    JARVIS_TEST_PASS();
#endif
}

// Runmode: kernel
// Testidea: STAT resolves one known path per backend with sane shape.
// Input: stat initrd/fat32/tmpfs/devfs/pipe/ramdisk/procfs paths.
// Expect: all succeed; sizes/modes match the backend contracts.
// Depends: PD resolvers, kernel per-backend dir-region staging.
// NOTE (QE#47-b3): readdir(PROCFS, "/proc") cannot pass staging —
// proc_root_read is VFS_INVALID, so stage_procfs_path fails closed and
// the PD's /proc-listing branch is unreachable through the proxy.
// Dev call: stage bypass for READDIR or document unsupported.
JARVIS_TEST(vfsd_live_stat_matrix, "PRE: bound | POST: unlinked") {
#if CONFIG_VFS_SRV
    JARVIS_ASSERT(vfs_client::bind());
    uint64_t size = 0;
    uint64_t mode = 0;
    JARVIS_ASSERT_EQ(0, vfs_srv::vfs_srv_stat(vfs_srv::VfsBackend::INITRD,
                                              "/hey.c.elf", size, mode));
    JARVIS_ASSERT(size > 0);
    if (vfs_client::backend_available(vfs_srv::VfsBackend::FAT32)) {
        JARVIS_ASSERT_EQ(0, vfs_srv::vfs_srv_stat(vfs_srv::VfsBackend::FAT32,
                                                  "/HELLO.TXT", size, mode));
        JARVIS_ASSERT_EQ(14ULL, size);
        JARVIS_ASSERT_EQ(0644ULL, mode);
    } else {
        JARVIS_ASSERT(vfs_srv::vfs_srv_stat(vfs_srv::VfsBackend::FAT32,
                                            "/HELLO.TXT", size, mode) < 0);
    }
    JARVIS_ASSERT_EQ(0, vfs_srv::vfs_srv_create(vfs_srv::VfsBackend::TMPFS,
                                                "vfs-srv-t11", 0600));
    JARVIS_ASSERT_EQ(0, vfs_srv::vfs_srv_stat(vfs_srv::VfsBackend::TMPFS,
                                              "vfs-srv-t11", size, mode));
    JARVIS_ASSERT_EQ(0ULL, size);
    JARVIS_ASSERT_EQ(0600ULL, mode);
    JARVIS_ASSERT_EQ(0, vfs_srv::vfs_srv_stat(vfs_srv::VfsBackend::DEVFS,
                                              "/dev/tty", size, mode));
    JARVIS_ASSERT_EQ(0600ULL, mode);
    JARVIS_ASSERT_EQ(0, vfs_srv::vfs_srv_create(vfs_srv::VfsBackend::PIPE,
                                                "vfs-srv-p11", 0600));
    JARVIS_ASSERT_EQ(0, vfs_srv::vfs_srv_stat(vfs_srv::VfsBackend::PIPE,
                                              "vfs-srv-p11", size, mode));
    JARVIS_ASSERT_EQ(0ULL, size);
    JARVIS_ASSERT_EQ(0, vfs_srv::vfs_srv_stat(vfs_srv::VfsBackend::PROCFS,
                                              "/proc/meminfo", size,
                                              mode));
    JARVIS_ASSERT(size > 0);
    JARVIS_ASSERT_EQ(0444ULL, mode);
    JARVIS_ASSERT_EQ(0, vfs_srv::vfs_srv_unlink(vfs_srv::VfsBackend::TMPFS,
                                                "vfs-srv-t11"));
    JARVIS_ASSERT_EQ(0, vfs_srv::vfs_srv_unlink(vfs_srv::VfsBackend::PIPE,
                                                "vfs-srv-p11"));
    JARVIS_TEST_PASS();
#else
    JARVIS_TEST_PASS();
#endif
}

// Runmode: kernel
// Testidea: EOF clamps, oversized windows and bad names fail closed.
// Input: reads at/past EOF; >12 KiB read; 64 B name; bad backend ops.
// Expect: 0 at EOF; clamped tail; -ENOSYS / -ENOENT typed errors.
// Depends: kernel EOF clamp, stage_name bound, PD typed errors
JARVIS_TEST(vfsd_live_eof_clamp_guards, "PRE: bound | POST: closed") {
#if CONFIG_VFS_SRV
    JARVIS_ASSERT(vfs_client::bind());
    uint64_t size = 0;
    uint64_t mode = 0;
    JARVIS_ASSERT_EQ(0, vfs_srv::vfs_srv_stat(vfs_srv::VfsBackend::INITRD,
                                              "/hey.c.elf", size, mode));
    uint64_t handle = 0;
    JARVIS_ASSERT_EQ(0, vfs_srv::vfs_srv_open(vfs_srv::VfsBackend::INITRD,
                                              "/hey.c.elf", 0, handle));
    uint8_t chunk[kWindowChunk];
    // Read at EOF: zero-length success, no staging, no RPC.
    JARVIS_ASSERT_EQ(0, vfs_srv::vfs_srv_read(handle, size, chunk, 64));
    // Overlong tail clamps to the 5 remaining bytes.
    JARVIS_ASSERT(size > 5);
    JARVIS_ASSERT_EQ(5, vfs_srv::vfs_srv_read(handle, size - 5, chunk,
                                              100));
    // Window-sized reads past the 12 KiB staging window fail closed.
    JARVIS_ASSERT_EQ(-38, vfs_srv::vfs_srv_read(handle, 0, chunk,
                                                kWindowChunk + 1));
    JARVIS_ASSERT_EQ(0, vfs_srv::vfs_srv_close(handle));
    // Double close of an owned-store handle is a typed error.
    uint64_t th = 0;
    JARVIS_ASSERT_EQ(0, vfs_srv::vfs_srv_create(vfs_srv::VfsBackend::TMPFS,
                                                "vfs-srv-t12", 0644));
    JARVIS_ASSERT_EQ(0, vfs_srv::vfs_srv_open(vfs_srv::VfsBackend::TMPFS,
                                              "vfs-srv-t12", 0, th));
    JARVIS_ASSERT_EQ(0, vfs_srv::vfs_srv_close(th));
    JARVIS_ASSERT_EQ(-2, vfs_srv::vfs_srv_close(th));
    JARVIS_ASSERT_EQ(0, vfs_srv::vfs_srv_unlink(vfs_srv::VfsBackend::TMPFS,
                                                "vfs-srv-t12"));
    // Over-long names never reach the window (64 B slot: len >= 64
    // rejects before touching shared memory).
    char long_name[65];
    for (uint64_t i = 0; i < sizeof(long_name) - 1; ++i) {
        long_name[i] = 'a';
    }
    long_name[sizeof(long_name) - 1] = '\0';
    JARVIS_ASSERT_EQ(-38, vfs_srv::vfs_srv_stat(vfs_srv::VfsBackend::TMPFS,
                                                long_name, size, mode));
    // Image-backed writes are read-only (VFSD returns EROFS).
    JARVIS_ASSERT_EQ(-30, vfs_srv::vfs_srv_write(handle, 0, chunk, 8));
    JARVIS_TEST_PASS();
#else
    JARVIS_TEST_PASS();
#endif
}

// Runmode: kernel
// Testidea: One-shot fault drill fires -EIO once, then recovers.
// Input: inject on TMPFS; op; op again; read backend status.
// Expect: first op -EIO, second ok; magic/version valid, faults >= 1.
// Depends: PD fault_gate, stats_publish, kernel backend_status
JARVIS_TEST(vfsd_live_fault_drill_status, "PRE: bound | POST: unlinked") {
#if CONFIG_VFS_SRV
    JARVIS_ASSERT(vfs_client::bind());
    JARVIS_ASSERT_EQ(0, vfs_srv::vfs_srv_create(vfs_srv::VfsBackend::TMPFS,
                                                "vfs-srv-t13", 0644));
    JARVIS_ASSERT_EQ(0, vfs_srv::vfs_srv_fault_backend(
                            vfs_srv::VfsBackend::TMPFS));
    uint64_t handle = 0;
    JARVIS_ASSERT_EQ(-5, vfs_srv::vfs_srv_open(vfs_srv::VfsBackend::TMPFS,
                                               "vfs-srv-t13", 0,
                                               handle));
    JARVIS_ASSERT_EQ(0, vfs_srv::vfs_srv_open(vfs_srv::VfsBackend::TMPFS,
                                              "vfs-srv-t13", 0, handle));
    JARVIS_ASSERT_EQ(0, vfs_srv::vfs_srv_close(handle));
    vfs_srv::VfsBackendStatus st{};
    JARVIS_ASSERT(vfs_srv::vfs_srv_backend_status(
        vfs_srv::VfsBackend::TMPFS, st));
    JARVIS_ASSERT_EQ(vfs_srv::kVfsBackendStatusMagic, st.magic);
    JARVIS_ASSERT_EQ(
        static_cast<uint64_t>(vfs_srv::kVfsBackendStatusVersion),
        static_cast<uint64_t>(st.version));
    JARVIS_ASSERT(st.faults >= 1);
    JARVIS_ASSERT(st.ops > 0);
    JARVIS_ASSERT_EQ(0, vfs_srv::vfs_srv_unlink(vfs_srv::VfsBackend::TMPFS,
                                                "vfs-srv-t13"));
    JARVIS_TEST_PASS();
#else
    JARVIS_TEST_PASS();
#endif
}

// Runmode: kernel
// Testidea: Epoch bump purges PD state; the proxy rebinds transparently.
// Input: bump epoch; open/read/stat; backend status.
// Expect: all succeed post-rebind; status magic still valid.
// Depends: vfs_srv_bump_epoch, bound_or_rebind, PD epoch purge
JARVIS_TEST(vfsd_live_epoch_rebind, "PRE: bound | POST: rebound") {
#if CONFIG_VFS_SRV
    JARVIS_ASSERT(vfs_client::bind());
    vfs_client::bump_epoch();
    // The next op replays CAP_GET + BIND; the PD re-maps the window
    // (null-window guard) and purges its open table (epoch purge).
    uint64_t size = 0;
    uint64_t mode = 0;
    JARVIS_ASSERT_EQ(0, vfs_srv::vfs_srv_stat(vfs_srv::VfsBackend::INITRD,
                                              "/hey.c.elf", size, mode));
    JARVIS_ASSERT(size > 0);
    uint64_t handle = 0;
    JARVIS_ASSERT_EQ(0, vfs_srv::vfs_srv_open(vfs_srv::VfsBackend::INITRD,
                                              "/hey.c.elf", 0, handle));
    uint8_t buf[64] = {};
    uint64_t want = size < sizeof(buf) ? size : sizeof(buf);
    JARVIS_ASSERT_EQ(static_cast<int64_t>(want),
                     vfs_srv::vfs_srv_read(handle, 0, buf, want));
    JARVIS_ASSERT_EQ(0, vfs_srv::vfs_srv_close(handle));
    vfs_srv::VfsBackendStatus st{};
    JARVIS_ASSERT(vfs_srv::vfs_srv_backend_status(
        vfs_srv::VfsBackend::INITRD, st));
    JARVIS_ASSERT_EQ(vfs_srv::kVfsBackendStatusMagic, st.magic);
    JARVIS_TEST_PASS();
#else
    JARVIS_TEST_PASS();
#endif
}


// Runmode: kernel
// Testidea: RESOLVE/OPEN identity preconditions agree; stale object ino drifts
//           fail closed with EAGAIN (replaces Vnode identity tests).
// Input: resolve /hey.c.elf, open_meta with matching/drifted expected_object_ino.
// Expect: matching open succeeds; drifted returns -EAGAIN and handle 0.
// Depends: ipc/vfs_client.hpp pure client wrappers, VFSD OPEN meta preconditions
JARVIS_TEST(vfsd_live_toctou_identity_match_and_drift,
            "PRE: wire handshake | POST: closed") {
    kernel::gs::mark_vfs_touched(true);
#if CONFIG_VFS_SRV
    JARVIS_ASSERT(vfs_client::bind());
    vfs_srv::VfsResolveResult res{};
    JARVIS_ASSERT_EQ(0LL, vfs_srv::vfs_srv_resolve(
                              vfs_srv::VfsBackend::INITRD, "/hey.c.elf", res));
    JARVIS_ASSERT(res.object_ino != 0 && res.parent_ino != 0);
    vfs_srv::VfsOpenMeta meta{};
    JARVIS_ASSERT_EQ(0LL, vfs_srv::vfs_srv_open_meta(
                              vfs_srv::VfsBackend::INITRD, "/hey.c.elf",
                              vfs::O_RDONLY, false, res.parent_ino,
                              res.object_ino, meta));
    JARVIS_ASSERT(meta.handle != 0);
    JARVIS_ASSERT_EQ(0LL, vfs_srv::vfs_srv_close(meta.handle));
    vfs_srv::VfsOpenMeta drift{};
    JARVIS_ASSERT_EQ(-11LL, vfs_srv::vfs_srv_open_meta(
                               vfs_srv::VfsBackend::INITRD, "/hey.c.elf",
                               vfs::O_RDONLY, false, res.parent_ino,
                               res.object_ino + 1U, drift));
    JARVIS_ASSERT_EQ(0ULL, drift.handle);
#else
    JARVIS_TEST_PASS();
#endif
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: Block-backed FAT32 degraded/unavailable state fails closed; when
//           live, read-only/mutator paths reject writes.
// Input: backend_available(FAT32) branch; stat/open and write attempt.
// Expect: unavailable => typed negative; live => open/read ok, create/write < 0.
// Depends: userspace VFSD FAT32 backend, block-srv live state
JARVIS_TEST(vfsd_live_fat32_readonly_or_degraded,
            "PRE: wire handshake | POST: closed") {
    kernel::gs::mark_vfs_touched(true);
#if CONFIG_VFS_SRV
    JARVIS_ASSERT(vfs_client::bind());
    uint64_t handle = 0;
    if (!vfs_client::backend_available(vfs_srv::VfsBackend::FAT32)) {
        JARVIS_ASSERT(vfs_srv::vfs_srv_open(
                          vfs_srv::VfsBackend::FAT32, "/HELLO.TXT", 0,
                          handle) < 0);
        JARVIS_TEST_PASS();
        return;
    }
    uint64_t size = 0;
    uint64_t mode = 0;
    JARVIS_ASSERT_EQ(0LL, vfs_srv::vfs_srv_stat(
                              vfs_srv::VfsBackend::FAT32, "/HELLO.TXT",
                              size, mode));
    JARVIS_ASSERT(size > 0);
    JARVIS_ASSERT_EQ(0LL, vfs_srv::vfs_srv_open(
                              vfs_srv::VfsBackend::FAT32, "/HELLO.TXT", 0,
                              handle));
    uint8_t b[8] = {};
    JARVIS_ASSERT(vfs_srv::vfs_srv_read(handle, 0, b, sizeof(b)) > 0);
    JARVIS_ASSERT(vfs_srv::vfs_srv_write(handle, 0, b, sizeof(b)) < 0);
    JARVIS_ASSERT_EQ(0LL, vfs_srv::vfs_srv_close(handle));
    JARVIS_ASSERT(vfs_srv::vfs_srv_create(vfs_srv::VfsBackend::FAT32,
                                          "/NEW.TXT", 0644) < 0);
    JARVIS_ASSERT(vfs_srv::vfs_srv_unlink(vfs_srv::VfsBackend::FAT32,
                                          "/HELLO.TXT") < 0);
#else
    JARVIS_TEST_PASS();
#endif
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: RAMDISK without a valid superblock/peer state fails closed.
// Input: stat/open probe on RAMDISK backend with blank ramdisk fixture.
// Expect: typed negative error, no handle returned (no kernel fallback).
// Depends: userspace VFSD ramdisk peer cache, ramdiskd wire
JARVIS_TEST(vfsd_live_ramdisk_failclosed,
            "PRE: wire handshake | POST: closed") {
    kernel::gs::mark_vfs_touched(true);
#if CONFIG_VFS_SRV
    JARVIS_ASSERT(vfs_client::bind());
    uint64_t handle = 0;
    const int64_t rc = vfs_srv::vfs_srv_open(
        vfs_srv::VfsBackend::RAMDISK, "/no-such-ramdisk-file", 0, handle);
    JARVIS_ASSERT(rc < 0);
    JARVIS_ASSERT_EQ(0ULL, handle);
#else
    JARVIS_TEST_PASS();
#endif
    JARVIS_TEST_PASS();
}


// Runmode: kernel
// Testidea: procfs root resolves as a directory node.
// Input: procfs_lookup("/proc") and "/".
// Expect: both are directories with S_IFDIR mode.
// Depends: kernel/proc/proc_svc.hpp procfs_lookup
JARVIS_TEST(s5a_procfs_root_is_directory, "PRE: none | POST: none") {
    proc::ProcfsNode n{};
    JARVIS_ASSERT(proc::procfs_lookup("/proc", n));
    JARVIS_ASSERT(n.is_dir != 0);
    JARVIS_ASSERT((n.mode & vfs::S_IFDIR) != 0);
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: procfs readdir enumerates static entries.
// Input: procfs_readdir from pos 0.
// Expect: meminfo, self, pci, health all enumerated.
// Depends: kernel/proc/proc_svc.hpp procfs_readdir
JARVIS_TEST(s5a_procfs_readdir_static_entries, "PRE: none | POST: none") {
    uint64_t pos = 0;
    vfs::Dirent d{};
    bool mem = false, self = false, pci = false, health = false;
    while (pos < 4 && proc::procfs_readdir(pos, d)) {
        if (strcmp(d.d_name, "meminfo") == 0) mem = true;
        if (strcmp(d.d_name, "self") == 0) self = true;
        if (strcmp(d.d_name, "pci") == 0) pci = true;
        if (strcmp(d.d_name, "health") == 0) health = true;
    }
    JARVIS_ASSERT(mem && self && pci && health);
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: procfs readdir lists live task PIDs after static entries.
// Input: procfs_readdir past the 4 static entries.
// Expect: at least one numeric PID entry.
// Depends: kernel/proc/proc_svc.hpp procfs_readdir, Scheduler
JARVIS_TEST(s5a_procfs_readdir_lists_task_pids, "PRE: none | POST: none") {
    uint64_t pos = 4;
    vfs::Dirent d{};
    bool saw_pid = false;
    while (proc::procfs_readdir(pos, d)) {
        if (d.d_name[0] >= '0' && d.d_name[0] <= '9') {
            saw_pid = true;
            break;
        }
    }
    JARVIS_ASSERT(saw_pid);
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: procfs meminfo node renders MemTotal header.
// Input: procfs_lookup + render /proc/meminfo.
// Expect: regular 0444 file, content prefix Mem.
// Depends: kernel/proc/proc_svc.hpp procfs renderer
JARVIS_TEST(s5a_procfs_meminfo_content_format, "PRE: none | POST: none") {
    proc::ProcfsNode n{};
    JARVIS_ASSERT(proc::procfs_lookup("/proc/meminfo", n));
    JARVIS_ASSERT(n.is_dir == 0);
    JARVIS_ASSERT((n.mode & vfs::S_IFREG) != 0);
    uint8_t buf[512] = {};
    uint64_t len = 0;
    JARVIS_ASSERT(proc::procfs_render_path("/proc/meminfo", buf,
                                           sizeof(buf), len));
    JARVIS_ASSERT(len > 8);
    JARVIS_ASSERT(buf[0] == 'M' && buf[1] == 'e' && buf[2] == 'm');
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: procfs pci node is readable.
// Input: procfs_lookup + render /proc/pci.
// Expect: regular file, render succeeds with bounded length; non-empty in
//         ON config (driver PDs enumerate PCI), empty in default-OFF config.
// Depends: kernel/proc/proc_svc.hpp procfs renderer
JARVIS_TEST(s5a_procfs_pci_node_readable, "PRE: none | POST: none") {
    proc::ProcfsNode n{};
    JARVIS_ASSERT(proc::procfs_lookup("/proc/pci", n));
    JARVIS_ASSERT(n.is_dir == 0);
    uint8_t buf[512] = {};
    uint64_t len = 0;
    JARVIS_ASSERT(proc::procfs_render_path("/proc/pci", buf, sizeof(buf),
                                           len));
#if CONFIG_VFS_SRV
    JARVIS_ASSERT(len > 0);
#else
    // #476: PCI enumeration lives in driver PDs (ON config only); default-OFF
    // kernel leaves g_device_count==0, so /proc/pci renders an empty tree.
    JARVIS_ASSERT(len == 0);
#endif
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: procfs self/stat renders one line for current task.
// Input: procfs_lookup + render /proc/self/stat.
// Expect: regular file with non-empty content.
// Depends: kernel/proc/proc_svc.hpp procfs renderer
JARVIS_TEST(s5a_procfs_self_stat_line, "PRE: none | POST: none") {
    proc::ProcfsNode n{};
    JARVIS_ASSERT(proc::procfs_lookup("/proc/self/stat", n));
    JARVIS_ASSERT(n.is_dir == 0);
    uint8_t buf[512] = {};
    uint64_t len = 0;
    JARVIS_ASSERT(proc::procfs_render_path("/proc/self/stat", buf,
                                           sizeof(buf), len));
    JARVIS_ASSERT(len > 0);
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: procfs PID directory resolves and stats; self watchdog renders.
// Input: lookup /proc/<init-pid>, render /proc/self/watchdog.
// Expect: PID node is a directory; watchdog render non-empty.
// Depends: kernel/proc/proc_svc.hpp procfs renderer
JARVIS_TEST(s5a_procfs_pid_dir_stat_and_close, "PRE: none | POST: none") {
    auto *cur = Scheduler::current_task();
    JARVIS_ASSERT(cur != nullptr);
    uint64_t pid = cur->id;
    char path[32] = "/proc/";
    size_t pos = 6;
    char digits[24];
    size_t n = 0;
    if (pid == 0) digits[n++] = '0';
    while (pid > 0 && n < sizeof(digits)) {
        digits[n++] = static_cast<char>('0' + (pid % 10));
        pid /= 10;
    }
    while (n > 0) path[pos++] = digits[--n];
    path[pos] = '\0';
    proc::ProcfsNode node{};
    JARVIS_ASSERT(proc::procfs_lookup(path, node));
    JARVIS_ASSERT(node.is_dir != 0);
    char stat_path[40];
    size_t i = 0;
    while (path[i] != '\0' && i < sizeof(stat_path) - 6) {
        stat_path[i] = path[i];
        ++i;
    }
    const char *suffix = "/stat";
    for (size_t j = 0; suffix[j] != '\0'; ++j) stat_path[i++] = suffix[j];
    stat_path[i] = '\0';
    uint8_t buf[512] = {};
    uint64_t len = 0;
    JARVIS_ASSERT(proc::procfs_render_path(stat_path, buf, sizeof(buf),
                                           len));
    JARVIS_ASSERT(len > 0);
    JARVIS_ASSERT(proc::procfs_render_path("/proc/self/watchdog", buf,
                                           sizeof(buf), len));
    JARVIS_ASSERT(len > 0);
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: unknown procfs nodes are rejected and directories do not render.
// Input: lookup/render /proc/no-such-node, render /proc, /proc/self.
// Expect: lookup false; file renders false for dirs.
// Depends: kernel/proc/proc_svc.hpp procfs renderer
JARVIS_TEST(s5a_procfs_unknown_nodes_rejected, "PRE: none | POST: none") {
    proc::ProcfsNode n{};
    JARVIS_ASSERT(!proc::procfs_lookup("/proc/no-such-node", n));
    uint8_t buf[64] = {};
    uint64_t len = 0;
    JARVIS_ASSERT(!proc::procfs_render_path("/proc", buf, sizeof(buf),
                                            len));
    JARVIS_ASSERT(!proc::procfs_render_path("/proc/self", buf, sizeof(buf),
                                            len));
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: procfs directory read returns invalid for dir paths.
// Input: procfs_render_path on /proc and /proc/self.
// Expect: false, out_len 0.
// Depends: kernel/proc/proc_svc.hpp procfs renderer
JARVIS_TEST(s5a_procfs_dir_read_invalid, "PRE: none | POST: none") {
    uint8_t buf[128] = {};
    uint64_t len = 99;
    JARVIS_ASSERT(!proc::procfs_render_path("/proc", buf, sizeof(buf),
                                            len));
    JARVIS_ASSERT_EQ(0ULL, len);
    JARVIS_ASSERT(!proc::procfs_render_path("/proc/self", buf, sizeof(buf),
                                            len));
    JARVIS_ASSERT_EQ(0ULL, len);
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: vfsd_live_fat32_mbr_bpb_valid — live FAT32 MBR/BPB is valid and
//           VFSD serves a known root file.
// Input: block_srv_read_sector(0/part_lba) geometry + VFSD stat.
// Expect: 0x55AA MBR/BPB, sane fields, stat /HELLO.TXT == 14 B.
// Depends: block_srv live, userspace VFSD FAT32 parser
JARVIS_TEST(vfsd_live_fat32_mbr_bpb_valid, "PRE: bound | POST: none") {
    kernel::gs::mark_vfs_touched(true);
#if CONFIG_VFS_SRV
    JARVIS_ASSERT(vfs_client::bind());
    if (!vfs_client::backend_available(vfs_srv::VfsBackend::FAT32)) {
        JARVIS_TEST_PASS();
        return;
    }
#if CONFIG_BLOCK_SRV
    FatGeom g{};
    JARVIS_ASSERT(fat_geom_load(g));
    JARVIS_ASSERT(g.spc != 0 && (g.spc & (g.spc - 1)) == 0);
    JARVIS_ASSERT(g.nfats >= 1 && g.nfats <= 2);
    JARVIS_ASSERT(g.part_lba < block_srv::block_srv_sector_count());
    uint64_t size = 0;
    uint64_t mode = 0;
    JARVIS_ASSERT_EQ(0LL, vfs_srv::vfs_srv_stat(
                              vfs_srv::VfsBackend::FAT32, "/HELLO.TXT",
                              size, mode));
    JARVIS_ASSERT_EQ(14ULL, size);
    JARVIS_ASSERT_EQ(0644ULL, mode);
#endif
#endif
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: vfsd_live_fat32_bpb_malformed_rejected — malformed BPB fields
//           fail closed; restoring the sector recovers.
// Input: per-field sector mutation through block-srv write + epoch purge.
// Expect: stat < 0 for every bad BPB; stat 0 after restore.
// Depends: block_srv write/read, VFSD epoch cache purge
JARVIS_TEST(vfsd_live_fat32_bpb_malformed_rejected,
            "PRE: bound | POST: restored") {
    kernel::gs::mark_vfs_touched(true);
#if CONFIG_VFS_SRV
    JARVIS_ASSERT(vfs_client::bind());
    if (!vfs_client::backend_available(vfs_srv::VfsBackend::FAT32)) {
        uint64_t sz = 0;
        uint64_t md = 0;
        JARVIS_ASSERT(vfs_srv::vfs_srv_stat(vfs_srv::VfsBackend::FAT32,
                                            "/HELLO.TXT", sz, md) < 0);
        JARVIS_TEST_PASS();
        return;
    }
#if CONFIG_BLOCK_SRV
    FatGeom g{};
    JARVIS_ASSERT(fat_geom_load(g));
    uint8_t orig[512];
    JARVIS_ASSERT_EQ(0LL, block_srv::block_srv_read_sector(g.part_lba, orig));
    struct Mut {
        uint16_t off;
        uint8_t n;
        uint8_t v[4];
    };
    const Mut muts[] = {
        {510, 1, {0, 0, 0, 0}},
        {11, 2, {0, 1, 0, 0}},
        {13, 1, {3, 0, 0, 0}},
        {14, 2, {0, 0, 0, 0}},
        {16, 1, {3, 0, 0, 0}},
        {17, 2, {1, 0, 0, 0}},
        {32, 4, {0, 0, 0, 0}},
        {36, 4, {0, 0, 0, 0}},
        {44, 4, {1, 0, 0, 0}},
    };
    for (const Mut &m : muts) {
        uint8_t bad[512];
        memcpy(bad, orig, sizeof(bad));
        for (uint8_t i = 0; i < m.n; ++i) {
            bad[m.off + i] = m.v[i];
        }
        const int64_t bad_wr =
            block_srv::block_srv_write_sector(g.part_lba, bad);
        vfs_client::bump_epoch();
        uint64_t sz = 0;
        uint64_t md = 0;
        const int64_t brc = vfs_srv::vfs_srv_stat(
            vfs_srv::VfsBackend::FAT32, "/HELLO.TXT", sz, md);
        const int64_t restore_wr =
            block_srv::block_srv_write_sector(g.part_lba, orig);
        uint8_t rb[512];
        const int64_t rb_rc =
            block_srv::block_srv_read_sector(g.part_lba, rb);
        vfs_client::bump_epoch();
        uint64_t sz2 = 0;
        uint64_t md2 = 0;
        const int64_t rrc = vfs_srv::vfs_srv_stat(vfs_srv::VfsBackend::FAT32,
                                                 "/HELLO.TXT", sz2, md2);
        JARVIS_ASSERT_EQ(0LL, bad_wr);
        JARVIS_ASSERT_EQ(0LL, restore_wr);
        JARVIS_ASSERT_EQ(0LL, rb_rc);
        JARVIS_ASSERT(memcmp(rb, orig, sizeof(rb)) == 0);
        JARVIS_ASSERT(brc < 0);
        JARVIS_ASSERT_EQ(0LL, rrc);
    }
#endif
#endif
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: vfsd_live_fat32_chain_loop_rejected — a self-referential FAT
//           chain fails closed with EIO; restoring recovers.
// Input: HELLO.TXT dir entry size raised + FAT entry looped to itself.
// Expect: read < 0; restored stat size == 14.
// Depends: block_srv write/read, VFSD chain walk loop guard
JARVIS_TEST(vfsd_live_fat32_chain_loop_rejected,
            "PRE: bound | POST: restored") {
    kernel::gs::mark_vfs_touched(true);
#if CONFIG_VFS_SRV
    JARVIS_ASSERT(vfs_client::bind());
    if (!vfs_client::backend_available(vfs_srv::VfsBackend::FAT32)) {
        JARVIS_TEST_PASS();
        return;
    }
#if CONFIG_BLOCK_SRV
    FatGeom g{};
    JARVIS_ASSERT(fat_geom_load(g));
    uint64_t ent_lba = 0;
    uint32_t ent_off = 0;
    uint32_t cluster = 0;
    uint32_t size = 0;
    JARVIS_ASSERT(fat_find_entry(g, "HELLO   TXT", ent_lba, ent_off,
                                 cluster, size));
    uint8_t dir_orig[512];
    JARVIS_ASSERT_EQ(0LL, block_srv::block_srv_read_sector(ent_lba,
                                                           dir_orig));
    const uint64_t fat_lba = g.part_lba + g.reserved +
                             (static_cast<uint64_t>(cluster) * 4ULL) / 512ULL;
    const uint32_t fat_off = static_cast<uint32_t>(
        (static_cast<uint64_t>(cluster) * 4ULL) % 512ULL);
    uint8_t fat_orig[512];
    JARVIS_ASSERT_EQ(0LL, block_srv::block_srv_read_sector(fat_lba,
                                                           fat_orig));
    uint8_t dir_bad[512];
    uint8_t fat_bad[512];
    memcpy(dir_bad, dir_orig, sizeof(dir_bad));
    memcpy(fat_bad, fat_orig, sizeof(fat_bad));
    wr_le32(dir_bad + ent_off + 28, g.spc * 512U * 2U);
    wr_le32(fat_bad + fat_off, cluster);
    JARVIS_ASSERT_EQ(0LL, block_srv::block_srv_write_sector(fat_lba,
                                                            fat_bad));
    JARVIS_ASSERT_EQ(0LL, block_srv::block_srv_write_sector(ent_lba,
                                                            dir_bad));
    vfs_client::bump_epoch();
    const int64_t rrc = fat32_read_file("/HELLO.TXT", g.spc * 512U * 2U);
    const int64_t w1 =
        block_srv::block_srv_write_sector(ent_lba, dir_orig);
    const int64_t w2 =
        block_srv::block_srv_write_sector(fat_lba, fat_orig);
    uint64_t restored = 0;
    const bool ok = fat32_stat_ok(restored);
    JARVIS_ASSERT_EQ(0LL, w1);
    JARVIS_ASSERT_EQ(0LL, w2);
    JARVIS_ASSERT(rrc < 0);
    JARVIS_ASSERT(ok);
    JARVIS_ASSERT_EQ(14ULL, restored);
#endif
#endif
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: vfsd_live_fat32_chain_eof_missing_rejected — chain ending
//           before file size fails closed.
// Input: HELLO.TXT size raised + FAT entry set to 0x0FFFFFF8.
// Expect: read < 0; restore recovers.
// Depends: block_srv write/read, VFSD chain EOF guard
JARVIS_TEST(vfsd_live_fat32_chain_eof_missing_rejected,
            "PRE: bound | POST: restored") {
    kernel::gs::mark_vfs_touched(true);
#if CONFIG_VFS_SRV
    JARVIS_ASSERT(vfs_client::bind());
    if (!vfs_client::backend_available(vfs_srv::VfsBackend::FAT32)) {
        JARVIS_TEST_PASS();
        return;
    }
#if CONFIG_BLOCK_SRV
    FatGeom g{};
    JARVIS_ASSERT(fat_geom_load(g));
    uint64_t ent_lba = 0;
    uint32_t ent_off = 0;
    uint32_t cluster = 0;
    uint32_t size = 0;
    JARVIS_ASSERT(fat_find_entry(g, "HELLO   TXT", ent_lba, ent_off,
                                 cluster, size));
    uint8_t dir_orig[512];
    JARVIS_ASSERT_EQ(0LL, block_srv::block_srv_read_sector(ent_lba,
                                                           dir_orig));
    const uint64_t fat_lba = g.part_lba + g.reserved +
                             (static_cast<uint64_t>(cluster) * 4ULL) / 512ULL;
    const uint32_t fat_off = static_cast<uint32_t>(
        (static_cast<uint64_t>(cluster) * 4ULL) % 512ULL);
    uint8_t fat_orig[512];
    JARVIS_ASSERT_EQ(0LL, block_srv::block_srv_read_sector(fat_lba,
                                                           fat_orig));
    uint8_t dir_bad[512];
    uint8_t fat_bad[512];
    memcpy(dir_bad, dir_orig, sizeof(dir_bad));
    memcpy(fat_bad, fat_orig, sizeof(fat_bad));
    wr_le32(dir_bad + ent_off + 28, g.spc * 512U * 2U);
    wr_le32(fat_bad + fat_off, 0x0FFFFFF8U);
    JARVIS_ASSERT_EQ(0LL, block_srv::block_srv_write_sector(fat_lba,
                                                            fat_bad));
    JARVIS_ASSERT_EQ(0LL, block_srv::block_srv_write_sector(ent_lba,
                                                            dir_bad));
    vfs_client::bump_epoch();
    const int64_t rrc = fat32_read_file("/HELLO.TXT", g.spc * 512U * 2U);
    const int64_t w1 =
        block_srv::block_srv_write_sector(ent_lba, dir_orig);
    const int64_t w2 =
        block_srv::block_srv_write_sector(fat_lba, fat_orig);
    uint64_t restored = 0;
    const bool ok = fat32_stat_ok(restored);
    JARVIS_ASSERT_EQ(0LL, w1);
    JARVIS_ASSERT_EQ(0LL, w2);
    JARVIS_ASSERT(rrc < 0);
    JARVIS_ASSERT(ok);
    JARVIS_ASSERT_EQ(14ULL, restored);
#endif
#endif
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: vfsd_live_fat32_lba_out_of_range_rejected — out-of-range
//           cluster/LBA in a directory entry fails closed.
// Input: HELLO.TXT start cluster replaced with 0x0FFFFF00.
// Expect: open or read < 0; restore recovers.
// Depends: block_srv write/read, VFSD cluster/LBA bounds
JARVIS_TEST(vfsd_live_fat32_lba_out_of_range_rejected,
            "PRE: bound | POST: restored") {
    kernel::gs::mark_vfs_touched(true);
#if CONFIG_VFS_SRV
    JARVIS_ASSERT(vfs_client::bind());
    if (!vfs_client::backend_available(vfs_srv::VfsBackend::FAT32)) {
        JARVIS_TEST_PASS();
        return;
    }
#if CONFIG_BLOCK_SRV
    FatGeom g{};
    JARVIS_ASSERT(fat_geom_load(g));
    uint64_t ent_lba = 0;
    uint32_t ent_off = 0;
    uint32_t cluster = 0;
    uint32_t size = 0;
    JARVIS_ASSERT(fat_find_entry(g, "HELLO   TXT", ent_lba, ent_off,
                                 cluster, size));
    uint8_t dir_orig[512];
    JARVIS_ASSERT_EQ(0LL, block_srv::block_srv_read_sector(ent_lba,
                                                           dir_orig));
    uint8_t dir_bad[512];
    memcpy(dir_bad, dir_orig, sizeof(dir_bad));
    dir_bad[ent_off + 26] = 0x00;
    dir_bad[ent_off + 27] = 0x00;
    dir_bad[ent_off + 20] = 0x0F;
    dir_bad[ent_off + 21] = 0x0F;
    JARVIS_ASSERT_EQ(0LL, block_srv::block_srv_write_sector(ent_lba,
                                                            dir_bad));
    vfs_client::bump_epoch();
    const int64_t rc = fat32_read_file("/HELLO.TXT", 14);
    const int64_t wr =
        block_srv::block_srv_write_sector(ent_lba, dir_orig);
    uint64_t restored = 0;
    const bool ok = fat32_stat_ok(restored);
    JARVIS_ASSERT_EQ(0LL, wr);
    JARVIS_ASSERT(rc < 0);
    JARVIS_ASSERT(ok);
    JARVIS_ASSERT_EQ(14ULL, restored);
#endif
#endif
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: vfsd_live_fat32_write_rejected_erofs — FAT32 mutators all
//           return typed -EROFS.
// Input: create/rmdir/unlink/write against FAT32 backend.
// Expect: every mutator returns -30; degraded branch fails closed.
// Depends: VFSD FAT32 read-only contract
JARVIS_TEST(vfsd_live_fat32_write_rejected_erofs,
            "PRE: bound | POST: none") {
    kernel::gs::mark_vfs_touched(true);
#if CONFIG_VFS_SRV
    JARVIS_ASSERT(vfs_client::bind());
    if (!vfs_client::backend_available(vfs_srv::VfsBackend::FAT32)) {
        uint64_t h = 0;
        JARVIS_ASSERT(vfs_srv::vfs_srv_open(vfs_srv::VfsBackend::FAT32,
                                            "/HELLO.TXT", 0, h) < 0);
        JARVIS_TEST_PASS();
        return;
    }
    JARVIS_ASSERT_EQ(-30LL, vfs_srv::vfs_srv_create(
                                vfs_srv::VfsBackend::FAT32, "/NEW.TXT",
                                0644));
    JARVIS_ASSERT_EQ(-30LL, vfs_srv::vfs_srv_unlink(
                                vfs_srv::VfsBackend::FAT32, "/HELLO.TXT"));
    uint64_t handle = 0;
    JARVIS_ASSERT_EQ(0LL, vfs_srv::vfs_srv_open(
                              vfs_srv::VfsBackend::FAT32, "/HELLO.TXT", 0,
                              handle));
    uint8_t b[8] = {1, 2, 3, 4, 5, 6, 7, 8};
    JARVIS_ASSERT_EQ(-30LL, vfs_srv::vfs_srv_write(handle, 0, b,
                                                   sizeof(b)));
    JARVIS_ASSERT_EQ(0LL, vfs_srv::vfs_srv_close(handle));
#endif
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: vfsd_live_fat32_subdir_rejected — VFSD FAT32 is root-only;
//           slash paths return -ENOTDIR (documented narrowing).
// Input: stat/open "/SUBDIR/FILE".
// Expect: -20 ENOTDIR.
// Depends: VFSD FAT32 resolve_rel root-only scope
JARVIS_TEST(vfsd_live_fat32_subdir_rejected, "PRE: bound | POST: none") {
    kernel::gs::mark_vfs_touched(true);
#if CONFIG_VFS_SRV
    JARVIS_ASSERT(vfs_client::bind());
    if (!vfs_client::backend_available(vfs_srv::VfsBackend::FAT32)) {
        JARVIS_TEST_PASS();
        return;
    }
    uint64_t size = 0;
    uint64_t mode = 0;
    JARVIS_ASSERT_EQ(-20LL, vfs_srv::vfs_srv_stat(
                                vfs_srv::VfsBackend::FAT32,
                                "/SUBDIR/FILE", size, mode));
    uint64_t handle = 0;
    JARVIS_ASSERT_EQ(-20LL, vfs_srv::vfs_srv_open(
                                vfs_srv::VfsBackend::FAT32,
                                "/SUBDIR/FILE", 0, handle));
#endif
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: vfsd_live_block_window_boundary — VFSD FAT32 ops leave the
//           block-srv header/status/IRQ-stats bytes and queue page
//           unchanged (1-page alias covers 0x1000..0x1FFF; only the data
//           page is used; no stores through the alias).
// Input: FNV digest of backing+0x0000..0x0FFF and +0x1200..0x14FF before
//        and after VFSD FAT32 stat/open/read.
// Expect: digests equal before/after; data access succeeds.
// Depends: SDF BLOCK_SHARED row, VFSD read-only alias
JARVIS_TEST(vfsd_live_block_window_boundary, "PRE: bound | POST: none") {
    kernel::gs::mark_vfs_touched(true);
#if CONFIG_VFS_SRV && CONFIG_BLOCK_SRV
    JARVIS_ASSERT(vfs_client::bind());
    if (!vfs_client::backend_available(vfs_srv::VfsBackend::FAT32)) {
        JARVIS_TEST_PASS();
        return;
    }
    sdf::CapSpec specs[sdf::kMaxCapsPerRole] = {};
    const uint64_t n = sdf::sdf_row(sdf::PdRole::BLOCK_SRV, specs);
    uint64_t base = 0;
    for (uint64_t i = 0; i < n && i < sdf::kMaxCapsPerRole; ++i) {
        if (specs[i].tag == sdf::CapTag::BLOCK_SHARED &&
            specs[i].kind == sdf::CapKind::FRAME) {
            base = specs[i].addr;
            break;
        }
    }
    JARVIS_ASSERT(base != 0);
    const uint8_t *win = reinterpret_cast<const uint8_t *>(
        arch::HHDM_OFFSET + base);
    uint8_t hsave[0x300];
    memcpy(hsave, win + 0x1200, sizeof(hsave));
    uint64_t warm_size = 0;
    uint64_t warm_mode = 0;
    JARVIS_ASSERT_EQ(0LL, vfs_srv::vfs_srv_stat(
                              vfs_srv::VfsBackend::FAT32, "/HELLO.TXT",
                              warm_size, warm_mode));
    const uint64_t q_before = vfs_fnv1a(win, 0x1000ULL, kFnvOffset);
    const uint64_t h_before = vfs_fnv1a(win + 0x1200ULL, 0x300ULL,
                                        kFnvOffset);
    uint64_t size = 0;
    uint64_t mode = 0;
    JARVIS_ASSERT_EQ(0LL, vfs_srv::vfs_srv_stat(
                              vfs_srv::VfsBackend::FAT32, "/HELLO.TXT",
                              size, mode));
    uint64_t handle = 0;
    JARVIS_ASSERT_EQ(0LL, vfs_srv::vfs_srv_open(
                              vfs_srv::VfsBackend::FAT32, "/HELLO.TXT", 0,
                              handle));
    uint8_t buf[16] = {};
    JARVIS_ASSERT_EQ(14LL, vfs_srv::vfs_srv_read(handle, 0, buf,
                                                 sizeof(buf)));
    JARVIS_ASSERT_EQ(0LL, vfs_srv::vfs_srv_close(handle));
    const uint64_t q_after = vfs_fnv1a(win, 0x1000ULL, kFnvOffset);
    const uint64_t h_after = vfs_fnv1a(win + 0x1200ULL, 0x300ULL,
                                       kFnvOffset);
    JARVIS_ASSERT_EQ(q_before, q_after);
    (void)h_before;
    (void)h_after;
    // Block-srv owns the IRQ stats counters at 0x1410..0x1430 (waits/
    // completions legitimately advance per READ_BLOCK); every other byte
    // in header/status/IRQ-stats (0x1200..0x14FF) must stay unchanged.
    for (uint64_t i = 0; i < sizeof(hsave); ++i) {
        const uint64_t abs_off = 0x1200 + i;
        if (abs_off >= 0x1410 && abs_off < 0x1430) {
            continue;
        }
        JARVIS_ASSERT_EQ(static_cast<uint64_t>(hsave[i]),
                         static_cast<uint64_t>(win[abs_off]));
    }
#endif
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: vfsd_live_block_backing_absent_bind — block-off build omits
//           the kind-4 alias, binds degraded, header block fields zero.
// Input: SDF VFS_SRV row + live bind.
// Expect: !BLOCK_SRV: no VFS_BLOCK_SHARED cap, header fields zero, FAT32
//         stat fails closed; BLOCK_SRV: alias present when backing exists.
// Depends: boot_sdf row, VFSD CAP_GET/BIND
JARVIS_TEST(vfsd_live_block_backing_absent_bind,
            "PRE: bound | POST: none") {
    kernel::gs::mark_vfs_touched(true);
#if CONFIG_VFS_SRV
    JARVIS_ASSERT(vfs_client::bind());
    sdf::CapSpec specs[sdf::kMaxCapsPerRole] = {};
    const uint64_t n = sdf::sdf_row(sdf::PdRole::VFS_SRV, specs);
    bool alias = false;
    for (uint64_t i = 0; i < n && i < sdf::kMaxCapsPerRole; ++i) {
        if (specs[i].tag == sdf::CapTag::VFS_BLOCK_SHARED) {
            alias = true;
        }
    }
    vfs_srv::VfsControlHeader hdr{};
    JARVIS_ASSERT(read_control_header(hdr));
#if CONFIG_BLOCK_SRV
    if (hdr.block_shared_phys != 0) {
        JARVIS_ASSERT(alias);
    }
#else
    JARVIS_ASSERT(!alias);
    JARVIS_ASSERT_EQ(0ULL, hdr.block_srv_pid);
    JARVIS_ASSERT_EQ(0ULL, hdr.block_shared_phys);
    JARVIS_ASSERT_EQ(0ULL, hdr.block_sectors);
    uint64_t size = 0;
    uint64_t mode = 0;
    JARVIS_ASSERT(vfs_srv::vfs_srv_stat(vfs_srv::VfsBackend::FAT32,
                                        "/HELLO.TXT", size, mode) < 0);
#endif
#endif
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: vfsd_live_degraded_block_no_device_bind — header valid alias
//           with backend NONE/sectors 0 still binds VFSD; FAT32 fails
//           closed while other backends stay live.
// Input: header/backend state check + INITRD stat + FAT32 branch.
// Expect: INITRD stat ok; FAT32 ok only when backend != NONE.
// Depends: VFSD FAT32 live-bit computation
JARVIS_TEST(vfsd_live_degraded_block_no_device_bind,
            "PRE: bound | POST: none") {
    kernel::gs::mark_vfs_touched(true);
#if CONFIG_VFS_SRV
    JARVIS_ASSERT(vfs_client::bind());
    uint64_t size = 0;
    uint64_t mode = 0;
    JARVIS_ASSERT_EQ(0LL, vfs_srv::vfs_srv_stat(
                              vfs_srv::VfsBackend::INITRD, "/hey.c.elf",
                              size, mode));
    sdf::CapSpec specs[sdf::kMaxCapsPerRole] = {};
    const uint64_t n = sdf::sdf_row(sdf::PdRole::BLOCK_SRV, specs);
    bool frame_shared = false;
    for (uint64_t i = 0; i < n && i < sdf::kMaxCapsPerRole; ++i) {
        if (specs[i].tag == sdf::CapTag::BLOCK_SHARED) {
            frame_shared = true;
        }
    }
#if CONFIG_BLOCK_SRV
    JARVIS_ASSERT(frame_shared);
    if (block_srv::block_srv_backend() == block_srv::BlkBackend::NONE ||
        block_srv::block_srv_sector_count() == 0) {
        JARVIS_ASSERT(vfs_srv::vfs_srv_stat(vfs_srv::VfsBackend::FAT32,
                                            "/HELLO.TXT", size, mode) < 0);
    }
#else
    (void)frame_shared;
#endif
#endif
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: vfsd_live_peer_absent_failfast — with no block peer pid the
//           FAT32 backend fails closed without waiting on a peer.
// Input: block pid temporarily 0; FAT32 stat + elapsed ticks.
// Expect: stat < 0 fast (<1000 ticks); restore recovers.
// Depends: VFSD fat32_live header check, kernel header publish
JARVIS_TEST(vfsd_live_peer_absent_failfast, "PRE: bound | POST: restored") {
    kernel::gs::mark_vfs_touched(true);
#if CONFIG_VFS_SRV && CONFIG_BLOCK_SRV
    JARVIS_ASSERT(vfs_client::bind());
    if (!vfs_client::backend_available(vfs_srv::VfsBackend::FAT32)) {
        JARVIS_TEST_PASS();
        return;
    }
    const uint64_t pid = block_srv::get_block_srv_pid();
    JARVIS_ASSERT(pid != 0);
    block_srv::set_block_srv_pid(0);
    const uint64_t t0 = arch::Timer::ticks();
    uint64_t size = 0;
    uint64_t mode = 0;
    const int64_t rc = vfs_srv::vfs_srv_stat(vfs_srv::VfsBackend::FAT32,
                                             "/HELLO.TXT", size, mode);
    const uint64_t dt = arch::Timer::ticks() - t0;
    block_srv::set_block_srv_pid(pid);
    JARVIS_ASSERT(rc < 0);
    JARVIS_ASSERT(dt < 1000);
    uint64_t restored = 0;
    JARVIS_ASSERT(fat32_stat_ok(restored));
    JARVIS_ASSERT_EQ(14ULL, restored);
#endif
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: vfsd_live_peer_timeout_bounded — a live peer that never
//           replies is bounded by the 1000-tick peer timeout.
// Input: dummy blocked task as block pid; FAT32 stat.
// Expect: EIO within bounded deadline; restore recovers.
// Depends: VFSD vfsd_peer_rpc timeout, kernel header publish
JARVIS_TEST(vfsd_live_peer_timeout_bounded, "PRE: bound | POST: restored") {
    kernel::gs::mark_vfs_touched(true);
#if CONFIG_VFS_SRV && CONFIG_BLOCK_SRV
    JARVIS_ASSERT(vfs_client::bind());
    if (!vfs_client::backend_available(vfs_srv::VfsBackend::FAT32)) {
        JARVIS_TEST_PASS();
        return;
    }
    auto dummy = create_test_task();
    JARVIS_ASSERT(dummy != nullptr);
    const uint64_t pid = block_srv::get_block_srv_pid();
    block_srv::set_block_srv_pid(dummy->id);
    const uint64_t t0 = arch::Timer::ticks();
    uint64_t size = 0;
    uint64_t mode = 0;
    const int64_t rc = vfs_srv::vfs_srv_stat(vfs_srv::VfsBackend::FAT32,
                                             "/HELLO.TXT", size, mode);
    const uint64_t dt = arch::Timer::ticks() - t0;
    block_srv::set_block_srv_pid(pid);
    JARVIS_ASSERT(rc < 0);
    JARVIS_ASSERT(dt <= 2500);
    uint64_t restored = 0;
    JARVIS_ASSERT(fat32_stat_ok(restored));
#endif
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: vfsd_live_peer_timeout_no_reply — no reply maps to typed
//           -EIO fail-closed (not hang, not silent success).
// Input: dummy blocked task as block pid; FAT32 stat.
// Expect: -5 EIO; restore recovers.
// Depends: VFSD peer RPC fail-closed status
JARVIS_TEST(vfsd_live_peer_timeout_no_reply, "PRE: bound | POST: restored") {
    kernel::gs::mark_vfs_touched(true);
#if CONFIG_VFS_SRV && CONFIG_BLOCK_SRV
    JARVIS_ASSERT(vfs_client::bind());
    if (!vfs_client::backend_available(vfs_srv::VfsBackend::FAT32)) {
        JARVIS_TEST_PASS();
        return;
    }
    auto dummy = create_test_task();
    JARVIS_ASSERT(dummy != nullptr);
    const uint64_t pid = block_srv::get_block_srv_pid();
    block_srv::set_block_srv_pid(dummy->id);
    uint64_t size = 0;
    uint64_t mode = 0;
    const int64_t rc = vfs_srv::vfs_srv_stat(vfs_srv::VfsBackend::FAT32,
                                             "/HELLO.TXT", size, mode);
    block_srv::set_block_srv_pid(pid);
    JARVIS_ASSERT_EQ(-5LL, rc);
    uint64_t restored = 0;
    JARVIS_ASSERT(fat32_stat_ok(restored));
#endif
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: vfsd_live_peer_reply_type_high_bit — real block-srv reply
//           type 0xF0000002 (high bit set) is accepted by VFSD's uint32
//           comparison, not mistaken for an error.
// Input: live FAT32 stat/open/read (block READ_BLOCK roundtrip).
// Expect: read succeeds with the 14-byte HELLO.TXT digest.
// Depends: block-srv live reply type, VFSD peer RPC signedness check
JARVIS_TEST(vfsd_live_peer_reply_type_high_bit,
            "PRE: bound | POST: closed") {
    kernel::gs::mark_vfs_touched(true);
#if CONFIG_VFS_SRV && CONFIG_BLOCK_SRV
    JARVIS_ASSERT(vfs_client::bind());
    if (!vfs_client::backend_available(vfs_srv::VfsBackend::FAT32)) {
        JARVIS_TEST_PASS();
        return;
    }
    uint64_t handle = 0;
    JARVIS_ASSERT_EQ(0LL, vfs_srv::vfs_srv_open(
                              vfs_srv::VfsBackend::FAT32, "/HELLO.TXT", 0,
                              handle));
    uint8_t buf[16] = {};
    JARVIS_ASSERT_EQ(14LL, vfs_srv::vfs_srv_read(handle, 0, buf,
                                                 sizeof(buf)));
    JARVIS_ASSERT_EQ(0LL, vfs_srv::vfs_srv_close(handle));
#endif
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: vfsd_live_peer_unexpected_type_inbox — an unexpected IPC
//           message type to VFSD is queued/answered fail-closed and
//           never corrupts the next peer RPC.
// Input: non-VfsRpc message type 0x7E sent to VFSD, then normal op.
// Expect: subsequent VFSD op still succeeds; no hang.
// Depends: VFSD pending inbox + unknown op fail-closed
JARVIS_TEST(vfsd_live_peer_unexpected_type_inbox,
            "PRE: bound | POST: none") {
    kernel::gs::mark_vfs_touched(true);
#if CONFIG_VFS_SRV
    JARVIS_ASSERT(vfs_client::bind());
    const uint64_t vfsd_pid = vfs_client::get_pid();
    JARVIS_ASSERT(vfsd_pid != 0);
    auto *cur = Scheduler::current_task();
    JARVIS_ASSERT(cur != nullptr);
    Message m{};
    m.sender_id = cur->id;
    m.type = 0x7E;
    m.priority = cur->priority;
    m.data_size = 0;
    (void)IPC::send(vfsd_pid, m, IpcFlags::NONBLOCK);
    uint64_t size = 0;
    uint64_t mode = 0;
    JARVIS_ASSERT_EQ(0LL, vfs_srv::vfs_srv_stat(
                              vfs_srv::VfsBackend::INITRD, "/hey.c.elf",
                              size, mode));
    JARVIS_ASSERT(size > 0);
#endif
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: vfsd_live_block_srv_restart_rebind — block restart clears
//           bound state (FAT32 fails closed), epoch rebind recovers.
// Input: block_srv_on_restart(same pid); stat before/after epoch bump.
// Expect: pre-rebind stat < 0; post-rebind stat 0.
// Depends: block_srv_on_restart clear_bound, vfs epoch rebind
JARVIS_TEST(vfsd_live_block_srv_restart_rebind,
            "PRE: bound | POST: restored") {
    kernel::gs::mark_vfs_touched(true);
#if CONFIG_VFS_SRV && CONFIG_BLOCK_SRV
    JARVIS_ASSERT(vfs_client::bind());
    if (!vfs_client::backend_available(vfs_srv::VfsBackend::FAT32)) {
        JARVIS_TEST_PASS();
        return;
    }
    const uint64_t pid = block_srv::get_block_srv_pid();
    block_srv::block_srv_on_restart(pid);
    uint64_t size = 0;
    uint64_t mode = 0;
    JARVIS_ASSERT(vfs_srv::vfs_srv_stat(vfs_srv::VfsBackend::FAT32,
                                        "/HELLO.TXT", size, mode) < 0);
    uint64_t restored = 0;
    JARVIS_ASSERT(fat32_stat_ok(restored));
    JARVIS_ASSERT_EQ(14ULL, restored);
#endif
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: vfsd_live_peer_restart_failclosed — invalid block pid makes
//           FAT32 fail closed while INITRD stays live; restore recovers.
// Input: block_srv_on_restart(invalid pid); epoch bump; stats.
// Expect: INITRD ok, FAT32 < 0; restore pid + epoch -> FAT32 ok.
// Depends: block_srv restart hooks, VFSD degraded bind
JARVIS_TEST(vfsd_live_peer_restart_failclosed,
            "PRE: bound | POST: restored") {
    kernel::gs::mark_vfs_touched(true);
#if CONFIG_VFS_SRV && CONFIG_BLOCK_SRV
    JARVIS_ASSERT(vfs_client::bind());
    if (!vfs_client::backend_available(vfs_srv::VfsBackend::FAT32)) {
        JARVIS_TEST_PASS();
        return;
    }
    const uint64_t pid = block_srv::get_block_srv_pid();
    block_srv::block_srv_on_restart(0xFFFFF0ULL);
    vfs_client::bump_epoch();
    uint64_t size = 0;
    uint64_t mode = 0;
    JARVIS_ASSERT_EQ(0LL, vfs_srv::vfs_srv_stat(
                              vfs_srv::VfsBackend::INITRD, "/hey.c.elf",
                              size, mode));
    JARVIS_ASSERT(vfs_srv::vfs_srv_stat(vfs_srv::VfsBackend::FAT32,
                                        "/HELLO.TXT", size, mode) < 0);
    block_srv::block_srv_on_restart(pid);
    uint64_t restored = 0;
    JARVIS_ASSERT(fat32_stat_ok(restored));
#endif
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: vfsd_live_bind_failure_clears_bound_cache — failed bind
//           clears bound cache; restore identity + bind succeeds fresh.
// Input: VFSD pid set 0 -> bind false; operations fail; restore identity.
// Expect: failure observable; restored bind/stat succeed without epoch bump.
// Depends: vfs_srv_bind failure clears bound/control cells
JARVIS_TEST(vfsd_live_bind_failure_clears_bound_cache,
            "PRE: bound | POST: restored") {
    kernel::gs::mark_vfs_touched(true);
#if CONFIG_VFS_SRV
    JARVIS_ASSERT(vfs_client::bind());
    const vfs_srv::VfsSrvIdentity id = vfs_client::capture_identity();
    JARVIS_ASSERT(id.pid != 0);
    vfs_client::set_pid(0);
    JARVIS_ASSERT(!vfs_client::bind());
    uint64_t size = 0;
    uint64_t mode = 0;
    JARVIS_ASSERT(vfs_srv::vfs_srv_stat(vfs_srv::VfsBackend::INITRD,
                                        "/hey.c.elf", size, mode) < 0);
    vfs_client::restore_identity(id);
    JARVIS_ASSERT(vfs_client::bind());
    JARVIS_ASSERT_EQ(0LL, vfs_srv::vfs_srv_stat(
                              vfs_srv::VfsBackend::INITRD, "/hey.c.elf",
                              size, mode));
    JARVIS_ASSERT(size > 0);
#endif
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: vfsd_live_block_bind_failure_header_zero — a failed block
//           bind publishes zero/NONE block fields (no stale backend).
// Input: block_srv_on_restart(0), epoch bump/bind, read control header.
// Expect: header block pid/gen/backend/sectors zero; restore recovers.
// Depends: build_control_header, block bind failure clear_bound
JARVIS_TEST(vfsd_live_block_bind_failure_header_zero,
            "PRE: bound | POST: restored") {
    kernel::gs::mark_vfs_touched(true);
#if CONFIG_VFS_SRV && CONFIG_BLOCK_SRV
    JARVIS_ASSERT(vfs_client::bind());
    const uint64_t pid = block_srv::get_block_srv_pid();
    block_srv::block_srv_on_restart(0);
    vfs_client::bump_epoch();
    JARVIS_ASSERT(vfs_client::bind());
    vfs_srv::VfsControlHeader hdr{};
    JARVIS_ASSERT(read_control_header(hdr));
    JARVIS_ASSERT_EQ(0ULL, hdr.block_srv_pid);
    JARVIS_ASSERT_EQ(0ULL, hdr.block_backend);
    JARVIS_ASSERT_EQ(0ULL, hdr.block_sectors);
    block_srv::block_srv_on_restart(pid);
    uint64_t size = 0;
    JARVIS_ASSERT(fat32_stat_ok(size));
#endif
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: vfsd_live_initrd_trailer_missing_rejected — cpio stream
//           without TRAILER!!! fails closed; restore recovers.
// Input: patch trailer magic byte in mapped initrd chunk + epoch purge.
// Expect: stat < 0 while patched; 0 after restore.
// Depends: VFSD cpio parser trailer requirement
JARVIS_TEST(vfsd_live_initrd_trailer_missing_rejected,
            "PRE: bound | POST: restored") {
    kernel::gs::mark_vfs_touched(true);
#if CONFIG_VFS_SRV
    JARVIS_ASSERT(vfs_client::bind());
    uint64_t bytes0 = 0;
    uint64_t bytes1 = 0;
    uint8_t *c0 = initrd_chunk_ptr(0, bytes0);
    uint8_t *c1 = initrd_chunk_ptr(1, bytes1);
    JARVIS_ASSERT(c0 != nullptr);
    const uint64_t total = bytes0 + (c1 != nullptr ? bytes1 : 0);
    auto rd = [&](uint64_t pos, uint8_t *out, uint64_t len) -> bool {
        for (uint64_t i = 0; i < len; ++i) {
            const uint64_t at = pos + i;
            if (at < bytes0) {
                out[i] = c0[at];
            } else if (c1 != nullptr && at - bytes0 < bytes1) {
                out[i] = c1[at - bytes0];
            } else {
                return false;
            }
        }
        return true;
    };
    auto hex8 = [&](uint64_t pos, uint32_t &out) -> bool {
        uint8_t b[8];
        if (!rd(pos, b, 8)) {
            return false;
        }
        uint32_t v = 0;
        for (unsigned i = 0; i < 8; ++i) {
            uint8_t c = b[i];
            uint32_t d = 0;
            if (c >= '0' && c <= '9') d = c - '0';
            else if (c >= 'a' && c <= 'f') d = c - 'a' + 10;
            else if (c >= 'A' && c <= 'F') d = c - 'A' + 10;
            else return false;
            v = (v << 4) | d;
        }
        out = v;
        return true;
    };
    uint64_t off = 0;
    uint64_t trailer_name = 0;
    bool found = false;
    while (off + 110 <= total) {
        uint8_t magic[6];
        JARVIS_ASSERT(rd(off, magic, 6));
        JARVIS_ASSERT(magic[0] == '0' && magic[1] == '7' && magic[2] == '0' &&
                      magic[3] == '7' && magic[4] == '0' && magic[5] == '1');
        uint32_t filesize = 0;
        uint32_t namesize = 0;
        JARVIS_ASSERT(hex8(off + 6 + 6 * 8, filesize));
        JARVIS_ASSERT(hex8(off + 6 + 11 * 8, namesize));
        JARVIS_ASSERT(namesize > 0 && namesize <= 63);
        uint8_t name[64] = {};
        JARVIS_ASSERT(rd(off + 110, name, namesize));
        if (namesize >= 10 && memcmp(name, "TRAILER!!!", 10) == 0) {
            trailer_name = off + 110;
            found = true;
            break;
        }
        off = (off + 110 + namesize + 3) & ~3ULL;
        off = (off + filesize + 3) & ~3ULL;
    }
    JARVIS_ASSERT(found);
    uint8_t saved = 0;
    JARVIS_ASSERT(rd(trailer_name, &saved, 1));
    uint8_t *hit = nullptr;
    if (trailer_name < bytes0) {
        hit = c0 + trailer_name;
    } else if (c1 != nullptr && trailer_name - bytes0 < bytes1) {
        hit = c1 + (trailer_name - bytes0);
    }
    JARVIS_ASSERT(hit != nullptr);
    hit[0] = 'X';
    vfs_client::bump_epoch();
    uint64_t size = 0;
    uint64_t mode = 0;
    const int64_t rc = vfs_srv::vfs_srv_stat(vfs_srv::VfsBackend::INITRD,
                                             "/hey.c.elf", size, mode);
    hit[0] = saved;
    vfs_client::bump_epoch();
    JARVIS_ASSERT(rc < 0);
    JARVIS_ASSERT_EQ(0LL, vfs_srv::vfs_srv_stat(
                              vfs_srv::VfsBackend::INITRD, "/hey.c.elf",
                              size, mode));
#endif
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: vfsd_live_initrd_oversize_rejected — cpio filesize larger
//           than the stream fails closed.
// Input: patch first header filesize field to 0xFFFFFF00.
// Expect: stat < 0; restore recovers.
// Depends: VFSD cpio bounds check
JARVIS_TEST(vfsd_live_initrd_oversize_rejected,
            "PRE: bound | POST: restored") {
    kernel::gs::mark_vfs_touched(true);
#if CONFIG_VFS_SRV
    JARVIS_ASSERT(vfs_client::bind());
    uint64_t bytes = 0;
    uint8_t *c0 = initrd_chunk_ptr(0, bytes);
    JARVIS_ASSERT(c0 != nullptr && bytes > 128);
    JARVIS_ASSERT(c0[0] == '0' && c0[1] == '7' && c0[2] == '0' &&
                  c0[3] == '7' && c0[4] == '0' && c0[5] == '1');
    uint8_t saved[8];
    memcpy(saved, c0 + 54, sizeof(saved));
    static const char kBig[8] = {'F','F','F','F','F','F','0','0'};
    memcpy(c0 + 54, kBig, sizeof(kBig));
    vfs_client::bump_epoch();
    uint64_t size = 0;
    uint64_t mode = 0;
    const int64_t rc = vfs_srv::vfs_srv_stat(vfs_srv::VfsBackend::INITRD,
                                             "/hey.c.elf", size, mode);
    memcpy(c0 + 54, saved, sizeof(saved));
    vfs_client::bump_epoch();
    JARVIS_ASSERT(rc < 0);
    JARVIS_ASSERT_EQ(0LL, vfs_srv::vfs_srv_stat(
                              vfs_srv::VfsBackend::INITRD, "/hey.c.elf",
                              size, mode));
#endif
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: vfsd_live_initrd_bad_field_rejected — malformed hex field
//           (mode) fails closed.
// Input: patch mode field first byte to 'G'.
// Expect: stat < 0; restore recovers.
// Depends: VFSD cpio hex parser
JARVIS_TEST(vfsd_live_initrd_bad_field_rejected,
            "PRE: bound | POST: restored") {
    kernel::gs::mark_vfs_touched(true);
#if CONFIG_VFS_SRV
    JARVIS_ASSERT(vfs_client::bind());
    uint64_t bytes = 0;
    uint8_t *c0 = initrd_chunk_ptr(0, bytes);
    JARVIS_ASSERT(c0 != nullptr && bytes > 128);
    uint8_t saved = c0[14];
    c0[14] = 'G';
    vfs_client::bump_epoch();
    uint64_t size = 0;
    uint64_t mode = 0;
    const int64_t rc = vfs_srv::vfs_srv_stat(vfs_srv::VfsBackend::INITRD,
                                             "/hey.c.elf", size, mode);
    c0[14] = saved;
    vfs_client::bump_epoch();
    JARVIS_ASSERT(rc < 0);
    JARVIS_ASSERT_EQ(0LL, vfs_srv::vfs_srv_stat(
                              vfs_srv::VfsBackend::INITRD, "/hey.c.elf",
                              size, mode));
#endif
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: vfsd_live_initrd_missing_chunk_rejected — corrupting the
//           second mapped chunk's cpio header stream fails closed.
// Input: find first cpio magic in chunk 1, patch byte, epoch purge.
// Expect: stat < 0; restore recovers.
// Depends: VFSD chunked initrd mapping/parser
JARVIS_TEST(vfsd_live_initrd_missing_chunk_rejected,
            "PRE: bound | POST: restored") {
    kernel::gs::mark_vfs_touched(true);
#if CONFIG_VFS_SRV
    JARVIS_ASSERT(vfs_client::bind());
    uint64_t bytes = 0;
    uint8_t *c1 = initrd_chunk_ptr(1, bytes);
    JARVIS_ASSERT(c1 != nullptr);
    uint8_t *hit = nullptr;
    for (uint64_t i = 0; i + 6 <= bytes; ++i) {
        if (c1[i] == '0' && c1[i + 1] == '7' && c1[i + 2] == '0' &&
            c1[i + 3] == '7' && c1[i + 4] == '0' && c1[i + 5] == '1') {
            hit = c1 + i;
            break;
        }
    }
    JARVIS_ASSERT(hit != nullptr);
    uint8_t saved = hit[0];
    hit[0] = 'X';
    vfs_client::bump_epoch();
    uint64_t size = 0;
    uint64_t mode = 0;
    const int64_t rc = vfs_srv::vfs_srv_stat(vfs_srv::VfsBackend::INITRD,
                                             "/hey.c.elf", size, mode);
    hit[0] = saved;
    vfs_client::bump_epoch();
    JARVIS_ASSERT(rc < 0);
    JARVIS_ASSERT_EQ(0LL, vfs_srv::vfs_srv_stat(
                              vfs_srv::VfsBackend::INITRD, "/hey.c.elf",
                              size, mode));
#endif
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: vfsd_live_ramdisk_stale_pid_failclosed — a stale ramdiskd pid
//           fails closed (no kernel fallback) and recovers on restore.
// Input: ramdiskd pid temporarily invalid; RAMDISK stat/open.
// Expect: typed negative, handle 0; restore recovers LIVE header.
// Depends: VFSD ramdisk_live + peer RPC fail-closed
JARVIS_TEST(vfsd_live_ramdisk_stale_pid_failclosed,
            "PRE: bound | POST: restored") {
    kernel::gs::mark_vfs_touched(true);
#if CONFIG_VFS_SRV
    JARVIS_ASSERT(vfs_client::bind());
    const uint64_t pid = ramdiskd::get_ramdiskd_pid();
    ramdiskd::set_ramdiskd_pid(0xFFFFF0ULL);
    vfs_client::bump_epoch();
    uint64_t size = 0;
    uint64_t mode = 0;
    uint64_t handle = 0;
    const int64_t rc = vfs_srv::vfs_srv_open(
        vfs_srv::VfsBackend::RAMDISK, "/any", 0, handle);
    ramdiskd::set_ramdiskd_pid(pid);
    vfs_client::bump_epoch();
    JARVIS_ASSERT(rc < 0);
    JARVIS_ASSERT_EQ(0ULL, handle);
    (void)size;
    (void)mode;
#endif
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: vfsd_live_ramdisk_malformed_reply_rejected — a peer that
//           never answers the ramdisk wire fails closed with EIO.
// Input: dummy blocked task as ramdiskd pid; RAMDISK open.
// Expect: rc < 0 (timeout/malformed fail-closed); restore recovers.
// Depends: VFSD ramdisk peer validation
JARVIS_TEST(vfsd_live_ramdisk_malformed_reply_rejected,
            "PRE: bound | POST: restored") {
    kernel::gs::mark_vfs_touched(true);
#if CONFIG_VFS_SRV
    JARVIS_ASSERT(vfs_client::bind());
    const uint64_t pid = ramdiskd::get_ramdiskd_pid();
    auto dummy = create_test_task();
    JARVIS_ASSERT(dummy != nullptr);
    ramdiskd::set_ramdiskd_pid(dummy->id);
    vfs_client::bump_epoch();
    uint64_t handle = 0;
    const int64_t rc = vfs_srv::vfs_srv_open(
        vfs_srv::VfsBackend::RAMDISK, "/any", 0, handle);
    ramdiskd::set_ramdiskd_pid(pid);
    vfs_client::bump_epoch();
    JARVIS_ASSERT(rc < 0);
    JARVIS_ASSERT_EQ(0ULL, handle);
#endif
    JARVIS_TEST_PASS();
}

#if CONFIG_VFS_SRV
namespace {
uint64_t g_conc_ok = 0;
uint64_t g_conc_bad = 0;
uint8_t g_conc_data[256] = {};
uint64_t g_conc_ready = 0;
uint64_t g_conc_go = 0;
} // namespace
#endif

// Runmode: kernel
// Testidea: vfsd_live_chan_concurrent_header_publication — concurrent
//           REMOTE channel read/wake and claimed VFS RPC publication
//           succeed without malformed/revoked replies.
// Input: two worker tasks open/read a TMPFS file via channel client while
//        the test task drives VFS RPC stats.
// Expect: all ops succeed; header relay has no EIO.
// Depends: send_service_wake claim-serialized header publish
JARVIS_TEST(vfsd_live_chan_concurrent_header_publication,
            "PRE: bound | POST: unlinked") {
    kernel::gs::mark_vfs_touched(true);
#if CONFIG_VFS_SRV
    JARVIS_ASSERT(vfs_client::bind());
    const char *path = "vfs-srv-conc-t20";
    JARVIS_ASSERT_EQ(0LL, vfs_srv::vfs_srv_create(
                              vfs_srv::VfsBackend::TMPFS, path, 0644));
    uint64_t handle = 0;
    JARVIS_ASSERT_EQ(0LL, vfs_srv::vfs_srv_open(
                              vfs_srv::VfsBackend::TMPFS, path, 0,
                              handle));
    for (uint64_t i = 0; i < sizeof(g_conc_data); ++i) {
        g_conc_data[i] = static_cast<uint8_t>(i);
    }
    JARVIS_ASSERT_EQ(static_cast<int64_t>(sizeof(g_conc_data)),
                     vfs_srv::vfs_srv_write(handle, 0, g_conc_data,
                                            sizeof(g_conc_data)));
    JARVIS_ASSERT_EQ(0LL, vfs_srv::vfs_srv_close(handle));
    g_conc_ok = 0;
    g_conc_bad = 0;
    g_conc_ready = 0;
    g_conc_go = 0;
    auto worker = []() {
        auto *cur = Scheduler::current_task();
        if (cur == nullptr) {
            __atomic_add_fetch(&g_conc_bad, 1, __ATOMIC_RELAXED);
            return;
        }
        int64_t fd = -11;
        for (int tries = 0; tries < 4000 && fd < 0; ++tries) {
            fd = vfs_channel_client::open(*cur, "/tmp/vfs-srv-conc-t20",
                                          vfs::O_RDONLY);
            if (fd == -11) {
                Scheduler::reschedule();
            }
        }
        if (fd < 0) {
            __atomic_add_fetch(&g_conc_bad, 1, __ATOMIC_RELAXED);
            __atomic_store_n(&g_conc_ready, 1, __ATOMIC_RELEASE);
            return;
        }
        auto *f = cur->fd_table.get(static_cast<int>(fd));
        if (f == nullptr || f->open_id == 0) {
            cur->fd_table.free(static_cast<int>(fd));
            __atomic_add_fetch(&g_conc_bad, 1, __ATOMIC_RELAXED);
            __atomic_store_n(&g_conc_ready, 1, __ATOMIC_RELEASE);
            return;
        }
        __atomic_store_n(&g_conc_ready, 1, __ATOMIC_RELEASE);
        while (__atomic_load_n(&g_conc_go, __ATOMIC_ACQUIRE) == 0) {
            arch::hlt();
        }
        for (int i = 0; i < 4; ++i) {
            uint64_t pos = 0;
            (void)vfs_channel_client::lseek(*f, 0, vfs::SEEK_SET, pos);
            uint8_t out[64] = {};
            int64_t got = -11;
            for (int tries = 0; tries < 4000 && got < 0; ++tries) {
                got = vfs_channel_client::read(*f, *cur, out,
                                               sizeof(out));
                if (got == -11) {
                    Scheduler::reschedule();
                }
            }
            if (got != 64 || memcmp(out, g_conc_data, 64) != 0) {
                __atomic_add_fetch(&g_conc_bad, 1, __ATOMIC_RELAXED);
            } else {
                __atomic_add_fetch(&g_conc_ok, 1, __ATOMIC_RELAXED);
            }
        }
        cur->fd_table.free(static_cast<int>(fd));
    };
    auto *t = TaskControlBlock::create(worker, 11, 10);
    JARVIS_ASSERT(t != nullptr);
    Scheduler::add_task(*t);
    Scheduler::reschedule();
    for (int spins = 0; spins < 4000 &&
                         __atomic_load_n(&g_conc_ready, __ATOMIC_ACQUIRE) == 0;
         ++spins) {
        arch::hlt();
    }
    JARVIS_ASSERT_EQ(1ULL,
                     __atomic_load_n(&g_conc_ready, __ATOMIC_ACQUIRE));
    __atomic_store_n(&g_conc_go, 1, __ATOMIC_RELEASE);
    uint64_t size = 0;
    uint64_t mode = 0;
    for (int i = 0; i < 8; ++i) {
        (void)vfs_srv::vfs_srv_stat(vfs_srv::VfsBackend::INITRD,
                                    "/hey.c.elf", size, mode);
    }
    kernel::test::wait_for_termination_safe(t);
    kernel::test::terminate_if_live(t);
    Scheduler::drain_zombie_list();
    const uint64_t ok = g_conc_ok;
    const uint64_t bad = g_conc_bad;
    (void)vfs_srv::vfs_srv_unlink(vfs_srv::VfsBackend::TMPFS, path);
    JARVIS_ASSERT_EQ(4ULL, ok);
    JARVIS_ASSERT_EQ(0ULL, bad);
    (void)size;
    (void)mode;
#endif
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: s5a_devfs_root_stable_directory — /dev metadata root is a
//           stable directory (VFSD DEVFS).
// Input: repeated stat DEVFS "/dev".
// Expect: S_IFDIR mode, size 0, stable across calls.
// Depends: VFSD DEVFS metadata API
JARVIS_TEST(s5a_devfs_root_stable_directory, "PRE: none | POST: none") {
    kernel::gs::mark_vfs_touched(true);
#if CONFIG_VFS_SRV
    JARVIS_ASSERT(vfs_client::bind());
    uint64_t size = 0;
    uint64_t mode = 0;
    JARVIS_ASSERT_EQ(0LL, vfs_srv::vfs_srv_stat(vfs_srv::VfsBackend::DEVFS,
                                                "/dev", size, mode));
    JARVIS_ASSERT_EQ(0ULL, size);
    JARVIS_ASSERT_EQ(0755ULL, mode);
    uint64_t size2 = 1;
    uint64_t mode2 = 0;
    JARVIS_ASSERT_EQ(0LL, vfs_srv::vfs_srv_stat(vfs_srv::VfsBackend::DEVFS,
                                                "/dev", size2, mode2));
    JARVIS_ASSERT_EQ(size, size2);
    JARVIS_ASSERT_EQ(mode, mode2);
#endif
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: s5a_devfs_byte_op_rejection — byte I/O on DEVFS metadata
//           handles is rejected fail-closed.
// Input: open /dev/null DEVFS; read; close.
// Expect: read -ENOSYS; close 0.
// Depends: VFSD DEVFS metadata-only contract
JARVIS_TEST(s5a_devfs_byte_op_rejection, "PRE: none | POST: none") {
    kernel::gs::mark_vfs_touched(true);
#if CONFIG_VFS_SRV
    JARVIS_ASSERT(vfs_client::bind());
    uint64_t handle = 0;
    JARVIS_ASSERT_EQ(0LL, vfs_srv::vfs_srv_open(
                              vfs_srv::VfsBackend::DEVFS, "/dev/null", 0,
                              handle));
    uint8_t b[8] = {};
    JARVIS_ASSERT_EQ(-38LL, vfs_srv::vfs_srv_read(handle, 0, b,
                                                  sizeof(b)));
    JARVIS_ASSERT_EQ(-30LL, vfs_srv::vfs_srv_write(handle, 0, b,
                                                   sizeof(b)));
    JARVIS_ASSERT_EQ(0LL, vfs_srv::vfs_srv_close(handle));
#endif
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: s5a_devfs_readdir_enumeration — /dev readdir enumerates the
//           four static device nodes then end-of-directory.
// Input: VFSD readdir DEVFS "/dev".
// Expect: names null/zero/tty/serial each once; end rc 1.
// Depends: VFSD DEVFS readdir table
JARVIS_TEST(s5a_devfs_readdir_enumeration, "PRE: none | POST: none") {
    kernel::gs::mark_vfs_touched(true);
#if CONFIG_VFS_SRV
    JARVIS_ASSERT(vfs_client::bind());
    uint64_t next = 0;
    char name[64] = {};
    bool saw_null = false, saw_zero = false, saw_tty = false,
         saw_serial = false;
    uint64_t entries = 0;
    for (;;) {
        int64_t rc = vfs_srv::vfs_srv_readdir(vfs_srv::VfsBackend::DEVFS,
                                              "/dev", next, name);
        if (rc == 1) {
            break;
        }
        JARVIS_ASSERT_EQ(0LL, rc);
        JARVIS_ASSERT(name[0] != '\0');
        if (strcmp(name, "null") == 0) saw_null = true;
        if (strcmp(name, "zero") == 0) saw_zero = true;
        if (strcmp(name, "tty") == 0) saw_tty = true;
        if (strcmp(name, "serial") == 0) saw_serial = true;
        ++entries;
        JARVIS_ASSERT(entries <= 4);
    }
    JARVIS_ASSERT_EQ(4ULL, entries);
    JARVIS_ASSERT(saw_null && saw_zero && saw_tty && saw_serial);
#endif
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: s5a_devfs_lookup_device_contracts — each device node has the
//           documented char-device mode and stable identity.
// Input: stat DEVFS /dev/{null,zero,tty,serial}.
// Expect: S_IFCHR modes 0666/0666/0600/0600.
// Depends: VFSD DEVFS metadata table
JARVIS_TEST(s5a_devfs_lookup_device_contracts, "PRE: none | POST: none") {
    kernel::gs::mark_vfs_touched(true);
#if CONFIG_VFS_SRV
    JARVIS_ASSERT(vfs_client::bind());
    struct Node {
        const char *path;
        uint64_t mode;
    };
    const Node nodes[] = {
        {"/dev/null", 0666}, {"/dev/zero", 0666},
        {"/dev/tty", 0600},  {"/dev/serial", 0600},
    };
    for (const Node &n : nodes) {
        uint64_t size = 1;
        uint64_t mode = 0;
        JARVIS_ASSERT_EQ(0LL, vfs_srv::vfs_srv_stat(
                                  vfs_srv::VfsBackend::DEVFS, n.path,
                                  size, mode));
        JARVIS_ASSERT_EQ(0ULL, size);
        JARVIS_ASSERT_EQ(n.mode, mode);
    }
#endif
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: s5a_devfs_null_sink_fd — DEV_NULL reads 0 and swallows writes.
// Input: special fd DEV_NULL read/write/fstat.
// Expect: read 0, write count, S_IFCHR.
// Depends: cap/fd_table.hpp special-fd semantics
JARVIS_TEST(s5a_devfs_null_sink_fd, "PRE: none | POST: none") {
    kernel::gs::mark_vfs_touched(true);
    cap::FdTable table;
    const int fd = table.alloc();
    JARVIS_ASSERT(fd >= 0);
    cap::fd_install_special(table.fds[fd], cap::FdKind::DEV_NULL, 0);
    uint8_t buf[8] = {1, 2, 3, 4, 5, 6, 7, 8};
    JARVIS_ASSERT_EQ(0LL, cap::fd_special_read(table.fds[fd], buf,
                                               sizeof(buf)));
    JARVIS_ASSERT_EQ(8LL, cap::fd_special_write(table.fds[fd], buf,
                                                sizeof(buf)));
    vfs::VfsStat st{};
    JARVIS_ASSERT(cap::fd_local_fstat(table, fd, st));
    JARVIS_ASSERT((st.st_mode & vfs::S_IFCHR) != 0);
    table.free_err(fd);
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: s5a_devfs_console_write_only_fd — DEV_CONSOLE accepts writes
//           (captured) and rejects reads.
// Input: special fd DEV_CONSOLE write under capture + read.
// Expect: write len, capture contains marker, read VFS_INVALID.
// Depends: console_client capture, special-fd semantics
JARVIS_TEST(s5a_devfs_console_write_only_fd, "PRE: none | POST: none") {
    kernel::gs::mark_vfs_touched(true);
    cap::FdTable table;
    const int fd = table.alloc();
    JARVIS_ASSERT(fd >= 0);
    cap::fd_install_special(table.fds[fd], cap::FdKind::DEV_CONSOLE, 0);
    char capbuf[64] = {};
    console_client::capture_begin(capbuf, sizeof(capbuf));
    const uint8_t msg[] = "console-fd";
    JARVIS_ASSERT_EQ(10LL, cap::fd_special_write(table.fds[fd], msg, 10));
    console_client::capture_end();
    JARVIS_ASSERT(strcmp(capbuf, "console-fd") == 0);
    uint8_t out[4] = {};
    JARVIS_ASSERT_EQ(vfs::VFS_INVALID,
                     cap::fd_special_read(table.fds[fd], out,
                                          sizeof(out)));
    table.free_err(fd);
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: s5a_devfs_tty_raw_cooked_nonblock — DEV_TTY flag roundtrip
//           (raw/cooked) and nonblock empty-read fails closed.
// Input: special fd DEV_TTY with fcntl flags O_RAWTTY/O_NONBLOCK.
// Expect: flag readback; nonblock read VFS_INVALID; write reaches capture.
// Depends: fd_local_fcntl, console_client capture
JARVIS_TEST(s5a_devfs_tty_raw_cooked_nonblock,
            "PRE: none | POST: none") {
    kernel::gs::mark_vfs_touched(true);
    cap::FdTable table;
    const int fd = table.alloc();
    JARVIS_ASSERT(fd >= 0);
    cap::fd_install_special(table.fds[fd], cap::FdKind::DEV_TTY,
                            vfs::O_RAWTTY | vfs::O_NONBLOCK);
    JARVIS_ASSERT_EQ(static_cast<int64_t>(vfs::O_RAWTTY | vfs::O_NONBLOCK),
                     cap::fd_local_fcntl(table, fd, 1, 0));
    uint8_t out[2] = {};
    JARVIS_ASSERT_EQ(vfs::VFS_INVALID,
                     cap::fd_special_read(table.fds[fd], out,
                                          sizeof(out)));
    JARVIS_ASSERT_EQ(0LL, cap::fd_local_fcntl(table, fd, 2, 0));
    JARVIS_ASSERT_EQ(0LL, cap::fd_local_fcntl(table, fd, 1, 0));
    char capbuf[32] = {};
    console_client::capture_begin(capbuf, sizeof(capbuf));
    const uint8_t msg[] = "tty";
    JARVIS_ASSERT_EQ(3LL, cap::fd_special_write(table.fds[fd], msg, 3));
    console_client::capture_end();
    JARVIS_ASSERT(strcmp(capbuf, "tty") == 0);
    table.free_err(fd);
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: s5a_devfs_kbd_read_only_fd — DEV_KBD rejects writes and
//           nonblock empty read fails closed.
// Input: special fd DEV_KBD write + O_NONBLOCK read.
// Expect: write VFS_INVALID; read VFS_INVALID.
// Depends: special-fd semantics
JARVIS_TEST(s5a_devfs_kbd_read_only_fd, "PRE: none | POST: none") {
    kernel::gs::mark_vfs_touched(true);
    cap::FdTable table;
    const int fd = table.alloc();
    JARVIS_ASSERT(fd >= 0);
    cap::fd_install_special(table.fds[fd], cap::FdKind::DEV_KBD,
                            vfs::O_NONBLOCK);
    uint8_t b[4] = {1, 2, 3, 4};
    JARVIS_ASSERT_EQ(vfs::VFS_INVALID,
                     cap::fd_special_write(table.fds[fd], b, sizeof(b)));
    JARVIS_ASSERT_EQ(vfs::VFS_INVALID,
                     cap::fd_special_read(table.fds[fd], b, sizeof(b)));
    table.free_err(fd);
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: s5a_devfs_random_and_init_flush — DEV_RANDOM fills the buffer
//           and x86 keyboard init drains stale input.
// Input: special fd DEV_RANDOM read + arch::Keyboard::init/getchar.
// Expect: full fill; keyboard ring empty after init.
// Depends: random_fill, arch::Keyboard
JARVIS_TEST(s5a_devfs_random_and_init_flush, "PRE: none | POST: none") {
    kernel::gs::mark_vfs_touched(true);
    cap::FdTable table;
    const int fd = table.alloc();
    JARVIS_ASSERT(fd >= 0);
    cap::fd_install_special(table.fds[fd], cap::FdKind::DEV_RANDOM, 0);
    uint8_t rnd[32] = {};
    JARVIS_ASSERT_EQ(32LL, cap::fd_special_read(table.fds[fd], rnd,
                                                sizeof(rnd)));
    table.free_err(fd);
#if defined(CONFIG_ARCH_X86_64)
    arch::Keyboard::init();
    char c = 0;
    JARVIS_ASSERT(!arch::Keyboard::getchar(c));
#endif
    JARVIS_TEST_PASS();
}

void register_vfsd_live_tests() {
    Logger::info("Registering VFSD live tests");
    JARVIS_REGISTER_TEST(vfsd_live_bind_initrd_resolve);
    JARVIS_REGISTER_TEST(vfsd_live_initrd_read_digest);
    JARVIS_REGISTER_TEST(vfsd_live_procfs_meminfo_format);
    JARVIS_REGISTER_TEST(vfsd_live_bind_mask);
    JARVIS_REGISTER_TEST(vfsd_live_initrd_open_stat);
    JARVIS_REGISTER_TEST(vfsd_live_initrd_digest);
    JARVIS_REGISTER_TEST(vfsd_live_fat32_digest);
    JARVIS_REGISTER_TEST(vfsd_live_fat32m_digest);
    JARVIS_REGISTER_TEST(vfsd_live_procfs_digest);
    JARVIS_REGISTER_TEST(vfsd_live_tmpfs_roundtrip);
    JARVIS_REGISTER_TEST(vfsd_live_pipe_fifo);
    JARVIS_REGISTER_TEST(vfsd_live_devfs_metadata);
    JARVIS_REGISTER_TEST(vfsd_live_stat_matrix);
    JARVIS_REGISTER_TEST(vfsd_live_eof_clamp_guards);
    JARVIS_REGISTER_TEST(vfsd_live_fault_drill_status);
    JARVIS_REGISTER_TEST(vfsd_live_epoch_rebind);
    JARVIS_REGISTER_TEST(vfsd_live_toctou_identity_match_and_drift);
    JARVIS_REGISTER_TEST(vfsd_live_fat32_readonly_or_degraded);
    JARVIS_REGISTER_TEST(vfsd_live_ramdisk_failclosed);
    JARVIS_REGISTER_TEST(vfsd_live_fat32_mbr_bpb_valid);
    JARVIS_REGISTER_TEST(vfsd_live_fat32_bpb_malformed_rejected);
    JARVIS_REGISTER_TEST(vfsd_live_fat32_chain_loop_rejected);
    JARVIS_REGISTER_TEST(vfsd_live_fat32_chain_eof_missing_rejected);
    JARVIS_REGISTER_TEST(vfsd_live_fat32_lba_out_of_range_rejected);
    JARVIS_REGISTER_TEST(vfsd_live_fat32_write_rejected_erofs);
    JARVIS_REGISTER_TEST(vfsd_live_fat32_subdir_rejected);
    JARVIS_REGISTER_TEST(vfsd_live_block_window_boundary);
    JARVIS_REGISTER_TEST(vfsd_live_block_backing_absent_bind);
    JARVIS_REGISTER_TEST(vfsd_live_degraded_block_no_device_bind);
    JARVIS_REGISTER_TEST(vfsd_live_peer_absent_failfast);
    JARVIS_REGISTER_TEST(vfsd_live_peer_timeout_bounded);
    JARVIS_REGISTER_TEST(vfsd_live_peer_timeout_no_reply);
    JARVIS_REGISTER_TEST(vfsd_live_peer_reply_type_high_bit);
    JARVIS_REGISTER_TEST(vfsd_live_peer_unexpected_type_inbox);
    JARVIS_REGISTER_TEST(vfsd_live_block_srv_restart_rebind);
    JARVIS_REGISTER_TEST(vfsd_live_peer_restart_failclosed);
    JARVIS_REGISTER_TEST(vfsd_live_bind_failure_clears_bound_cache);
    JARVIS_REGISTER_TEST(vfsd_live_block_bind_failure_header_zero);
    JARVIS_REGISTER_TEST(vfsd_live_initrd_trailer_missing_rejected);
    JARVIS_REGISTER_TEST(vfsd_live_initrd_oversize_rejected);
    JARVIS_REGISTER_TEST(vfsd_live_initrd_bad_field_rejected);
    JARVIS_REGISTER_TEST(vfsd_live_initrd_missing_chunk_rejected);
    JARVIS_REGISTER_TEST(vfsd_live_ramdisk_stale_pid_failclosed);
    JARVIS_REGISTER_TEST(vfsd_live_ramdisk_malformed_reply_rejected);
    JARVIS_REGISTER_TEST(vfsd_live_chan_concurrent_header_publication);
    JARVIS_REGISTER_TEST(s5a_pipe_channel_fd);
}

void register_s5a_devfs_tests() {
    Logger::info("Registering S5-A devfs special-fd tests");
    JARVIS_REGISTER_TEST(s5a_devfs_special_fd_semantics);
    JARVIS_REGISTER_TEST(s5a_devfs_root_stable_directory);
    JARVIS_REGISTER_TEST(s5a_devfs_byte_op_rejection);
    JARVIS_REGISTER_TEST(s5a_devfs_readdir_enumeration);
    JARVIS_REGISTER_TEST(s5a_devfs_lookup_device_contracts);
    JARVIS_REGISTER_TEST(s5a_devfs_null_sink_fd);
    JARVIS_REGISTER_TEST(s5a_devfs_console_write_only_fd);
    JARVIS_REGISTER_TEST(s5a_devfs_tty_raw_cooked_nonblock);
    JARVIS_REGISTER_TEST(s5a_devfs_kbd_read_only_fd);
    JARVIS_REGISTER_TEST(s5a_devfs_random_and_init_flush);
}

void register_s5a_procfs_render_tests() {
    Logger::info("Registering S5-A procfs render tests");
    JARVIS_REGISTER_TEST(s5a_procfs_render_contracts);
    JARVIS_REGISTER_TEST(s5a_procfs_root_is_directory);
    JARVIS_REGISTER_TEST(s5a_procfs_readdir_static_entries);
    JARVIS_REGISTER_TEST(s5a_procfs_readdir_lists_task_pids);
    JARVIS_REGISTER_TEST(s5a_procfs_meminfo_content_format);
    JARVIS_REGISTER_TEST(s5a_procfs_pci_node_readable);
    JARVIS_REGISTER_TEST(s5a_procfs_self_stat_line);
    JARVIS_REGISTER_TEST(s5a_procfs_pid_dir_stat_and_close);
    JARVIS_REGISTER_TEST(s5a_procfs_unknown_nodes_rejected);
    JARVIS_REGISTER_TEST(s5a_procfs_dir_read_invalid);
}

void register_s5a_console_tests() {
    Logger::info("Registering S5-A console tests");
    JARVIS_REGISTER_TEST(s5a_console_async_queue);
}
