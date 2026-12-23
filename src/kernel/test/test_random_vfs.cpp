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

/// @file test_random_vfs.cpp
/// @brief /dev/random special-fd tests (#476 S5-A: DEV_RANDOM FdKind
///        replaces the retired devfs Vnode).

#include <test.hpp>
#include <logger.hpp>
#include <kernel/cap/fd_table.hpp>
#include <kernel/ipc/vfs_types.hpp>

using namespace kernel;
using namespace kernel::vfs;

// Runmode: kernel
// Testidea: /dev/random is a character-device special descriptor.
// Input: fd_install_special(DEV_RANDOM) + fd_local_fstat.
// Expect: fstat reports S_IFCHR with size 0.
// Depends: cap/fd_table.hpp special-fd semantics
JARVIS_TEST(dev_random_resolve, "PRE: none | POST: none") {
    cap::FdTable table;
    const int fd = table.alloc();
    JARVIS_ASSERT(fd >= 0);
    cap::fd_install_special(table.fds[fd], cap::FdKind::DEV_RANDOM,
                            O_RDONLY);
    VfsStat st{};
    const bool ok = cap::fd_local_fstat(table, fd, st);
    table.free_err(fd);
    JARVIS_ASSERT(ok);
    JARVIS_ASSERT((st.st_mode & S_IFCHR) != 0);
    JARVIS_ASSERT_EQ(static_cast<uint64_t>(0), st.st_size);
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: Reading from a DEV_RANDOM special fd returns non-zero bytes.
// Input: fd_special_read on DEV_RANDOM descriptor, 256-byte buffer.
// Expect: Returns 256 bytes, buffer not all-zero or all-FF.
// Depends: cap::fd_special_read(DEV_RANDOM)
JARVIS_TEST(dev_random_read, "PRE: none | POST: none") {
    cap::FdTable table;
    const int fd = table.alloc();
    JARVIS_ASSERT(fd >= 0);
    cap::fd_install_special(table.fds[fd], cap::FdKind::DEV_RANDOM,
                            O_RDONLY);
    uint8_t buf[256] = {};
    int64_t nread = cap::fd_special_read(table.fds[fd], buf, sizeof(buf));
    table.free_err(fd);
    JARVIS_ASSERT_EQ(static_cast<int64_t>(sizeof(buf)), nread);

    bool all_zero = true;
    bool all_ff = true;
    for (size_t i = 0; i < sizeof(buf); ++i) {
        if (buf[i] != 0)
            all_zero = false;
        if (buf[i] != 0xFF)
            all_ff = false;
    }
    JARVIS_ASSERT_FMT(!all_zero, "read /dev/random returned %zu zero bytes",
                      sizeof(buf));
    JARVIS_ASSERT_FMT(!all_ff, "read /dev/random returned %zu 0xFF bytes",
                      sizeof(buf));
    JARVIS_TEST_PASS();
}

void register_random_vfs_tests() {
    Logger::info("Registering /dev/random VFS tests");
    JARVIS_REGISTER_TEST(dev_random_resolve);
    JARVIS_REGISTER_TEST(dev_random_read);
}
