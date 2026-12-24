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

/// @file test_vfs_srv.cpp
/// @brief Vfs-srv PD live tests (issue #47, strangler step-b3).
/// ON-build only (CONFIG_VFS_SRV=1): BIND/CAP_GET against the real
/// userspace vfs-srv PD, per-backend open/read/stat/readdir through the
/// shared window, digest parity lines, fault drills, EOF/rebind guards.
/// OFF build registers vacuous passes so the default aggregates stay
/// green.

#include <test.hpp>
#include <logger.hpp>

using namespace kernel;

#if CONFIG_VFS_SRV
#include <kernel/ipc/vfs_client.hpp>
#include <kernel/ipc/vfs_types.hpp>
#include <kernel/ipc/vfs_channel_client.hpp>
#include <kernel/task/scheduler.hpp>
#include <kernel/task/task.hpp>
#include <kernel/arch/irq_guard.hpp>
#include <kernel/arch/io.hpp>
#include <kernel/arch/timer.hpp>
#include <kernel/memory/address.hpp>
#include <kernel/memory/pmm.hpp>
#include <kernel/memory/vmm.hpp>
#include <kernel/test/test_isolate.hpp>
#include <kernel/test/test_sched_helpers.hpp>
#include <string.hpp>

namespace {

// FNV-1a 64 (host parity oracle mirrors this exact fold).
uint64_t vfs_fnv1a(const uint8_t *data, uint64_t len, uint64_t hash) {
    for (uint64_t i = 0; i < len; ++i) {
        hash ^= static_cast<uint64_t>(data[i]);
        hash *= 1099511628211ULL;
    }
    return hash;
}

constexpr uint64_t kFnvOffset = 14695981039346656037ULL;
constexpr uint64_t kWindowChunk = 0x3000;

} // namespace
#endif

