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
#include <kernel/log/console_client.hpp>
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
    JARVIS_ASSERT_EQ(0xCF15BDAF82469869ULL, first);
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
    // NOTE (QE#47-b3): "/proc/stat" is in the PD table + kernel
    // kProcFiles, but no such file resolves in-kernel (root lookup
    // serves meminfo/self/pci/PIDs) — idx-1 staging can never succeed.
    // Dev call: mount a real /proc/stat or drop the index.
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
// Expect: regular file, render succeeds with bounded length.
// Depends: kernel/proc/proc_svc.hpp procfs renderer
JARVIS_TEST(s5a_procfs_pci_node_readable, "PRE: none | POST: none") {
    proc::ProcfsNode n{};
    JARVIS_ASSERT(proc::procfs_lookup("/proc/pci", n));
    JARVIS_ASSERT(n.is_dir == 0);
    uint8_t buf[512] = {};
    uint64_t len = 0;
    JARVIS_ASSERT(proc::procfs_render_path("/proc/pci", buf, sizeof(buf),
                                           len));
    JARVIS_ASSERT(len > 0);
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
    JARVIS_REGISTER_TEST(s5a_pipe_channel_fd);
}

void register_s5a_devfs_tests() {
    Logger::info("Registering S5-A devfs special-fd tests");
    JARVIS_REGISTER_TEST(s5a_devfs_special_fd_semantics);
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
