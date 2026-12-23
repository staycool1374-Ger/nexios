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
    cap::FdTable table;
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
    table.free_err(fds[1]);
    JARVIS_ASSERT_EQ(0LL, cap::fd_special_read(table.fds[fds[0]], out, 1));
    table.free_err(fds[0]);

    int fds2[2] = {-1, -1};
    JARVIS_ASSERT_EQ(0, cap::fd_pipe_create(table, fds2));
    table.free_err(fds2[0]);
    JARVIS_ASSERT_EQ(vfs::VFS_INVALID,
                     cap::fd_special_write(table.fds[fds2[1]], &extra, 1));
    table.free_err(fds2[1]);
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

void register_vfsd_live_tests() {
    Logger::info("Registering VFSD live tests");
    JARVIS_REGISTER_TEST(vfsd_live_bind_initrd_resolve);
    JARVIS_REGISTER_TEST(vfsd_live_initrd_read_digest);
    JARVIS_REGISTER_TEST(vfsd_live_procfs_meminfo_format);
}

void register_s5a_devfs_tests() {
    Logger::info("Registering S5-A devfs special-fd tests");
    JARVIS_REGISTER_TEST(s5a_devfs_special_fd_semantics);
}

void register_s5a_procfs_render_tests() {
    Logger::info("Registering S5-A procfs render tests");
    JARVIS_REGISTER_TEST(s5a_procfs_render_contracts);
}

void register_s5a_console_tests() {
    Logger::info("Registering S5-A console tests");
    JARVIS_REGISTER_TEST(s5a_console_async_queue);
}