// Runmode: kernel
// Testidea: PD binds with all seven backends live.
// Input: vfs_srv_bind() against the live vfs-srv PD.
// Expect: bind true; every backend bit set in the bound mask.
// Depends: vfs_srv_bind, SDF VFS_SRV row, PD CAP_GET/BIND handlers
JARVIS_TEST(vfs_srv_bind_mask, "PRE: vfs-srv PD live | POST: bound") {
#if CONFIG_VFS_SRV
    JARVIS_ASSERT(kernel::vfs_client::bind());
    JARVIS_ASSERT(kernel::vfs_client::backend_available(
        kernel::vfs_srv::VfsBackend::INITRD));
    JARVIS_ASSERT(kernel::vfs_client::backend_available(
        kernel::vfs_srv::VfsBackend::FAT32));
    JARVIS_ASSERT(kernel::vfs_client::backend_available(
        kernel::vfs_srv::VfsBackend::TMPFS));
    JARVIS_ASSERT(kernel::vfs_client::backend_available(
        kernel::vfs_srv::VfsBackend::DEVFS));
    JARVIS_ASSERT(kernel::vfs_client::backend_available(
        kernel::vfs_srv::VfsBackend::PIPE));
    JARVIS_ASSERT(kernel::vfs_client::backend_available(
        kernel::vfs_srv::VfsBackend::RAMDISK));
    JARVIS_ASSERT(kernel::vfs_client::backend_available(
        kernel::vfs_srv::VfsBackend::PROCFS));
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
JARVIS_TEST(vfs_srv_initrd_open_stat, "PRE: bound | POST: closed") {
#if CONFIG_VFS_SRV
    JARVIS_ASSERT(kernel::vfs_client::bind());
    uint64_t size = 0;
    uint64_t mode = 0;
    JARVIS_ASSERT_EQ(0, kernel::vfs_srv::vfs_srv_stat(kernel::vfs_srv::VfsBackend::INITRD,
                                              "/hey.c.elf", size, mode));
    JARVIS_ASSERT(size > 0);
    uint64_t handle = 0;
    JARVIS_ASSERT_EQ(0, kernel::vfs_srv::vfs_srv_open(kernel::vfs_srv::VfsBackend::INITRD,
                                              "/hey.c.elf", 0, handle));
    JARVIS_ASSERT(handle != 0);
    JARVIS_ASSERT_EQ(0ULL, (handle >> 56));
    JARVIS_ASSERT_EQ(0, kernel::vfs_srv::vfs_srv_close(handle));
    // Missing entry is a typed error, not a silent ok.
    JARVIS_ASSERT_EQ(-2, kernel::vfs_srv::vfs_srv_open(kernel::vfs_srv::VfsBackend::INITRD,
                                               "/no-such-file", 0,
                                               handle));
    JARVIS_ASSERT_EQ(-2, kernel::vfs_srv::vfs_srv_stat(kernel::vfs_srv::VfsBackend::INITRD,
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
JARVIS_TEST(vfs_srv_initrd_digest, "PRE: bound | POST: closed") {
#if CONFIG_VFS_SRV
    JARVIS_ASSERT(kernel::vfs_client::bind());
    uint64_t size = 0;
    uint64_t mode = 0;
    JARVIS_ASSERT_EQ(0, kernel::vfs_srv::vfs_srv_stat(kernel::vfs_srv::VfsBackend::INITRD,
                                              "/hey.c.elf", size, mode));
    uint64_t handle = 0;
    JARVIS_ASSERT_EQ(0, kernel::vfs_srv::vfs_srv_open(kernel::vfs_srv::VfsBackend::INITRD,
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
            kernel::vfs_srv::vfs_srv_read(handle, off, chunk, want);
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
            kernel::vfs_srv::vfs_srv_read(handle, off, chunk, want);
        JARVIS_ASSERT_EQ(static_cast<int64_t>(want), got);
        second = vfs_fnv1a(chunk, want, second);
        off += want;
    }
    JARVIS_ASSERT_EQ(first, second);
    JARVIS_ASSERT(first != kFnvOffset);
    Logger::info("S VFS initrd digest=%lx size=%lu", first, size);
    JARVIS_ASSERT_EQ(0, kernel::vfs_srv::vfs_srv_close(handle));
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
JARVIS_TEST(vfs_srv_fat32_digest, "PRE: bound | POST: closed") {
#if CONFIG_VFS_SRV
    JARVIS_ASSERT(kernel::vfs_client::bind());
    uint64_t size = 0;
    uint64_t mode = 0;
    JARVIS_ASSERT_EQ(0, kernel::vfs_srv::vfs_srv_stat(kernel::vfs_srv::VfsBackend::FAT32,
                                              "/HELLO.TXT", size, mode));
    JARVIS_ASSERT(size > 0);
    uint64_t handle = 0;
    JARVIS_ASSERT_EQ(0, kernel::vfs_srv::vfs_srv_open(kernel::vfs_srv::VfsBackend::FAT32,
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
            kernel::vfs_srv::vfs_srv_read(handle, off, chunk, want);
        JARVIS_ASSERT_EQ(static_cast<int64_t>(want), got);
        first = vfs_fnv1a(chunk, want, first);
        off += want;
    }
    Logger::info("S VFS fat32 digest=%lx size=%lu", first, size);
    JARVIS_ASSERT_EQ(0, kernel::vfs_srv::vfs_srv_close(handle));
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
JARVIS_TEST(vfs_srv_fat32m_digest, "PRE: bound | POST: closed") {
#if CONFIG_VFS_SRV
    JARVIS_ASSERT(kernel::vfs_client::bind());
    uint64_t size = 0;
    uint64_t mode = 0;
    JARVIS_ASSERT_EQ(0, kernel::vfs_srv::vfs_srv_stat(kernel::vfs_srv::VfsBackend::FAT32,
                                              "/MULTI.TXT", size, mode));
    JARVIS_ASSERT(size > 0);
    uint64_t handle = 0;
    JARVIS_ASSERT_EQ(0, kernel::vfs_srv::vfs_srv_open(kernel::vfs_srv::VfsBackend::FAT32,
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
            kernel::vfs_srv::vfs_srv_read(handle, off, chunk, want);
        JARVIS_ASSERT_EQ(static_cast<int64_t>(want), got);
        digest = vfs_fnv1a(chunk, want, digest);
        off += want;
    }
    Logger::info("S VFS fat32m digest=%lx size=%lu", digest, size);
    JARVIS_ASSERT_EQ(0, kernel::vfs_srv::vfs_srv_close(handle));
    JARVIS_TEST_PASS();
#else
    JARVIS_TEST_PASS();
#endif
}

// Runmode: kernel
// Testidea: Ramdisk probe file planted kernel-side reads back via PD.
// Input: 600 B pattern written through kernel VFS, read via vfs-srv.
// Expect: byte-exact round-trip; S VFS ramdisk digest line printed.
// Depends: kernel::vfs::create/write, PD resolve_ramdisk, stage_ramdisk_span
JARVIS_TEST(vfs_srv_ramdisk_probe_digest, "PRE: ramdiskd | POST: unlinked") {
#if CONFIG_VFS_SRV
    kernel::test::mark_vfs_touched();
    JARVIS_ASSERT(kernel::vfs_client::bind());
    const char *kpath = "/mnt/ramdisk/vfs-srv-probe";
    (void)kpath;
    /* PENDING: #739 kernel-side ramdisk probe plant retired in S5-A;
       Refs: #476, #739 */
    uint8_t pattern[600];
    for (uint64_t i = 0; i < sizeof(pattern); ++i) {
        pattern[i] = static_cast<uint8_t>((i * 7 + 3) & 0xFF);
    }
    (void)pattern;
    uint64_t size = 0;
    uint64_t mode = 0;
    JARVIS_ASSERT_EQ(0, kernel::vfs_srv::vfs_srv_stat(kernel::vfs_srv::VfsBackend::RAMDISK,
                                              "vfs-srv-probe", size,
                                              mode));
    JARVIS_ASSERT_EQ(sizeof(pattern), size);
    uint64_t handle = 0;
    JARVIS_ASSERT_EQ(0, kernel::vfs_srv::vfs_srv_open(kernel::vfs_srv::VfsBackend::RAMDISK,
                                              "vfs-srv-probe", 0,
                                              handle));
    JARVIS_ASSERT_EQ(5ULL, (handle >> 56));
    uint8_t back[600] = {};
    JARVIS_ASSERT_EQ(static_cast<int64_t>(sizeof(back)),
                     kernel::vfs_srv::vfs_srv_read(handle, 0, back,
                                           sizeof(back)));
    JARVIS_ASSERT(memcmp(pattern, back, sizeof(pattern)) == 0);
    uint64_t digest = vfs_fnv1a(back, sizeof(back), kFnvOffset);
    Logger::info("S VFS ramdisk digest=%lx size=%lu", digest, size);
    JARVIS_ASSERT_EQ(0, kernel::vfs_srv::vfs_srv_close(handle));
    JARVIS_ASSERT_EQ(0, kernel::vfs::unlink(kpath));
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
JARVIS_TEST(vfs_srv_procfs_digest, "PRE: bound | POST: closed") {
#if CONFIG_VFS_SRV
    JARVIS_ASSERT(kernel::vfs_client::bind());
    uint64_t handle = 0;
    JARVIS_ASSERT_EQ(0, kernel::vfs_srv::vfs_srv_open(kernel::vfs_srv::VfsBackend::PROCFS,
                                              "/proc/meminfo", 0,
                                              handle));
    JARVIS_ASSERT_EQ(6ULL, (handle >> 56));
    uint8_t buf[512] = {};
    int64_t got = kernel::vfs_srv::vfs_srv_read(handle, 0, buf, sizeof(buf));
    JARVIS_ASSERT(got > 9);
    JARVIS_ASSERT(buf[0] == 'M' && buf[1] == 'e' && buf[2] == 'm');
    uint64_t digest =
        vfs_fnv1a(buf, static_cast<uint64_t>(got), kFnvOffset);
    Logger::info("S VFS procfs digest=%lx size=%ld", digest, got);
    JARVIS_ASSERT_EQ(0, kernel::vfs_srv::vfs_srv_close(handle));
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
JARVIS_TEST(vfs_srv_tmpfs_roundtrip, "PRE: bound | POST: unlinked") {
#if CONFIG_VFS_SRV
    JARVIS_ASSERT(kernel::vfs_client::bind());
    const char *path = "vfs-srv-tmpfs-t8";
    JARVIS_ASSERT_EQ(0, kernel::vfs_srv::vfs_srv_create(kernel::vfs_srv::VfsBackend::TMPFS,
                                                path, 0644));
    JARVIS_ASSERT_EQ(-17, kernel::vfs_srv::vfs_srv_create(
                              kernel::vfs_srv::VfsBackend::TMPFS, path, 0644));
    uint64_t handle = 0;
    JARVIS_ASSERT_EQ(0, kernel::vfs_srv::vfs_srv_open(kernel::vfs_srv::VfsBackend::TMPFS,
                                              path, 0, handle));
    JARVIS_ASSERT_EQ(2ULL, (handle >> 56));
    uint8_t pattern[256];
    for (uint64_t i = 0; i < sizeof(pattern); ++i) {
        pattern[i] = static_cast<uint8_t>((i * 5 + 1) & 0xFF);
    }
    JARVIS_ASSERT_EQ(static_cast<int64_t>(sizeof(pattern)),
                     kernel::vfs_srv::vfs_srv_write(handle, 0, pattern,
                                            sizeof(pattern)));
    uint64_t size = 0;
    uint64_t mode = 0;
    JARVIS_ASSERT_EQ(0, kernel::vfs_srv::vfs_srv_stat(kernel::vfs_srv::VfsBackend::TMPFS,
                                              path, size, mode));
    JARVIS_ASSERT_EQ(sizeof(pattern), size);
    uint8_t back[256] = {};
    JARVIS_ASSERT_EQ(static_cast<int64_t>(sizeof(back)),
                     kernel::vfs_srv::vfs_srv_read(handle, 0, back,
                                           sizeof(back)));
    JARVIS_ASSERT(memcmp(pattern, back, sizeof(pattern)) == 0);
    JARVIS_ASSERT_EQ(0, kernel::vfs_srv::vfs_srv_close(handle));
    JARVIS_ASSERT_EQ(0, kernel::vfs_srv::vfs_srv_unlink(kernel::vfs_srv::VfsBackend::TMPFS,
                                                path));
    JARVIS_ASSERT_EQ(-2, kernel::vfs_srv::vfs_srv_open(kernel::vfs_srv::VfsBackend::TMPFS,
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
JARVIS_TEST(vfs_srv_pipe_fifo, "PRE: bound | POST: unlinked") {
#if CONFIG_VFS_SRV
    JARVIS_ASSERT(kernel::vfs_client::bind());
    const char *path = "vfs-srv-pipe-t9";
    JARVIS_ASSERT_EQ(0, kernel::vfs_srv::vfs_srv_create(kernel::vfs_srv::VfsBackend::PIPE,
                                                path, 0600));
    uint64_t handle = 0;
    JARVIS_ASSERT_EQ(0, kernel::vfs_srv::vfs_srv_open(kernel::vfs_srv::VfsBackend::PIPE,
                                              path, 0, handle));
    JARVIS_ASSERT_EQ(4ULL, (handle >> 56));
    uint8_t pattern[100];
    for (uint64_t i = 0; i < sizeof(pattern); ++i) {
        pattern[i] = static_cast<uint8_t>(i & 0xFF);
    }
    JARVIS_ASSERT_EQ(static_cast<int64_t>(sizeof(pattern)),
                     kernel::vfs_srv::vfs_srv_write(handle, 0, pattern,
                                            sizeof(pattern)));
    uint8_t head[40] = {};
    JARVIS_ASSERT_EQ(static_cast<int64_t>(sizeof(head)),
                     kernel::vfs_srv::vfs_srv_read(handle, 0, head,
                                           sizeof(head)));
    JARVIS_ASSERT(memcmp(pattern, head, sizeof(head)) == 0);
    uint8_t tail[60] = {};
    JARVIS_ASSERT_EQ(static_cast<int64_t>(sizeof(tail)),
                     kernel::vfs_srv::vfs_srv_read(handle, 0, tail,
                                           sizeof(tail)));
    JARVIS_ASSERT(memcmp(pattern + 40, tail, sizeof(tail)) == 0);
    uint8_t probe[8] = {};
    JARVIS_ASSERT_EQ(0, kernel::vfs_srv::vfs_srv_read(handle, 0, probe,
                                              sizeof(probe)));
    JARVIS_ASSERT_EQ(0, kernel::vfs_srv::vfs_srv_close(handle));
    JARVIS_ASSERT_EQ(0, kernel::vfs_srv::vfs_srv_unlink(kernel::vfs_srv::VfsBackend::PIPE,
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
JARVIS_TEST(vfs_srv_devfs_metadata, "PRE: bound | POST: closed") {
#if CONFIG_VFS_SRV
    JARVIS_ASSERT(kernel::vfs_client::bind());
    uint64_t size = 0;
    uint64_t mode = 0;
    JARVIS_ASSERT_EQ(0, kernel::vfs_srv::vfs_srv_stat(kernel::vfs_srv::VfsBackend::DEVFS,
                                              "/dev/null", size, mode));
    JARVIS_ASSERT_EQ(0666ULL, mode);
    uint64_t handle = 0;
    JARVIS_ASSERT_EQ(0, kernel::vfs_srv::vfs_srv_open(kernel::vfs_srv::VfsBackend::DEVFS,
                                              "/dev/null", 0, handle));
    uint8_t buf[16] = {};
    JARVIS_ASSERT_EQ(-38, kernel::vfs_srv::vfs_srv_read(handle, 0, buf,
                                                sizeof(buf)));
    JARVIS_ASSERT_EQ(0, kernel::vfs_srv::vfs_srv_close(handle));
    uint64_t next = 0;
    char name[64] = {};
    uint64_t entries = 0;
    for (;;) {
        int64_t rc = kernel::vfs_srv::vfs_srv_readdir(kernel::vfs_srv::VfsBackend::DEVFS,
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
JARVIS_TEST(vfs_srv_stat_matrix, "PRE: bound | POST: unlinked") {
#if CONFIG_VFS_SRV
    JARVIS_ASSERT(kernel::vfs_client::bind());
    uint64_t size = 0;
    uint64_t mode = 0;
    JARVIS_ASSERT_EQ(0, kernel::vfs_srv::vfs_srv_stat(kernel::vfs_srv::VfsBackend::INITRD,
                                              "/hey.c.elf", size, mode));
    JARVIS_ASSERT(size > 0);
    JARVIS_ASSERT_EQ(0, kernel::vfs_srv::vfs_srv_stat(kernel::vfs_srv::VfsBackend::FAT32,
                                              "/HELLO.TXT", size, mode));
    JARVIS_ASSERT_EQ(14ULL, size);
    JARVIS_ASSERT_EQ(0644ULL, mode);
    JARVIS_ASSERT_EQ(0, kernel::vfs_srv::vfs_srv_create(kernel::vfs_srv::VfsBackend::TMPFS,
                                                "vfs-srv-t11", 0600));
    JARVIS_ASSERT_EQ(0, kernel::vfs_srv::vfs_srv_stat(kernel::vfs_srv::VfsBackend::TMPFS,
                                              "vfs-srv-t11", size, mode));
    JARVIS_ASSERT_EQ(0ULL, size);
    JARVIS_ASSERT_EQ(0600ULL, mode);
    JARVIS_ASSERT_EQ(0, kernel::vfs_srv::vfs_srv_stat(kernel::vfs_srv::VfsBackend::DEVFS,
                                              "/dev/tty", size, mode));
    JARVIS_ASSERT_EQ(0600ULL, mode);
    JARVIS_ASSERT_EQ(0, kernel::vfs_srv::vfs_srv_create(kernel::vfs_srv::VfsBackend::PIPE,
                                                "vfs-srv-p11", 0600));
    JARVIS_ASSERT_EQ(0, kernel::vfs_srv::vfs_srv_stat(kernel::vfs_srv::VfsBackend::PIPE,
                                              "vfs-srv-p11", size, mode));
    JARVIS_ASSERT_EQ(0ULL, size);
    JARVIS_ASSERT_EQ(0, kernel::vfs_srv::vfs_srv_stat(kernel::vfs_srv::VfsBackend::PROCFS,
                                              "/proc/meminfo", size,
                                              mode));
    JARVIS_ASSERT(size > 0);
    JARVIS_ASSERT_EQ(0444ULL, mode);
    // NOTE (QE#47-b3): "/proc/stat" is in the PD table + kernel
    // kProcFiles, but no such file resolves in-kernel (root lookup
    // serves meminfo/self/pci/PIDs) — idx-1 staging can never succeed.
    // Dev call: mount a real /proc/stat or drop the index.
    JARVIS_ASSERT_EQ(0, kernel::vfs_srv::vfs_srv_unlink(kernel::vfs_srv::VfsBackend::TMPFS,
                                                "vfs-srv-t11"));
    JARVIS_ASSERT_EQ(0, kernel::vfs_srv::vfs_srv_unlink(kernel::vfs_srv::VfsBackend::PIPE,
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
JARVIS_TEST(vfs_srv_eof_clamp_guards, "PRE: bound | POST: closed") {
#if CONFIG_VFS_SRV
    JARVIS_ASSERT(kernel::vfs_client::bind());
    uint64_t size = 0;
    uint64_t mode = 0;
    JARVIS_ASSERT_EQ(0, kernel::vfs_srv::vfs_srv_stat(kernel::vfs_srv::VfsBackend::INITRD,
                                              "/hey.c.elf", size, mode));
    uint64_t handle = 0;
    JARVIS_ASSERT_EQ(0, kernel::vfs_srv::vfs_srv_open(kernel::vfs_srv::VfsBackend::INITRD,
                                              "/hey.c.elf", 0, handle));
    uint8_t chunk[kWindowChunk];
    // Read at EOF: zero-length success, no staging, no RPC.
    JARVIS_ASSERT_EQ(0, kernel::vfs_srv::vfs_srv_read(handle, size, chunk, 64));
    // Overlong tail clamps to the 5 remaining bytes.
    JARVIS_ASSERT(size > 5);
    JARVIS_ASSERT_EQ(5, kernel::vfs_srv::vfs_srv_read(handle, size - 5, chunk,
                                              100));
    // Window-sized reads past the 12 KiB staging window fail closed.
    JARVIS_ASSERT_EQ(-38, kernel::vfs_srv::vfs_srv_read(handle, 0, chunk,
                                                kWindowChunk + 1));
    JARVIS_ASSERT_EQ(0, kernel::vfs_srv::vfs_srv_close(handle));
    // Double close of an owned-store handle is a typed error.
    uint64_t th = 0;
    JARVIS_ASSERT_EQ(0, kernel::vfs_srv::vfs_srv_create(kernel::vfs_srv::VfsBackend::TMPFS,
                                                "vfs-srv-t12", 0644));
    JARVIS_ASSERT_EQ(0, kernel::vfs_srv::vfs_srv_open(kernel::vfs_srv::VfsBackend::TMPFS,
                                              "vfs-srv-t12", 0, th));
    JARVIS_ASSERT_EQ(0, kernel::vfs_srv::vfs_srv_close(th));
    JARVIS_ASSERT_EQ(-2, kernel::vfs_srv::vfs_srv_close(th));
    JARVIS_ASSERT_EQ(0, kernel::vfs_srv::vfs_srv_unlink(kernel::vfs_srv::VfsBackend::TMPFS,
                                                "vfs-srv-t12"));
    // Over-long names never reach the window (64 B slot: len >= 64
    // rejects before touching shared memory).
    char long_name[65];
    for (uint64_t i = 0; i < sizeof(long_name) - 1; ++i) {
        long_name[i] = 'a';
    }
    long_name[sizeof(long_name) - 1] = '\0';
    JARVIS_ASSERT_EQ(-38, kernel::vfs_srv::vfs_srv_stat(kernel::vfs_srv::VfsBackend::TMPFS,
                                                long_name, size, mode));
    // Image-backed writes are read-only in b3.
    JARVIS_ASSERT_EQ(-38, kernel::vfs_srv::vfs_srv_write(handle, 0, chunk, 8));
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
JARVIS_TEST(vfs_srv_fault_drill_status, "PRE: bound | POST: unlinked") {
#if CONFIG_VFS_SRV
    JARVIS_ASSERT(kernel::vfs_client::bind());
    JARVIS_ASSERT_EQ(0, kernel::vfs_srv::vfs_srv_create(kernel::vfs_srv::VfsBackend::TMPFS,
                                                "vfs-srv-t13", 0644));
    JARVIS_ASSERT_EQ(0, kernel::vfs_srv::vfs_srv_fault_backend(
                            kernel::vfs_srv::VfsBackend::TMPFS));
    uint64_t handle = 0;
    JARVIS_ASSERT_EQ(-5, kernel::vfs_srv::vfs_srv_open(kernel::vfs_srv::VfsBackend::TMPFS,
                                               "vfs-srv-t13", 0,
                                               handle));
    JARVIS_ASSERT_EQ(0, kernel::vfs_srv::vfs_srv_open(kernel::vfs_srv::VfsBackend::TMPFS,
                                              "vfs-srv-t13", 0, handle));
    JARVIS_ASSERT_EQ(0, kernel::vfs_srv::vfs_srv_close(handle));
    kernel::vfs_srv::VfsBackendStatus st{};
    JARVIS_ASSERT(kernel::vfs_srv::vfs_srv_backend_status(
        kernel::vfs_srv::VfsBackend::TMPFS, st));
    JARVIS_ASSERT_EQ(kernel::vfs_srv::kVfsBackendStatusMagic, st.magic);
    JARVIS_ASSERT_EQ(
        static_cast<uint64_t>(kernel::vfs_srv::kVfsBackendStatusVersion),
        static_cast<uint64_t>(st.version));
    JARVIS_ASSERT(st.faults >= 1);
    JARVIS_ASSERT(st.ops > 0);
    JARVIS_ASSERT_EQ(0, kernel::vfs_srv::vfs_srv_unlink(kernel::vfs_srv::VfsBackend::TMPFS,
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
JARVIS_TEST(vfs_srv_epoch_rebind, "PRE: bound | POST: rebound") {
#if CONFIG_VFS_SRV
    JARVIS_ASSERT(kernel::vfs_client::bind());
    kernel::vfs_client::bump_epoch();
    // The next op replays CAP_GET + BIND; the PD re-maps the window
    // (null-window guard) and purges its open table (epoch purge).
    uint64_t size = 0;
    uint64_t mode = 0;
    JARVIS_ASSERT_EQ(0, kernel::vfs_srv::vfs_srv_stat(kernel::vfs_srv::VfsBackend::FAT32,
                                              "/HELLO.TXT", size, mode));
    JARVIS_ASSERT(size > 0);
    uint64_t handle = 0;
    JARVIS_ASSERT_EQ(0, kernel::vfs_srv::vfs_srv_open(kernel::vfs_srv::VfsBackend::FAT32,
                                              "/HELLO.TXT", 0, handle));
    uint8_t buf[64] = {};
    uint64_t want = size < sizeof(buf) ? size : sizeof(buf);
    JARVIS_ASSERT_EQ(static_cast<int64_t>(want),
                     kernel::vfs_srv::vfs_srv_read(handle, 0, buf, want));
    JARVIS_ASSERT_EQ(0, kernel::vfs_srv::vfs_srv_close(handle));
    kernel::vfs_srv::VfsBackendStatus st{};
    JARVIS_ASSERT(kernel::vfs_srv::vfs_srv_backend_status(
        kernel::vfs_srv::VfsBackend::INITRD, st));
    JARVIS_ASSERT_EQ(kernel::vfs_srv::kVfsBackendStatusMagic, st.magic);
    JARVIS_TEST_PASS();
#else
    JARVIS_TEST_PASS();
#endif
}

void register_vfs_srv_tests() {
    Logger::info("Registering VFS Server live tests");
    JARVIS_REGISTER_TEST(vfs_srv_bind_mask);
    JARVIS_REGISTER_TEST(vfs_srv_initrd_open_stat);
    JARVIS_REGISTER_TEST(vfs_srv_initrd_digest);
    JARVIS_REGISTER_TEST(vfs_srv_fat32_digest);
    JARVIS_REGISTER_TEST(vfs_srv_fat32m_digest);
    JARVIS_REGISTER_TEST(vfs_srv_ramdisk_probe_digest);
    JARVIS_REGISTER_TEST(vfs_srv_procfs_digest);
    JARVIS_REGISTER_TEST(vfs_srv_tmpfs_roundtrip);
    JARVIS_REGISTER_TEST(vfs_srv_pipe_fifo);
    JARVIS_REGISTER_TEST(vfs_srv_devfs_metadata);
    JARVIS_REGISTER_TEST(vfs_srv_stat_matrix);
    JARVIS_REGISTER_TEST(vfs_srv_eof_clamp_guards);
    JARVIS_REGISTER_TEST(vfs_srv_fault_drill_status);
    JARVIS_REGISTER_TEST(vfs_srv_epoch_rebind);
}

// ===========================================================================
// Issue #517 Option C per-open channels / route layer (ON gate classes).
// Everything below is CONFIG_VFS_SRV-only; OFF builds register vacuous
// passes so the default aggregate counts stay stable.
// ===========================================================================

#if CONFIG_VFS_SRV
namespace {

using kernel::cap::FileDescription;

TaskControlBlock *self_task() { return Scheduler::current_task(); }

void fill_pattern(uint8_t *buf, uint64_t len, uint64_t seed) {
    for (uint64_t idx = 0; idx < len; ++idx) {
        buf[idx] = static_cast<uint8_t>((seed + idx * 37U) & 0xFFU);
    }
}

bool bytes_equal(const uint8_t *lhs, const uint8_t *rhs, uint64_t len) {
    for (uint64_t idx = 0; idx < len; ++idx) {
        if (lhs[idx] != rhs[idx]) {
            return false;
        }
    }
    return true;
}

// Overhead-gate helpers: 64-sample ns measurement, insertion-sorted
// percentiles (no allocation, deterministic sample count).
constexpr uint32_t kTimingSamples = 64;

void sort_samples(uint64_t *samples, uint32_t count) {
    for (uint32_t idx = 1; idx < count; ++idx) {
        const uint64_t key = samples[idx];
        uint32_t pos = idx;
        while (pos > 0 && samples[pos - 1] > key) {
            samples[pos] = samples[pos - 1];
            --pos;
        }
        samples[pos] = key;
    }
}

uint64_t percentile_of(const uint64_t *sorted, uint32_t count,
                       uint32_t pct) {
    uint32_t idx = (count * pct) / 100U;
    if (idx >= count) {
        idx = count - 1;
    }
    return sorted[idx];
}

template <typename Fn>
void measure_ns(Fn fn, uint64_t &out_p50, uint64_t &out_p99) {
    uint64_t samples[kTimingSamples] = {};
    for (uint32_t idx = 0; idx < kTimingSamples; ++idx) {
        const uint64_t start = arch::Timer::ns_monotonic();
        fn();
        const uint64_t stop = arch::Timer::ns_monotonic();
        samples[idx] = stop - start;
    }
    sort_samples(samples, kTimingSamples);
    out_p50 = percentile_of(samples, kTimingSamples, 50);
    out_p99 = percentile_of(samples, kTimingSamples, 99);
}

int64_t open_path(const char *path, uint64_t flags) {
    TaskControlBlock *task = self_task();
    if (task == nullptr) {
        return -1;
    }
    return kernel::vfs_channel_client::open(*task, path, flags);
}

kernel::cap::FileDescription *fd_of(int fd) {
    TaskControlBlock *task = self_task();
    if (task == nullptr || fd < 0) {
        return nullptr;
    }
    return task->fd_table.get(fd);
}

uint32_t open_id_of(int fd) {
    kernel::cap::FileDescription *desc = fd_of(fd);
    return desc != nullptr ? desc->open_id : 0;
}

int64_t read_fd(int fd, uint8_t *buf, uint64_t len) {
    TaskControlBlock *task = self_task();
    kernel::cap::FileDescription *desc = fd_of(fd);
    if (task == nullptr || desc == nullptr) {
        return -1;
    }
    return kernel::vfs_channel_client::read(*desc, *task, buf, len);
}

int64_t write_fd(int fd, const uint8_t *buf, uint64_t len) {
    TaskControlBlock *task = self_task();
    kernel::cap::FileDescription *desc = fd_of(fd);
    if (task == nullptr || desc == nullptr) {
        return -1;
    }
    return kernel::vfs_channel_client::write(*desc, *task, buf, len);
}

int64_t seek_fd(int fd, int64_t offset, int whence) {
    kernel::cap::FileDescription *desc = fd_of(fd);
    if (desc == nullptr) {
        return -1;
    }
    uint64_t pos = 0;
    return kernel::vfs_channel_client::lseek(*desc, offset, whence, pos);
}

void close_fd(int fd) {
    TaskControlBlock *task = self_task();
    if (task != nullptr && fd >= 0) {
        task->fd_table.free(fd);
    }
}

int64_t unlink_path(const char *path, bool rmdir) {
    TaskControlBlock *task = self_task();
    if (task == nullptr) {
        return -1;
    }
    return kernel::vfs_channel_client::unlink(*task, path, rmdir);
}

// Shared probe state for the peer-task tests (task lambdas are plain
// function pointers: no captures).
struct PeerProbe {
    kernel::cap::FileDescription *desc;
    int64_t read_rc;
    bool ran;
};
PeerProbe g_peer_probe{};

void peer_read_probe() {
    TaskControlBlock *peer_task = Scheduler::current_task();
    uint8_t buf[16] = {};
    g_peer_probe.read_rc = kernel::vfs_channel_client::read(
        *g_peer_probe.desc, *peer_task, buf, sizeof(buf));
    g_peer_probe.ran = true;
}

// One deterministic "peer blocked in a REMOTE channel wait, then revoke"
// scenario.  Raw results only (assertions stay in the JARVIS_TEST bodies).
struct WaitRevokeProbe {
    bool waiter_seen;
    bool ran;
    int64_t peer_rc;
    uint64_t deferred_delta;
    uint64_t task_died_delta;
};

WaitRevokeProbe probe_revoke_while_waiting(int fd, bool kill_peer) {
    WaitRevokeProbe out{};
    kernel::vfs::OpenDescription *desc = kernel::vfs::open_desc_get(open_id_of(fd));
    if (desc == nullptr) {
        return out;
    }
    const uint32_t slot = desc->chan_slot;
    const uint32_t gen = desc->chan_gen;
    g_peer_probe.desc = fd_of(fd);
    g_peer_probe.read_rc = 0;
    g_peer_probe.ran = false;
    kernel::vfs_chan::vfs_chan_test_stall_service(true);
    TaskControlBlock *peer = TaskControlBlock::create(peer_read_probe, 12, 10);
    if (peer == nullptr) {
        kernel::vfs_chan::vfs_chan_test_stall_service(false);
        return out;
    }
    {
        arch::IrqGuard guard;
        Scheduler::add_task(*peer);
    }
    kernel::test::yield_as(*peer);
    Scheduler::reschedule();
    out.waiter_seen = kernel::test::wait_until_yielding(
        [slot, gen]() {
            return kernel::vfs_chan::vfs_chan_test_waiter_present(slot, gen);
        },
        500);
    const kernel::vfs_srv::VfsSrvIdentity ident = kernel::vfs_client::capture_identity();
    const kernel::vfs_srv::VfsChanStats stats_before = kernel::vfs_chan::vfs_chan_stats();
    if (kill_peer) {
        kernel::test::terminate_if_live(peer);
    } else {
        kernel::vfs_client::on_pd_death(ident.pid, ident.gen);
        // The PD is still alive in the test environment: restore the
        // identity BEFORE the woken peer exits so its deferred reclaim can
        // still remove the installed cap (a dead PD would tear the CSpace
        // down instead; skipping there is by design).
        kernel::vfs_client::restore_identity(ident);
    }
    kernel::test::wait_for_termination_safe(peer);
    Scheduler::set_current(*self_task());
    // Reap (task cleanup) BEFORE reading the unwound-state counters.
    Scheduler::drain_zombie_list();
    kernel::vfs_chan::vfs_chan_test_stall_service(false);
    out.ran = g_peer_probe.ran;
    out.peer_rc = g_peer_probe.read_rc;
    const kernel::vfs_srv::VfsChanStats stats_after = kernel::vfs_chan::vfs_chan_stats();
    out.deferred_delta = stats_after.deferred_reclaims -
                         stats_before.deferred_reclaims;
    out.task_died_delta = stats_after.task_died - stats_before.task_died;
    kernel::vfs_client::restore_identity(ident);
    kernel::test::terminate_if_live(peer);
    Scheduler::drain_zombie_list();
    return out;
}

// ---------------------------------------------------------------------------
// Issue #739: user-task authorize fixture.
//
// A real Ring-3 task issues path syscalls, so `vfsd_authorize` takes the USER
// path (`block_calls` = one `IPC::send_sync` per op) instead of the kernel
// bypass.  Nested authorization is observable too: the vfsd that serves each
// request runs its own open/fstat/close as a user task, i.e. 3 further
// authorized syscalls per request (no block call: vfsd short-circuits itself).
//
// Code runs from the auto-installed yield-stub page (kUserYieldStubVa,
// R+X on every arch, content replaced exactly like test_syscall.cpp); the
// private data page holds the path strings, the VfsStat output buffer and the
// done marker.  Stub machine code per arch:
//   repeat routed_ops: STAT("/hey.c.elf", &stat)
//   repeat dev_ops:    STAT("/dev/null", &stat)
//   done = magic; EXIT(0)
// Teardown is the standard join + terminate_and_drain (no live task left).
// ---------------------------------------------------------------------------
constexpr uint64_t kAuthProbeDataVa = 0x50000000ULL;
constexpr uint64_t kAuthProbeStatOff = 0x40;
constexpr uint64_t kAuthProbePathOff = 0x100;
constexpr uint64_t kAuthProbeDevPathOff = 0x140;
constexpr uint64_t kAuthProbeDoneMagic = 0x5EDULL;
constexpr uint64_t kAuthProbePrio = 20;
constexpr size_t kAuthProbeStackBytes = 32 * 1024;
constexpr uint64_t kAuthProbeJoinTicks = 400;
constexpr uint64_t kAuthProbeRoutedOps = 3;
constexpr uint64_t kAuthProbeDevOps = 2;

#if defined(CONFIG_ARCH_X86_64)
// int $0x80 ABI: rax=number, rbx/rcx/rdx/rsi=arg0..3.
constexpr uint8_t kX86MovEbxImm32 = 0xBB;
constexpr uint8_t kX86MovEcxImm32 = 0xB9;
constexpr uint8_t kX86MovEdxImm32 = 0xBA;
constexpr uint8_t kX86MovEaxImm32 = 0xB8;
constexpr uint32_t kX86StatNumber = 17;
constexpr uint32_t kX86ExitNumber = 6;

uint8_t *emit_x86_imm32(uint8_t *code, uint8_t opcode, uint32_t imm) {
    *code++ = opcode;
    for (uint32_t byte = 0; byte < 4; ++byte) {
        *code++ = static_cast<uint8_t>((imm >> (byte * 8)) & 0xFFU);
    }
    return code;
}

size_t emit_auth_probe(uint8_t *code, uint32_t data_va, uint32_t stat_va,
                       uint32_t path_va, uint32_t dev_va, uint64_t routed_ops,
                       uint64_t dev_ops) {
    uint8_t *ptr = code;
    for (uint64_t op = 0; op < routed_ops + dev_ops; ++op) {
        const uint32_t arg0 =
            op < routed_ops ? path_va : dev_va;
        ptr = emit_x86_imm32(ptr, kX86MovEbxImm32, arg0);
        ptr = emit_x86_imm32(ptr, kX86MovEcxImm32, stat_va);
        ptr = emit_x86_imm32(ptr, kX86MovEaxImm32, kX86StatNumber);
        *ptr++ = 0xCD; // int $0x80
        *ptr++ = 0x80;
    }
    ptr = emit_x86_imm32(ptr, kX86MovEdxImm32, data_va);
    *ptr++ = 0x48; // mov qword [rdx], imm32 (done marker)
    *ptr++ = 0xC7;
    *ptr++ = 0x02;
    for (uint32_t byte = 0; byte < 4; ++byte) {
        *ptr++ = static_cast<uint8_t>((kAuthProbeDoneMagic >> (byte * 8)) & 0xFFU);
    }
    ptr = emit_x86_imm32(ptr, kX86MovEaxImm32, kX86ExitNumber);
    *ptr++ = 0x31; // xor ebx, ebx (exit code 0)
    *ptr++ = 0xDB;
    *ptr++ = 0xCD; // int $0x80
    *ptr++ = 0x80;
    *ptr++ = 0xEB; // jmp self (unreachable safety net)
    *ptr++ = 0xFE;
    return static_cast<size_t>(ptr - code);
}
#elif defined(CONFIG_ARCH_AARCH64)
// svc #0 ABI: x8=number, x0..x3=arg0..3.
constexpr uint32_t a64_movz(uint32_t rd, uint32_t imm16) {
    return 0xD2800000U | ((imm16 & 0xFFFFU) << 5) | (rd & 0x1FU);
}
constexpr uint32_t a64_movk16(uint32_t rd, uint32_t imm16) {
    return 0xF2A00000U | ((imm16 & 0xFFFFU) << 5) | (rd & 0x1FU);
}
constexpr uint32_t A64_STR_X3_X2 = 0xF9000043U; // str x3,[x2]
constexpr uint32_t A64_SVC = 0xD4000001U;        // svc #0
constexpr uint32_t A64_B_SELF = 0x14000000U;     // b .
constexpr uint32_t kA64StatNumber = 17;
constexpr uint32_t kA64ExitNumber = 6;

uint32_t *emit_a64_addr(uint32_t *code, uint32_t rd, uint32_t addr) {
    *code++ = a64_movz(rd, addr & 0xFFFFU);
    *code++ = a64_movk16(rd, (addr >> 16) & 0xFFFFU);
    return code;
}

size_t emit_auth_probe(uint8_t *code, uint32_t data_va, uint32_t stat_va,
                       uint32_t path_va, uint32_t dev_va, uint64_t routed_ops,
                       uint64_t dev_ops) {
    uint32_t *start = reinterpret_cast<uint32_t *>(code);
    uint32_t *ptr = start;
    for (uint64_t op = 0; op < routed_ops + dev_ops; ++op) {
        const uint32_t arg0 = op < routed_ops ? path_va : dev_va;
        ptr = emit_a64_addr(ptr, 0, arg0);
        ptr = emit_a64_addr(ptr, 1, stat_va);
        *ptr++ = a64_movz(8, kA64StatNumber);
        *ptr++ = A64_SVC;
    }
    ptr = emit_a64_addr(ptr, 2, data_va);
    *ptr++ = a64_movz(3, static_cast<uint32_t>(kAuthProbeDoneMagic));
    *ptr++ = A64_STR_X3_X2;
    *ptr++ = a64_movz(8, kA64ExitNumber);
    *ptr++ = A64_SVC;
    *ptr++ = A64_B_SELF;
    return static_cast<size_t>(ptr - start) * sizeof(uint32_t);
}
#elif defined(CONFIG_ARCH_RISCV64)
// ecall ABI: a7=number, a0..a3=arg0..3.
constexpr uint32_t rv_lui(uint32_t rd, uint32_t imm20) {
    return ((imm20 & 0xFFFFFU) << 12) | ((rd & 0x1FU) << 7) | 0x37U;
}
constexpr uint32_t rv_addi(uint32_t rd, uint32_t rs1, int32_t imm12) {
    return ((static_cast<uint32_t>(imm12) & 0xFFFU) << 20) |
           ((rs1 & 0x1FU) << 15) | ((rd & 0x1FU) << 7) | 0x13U;
}
constexpr uint32_t rv_sd(uint32_t rs1, uint32_t rs2, uint32_t off) {
    return (((off >> 5) & 0x7FU) << 25) | ((rs2 & 0x1FU) << 20) |
           ((rs1 & 0x1FU) << 15) | (3U << 12) | ((off & 0x1FU) << 7) | 0x23U;
}
constexpr uint32_t RV_ECALL = 0x00000073U;
constexpr uint32_t RV_J_SELF = 0x0000006FU;
constexpr uint32_t kRvA0 = 10;
constexpr uint32_t kRvA1 = 11;
constexpr uint32_t kRvA2 = 12;
constexpr uint32_t kRvT0 = 5;
constexpr uint32_t kRvA7 = 17;
constexpr int32_t kRvStatNumber = 17;
constexpr int32_t kRvExitNumber = 6;

uint32_t *emit_rv_addr(uint32_t *code, uint32_t rd, uint32_t addr) {
    const uint32_t hi = (addr + 0x800U) >> 12;
    const int32_t lo = static_cast<int32_t>(addr) -
                       static_cast<int32_t>(hi << 12);
    *code++ = rv_lui(rd, hi);
    *code++ = rv_addi(rd, rd, lo);
    return code;
}

size_t emit_auth_probe(uint8_t *code, uint32_t data_va, uint32_t stat_va,
                       uint32_t path_va, uint32_t dev_va, uint64_t routed_ops,
                       uint64_t dev_ops) {
    uint32_t *start = reinterpret_cast<uint32_t *>(code);
    uint32_t *ptr = start;
    for (uint64_t op = 0; op < routed_ops + dev_ops; ++op) {
        const uint32_t arg0 = op < routed_ops ? path_va : dev_va;
        ptr = emit_rv_addr(ptr, kRvA0, arg0);
        ptr = emit_rv_addr(ptr, kRvA1, stat_va);
        *ptr++ = rv_addi(kRvA7, 0, kRvStatNumber);
        *ptr++ = RV_ECALL;
    }
    ptr = emit_rv_addr(ptr, kRvA2, data_va);
    *ptr++ = rv_addi(kRvT0, 0, static_cast<int32_t>(kAuthProbeDoneMagic));
    *ptr++ = rv_sd(kRvA2, kRvT0, 0);
    *ptr++ = rv_addi(kRvA7, 0, kRvExitNumber);
    *ptr++ = RV_ECALL;
    *ptr++ = RV_J_SELF;
    return static_cast<size_t>(ptr - start) * sizeof(uint32_t);
}
#endif

struct AuthProbe {
    TaskControlBlock *tcb;
    uint64_t data_phys;
};

struct AuthProbeResult {
    bool terminated;
    uint64_t exit_code;
    uint64_t done_magic;
};

void probe_copy_string(uint8_t *dst, const char *src) {
    uint64_t idx = 0;
    while (src[idx] != '\0') {
        dst[idx] = static_cast<uint8_t>(src[idx]);
        ++idx;
    }
    dst[idx] = 0;
}

bool auth_probe_spawn(AuthProbe &probe, uint64_t routed_ops, uint64_t dev_ops) {
    probe.tcb = TaskControlBlock::create_user(kernel::test::forever_entry,
                                              kAuthProbePrio, 10,
                                              kAuthProbeStackBytes);
    probe.data_phys = 0;
    if (probe.tcb == nullptr) {
        return false;
    }
    probe.data_phys = PMM::alloc_user_page();
    if (probe.data_phys == 0) {
        probe.tcb->cleanup();
        delete probe.tcb;
        probe.tcb = nullptr;
        return false;
    }
    VMM::map_page_in_pml4(kAuthProbeDataVa, probe.data_phys, true, false,
                          probe.tcb->get_page_table());
    const uint64_t code_phys = VMM::virt_to_phys_in_pml4(
        task::kUserYieldStubVa, probe.tcb->get_page_table());
    const uint64_t data_check = VMM::virt_to_phys_in_pml4(
        kAuthProbeDataVa, probe.tcb->get_page_table());
    if (code_phys == 0 || data_check != probe.data_phys) {
        probe.tcb->cleanup();
        delete probe.tcb;
        probe.tcb = nullptr;
        return false;
    }
    // NOLINTNEXTLINE(performance-no-int-to-ptr)
    auto *code = reinterpret_cast<uint8_t *>(arch::HHDM_OFFSET + code_phys);
    // NOLINTNEXTLINE(performance-no-int-to-ptr)
    auto *data = reinterpret_cast<uint8_t *>(arch::HHDM_OFFSET +
                                             probe.data_phys);
    for (uint64_t idx = 0; idx < 4096; ++idx) {
        code[idx] = 0;
        data[idx] = 0;
    }
    probe_copy_string(data + kAuthProbePathOff, "/hey.c.elf");
    probe_copy_string(data + kAuthProbeDevPathOff, "/dev/null");
    (void)emit_auth_probe(
        code, static_cast<uint32_t>(kAuthProbeDataVa),
        static_cast<uint32_t>(kAuthProbeDataVa + kAuthProbeStatOff),
        static_cast<uint32_t>(kAuthProbeDataVa + kAuthProbePathOff),
        static_cast<uint32_t>(kAuthProbeDataVa + kAuthProbeDevPathOff),
        routed_ops, dev_ops);
    if (!Scheduler::set_sched_policy(*probe.tcb, SchedPolicy::FIXED)) {
        probe.tcb->cleanup();
        delete probe.tcb;
        probe.tcb = nullptr;
        return false;
    }
    {
        arch::IrqGuard guard;
        Scheduler::add_task(*probe.tcb);
    }
    return true;
}

AuthProbeResult auth_probe_join(AuthProbe &probe) {
    AuthProbeResult out{};
    out.terminated = kernel::test::wait_for_termination_bounded(
        probe.tcb, kAuthProbeJoinTicks, "vfs-route-auth-user");
    // NOLINTNEXTLINE(performance-no-int-to-ptr)
    auto *data = reinterpret_cast<uint64_t *>(arch::HHDM_OFFSET +
                                              probe.data_phys);
    out.exit_code = probe.tcb->exit_code;
    out.done_magic = data[0];
    // A stub that reached EXIT is TERMINATED but not queued as a zombie:
    // terminate once to queue it, then reap (same discriminator as the FPU
    // user fixture; terminate() has no idempotency guard).
    const bool reached_exit = out.done_magic == kAuthProbeDoneMagic;
    if (probe.tcb->state != TaskState::TERMINATED || reached_exit) {
        (void)Scheduler::terminate_err(*probe.tcb, probe.tcb->exit_code);
    }
    Scheduler::drain_zombie_list();
    probe.tcb = nullptr;
    return out;
}

} // namespace
#endif

// Runmode: kernel
// Testidea: A REMOTE per-open channel serves data without VFS control RPCs.
// Input: route-open /tmp file, write+read 64 B through the channel.
// Expect: one channel minted+bound; data round-trips; the PD is woken per
//         op (wake/service counters advance) and route opens do not move.
// Depends: vfs_route_open, vfs_chan_mint/bind, PD TMPFS store
JARVIS_TEST(vfs_chan_open_bind_zero_rpc,
            "PRE: vfs-srv PD live | POST: fd closed") {
#if CONFIG_VFS_SRV
    JARVIS_ASSERT(kernel::vfs_client::bind());
    const size_t live_before = kernel::vfs_chan::vfs_chan_live_count();
    const size_t desc_before = kernel::vfs::open_desc_live_count();
    const kernel::vfs_srv::VfsChanStats stats_before = kernel::vfs_chan::vfs_chan_stats();
    const int fd = static_cast<int>(
        open_path("/tmp/qe517-c1", kernel::vfs::O_RDWR | kernel::vfs::O_CREAT));
    JARVIS_ASSERT(fd >= 0);
    const kernel::vfs_srv::VfsRouteStats route_before =
        kernel::vfs_client::route_stats();
    JARVIS_ASSERT_EQ(live_before + 1, kernel::vfs_chan::vfs_chan_live_count());
    JARVIS_ASSERT_EQ(desc_before + 1, kernel::vfs::open_desc_live_count());
    const kernel::vfs_srv::VfsChanStats stats_open = kernel::vfs_chan::vfs_chan_stats();
    JARVIS_ASSERT(stats_open.minted > stats_before.minted);
    JARVIS_ASSERT(stats_open.binds > stats_before.binds);
    uint8_t pattern[64];
    fill_pattern(pattern, sizeof(pattern), 5);
    JARVIS_ASSERT_EQ(static_cast<int64_t>(sizeof(pattern)),
                     write_fd(fd, pattern, sizeof(pattern)));
    JARVIS_ASSERT_EQ(0, seek_fd(fd, 0, kernel::vfs::SEEK_SET));
    uint8_t back[64] = {};
    JARVIS_ASSERT_EQ(static_cast<int64_t>(sizeof(back)),
                     read_fd(fd, back, sizeof(back)));
    JARVIS_ASSERT(bytes_equal(pattern, back, sizeof(pattern)));
    const kernel::vfs_srv::VfsChanStats stats_io = kernel::vfs_chan::vfs_chan_stats();
    // One service wake per op, no control RPC in between.
    JARVIS_ASSERT_EQ(stats_open.wake_sends + 2, stats_io.wake_sends);
    JARVIS_ASSERT_EQ(stats_open.service_calls + 2, stats_io.service_calls);
    JARVIS_ASSERT_EQ(stats_open.ops_write + 1, stats_io.ops_write);
    JARVIS_ASSERT_EQ(stats_open.ops_read + 1, stats_io.ops_read);
    const kernel::vfs_srv::VfsRouteStats route_after =
        kernel::vfs_client::route_stats();
    // Overhead gate (plan): zero VFS control RPC on the channel data path,
    // exactly one channel wait + one accepted notify per op, no auth/block
    // work for a kernel task.
    JARVIS_ASSERT_EQ(route_before.vfs_rpcs, route_after.vfs_rpcs);
    JARVIS_ASSERT_EQ(route_before.channel_waits + 2,
                     route_after.channel_waits);
    JARVIS_ASSERT_EQ(route_before.notifies + 2, route_after.notifies);
    JARVIS_ASSERT_EQ(route_before.block_calls, route_after.block_calls);
    JARVIS_ASSERT_EQ(route_before.auth_calls, route_after.auth_calls);
    JARVIS_ASSERT_EQ(route_before.opens, route_after.opens);
    JARVIS_ASSERT(route_after.reads > route_before.reads);
    JARVIS_ASSERT(route_after.writes > route_before.writes);
    close_fd(fd);
    JARVIS_ASSERT_EQ(live_before, kernel::vfs_chan::vfs_chan_live_count());
    JARVIS_ASSERT_EQ(desc_before, kernel::vfs::open_desc_live_count());
    JARVIS_ASSERT_EQ(0, unlink_path("/tmp/qe517-c1", false));
    JARVIS_TEST_PASS();
#else
    JARVIS_TEST_PASS();
#endif
}

// Runmode: kernel
// Testidea: Two channels keep independent ring order and data.
// Input: two files, interleaved writes, interleaved half/full reads.
// Expect: distinct slots, byte-exact per-file data, no cross-talk.
// Depends: two REMOTE channels (4-slot table), per-slot rings
JARVIS_TEST(vfs_chan_io_order_isolation,
            "PRE: vfs-srv PD live | POST: fds closed") {
#if CONFIG_VFS_SRV
    JARVIS_ASSERT(kernel::vfs_client::bind());
    const int fda = static_cast<int>(
        open_path("/tmp/qe517-iso-a", kernel::vfs::O_RDWR | kernel::vfs::O_CREAT));
    const int fdb = static_cast<int>(
        open_path("/tmp/qe517-iso-b", kernel::vfs::O_RDWR | kernel::vfs::O_CREAT));
    JARVIS_ASSERT(fda >= 0);
    JARVIS_ASSERT(fdb >= 0);
    JARVIS_ASSERT(fda != fdb);
    // The isolation reset ran before this test (reset-marker semantics).
    JARVIS_ASSERT_EQ(1, kernel::vfs_chan::vfs_chan_stats().snapshot_resets);
    kernel::vfs::OpenDescription *da = kernel::vfs::open_desc_get(open_id_of(fda));
    kernel::vfs::OpenDescription *db = kernel::vfs::open_desc_get(open_id_of(fdb));
    JARVIS_ASSERT(da != nullptr);
    JARVIS_ASSERT(db != nullptr);
    JARVIS_ASSERT(da->chan_slot != db->chan_slot);
    uint8_t pat_a[128];
    uint8_t pat_b[96];
    fill_pattern(pat_a, sizeof(pat_a), 21);
    fill_pattern(pat_b, sizeof(pat_b), 77);
    JARVIS_ASSERT_EQ(static_cast<int64_t>(sizeof(pat_a)),
                     write_fd(fda, pat_a, sizeof(pat_a)));
    JARVIS_ASSERT_EQ(static_cast<int64_t>(sizeof(pat_b)),
                     write_fd(fdb, pat_b, sizeof(pat_b)));
    JARVIS_ASSERT_EQ(0, seek_fd(fda, 0, kernel::vfs::SEEK_SET));
    JARVIS_ASSERT_EQ(0, seek_fd(fdb, 0, kernel::vfs::SEEK_SET));
    uint8_t get_a[128] = {};
    uint8_t get_b[96] = {};
    JARVIS_ASSERT_EQ(64, read_fd(fda, get_a, 64));
    JARVIS_ASSERT_EQ(static_cast<int64_t>(sizeof(get_b)),
                     read_fd(fdb, get_b, sizeof(get_b)));
    JARVIS_ASSERT_EQ(64, read_fd(fda, get_a + 64, 64));
    JARVIS_ASSERT(bytes_equal(pat_a, get_a, sizeof(pat_a)));
    JARVIS_ASSERT(bytes_equal(pat_b, get_b, sizeof(pat_b)));
    close_fd(fda);
    close_fd(fdb);
    JARVIS_ASSERT_EQ(0, unlink_path("/tmp/qe517-iso-a", false));
    JARVIS_ASSERT_EQ(0, unlink_path("/tmp/qe517-iso-b", false));
    JARVIS_TEST_PASS();
#else
    JARVIS_TEST_PASS();
#endif
}

// Runmode: kernel
// Testidea: EOF clamp, multi-chunk transfer and short final chunk.
// Input: 9000 B written (3 ring chunks), then reads at/past/inside EOF.
// Expect: full 9000 B back, no channel op at EOF, tail clamps.
// Depends: vfs_route read/write chunk loop, 16 KiB PD TMPFS store
JARVIS_TEST(vfs_chan_eof_bounds_chunk_short_transfer,
            "PRE: vfs-srv PD live | POST: fd closed") {
#if CONFIG_VFS_SRV
    JARVIS_ASSERT(kernel::vfs_client::bind());
    const int fd = static_cast<int>(
        open_path("/tmp/qe517-eof", kernel::vfs::O_RDWR | kernel::vfs::O_CREAT));
    JARVIS_ASSERT(fd >= 0);
    uint8_t big[9000];
    fill_pattern(big, sizeof(big), 31);
    // 9000 B spans three 4 KiB ring chunks (4096 + 4096 + 808).
    JARVIS_ASSERT_EQ(static_cast<int64_t>(sizeof(big)),
                     write_fd(fd, big, sizeof(big)));
    JARVIS_ASSERT_EQ(0, seek_fd(fd, 0, kernel::vfs::SEEK_SET));
    uint8_t back[9200] = {};
    // Request beyond EOF: short transfer terminates the loop.
    JARVIS_ASSERT_EQ(static_cast<int64_t>(sizeof(big)),
                     read_fd(fd, back, sizeof(back)));
    JARVIS_ASSERT(bytes_equal(big, back, sizeof(big)));
    // At EOF the REMOTE loop short-circuits like LOCAL: no ring op.
    const kernel::vfs_srv::VfsChanStats at_eof = kernel::vfs_chan::vfs_chan_stats();
    uint8_t eof_probe[16];
    __builtin_memset(eof_probe, 0xEE, sizeof(eof_probe));
    JARVIS_ASSERT_EQ(0, read_fd(fd, eof_probe, 100));
    JARVIS_ASSERT_EQ(0xEE, eof_probe[0]);
    JARVIS_ASSERT_EQ(0xEE, eof_probe[15]);
    JARVIS_ASSERT_EQ(at_eof.ops_read,
                     kernel::vfs_chan::vfs_chan_stats().ops_read);
    // Tail clamp: 10 remaining bytes for a 4096 B request.
    JARVIS_ASSERT_EQ(8990, seek_fd(fd, 8990, kernel::vfs::SEEK_SET));
    JARVIS_ASSERT_EQ(10, read_fd(fd, back, kernel::vfs_srv::kVfsChanDataSize));
    JARVIS_ASSERT(bytes_equal(big + 8990, back, 10));
    close_fd(fd);
    JARVIS_ASSERT_EQ(0, unlink_path("/tmp/qe517-eof", false));
    JARVIS_TEST_PASS();
#else
    JARVIS_TEST_PASS();
#endif
}

// Runmode: kernel
// Testidea: Async close reclaims channel + descriptor, never leaves the
//           pending-close ring with an undrained entry.
// Input: open, close via the fd table (task-context async CLOSE).
// Expect: live channel/descriptor counts return to baseline; closes
//         counter advanced; no close drops.
// Depends: vfs_route_finish_close, vfs_srv_close_async_task
JARVIS_TEST(vfs_chan_close_async_release,
            "PRE: vfs-srv PD live | POST: fd closed") {
#if CONFIG_VFS_SRV
    JARVIS_ASSERT(kernel::vfs_client::bind());
    const size_t live_before = kernel::vfs_chan::vfs_chan_live_count();
    const size_t desc_before = kernel::vfs::open_desc_live_count();
    const kernel::vfs_srv::VfsChanStats stats_before = kernel::vfs_chan::vfs_chan_stats();
    const kernel::vfs_srv::VfsRouteStats route_before =
        kernel::vfs_client::route_stats();
    const int fd = static_cast<int>(
        open_path("/tmp/qe517-cl", kernel::vfs::O_RDWR | kernel::vfs::O_CREAT));
    JARVIS_ASSERT(fd >= 0);
    close_fd(fd);
    JARVIS_ASSERT_EQ(live_before, kernel::vfs_chan::vfs_chan_live_count());
    JARVIS_ASSERT_EQ(desc_before, kernel::vfs::open_desc_live_count());
    const kernel::vfs_srv::VfsChanStats stats_after = kernel::vfs_chan::vfs_chan_stats();
    JARVIS_ASSERT(stats_after.closes > stats_before.closes);
    const kernel::vfs_srv::VfsRouteStats route_after =
        kernel::vfs_client::route_stats();
    JARVIS_ASSERT_EQ(route_before.close_drops, route_after.close_drops);
    JARVIS_ASSERT_EQ(0, unlink_path("/tmp/qe517-cl", false));
    JARVIS_TEST_PASS();
#else
    JARVIS_TEST_PASS();
#endif
}

// Runmode: kernel
// Testidea: dup shares one PD descriptor; close of one fd keeps the other
//           usable; the last close releases the slot.
// Input: open, fd_share into a second fd slot, close source, use copy.
// Expect: descriptor live count unchanged on share and on first close;
//         copy reads the same data; last close drops the count.
// Depends: kernel::vfs::fd_share, kernel::vfs::fd_release, shared OpenDescription
JARVIS_TEST(vfs_chan_dup_fork_share_semantics,
            "PRE: vfs-srv PD live | POST: fds closed") {
#if CONFIG_VFS_SRV
    JARVIS_ASSERT(kernel::vfs_client::bind());
    TaskControlBlock *task = self_task();
    JARVIS_ASSERT(task != nullptr);
    const int fd = static_cast<int>(
        open_path("/tmp/qe517-dup", kernel::vfs::O_RDWR | kernel::vfs::O_CREAT));
    JARVIS_ASSERT(fd >= 0);
    uint8_t pattern[32];
    fill_pattern(pattern, sizeof(pattern), 9);
    JARVIS_ASSERT_EQ(static_cast<int64_t>(sizeof(pattern)),
                     write_fd(fd, pattern, sizeof(pattern)));
    const size_t desc_open = kernel::vfs::open_desc_live_count();
    const int fd_copy = task->fd_table.alloc();
    JARVIS_ASSERT(fd_copy >= 0);
    kernel::vfs::fd_share(task->fd_table.fds[fd], task->fd_table.fds[fd_copy]);
    // Share bumps the refcount, it never allocates a second descriptor.
    JARVIS_ASSERT_EQ(desc_open, kernel::vfs::open_desc_live_count());
    JARVIS_ASSERT_EQ(task->fd_table.fds[fd].open_id,
                     task->fd_table.fds[fd_copy].open_id);
    JARVIS_ASSERT_EQ(0, seek_fd(fd_copy, 0, kernel::vfs::SEEK_SET));
    uint8_t back[32] = {};
    JARVIS_ASSERT_EQ(static_cast<int64_t>(sizeof(back)),
                     read_fd(fd_copy, back, sizeof(back)));
    JARVIS_ASSERT(bytes_equal(pattern, back, sizeof(pattern)));
    close_fd(fd);
    // The sibling reference keeps the channel + descriptor alive.
    JARVIS_ASSERT_EQ(desc_open, kernel::vfs::open_desc_live_count());
    JARVIS_ASSERT_EQ(0, seek_fd(fd_copy, 0, kernel::vfs::SEEK_SET));
    JARVIS_ASSERT_EQ(static_cast<int64_t>(sizeof(back)),
                     read_fd(fd_copy, back, sizeof(back)));
    close_fd(fd_copy);
    JARVIS_ASSERT_EQ(desc_open - 1, kernel::vfs::open_desc_live_count());
    JARVIS_ASSERT_EQ(0, unlink_path("/tmp/qe517-dup", false));
    JARVIS_TEST_PASS();
#else
    JARVIS_TEST_PASS();
#endif
}

// Runmode: kernel
// Testidea: LOCAL backends use the kernel-private stage, no cap/bind, and
//           the read path issues zero VFS RPC / channel wait / notify.
// Input: route-open /hey.c.elf (INITRD, LOCAL), read, then write.
// Expect: channel live, no mint/bind, ELF magic read, write -EROFS,
//         zero vfs/channel/wake/notify/auth deltas, conservative timing.
// Depends: vfs_chan_open_local, vfs_backend_io::stage_initrd
JARVIS_TEST(vfs_chan_local_backend_fast_path,
            "PRE: vfs-srv PD live | POST: fd closed") {
#if CONFIG_VFS_SRV
    JARVIS_ASSERT(kernel::vfs_client::bind());
    const size_t live_before = kernel::vfs_chan::vfs_chan_live_count();
    const kernel::vfs_srv::VfsChanStats stats_before = kernel::vfs_chan::vfs_chan_stats();
    const int fd = static_cast<int>(open_path("/hey.c.elf", 0));
    JARVIS_ASSERT(fd >= 0);
    JARVIS_ASSERT_EQ(live_before + 1, kernel::vfs_chan::vfs_chan_live_count());
    const kernel::vfs_srv::VfsChanStats stats_open = kernel::vfs_chan::vfs_chan_stats();
    // LOCAL: kernel-private stage only, no PMM frame, no CNode install.
    JARVIS_ASSERT_EQ(stats_before.minted, stats_open.minted);
    JARVIS_ASSERT_EQ(stats_before.binds, stats_open.binds);
    const kernel::vfs_srv::VfsRouteStats route_before =
        kernel::vfs_client::route_stats();
    uint8_t magic[4] = {};
    JARVIS_ASSERT_EQ(4, read_fd(fd, magic, sizeof(magic)));
    JARVIS_ASSERT_EQ(0x7F, magic[0]);
    JARVIS_ASSERT_EQ('E', magic[1]);
    JARVIS_ASSERT_EQ('L', magic[2]);
    JARVIS_ASSERT_EQ('F', magic[3]);
    const kernel::vfs_srv::VfsChanStats stats_read = kernel::vfs_chan::vfs_chan_stats();
    const kernel::vfs_srv::VfsRouteStats route_after =
        kernel::vfs_client::route_stats();
    // Overhead gate (plan): a kernel-task LOCAL read is pure kernel work.
    JARVIS_ASSERT_EQ(route_before.vfs_rpcs, route_after.vfs_rpcs);
    JARVIS_ASSERT_EQ(route_before.channel_waits,
                     route_after.channel_waits);
    JARVIS_ASSERT_EQ(route_before.notifies, route_after.notifies);
    JARVIS_ASSERT_EQ(route_before.auth_calls, route_after.auth_calls);
    JARVIS_ASSERT_EQ(stats_open.wake_sends, stats_read.wake_sends);
    // Conservative timing (plan wording): LOCAL p50 <= 2x clock baseline +
    // 100 us.  The baseline is one empty measured section (two clock reads).
    uint64_t base_p50 = 0;
    uint64_t base_p99 = 0;
    measure_ns([]() {}, base_p50, base_p99);
    uint64_t local_p50 = 0;
    uint64_t local_p99 = 0;
    measure_ns(
        [fd]() {
            uint8_t chunk[512] = {};
            (void)seek_fd(fd, 0, kernel::vfs::SEEK_SET);
            (void)kernel::vfs_channel_client::read(
                *fd_of(fd), *self_task(), chunk, sizeof(chunk));
        },
        local_p50, local_p99);
    Logger::info("S VFS timing local p50=%lu p99=%lu base=%lu",
                 local_p50, local_p99, base_p50);
    JARVIS_ASSERT(local_p50 <= 2 * base_p50 + 100000ULL);
    JARVIS_ASSERT(local_p99 < 5000000ULL);
    JARVIS_ASSERT_EQ(-static_cast<int64_t>(kernel::vfs_srv::kVfsErrnoEROFS),
                     write_fd(fd, magic, sizeof(magic)));
    close_fd(fd);
    JARVIS_ASSERT_EQ(live_before, kernel::vfs_chan::vfs_chan_live_count());
    JARVIS_TEST_PASS();
#else
    JARVIS_TEST_PASS();
#endif
}

// Runmode: kernel
// Testidea: The per-open io token is exclusive across tasks.
// Input: main holds open_desc_op_enter on a shared fd, peer task reads.
// Expect: peer gets -EAGAIN, never data; after op_exit main reads fine.
// Depends: kernel::vfs::open_desc_op_enter/exit, two-task dispatch
JARVIS_TEST(vfs_chan_concurrent_shared_fd_serialization_deterministic,
            "PRE: vfs-srv PD live | POST: fds closed") {
#if CONFIG_VFS_SRV
    JARVIS_ASSERT(kernel::vfs_client::bind());
    TaskControlBlock *task = self_task();
    JARVIS_ASSERT(task != nullptr);
    const int fd = static_cast<int>(
        open_path("/tmp/qe517-cc", kernel::vfs::O_RDWR | kernel::vfs::O_CREAT));
    JARVIS_ASSERT(fd >= 0);
    uint8_t pattern[16];
    fill_pattern(pattern, sizeof(pattern), 3);
    JARVIS_ASSERT_EQ(static_cast<int64_t>(sizeof(pattern)),
                     write_fd(fd, pattern, sizeof(pattern)));
    JARVIS_ASSERT_EQ(0, seek_fd(fd, 0, kernel::vfs::SEEK_SET));
    kernel::cap::FileDescription *desc = fd_of(fd);
    JARVIS_ASSERT(desc != nullptr);
    const uint32_t open_id = desc->open_id;
    // Main task owns the exclusive op token.
    JARVIS_ASSERT(kernel::vfs::open_desc_op_enter(open_id, task->id,
                                         task->generation));
    g_peer_probe.desc = desc;
    g_peer_probe.read_rc = 0;
    g_peer_probe.ran = false;
    TaskControlBlock *peer = TaskControlBlock::create(
        []() {
            TaskControlBlock *peer_task = Scheduler::current_task();
            uint8_t buf[8] = {};
            g_peer_probe.read_rc = kernel::vfs_channel_client::read(
                *g_peer_probe.desc, *peer_task, buf, sizeof(buf));
            g_peer_probe.ran = true;
        },
        12, 10);
    JARVIS_ASSERT(peer != nullptr);
    {
        arch::IrqGuard guard;
        Scheduler::add_task(*peer);
    }
    kernel::test::yield_as(*peer);
    Scheduler::reschedule();
    kernel::test::wait_for_termination_safe(peer);
    Scheduler::set_current(*task);
    JARVIS_ASSERT(g_peer_probe.ran);
    JARVIS_ASSERT_EQ(-static_cast<int64_t>(kernel::vfs_srv::kVfsErrnoEAGAIN),
                     g_peer_probe.read_rc);
    kernel::test::terminate_if_live(peer);
    Scheduler::drain_zombie_list();
    kernel::vfs::OpenDescRelease rel =
        kernel::vfs::open_desc_op_exit(open_id, task->id, task->generation);
    JARVIS_ASSERT(!rel.last);
    // Token released: the same fd serves data again.
    uint8_t back[16] = {};
    JARVIS_ASSERT_EQ(static_cast<int64_t>(sizeof(back)),
                     read_fd(fd, back, sizeof(back)));
    JARVIS_ASSERT(bytes_equal(pattern, back, sizeof(pattern)));
    close_fd(fd);
    JARVIS_ASSERT_EQ(0, unlink_path("/tmp/qe517-cc", false));
    JARVIS_TEST_PASS();
#else
    JARVIS_TEST_PASS();
#endif
}

void register_vfs_chan_live_tests() {
    Logger::info("Registering VFS per-open channel live tests");
    JARVIS_REGISTER_TEST(vfs_chan_open_bind_zero_rpc);
    JARVIS_REGISTER_TEST(vfs_chan_io_order_isolation);
    JARVIS_REGISTER_TEST(vfs_chan_eof_bounds_chunk_short_transfer);
    JARVIS_REGISTER_TEST(vfs_chan_close_async_release);
    JARVIS_REGISTER_TEST(vfs_chan_dup_fork_share_semantics);
    JARVIS_REGISTER_TEST(vfs_chan_local_backend_fast_path);
    JARVIS_REGISTER_TEST(
        vfs_chan_concurrent_shared_fd_serialization_deterministic);
}

// Runmode: kernel
// Testidea: Open-create resolves/authorizes the parent and the OPEN reply
//           object identity is enforced (TOCTOU precondition).
// Input: create /tmp file, resolve it, open_meta with stale object ino and
//        with the real one; create a new path with stale parent ino.
// Expect: stale preconditions -EAGAIN with no PD handle leak (a correct
//         open succeeds afterwards); correct preconditions 0.
// Depends: vfs_srv_resolve, vfs_srv_open_meta, PD precondition checks
JARVIS_TEST(vfs_route_open_create_auth_toctou,
            "PRE: vfs-srv PD live | POST: file unlinked") {
#if CONFIG_VFS_SRV
    JARVIS_ASSERT(kernel::vfs_client::bind());
    const int fd = static_cast<int>(
        open_path("/tmp/qe517-tc", kernel::vfs::O_RDWR | kernel::vfs::O_CREAT));
    JARVIS_ASSERT(fd >= 0);
    uint8_t pattern[32];
    fill_pattern(pattern, sizeof(pattern), 13);
    JARVIS_ASSERT_EQ(static_cast<int64_t>(sizeof(pattern)),
                     write_fd(fd, pattern, sizeof(pattern)));
    close_fd(fd);
    kernel::vfs_srv::VfsResolveResult res{};
    JARVIS_ASSERT_EQ(0,
                     kernel::vfs_srv::vfs_srv_resolve(kernel::vfs_srv::VfsBackend::TMPFS,
                                              "/tmp/qe517-tc", res));
    JARVIS_ASSERT(res.object_ino != 0);
    kernel::vfs_srv::VfsOpenMeta meta{};
    // Stale object ino: the OPEN reply is rolled back and rejected.
    JARVIS_ASSERT_EQ(-static_cast<int64_t>(kernel::vfs_srv::kVfsErrnoEAGAIN),
                     kernel::vfs_srv::vfs_srv_open_meta(
                         kernel::vfs_srv::VfsBackend::TMPFS, "/tmp/qe517-tc", 0,
                         false, res.parent_ino, res.object_ino + 1, meta));
    JARVIS_ASSERT_EQ(0ULL, meta.handle);
    JARVIS_ASSERT_EQ(0, kernel::vfs_srv::vfs_srv_open_meta(
                            kernel::vfs_srv::VfsBackend::TMPFS, "/tmp/qe517-tc",
                            0, false, res.parent_ino, res.object_ino, meta));
    JARVIS_ASSERT(meta.handle != 0);
    JARVIS_ASSERT_EQ(0, kernel::vfs_srv::vfs_srv_close_async_task(meta.handle));
    // Create intent: a stale parent precondition must not create.
    kernel::vfs_srv::VfsResolveResult pres{};
    JARVIS_ASSERT_EQ(0,
                     kernel::vfs_srv::vfs_srv_resolve(kernel::vfs_srv::VfsBackend::TMPFS,
                                              "/tmp", pres));
    JARVIS_ASSERT_EQ(-static_cast<int64_t>(kernel::vfs_srv::kVfsErrnoEAGAIN),
                     kernel::vfs_srv::vfs_srv_open_meta(
                         kernel::vfs_srv::VfsBackend::TMPFS, "/tmp/qe517-tc-new",
                         kernel::vfs::O_CREAT, true, pres.object_ino + 1, 0, meta));
    kernel::vfs_srv::VfsResolveResult none{};
    JARVIS_ASSERT(kernel::vfs_srv::vfs_srv_resolve(kernel::vfs_srv::VfsBackend::TMPFS,
                                           "/tmp/qe517-tc-new",
                                           none) != 0);
    JARVIS_ASSERT_EQ(0, kernel::vfs_srv::vfs_srv_open_meta(
                            kernel::vfs_srv::VfsBackend::TMPFS, "/tmp/qe517-tc-new",
                            kernel::vfs::O_CREAT, true, pres.object_ino, 0, meta));
    JARVIS_ASSERT(meta.handle != 0);
    JARVIS_ASSERT_EQ(0, kernel::vfs_srv::vfs_srv_close_async_task(meta.handle));
    JARVIS_ASSERT_EQ(0, unlink_path("/tmp/qe517-tc", false));
    JARVIS_ASSERT_EQ(0, unlink_path("/tmp/qe517-tc-new", false));
    JARVIS_TEST_PASS();
#else
    JARVIS_TEST_PASS();
#endif
}

// Runmode: kernel
// Testidea: stat/readdir route across prefixes and mount roots.
// Input: stat /, /tmp, /proc/meminfo, /dev/null; readdir /tmp.
// Expect: real stats for PD backends; /dev is the kernel-local sentinel;
//         the created file shows up in readdir before end-of-dir.
// Depends: canonicalize prefix map, vfs_route_stat/readdir
JARVIS_TEST(vfs_route_stat_readdir_paths_mountroots,
            "PRE: vfs-srv PD live | POST: file unlinked") {
#if CONFIG_VFS_SRV
    JARVIS_ASSERT(kernel::vfs_client::bind());
    TaskControlBlock *task = self_task();
    JARVIS_ASSERT(task != nullptr);
    kernel::vfs::VfsStat st{};
    JARVIS_ASSERT_EQ(0, kernel::vfs_channel_client::stat(*task, "/", st));
    JARVIS_ASSERT_EQ(0, kernel::vfs_channel_client::stat(*task, "/tmp", st));
    JARVIS_ASSERT_EQ(0,
                     kernel::vfs_channel_client::stat(*task, "/proc/meminfo", st));
    JARVIS_ASSERT(st.st_size > 0);
    JARVIS_ASSERT_EQ(kernel::vfs_channel_client::kRouteKernelLocal,
                     kernel::vfs_channel_client::stat(*task, "/dev/null", st));
    const int fd = static_cast<int>(
        open_path("/tmp/qe517-rd", kernel::vfs::O_RDWR | kernel::vfs::O_CREAT));
    JARVIS_ASSERT(fd >= 0);
    close_fd(fd);
    const int dir_fd = static_cast<int>(open_path("/tmp", kernel::vfs::O_RDONLY));
    JARVIS_ASSERT(dir_fd >= 0);
    uint64_t pos = 0;
    bool found = false;
    uint64_t entries = 0;
    for (;;) {
        kernel::vfs::Dirent dent{};
        const int64_t rc =
            kernel::vfs_channel_client::readdir(*task, dir_fd, pos, dent);
        if (rc == 1) {
            break;
        }
        JARVIS_ASSERT_EQ(0, rc);
        JARVIS_ASSERT(entries < 64); // bounded: no runaway directory
        ++entries;
        if (__builtin_strcmp(dent.d_name, "qe517-rd") == 0) {
            found = true;
        }
    }
    JARVIS_ASSERT(found);
    close_fd(dir_fd);
    JARVIS_ASSERT_EQ(0, unlink_path("/tmp/qe517-rd", false));
    JARVIS_TEST_PASS();
#else
    JARVIS_TEST_PASS();
#endif
}

// Runmode: kernel
// Testidea: The control-plane staging claim is single-holder, fail-fast.
// Input: claim, second claim, control RPC while held, release, reclaim.
// Expect: second claim and the RPC -EAGAIN; claim_busy advances; after
//         release the RPC succeeds.
// Depends: vfs_srv_claim_or_busy/release, g_claim
JARVIS_TEST(vfs_route_concurrent_control_rpc_staging_claim,
            "PRE: vfs-srv PD live | POST: claim released") {
#if CONFIG_VFS_SRV
    JARVIS_ASSERT(kernel::vfs_client::bind());
    const kernel::vfs_srv::VfsRouteStats stats_before =
        kernel::vfs_client::route_stats();
    int64_t rc = 0;
    JARVIS_ASSERT(kernel::vfs_srv::vfs_srv_claim_or_busy(rc));
    JARVIS_ASSERT_EQ(0, rc);
    int64_t busy_rc = 0;
    const kernel::vfs_srv::VfsChanStats chan_before = kernel::vfs_chan::vfs_chan_stats();
    JARVIS_ASSERT(!kernel::vfs_srv::vfs_srv_claim_or_busy(busy_rc));
    JARVIS_ASSERT_EQ(-static_cast<int64_t>(kernel::vfs_srv::kVfsErrnoEAGAIN),
                     busy_rc);
    JARVIS_ASSERT(kernel::vfs_chan::vfs_chan_stats().rpc_claim_busy >
                  chan_before.rpc_claim_busy);
    kernel::vfs_srv::VfsResolveResult res{};
    JARVIS_ASSERT_EQ(-static_cast<int64_t>(kernel::vfs_srv::kVfsErrnoEAGAIN),
                     kernel::vfs_srv::vfs_srv_resolve(kernel::vfs_srv::VfsBackend::TMPFS,
                                              "/tmp", res));
    kernel::vfs_srv::vfs_srv_release_claim();
    JARVIS_ASSERT(kernel::vfs_srv::vfs_srv_claim_or_busy(rc));
    JARVIS_ASSERT_EQ(0, rc);
    kernel::vfs_srv::vfs_srv_release_claim();
    JARVIS_ASSERT_EQ(0, kernel::vfs_srv::vfs_srv_resolve(kernel::vfs_srv::VfsBackend::TMPFS,
                                                 "/tmp", res));
    JARVIS_ASSERT(kernel::vfs_client::route_stats().claim_busy >
                  stats_before.claim_busy);
    JARVIS_TEST_PASS();
#else
    JARVIS_TEST_PASS();
#endif
}

// Runmode: kernel
// Testidea: mkdir/rmdir/unlink route matrix (TMPFS only, mount roots).
// Input: mkdir/rmdir cycle, duplicate mkdir, rmdir of a missing dir,
//        mkdir/rmdir on "/", mkdir on FAT32, unlink on INITRD and /dev.
// Expect: typed errors: -EEXIST, -ENOENT, -EBUSY, -EROFS, kernel-local.
// Depends: vfs_route_mkdir/unlink, PD TMPFS namespace
JARVIS_TEST(vfs_route_mkdir_unlink_rmdir_backend_matrix,
            "PRE: vfs-srv PD live | POST: entries removed") {
#if CONFIG_VFS_SRV
    JARVIS_ASSERT(kernel::vfs_client::bind());
    TaskControlBlock *task = self_task();
    JARVIS_ASSERT(task != nullptr);
    JARVIS_ASSERT_EQ(0, kernel::vfs_channel_client::mkdir(*task, "/tmp/qe517-md",
                                                    0755));
    JARVIS_ASSERT_EQ(-static_cast<int64_t>(kernel::vfs_srv::kVfsErrnoEEXIST),
                     kernel::vfs_channel_client::mkdir(*task, "/tmp/qe517-md",
                                                0755));
    JARVIS_ASSERT_EQ(0,
                     unlink_path("/tmp/qe517-md", true));
    JARVIS_ASSERT_EQ(-static_cast<int64_t>(kernel::vfs_srv::kVfsErrnoENOENT),
                     unlink_path("/tmp/qe517-md", true));
    JARVIS_ASSERT_EQ(-static_cast<int64_t>(kernel::vfs_srv::kVfsErrnoEEXIST),
                     kernel::vfs_channel_client::mkdir(*task, "/", 0755));
    JARVIS_ASSERT_EQ(-static_cast<int64_t>(kernel::vfs_srv::kVfsErrnoEBUSY),
                     unlink_path("/", true));
    JARVIS_ASSERT_EQ(-static_cast<int64_t>(kernel::vfs_srv::kVfsErrnoEROFS),
                     kernel::vfs_channel_client::mkdir(*task, "/mnt/qe517", 0755));
    JARVIS_ASSERT_EQ(-static_cast<int64_t>(kernel::vfs_srv::kVfsErrnoEROFS),
                     unlink_path("/hey.c.elf", false));
    JARVIS_ASSERT_EQ(kernel::vfs_channel_client::kRouteKernelLocal,
                     unlink_path("/dev/null", false));
    const int fd = static_cast<int>(
        open_path("/tmp/qe517-uf", kernel::vfs::O_RDWR | kernel::vfs::O_CREAT));
    JARVIS_ASSERT(fd >= 0);
    close_fd(fd);
    JARVIS_ASSERT_EQ(0, unlink_path("/tmp/qe517-uf", false));
    JARVIS_ASSERT_EQ(-static_cast<int64_t>(kernel::vfs_srv::kVfsErrnoENOENT),
                     unlink_path("/tmp/qe517-uf", false));
    JARVIS_TEST_PASS();
#else
    JARVIS_TEST_PASS();
#endif
}

// Runmode: kernel
// Testidea: /dev stays kernel-local on every route entry point; kernel
//           tasks bypass vfsd authorization, while a REAL Ring-3 task takes
//           the user authorize path exactly once per path op (issue #739).
// Input: (a) open/stat/mkdir/unlink on /dev from the kernel test task;
//        (b) a user stub task issuing 3 routed STAT(/hey.c.elf) and 2
//        STAT(/dev/null) syscalls, then EXIT.
// Expect: (a) kRouteKernelLocal everywhere, auth_calls unchanged;
//         (b) block_calls +5 (one authorize IPC per op, /dev included via
//         the kernel fallback), auth_calls +10 (each request nests one
//         vfsd-side authorized stat), vfs_rpcs +12 and route stats +6
//         (routed ops only: /dev does zero PD RPC).
// Depends: is_dev_path early return, vfsd_authorize user/kernel split,
//          create_user + auto yield-stub page, vfs_srv_rpc counters
JARVIS_TEST(vfs_route_auth_nested_vfsd_and_devfs_kernel_local,
            "PRE: vfs-srv PD live | POST: none") {
#if CONFIG_VFS_SRV
    JARVIS_ASSERT(kernel::vfs_client::bind());
    TaskControlBlock *task = self_task();
    JARVIS_ASSERT(task != nullptr);
    const kernel::vfs_srv::VfsRouteStats stats_before =
        kernel::vfs_client::route_stats();
    kernel::vfs::VfsStat st{};
    JARVIS_ASSERT_EQ(kernel::vfs_channel_client::kRouteKernelLocal,
                     kernel::vfs_channel_client::open(*task, "/dev/null", 0));
    JARVIS_ASSERT_EQ(kernel::vfs_channel_client::kRouteKernelLocal,
                     kernel::vfs_channel_client::stat(*task, "/dev/tty", st));
    JARVIS_ASSERT_EQ(kernel::vfs_channel_client::kRouteKernelLocal,
                     kernel::vfs_channel_client::mkdir(*task, "/dev/qe517", 0755));
    JARVIS_ASSERT_EQ(kernel::vfs_channel_client::kRouteKernelLocal,
                     unlink_path("/dev/null", false));
    const kernel::vfs_srv::VfsRouteStats stats_after =
        kernel::vfs_client::route_stats();
    JARVIS_ASSERT_EQ(stats_before.auth_calls, stats_after.auth_calls);

    // ---- user-path half (#739): a real Ring-3 caller issues the ops ----
    const kernel::vfs_srv::VfsRouteStats user_before =
        kernel::vfs_client::route_stats();
    AuthProbe probe{};
    JARVIS_ASSERT(auth_probe_spawn(probe, kAuthProbeRoutedOps,
                                  kAuthProbeDevOps));
    Scheduler::reschedule();
    const AuthProbeResult joined = auth_probe_join(probe);
    const kernel::vfs_srv::VfsRouteStats user_after =
        kernel::vfs_client::route_stats();
    JARVIS_ASSERT(joined.terminated);
    JARVIS_ASSERT_EQ(0ULL, joined.exit_code);
    JARVIS_ASSERT_EQ(kAuthProbeDoneMagic, joined.done_magic);
    const uint64_t user_ops = kAuthProbeRoutedOps + kAuthProbeDevOps;
    Logger::info("S VFS auth user: ops=%lu block=%lu auth=%lu rpc=%lu "
                 "stats=%lu",
                 user_ops, user_after.block_calls - user_before.block_calls,
                 user_after.auth_calls - user_before.auth_calls,
                 user_after.vfs_rpcs - user_before.vfs_rpcs,
                 user_after.stats - user_before.stats);
    // One user-path authorize IPC per path op (routed AND /dev: the /dev
    // route is kernel-local, but the generic kernel fallback still asks
    // vfsd); each request nests exactly one vfsd-side stat, which is
    // authorized as a user task too (auth 2 per op, no block call for vfsd).
    JARVIS_ASSERT_EQ(user_before.block_calls + user_ops,
                     user_after.block_calls);
    JARVIS_ASSERT_EQ(user_before.auth_calls + 2 * user_ops,
                     user_after.auth_calls);
    // Routed ops: our RESOLVE+STAT RPC pair plus the same pair from the
    // vfsd-side nested stat = 4 per op.  /dev contributes ZERO: the route
    // returned kRouteKernelLocal before any PD RPC and the nested vfsd stat
    // also stayed on the kernel devfs path.
    JARVIS_ASSERT_EQ(user_before.vfs_rpcs + 4 * kAuthProbeRoutedOps,
                     user_after.vfs_rpcs);
    // Route per-op counter: only the routed ops (ours + nested) enter the
    // VFS-SRV route; /dev never does.
    JARVIS_ASSERT_EQ(user_before.stats + 2 * kAuthProbeRoutedOps,
                     user_after.stats);
    JARVIS_TEST_PASS();
#else
    JARVIS_TEST_PASS();
#endif
}

void register_vfs_route_live_tests() {
    Logger::info("Registering VFS route live tests");
    JARVIS_REGISTER_TEST(vfs_route_open_create_auth_toctou);
    JARVIS_REGISTER_TEST(vfs_route_stat_readdir_paths_mountroots);
    JARVIS_REGISTER_TEST(vfs_route_concurrent_control_rpc_staging_claim);
    JARVIS_REGISTER_TEST(vfs_route_mkdir_unlink_rmdir_backend_matrix);
    JARVIS_REGISTER_TEST(vfs_route_auth_nested_vfsd_and_devfs_kernel_local);
}

// Runmode: kernel
// Testidea: A bounded channel wait expires -EIO and a late completion is
//           discarded as stale, never consumed as the next op's reply.
// Input: open REMOTE file; stall the PD past kVfsChanWaitTicks; post a
//        late cpl; issue the next op.
// Expect: first op -EIO (wait_timeouts++), next op flushes, and a synthetic
//         stale completion is discarded before the real one lands.
// Depends: wait_for_cpl, try_consume_cpl_locked seq-first discard,
//          vfs_chan_test_stall_service/inject_stale_cpl
JARVIS_TEST(vfs_chan_fault_wait_timeout_and_late_cpl_discard,
            "PRE: vfs-srv PD live | POST: fd closed") {
#if CONFIG_VFS_SRV
    JARVIS_ASSERT(kernel::vfs_client::bind());
    const int fd = static_cast<int>(
        open_path("/tmp/qe517-wt", kernel::vfs::O_RDWR | kernel::vfs::O_CREAT));
    JARVIS_ASSERT(fd >= 0);
    uint8_t pattern[32];
    fill_pattern(pattern, sizeof(pattern), 51);
    JARVIS_ASSERT_EQ(static_cast<int64_t>(sizeof(pattern)),
                     write_fd(fd, pattern, sizeof(pattern)));
    JARVIS_ASSERT_EQ(0, seek_fd(fd, 0, kernel::vfs::SEEK_SET));
    kernel::vfs::OpenDescription *desc = kernel::vfs::open_desc_get(open_id_of(fd));
    JARVIS_ASSERT(desc != nullptr);
    const uint32_t slot = desc->chan_slot;
    const uint32_t gen = desc->chan_gen;
    // 1) Suppressed CHANNEL_SERVICE: the caller waits to the bounded
    //    timeout instead of being woken.
    const kernel::vfs_srv::VfsChanStats stats_stall = kernel::vfs_chan::vfs_chan_stats();
    kernel::vfs_chan::vfs_chan_test_stall_service(true);
    uint8_t buf[8] = {};
    const int64_t stalled_rc = read_fd(fd, buf, sizeof(buf));
    kernel::vfs_chan::vfs_chan_test_stall_service(false);
    JARVIS_ASSERT_EQ(-static_cast<int64_t>(kernel::vfs_srv::kVfsErrnoEIO),
                     stalled_rc);
    const kernel::vfs_srv::VfsChanStats stats_timeout = kernel::vfs_chan::vfs_chan_stats();
    JARVIS_ASSERT(stats_timeout.wait_timeouts > stats_stall.wait_timeouts);
    JARVIS_ASSERT(stats_timeout.pending_wakes > stats_stall.pending_wakes);
    // 2) The next op flushes the delayed wake and completes the request
    //    left published by the timeout.
    JARVIS_ASSERT_EQ(static_cast<int64_t>(sizeof(buf)),
                     read_fd(fd, buf, sizeof(buf)));
    JARVIS_ASSERT(bytes_equal(pattern, buf, sizeof(buf)));
    // 3) One synthetic stale completion (seq - 1) is consumed/discarded
    //    before the real completion of the next op.
    JARVIS_ASSERT(kernel::vfs_chan::vfs_chan_test_inject_stale_cpl(slot, gen));
    JARVIS_ASSERT_EQ(0, seek_fd(fd, 0, kernel::vfs::SEEK_SET));
    const kernel::vfs_srv::VfsChanStats stats_stale = kernel::vfs_chan::vfs_chan_stats();
    JARVIS_ASSERT_EQ(static_cast<int64_t>(sizeof(buf)),
                     read_fd(fd, buf, sizeof(buf)));
    JARVIS_ASSERT(bytes_equal(pattern, buf, sizeof(buf)));
    JARVIS_ASSERT(kernel::vfs_chan::vfs_chan_stats().stale_cpl_discards >
                  stats_stale.stale_cpl_discards);
    close_fd(fd);
    JARVIS_ASSERT_EQ(0, unlink_path("/tmp/qe517-wt", false));
    JARVIS_TEST_PASS();
#else
    JARVIS_TEST_PASS();
#endif
}

// Runmode: kernel
// Testidea: Revoking a channel wakes a blocked waiter with -EIO.
// Input: peer task blocked in a REMOTE ring wait (stalled service), then
//        PD death/revoke.
// Expect: waiter was registered; peer wakes with -EIO, not a hang;
//         identity restored, channel slot reclaimable.
// Depends: vfs_chan_on_pd_death, notify_of(slot), wait_for_cpl,
//          vfs_chan_test_stall_service/waiter_present
JARVIS_TEST(vfs_chan_fault_revoke_wakes_waiter_eio,
            "PRE: vfs-srv PD live | POST: fd closed") {
#if CONFIG_VFS_SRV
    JARVIS_ASSERT(kernel::vfs_client::bind());
    const int fd = static_cast<int>(
        open_path("/tmp/qe517-rw", kernel::vfs::O_RDWR | kernel::vfs::O_CREAT));
    JARVIS_ASSERT(fd >= 0);
    uint8_t pattern[16];
    fill_pattern(pattern, sizeof(pattern), 53);
    JARVIS_ASSERT_EQ(static_cast<int64_t>(sizeof(pattern)),
                     write_fd(fd, pattern, sizeof(pattern)));
    JARVIS_ASSERT_EQ(0, seek_fd(fd, 0, kernel::vfs::SEEK_SET));
    const WaitRevokeProbe probe = probe_revoke_while_waiting(fd, false);
    JARVIS_ASSERT(probe.waiter_seen);
    JARVIS_ASSERT(probe.ran);
    JARVIS_ASSERT_EQ(-static_cast<int64_t>(kernel::vfs_srv::kVfsErrnoEIO),
                     probe.peer_rc);
    close_fd(fd);
    JARVIS_ASSERT_EQ(0, unlink_path("/tmp/qe517-rw", false));
    JARVIS_TEST_PASS();
#else
    JARVIS_TEST_PASS();
#endif
}

// Runmode: kernel
// Testidea: PD death revokes an OPEN REMOTE channel; I/O fails typed and
//           the identity can be restored for the rest of the suite.
// Input: open REMOTE fd, capture PD identity, vfs_srv_on_pd_death.
// Expect: pd_deaths++, read -EIO, restore identity, reopen + read works.
// Depends: vfs_srv_on_pd_death, vfs_chan_on_pd_death, revoke cascade
JARVIS_TEST(vfs_chan_fault_pd_death_revoke_cascade,
            "PRE: vfs-srv PD live | POST: identity restored") {
#if CONFIG_VFS_SRV
    JARVIS_ASSERT(kernel::vfs_client::bind());
    const int fd = static_cast<int>(
        open_path("/tmp/qe517-rv", kernel::vfs::O_RDWR | kernel::vfs::O_CREAT));
    JARVIS_ASSERT(fd >= 0);
    uint8_t pattern[16];
    fill_pattern(pattern, sizeof(pattern), 17);
    JARVIS_ASSERT_EQ(static_cast<int64_t>(sizeof(pattern)),
                     write_fd(fd, pattern, sizeof(pattern)));
    JARVIS_ASSERT_EQ(0, seek_fd(fd, 0, kernel::vfs::SEEK_SET));
    const kernel::vfs_srv::VfsSrvIdentity ident =
        kernel::vfs_client::capture_identity();
    JARVIS_ASSERT(ident.pid != 0);
    JARVIS_ASSERT(ident.gen != 0);
    const kernel::vfs_srv::VfsChanStats stats_before = kernel::vfs_chan::vfs_chan_stats();
    kernel::vfs_client::on_pd_death(ident.pid, ident.gen);
    JARVIS_ASSERT(kernel::vfs_chan::vfs_chan_stats().pd_deaths >
                  stats_before.pd_deaths);
    uint8_t buf[16] = {};
    JARVIS_ASSERT_EQ(-static_cast<int64_t>(kernel::vfs_srv::kVfsErrnoEIO),
                     read_fd(fd, buf, sizeof(buf)));
    // Identity is suite state: restore it before leaving the test.
    kernel::vfs_client::restore_identity(ident);
    close_fd(fd);
    const int fd2 = static_cast<int>(open_path("/tmp/qe517-rv",
                                               kernel::vfs::O_RDWR));
    JARVIS_ASSERT(fd2 >= 0);
    JARVIS_ASSERT_EQ(0, seek_fd(fd2, 0, kernel::vfs::SEEK_SET));
    JARVIS_ASSERT_EQ(static_cast<int64_t>(sizeof(buf)),
                     read_fd(fd2, buf, sizeof(buf)));
    JARVIS_ASSERT(bytes_equal(pattern, buf, sizeof(pattern)));
    close_fd(fd2);
    JARVIS_ASSERT_EQ(0, unlink_path("/tmp/qe517-rv", false));
    JARVIS_TEST_PASS();
#else
    JARVIS_TEST_PASS();
#endif
}

// Runmode: kernel
// Testidea: A dying task unwinds only its own shared-fd/wait state; the
//           sibling keeps the channel OPEN and the slot is reusable.
// Input: (1) shared fd into a peer that exits; (2) peer blocked in a
//        channel wait, then killed.
// Expect: descriptor live count unchanged after peer teardown; main fd
//         still reads; task_died advances; after the last close a fresh
//         open succeeds.
// Depends: kernel::vfs::fd_share, task teardown fd_release, vfs_route_task_died,
//          vfs_chan_task_died, vfs_chan_test_stall_service/waiter_present
JARVIS_TEST(vfs_chan_fault_killed_waiter_slot_reuse,
            "PRE: vfs-srv PD live | POST: fds closed") {
#if CONFIG_VFS_SRV
    JARVIS_ASSERT(kernel::vfs_client::bind());
    TaskControlBlock *task = self_task();
    JARVIS_ASSERT(task != nullptr);
    const int fd = static_cast<int>(
        open_path("/tmp/qe517-kw", kernel::vfs::O_RDWR | kernel::vfs::O_CREAT));
    JARVIS_ASSERT(fd >= 0);
    uint8_t pattern[16];
    fill_pattern(pattern, sizeof(pattern), 23);
    JARVIS_ASSERT_EQ(static_cast<int64_t>(sizeof(pattern)),
                     write_fd(fd, pattern, sizeof(pattern)));
    JARVIS_ASSERT_EQ(0, seek_fd(fd, 0, kernel::vfs::SEEK_SET));
    const size_t desc_before = kernel::vfs::open_desc_live_count();
    TaskControlBlock *peer = TaskControlBlock::create([]() {}, 12, 10);
    JARVIS_ASSERT(peer != nullptr);
    const int peer_fd = peer->fd_table.alloc();
    JARVIS_ASSERT(peer_fd >= 0);
    kernel::vfs::fd_share(task->fd_table.fds[fd], peer->fd_table.fds[peer_fd]);
    JARVIS_ASSERT_EQ(desc_before, kernel::vfs::open_desc_live_count());
    {
        arch::IrqGuard guard;
        Scheduler::add_task(*peer);
    }
    kernel::test::yield_as(*peer);
    Scheduler::reschedule();
    kernel::test::wait_for_termination_safe(peer);
    Scheduler::set_current(*task);
    kernel::test::terminate_if_live(peer);
    Scheduler::drain_zombie_list();
    // Peer teardown released its reference only: sibling still OPEN.
    JARVIS_ASSERT_EQ(desc_before, kernel::vfs::open_desc_live_count());
    uint8_t back[16] = {};
    JARVIS_ASSERT_EQ(static_cast<int64_t>(sizeof(back)),
                     read_fd(fd, back, sizeof(back)));
    JARVIS_ASSERT(bytes_equal(pattern, back, sizeof(pattern)));
    close_fd(fd);
    JARVIS_ASSERT_EQ(desc_before - 1, kernel::vfs::open_desc_live_count());
    // Waiter half: a peer blocked in the channel wait is killed; the
    // teardown clears only its waiter state and the channel stays usable.
    const int fd3 = static_cast<int>(
        open_path("/tmp/qe517-kw3", kernel::vfs::O_RDWR | kernel::vfs::O_CREAT));
    JARVIS_ASSERT(fd3 >= 0);
    JARVIS_ASSERT_EQ(static_cast<int64_t>(sizeof(pattern)),
                     write_fd(fd3, pattern, sizeof(pattern)));
    JARVIS_ASSERT_EQ(0, seek_fd(fd3, 0, kernel::vfs::SEEK_SET));
    const WaitRevokeProbe probe = probe_revoke_while_waiting(fd3, true);
    JARVIS_ASSERT(probe.waiter_seen);
    JARVIS_ASSERT(probe.task_died_delta > 0);
    // Pending request from the killed waiter is flushed by the next op.
    JARVIS_ASSERT_EQ(static_cast<int64_t>(sizeof(back)),
                     read_fd(fd3, back, sizeof(back)));
    JARVIS_ASSERT(bytes_equal(pattern, back, sizeof(back)));
    close_fd(fd3);
    const int fd2 = static_cast<int>(
        open_path("/tmp/qe517-kw2", kernel::vfs::O_RDWR | kernel::vfs::O_CREAT));
    JARVIS_ASSERT(fd2 >= 0); // slot was reclaimed, not leaked
    close_fd(fd2);
    JARVIS_ASSERT_EQ(0, unlink_path("/tmp/qe517-kw", false));
    JARVIS_ASSERT_EQ(0, unlink_path("/tmp/qe517-kw2", false));
    JARVIS_ASSERT_EQ(0, unlink_path("/tmp/qe517-kw3", false));
    JARVIS_TEST_PASS();
#else
    JARVIS_TEST_PASS();
#endif
}

// Runmode: kernel
// Testidea: A failed service-wake send is retried on the next op (flush)
//           instead of losing the request.
// Input: inject one wake send failure, read, then read again.
// Expect: first read -EAGAIN with wake_send_failures/pending_wakes +1;
//         the next op flushes the pending wake and completes.
// Depends: send_service_wake, pending_wake_needed flush phase,
//          vfs_chan_test_inject_send_failure
JARVIS_TEST(vfs_chan_fault_wake_failure_flush_retry,
            "PRE: vfs-srv PD live | POST: fd closed") {
#if CONFIG_VFS_SRV
    JARVIS_ASSERT(kernel::vfs_client::bind());
    const int fd = static_cast<int>(
        open_path("/tmp/qe517-sf", kernel::vfs::O_RDWR | kernel::vfs::O_CREAT));
    JARVIS_ASSERT(fd >= 0);
    uint8_t pattern[16];
    fill_pattern(pattern, sizeof(pattern), 55);
    JARVIS_ASSERT_EQ(static_cast<int64_t>(sizeof(pattern)),
                     write_fd(fd, pattern, sizeof(pattern)));
    JARVIS_ASSERT_EQ(0, seek_fd(fd, 0, kernel::vfs::SEEK_SET));
    const kernel::vfs_srv::VfsChanStats stats_before = kernel::vfs_chan::vfs_chan_stats();
    kernel::vfs_chan::vfs_chan_test_inject_send_failure(1);
    uint8_t buf[8] = {};
    JARVIS_ASSERT_EQ(-static_cast<int64_t>(kernel::vfs_srv::kVfsErrnoEAGAIN),
                     read_fd(fd, buf, sizeof(buf)));
    const kernel::vfs_srv::VfsChanStats stats_failed = kernel::vfs_chan::vfs_chan_stats();
    JARVIS_ASSERT_EQ(stats_before.wake_send_failures + 1,
                     stats_failed.wake_send_failures);
    JARVIS_ASSERT_EQ(stats_before.pending_wakes + 1,
                     stats_failed.pending_wakes);
    // Flush: the pending request's wake goes out, then the new op runs.
    JARVIS_ASSERT_EQ(static_cast<int64_t>(sizeof(buf)),
                     read_fd(fd, buf, sizeof(buf)));
    JARVIS_ASSERT(bytes_equal(pattern, buf, sizeof(buf)));
    close_fd(fd);
    JARVIS_ASSERT_EQ(0, unlink_path("/tmp/qe517-sf", false));
    JARVIS_TEST_PASS();
#else
    JARVIS_TEST_PASS();
#endif
}

// Runmode: kernel
// Testidea: A failed channel mint rolls back the PD open handle exactly
//           once (no leak, no double close).
// Input: fill all 4 channel slots, 5th open fails, close one, reopen.
// Expect: 5th open -ENFILE; mint_failures++; the rollback CLOSE is served
//         by the PD (ops delta) and the reopen on the same file succeeds.
// Depends: vfs_chan_mint_remote ENFILE, vfs_route_open rollback close
JARVIS_TEST(vfs_chan_fault_open_failure_rollback_no_pd_handle_leak,
            "PRE: vfs-srv PD live | POST: fds closed") {
#if CONFIG_VFS_SRV
    JARVIS_ASSERT(kernel::vfs_client::bind());
    static const char *const kPaths[4] = {
        "/tmp/qe517-rb0", "/tmp/qe517-rb1", "/tmp/qe517-rb2",
        "/tmp/qe517-rb3"};
    int fds[4] = {-1, -1, -1, -1};
    for (uint32_t idx = 0; idx < 4; ++idx) {
        fds[idx] = static_cast<int>(
            open_path(kPaths[idx], kernel::vfs::O_RDWR | kernel::vfs::O_CREAT));
        JARVIS_ASSERT(fds[idx] >= 0);
    }
    JARVIS_ASSERT_EQ(kernel::vfs_srv::kVfsMaxChannels,
                     kernel::vfs_chan::vfs_chan_live_count());
    kernel::vfs_srv::VfsBackendStatus st{};
    JARVIS_ASSERT(kernel::vfs_srv::vfs_srv_backend_status(kernel::vfs_srv::VfsBackend::TMPFS,
                                                  st));
    const uint32_t ops_before = st.ops;
    const kernel::vfs_srv::VfsChanStats stats_before = kernel::vfs_chan::vfs_chan_stats();
    const kernel::vfs_srv::VfsRouteStats route_before =
        kernel::vfs_client::route_stats();
    const int fd5 = static_cast<int>(
        open_path("/tmp/qe517-rb4", kernel::vfs::O_RDWR | kernel::vfs::O_CREAT));
    JARVIS_ASSERT_EQ(-static_cast<int64_t>(kernel::vfs_srv::kVfsErrnoENFILE), fd5);
    JARVIS_ASSERT(kernel::vfs_chan::vfs_chan_stats().mint_failures >
                  stats_before.mint_failures);
    JARVIS_ASSERT(kernel::vfs_client::route_stats().rollbacks >
                  route_before.rollbacks);
    JARVIS_ASSERT(kernel::vfs_srv::vfs_srv_backend_status(kernel::vfs_srv::VfsBackend::TMPFS,
                                                  st));
    // Between the two status RPCs the PD served RESOLVE + OPEN + the
    // rollback CLOSE (+ this STATUS): >= 4 ops proves the close went out.
    JARVIS_ASSERT(st.ops >= ops_before + 4);
    close_fd(fds[0]);
    const int fd6 = static_cast<int>(open_path(kPaths[0], kernel::vfs::O_RDWR));
    JARVIS_ASSERT(fd6 >= 0);
    uint8_t pattern[24];
    fill_pattern(pattern, sizeof(pattern), 29);
    JARVIS_ASSERT_EQ(static_cast<int64_t>(sizeof(pattern)),
                     write_fd(fd6, pattern, sizeof(pattern)));
    JARVIS_ASSERT_EQ(0, seek_fd(fd6, 0, kernel::vfs::SEEK_SET));
    uint8_t back[24] = {};
    JARVIS_ASSERT_EQ(static_cast<int64_t>(sizeof(back)),
                     read_fd(fd6, back, sizeof(back)));
    JARVIS_ASSERT(bytes_equal(pattern, back, sizeof(pattern)));
    close_fd(fd6);
    for (uint32_t idx = 1; idx < 4; ++idx) {
        close_fd(fds[idx]);
    }
    for (uint32_t idx = 0; idx < 4; ++idx) {
        JARVIS_ASSERT_EQ(0, unlink_path(kPaths[idx], false));
    }
    JARVIS_ASSERT_EQ(0, unlink_path("/tmp/qe517-rb4", false));
    JARVIS_TEST_PASS();
#else
    JARVIS_TEST_PASS();
#endif
}

// Runmode: kernel
// Testidea: A revoke arriving while an op holds the slot defers reclaim
//           until the op pin drops, then the slot is reused.
// Input: peer blocked in a REMOTE op (active op_refs), PD death revoke.
// Expect: deferred_reclaims advances, no double release, fresh open works.
// Depends: op_refs/revoke_requested, deferred reclaim path,
//          vfs_chan_on_pd_death
JARVIS_TEST(vfs_chan_fault_revoke_vs_active_op_deferred_reuse,
            "PRE: vfs-srv PD live | POST: fd closed") {
#if CONFIG_VFS_SRV
    JARVIS_ASSERT(kernel::vfs_client::bind());
    const int fd = static_cast<int>(
        open_path("/tmp/qe517-dr", kernel::vfs::O_RDWR | kernel::vfs::O_CREAT));
    JARVIS_ASSERT(fd >= 0);
    uint8_t pattern[16];
    fill_pattern(pattern, sizeof(pattern), 57);
    JARVIS_ASSERT_EQ(static_cast<int64_t>(sizeof(pattern)),
                     write_fd(fd, pattern, sizeof(pattern)));
    JARVIS_ASSERT_EQ(0, seek_fd(fd, 0, kernel::vfs::SEEK_SET));
    const WaitRevokeProbe probe = probe_revoke_while_waiting(fd, false);
    JARVIS_ASSERT(probe.waiter_seen);
    JARVIS_ASSERT(probe.ran);
    JARVIS_ASSERT_EQ(-static_cast<int64_t>(kernel::vfs_srv::kVfsErrnoEIO),
                     probe.peer_rc);
    // Revoke hit a slot with op_refs != 0 in flight: deferred reclaim.
    JARVIS_ASSERT(probe.deferred_delta > 0);
    close_fd(fd);
    const int fd2 = static_cast<int>(
        open_path("/tmp/qe517-dr2", kernel::vfs::O_RDWR | kernel::vfs::O_CREAT));
    JARVIS_ASSERT(fd2 >= 0); // slot reclaimed, not leaked
    close_fd(fd2);
    JARVIS_ASSERT_EQ(0, unlink_path("/tmp/qe517-dr", false));
    JARVIS_ASSERT_EQ(0, unlink_path("/tmp/qe517-dr2", false));
    JARVIS_TEST_PASS();
#else
    JARVIS_TEST_PASS();
#endif
}

// Runmode: kernel
// Testidea: Teardown close is enqueue-only: a full 32-entry ring drops
//           with accounting and never issues IPC.
// Input: enqueue 32 teardown closes, then a 33rd.
// Expect: ring accepts 32 with zero drops; the 33rd increments close_drops;
//         close_drain_sends stays 0 (no IPC from teardown).
// Depends: vfs_srv_close_enqueue_teardown, enqueue_close_entry
JARVIS_TEST(vfs_chan_fault_teardown_close_no_ipc_full_ring,
            "PRE: vfs-srv PD live | POST: ring reset by isolation") {
#if CONFIG_VFS_SRV
    const kernel::vfs_srv::VfsRouteStats stats_before =
        kernel::vfs_client::route_stats();
    for (uint32_t idx = 0; idx < 32; ++idx) {
        kernel::vfs_srv::vfs_srv_close_enqueue_teardown(0x1000U + idx);
    }
    const kernel::vfs_srv::VfsRouteStats stats_full =
        kernel::vfs_client::route_stats();
    JARVIS_ASSERT_EQ(stats_before.close_drops, stats_full.close_drops);
    kernel::vfs_srv::vfs_srv_close_enqueue_teardown(0x2000U);
    const kernel::vfs_srv::VfsRouteStats stats_over =
        kernel::vfs_client::route_stats();
    JARVIS_ASSERT_EQ(stats_full.close_drops + 1, stats_over.close_drops);
    JARVIS_ASSERT_EQ(stats_before.close_drain_sends,
                     stats_over.close_drain_sends);
    JARVIS_TEST_PASS();
#else
    JARVIS_TEST_PASS();
#endif
}

void register_vfs_chan_fault_tests() {
    Logger::info("Registering VFS channel fault tests");
    JARVIS_REGISTER_TEST(vfs_chan_fault_wait_timeout_and_late_cpl_discard);
    JARVIS_REGISTER_TEST(vfs_chan_fault_revoke_wakes_waiter_eio);
    JARVIS_REGISTER_TEST(vfs_chan_fault_pd_death_revoke_cascade);
    JARVIS_REGISTER_TEST(vfs_chan_fault_killed_waiter_slot_reuse);
    JARVIS_REGISTER_TEST(vfs_chan_fault_wake_failure_flush_retry);
    JARVIS_REGISTER_TEST(
        vfs_chan_fault_open_failure_rollback_no_pd_handle_leak);
    JARVIS_REGISTER_TEST(vfs_chan_fault_revoke_vs_active_op_deferred_reuse);
    JARVIS_REGISTER_TEST(vfs_chan_fault_teardown_close_no_ipc_full_ring);
}

// Runmode: kernel
// Testidea: Epoch mismatch and a corrupted channel header both fail closed.
// Input: open REMOTE fd; bump the epoch; read. Then mint directly, corrupt
//        the header magic, and try CHANNEL_BIND.
// Expect: read -EIO after the epoch bump; bind rejected (never a silent
//         bind of a bad header); identity restorable.
// Depends: rings_ok/chan_header_ok epoch checks, PD CHANNEL_BIND validate
JARVIS_TEST(vfs_chan_epoch_mismatch_and_header_corruption_reject,
            "PRE: vfs-srv PD live | POST: identity restored") {
#if CONFIG_VFS_SRV
    JARVIS_ASSERT(kernel::vfs_client::bind());
    const int fd = static_cast<int>(
        open_path("/tmp/qe517-ep", kernel::vfs::O_RDWR | kernel::vfs::O_CREAT));
    JARVIS_ASSERT(fd >= 0);
    uint8_t pattern[16];
    fill_pattern(pattern, sizeof(pattern), 41);
    JARVIS_ASSERT_EQ(static_cast<int64_t>(sizeof(pattern)),
                     write_fd(fd, pattern, sizeof(pattern)));
    JARVIS_ASSERT_EQ(0, seek_fd(fd, 0, kernel::vfs::SEEK_SET));
    const kernel::vfs_srv::VfsSrvIdentity ident =
        kernel::vfs_client::capture_identity();
    const uint32_t epoch0 = kernel::vfs_srv::vfs_srv_epoch();
    JARVIS_ASSERT(epoch0 != 0);
    kernel::vfs_client::bump_epoch();
    JARVIS_ASSERT(kernel::vfs_srv::vfs_srv_epoch() != epoch0);
    uint8_t buf[16] = {};
    JARVIS_ASSERT_EQ(-static_cast<int64_t>(kernel::vfs_srv::kVfsErrnoEIO),
                     read_fd(fd, buf, sizeof(buf)));
    kernel::vfs_client::restore_identity(ident);
    JARVIS_ASSERT_EQ(epoch0, kernel::vfs_srv::vfs_srv_epoch());
    close_fd(fd);
    // Header corruption: the PD must refuse to bind a bad channel header.
    kernel::vfs_srv::VfsResolveResult res{};
    JARVIS_ASSERT_EQ(0, kernel::vfs_srv::vfs_srv_resolve(
                            kernel::vfs_srv::VfsBackend::TMPFS, "/tmp/qe517-ep",
                            res));
    kernel::vfs_srv::VfsOpenMeta meta{};
    JARVIS_ASSERT_EQ(0, kernel::vfs_srv::vfs_srv_open_meta(
                            kernel::vfs_srv::VfsBackend::TMPFS, "/tmp/qe517-ep",
                            0, false, res.parent_ino, res.object_ino, meta));
    JARVIS_ASSERT(meta.handle != 0);
    uint32_t slot = 0;
    uint32_t gen = 0;
    uint64_t phys = 0;
    JARVIS_ASSERT_EQ(0, kernel::vfs_srv::vfs_chan_mint_remote(
                            meta.handle, meta.size, meta.perms, slot, gen,
                            phys));
    JARVIS_ASSERT(phys != 0);
    auto *hdr = reinterpret_cast<kernel::vfs_srv::VfsChannelHeader *>(
        arch::HHDM_OFFSET + phys + kernel::vfs_srv::kVfsChanHdrOffset);
    JARVIS_ASSERT_EQ(kernel::vfs_srv::kVfsChannelMagic, hdr->magic);
    hdr->magic = 0;
    JARVIS_ASSERT(kernel::vfs_srv::vfs_chan_bind_remote(slot, gen) != 0);
    hdr->magic = kernel::vfs_srv::kVfsChannelMagic;
    (void)kernel::vfs_srv::vfs_chan_release(slot, gen);
    JARVIS_ASSERT_EQ(0, kernel::vfs_srv::vfs_srv_close_async_task(meta.handle));
    JARVIS_ASSERT_EQ(0, unlink_path("/tmp/qe517-ep", false));
    JARVIS_TEST_PASS();
#else
    JARVIS_TEST_PASS();
#endif
}

// Runmode: kernel
// Testidea: A PD restart bumps the epoch and a fresh-PD window drop makes
//           window-gated ops -ENOSYS while CHANNEL_SERVICE keeps working.
// Input: open REMOTE fd; drop the PD window; try RESOLVE/MKDIR and a channel
//        read; rebind; retry.  Then vfs_srv_on_restart + identity restore.
// Expect: window ops -ENOSYS after the drop, channel data still moves,
//         rebind remaps, restart bumps the epoch, identity restores.
// Depends: vfs_srv_test_drop_pd_window, VfsSrvOp::TEST_WINDOW_DROP,
//          vfs_srv_on_restart, epoch CAS, vfs_srv_bound_or_rebind
JARVIS_TEST(vfs_chan_epoch_restart_rebind_identity_restore,
            "PRE: vfs-srv PD live | POST: identity restored") {
#if CONFIG_VFS_SRV
    JARVIS_ASSERT(CONFIG_CAP_MAX_FRAME_MAPS >= 13);
    JARVIS_ASSERT(CONFIG_CAP_MAX_FRAME_MAPS <= 16);
    JARVIS_ASSERT(CONFIG_USER_SHM_VA_BASE +
                      CONFIG_CAP_MAX_FRAME_MAPS *
                          CONFIG_USER_SHM_REGION_SIZE <=
                  CONFIG_USER_THREAD_STACK_BASE);
    JARVIS_ASSERT(kernel::vfs_client::bind());
    const int fd = static_cast<int>(
        open_path("/tmp/qe517-rs", kernel::vfs::O_RDWR | kernel::vfs::O_CREAT));
    JARVIS_ASSERT(fd >= 0);
    uint8_t pattern[24];
    fill_pattern(pattern, sizeof(pattern), 43);
    JARVIS_ASSERT_EQ(static_cast<int64_t>(sizeof(pattern)),
                     write_fd(fd, pattern, sizeof(pattern)));
    JARVIS_ASSERT_EQ(0, seek_fd(fd, 0, kernel::vfs::SEEK_SET));
    // Fresh-PD shape: the PD window is gone.
    JARVIS_ASSERT(kernel::vfs_client::test_drop_pd_window());
    kernel::vfs_srv::VfsResolveResult res{};
    JARVIS_ASSERT_EQ(-static_cast<int64_t>(kernel::vfs_srv::kVfsErrnoENOSYS),
                     kernel::vfs_srv::vfs_srv_resolve(kernel::vfs_srv::VfsBackend::TMPFS,
                                              "/tmp", res));
    kernel::vfs_srv::VfsMutateResult mutated{};
    JARVIS_ASSERT_EQ(-static_cast<int64_t>(kernel::vfs_srv::kVfsErrnoENOSYS),
                     kernel::vfs_srv::vfs_srv_mkdir(kernel::vfs_srv::VfsBackend::TMPFS,
                                           "/tmp/qe517-wd", 0755, 0, 0,
                                           mutated));
    // CHANNEL_SERVICE (23) is excluded from the window gate: data on an
    // already-open channel still moves.
    uint8_t back[24] = {};
    JARVIS_ASSERT_EQ(static_cast<int64_t>(sizeof(back)),
                     read_fd(fd, back, sizeof(back)));
    JARVIS_ASSERT(bytes_equal(pattern, back, sizeof(pattern)));
    // Rebind remaps the window.
    JARVIS_ASSERT(kernel::vfs_client::bind());
    JARVIS_ASSERT_EQ(0, kernel::vfs_srv::vfs_srv_resolve(kernel::vfs_srv::VfsBackend::TMPFS,
                                                 "/tmp", res));
    // Restart shape: epoch bump, typed failure on the old channel, then
    // identity restore + rebind.
    const kernel::vfs_srv::VfsSrvIdentity ident =
        kernel::vfs_client::capture_identity();
    const uint32_t epoch0 = kernel::vfs_srv::vfs_srv_epoch();
    kernel::vfs_srv::vfs_srv_on_restart(ident.pid);
    JARVIS_ASSERT(kernel::vfs_srv::vfs_srv_epoch() != epoch0);
    JARVIS_ASSERT(kernel::vfs_srv::vfs_srv_alive());
    uint8_t buf[8] = {};
    JARVIS_ASSERT_EQ(0, seek_fd(fd, 0, kernel::vfs::SEEK_SET));
    const int64_t restart_rc = read_fd(fd, buf, sizeof(buf));
    JARVIS_ASSERT_FMT(restart_rc ==
                          -static_cast<int64_t>(kernel::vfs_srv::kVfsErrnoEIO),
                      "post-restart read rc=%ld", restart_rc);
    // Identity is suite state: restore before reclaiming the channel.
    kernel::vfs_client::restore_identity(ident);
    close_fd(fd);
    const int fd2 = static_cast<int>(
        open_path("/tmp/qe517-rs", kernel::vfs::O_RDWR));
    JARVIS_ASSERT(fd2 >= 0);
    uint8_t back2[24] = {};
    JARVIS_ASSERT_EQ(static_cast<int64_t>(sizeof(back2)),
                     read_fd(fd2, back2, sizeof(back2)));
    JARVIS_ASSERT(bytes_equal(pattern, back2, sizeof(back2)));
    close_fd(fd2);
    JARVIS_ASSERT_EQ(0, unlink_path("/tmp/qe517-rs", false));
    JARVIS_ASSERT_EQ(epoch0, kernel::vfs_srv::vfs_srv_epoch());
    JARVIS_TEST_PASS();
#else
    JARVIS_TEST_PASS();
#endif
}

void register_vfs_chan_epoch_tests() {
    Logger::info("Registering VFS channel epoch tests");
    JARVIS_REGISTER_TEST(vfs_chan_epoch_mismatch_and_header_corruption_reject);
    JARVIS_REGISTER_TEST(vfs_chan_epoch_restart_rebind_identity_restore);
}
