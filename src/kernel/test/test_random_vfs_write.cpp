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

/// @file test_random_vfs_write.cpp
/// @brief /dev/random special-fd write tests (#476 S5-A: DEV_RANDOM
///        FdKind replaces the retired devfs Vnode; write is a no-op that
///        echoes the requested count).

#include <test.hpp>
#include <logger.hpp>
#include <kernel/cap/fd_table.hpp>
#include <kernel/ipc/vfs_types.hpp>

using namespace kernel;
using namespace kernel::vfs;

// Runmode: kernel
// Testidea: Writing to a DEV_RANDOM special fd returns the byte count.
// Input: fd_special_write on DEV_RANDOM descriptor with 128-byte buffer.
// Expect: Returns 128 (write is a no-op that echoes count).
// Depends: cap::fd_install_special(DEV_RANDOM), fd_special_write
JARVIS_TEST(dev_random_write, "PRE: none | POST: none") {
    cap::FdTable table;
    const int fd = table.alloc();
    JARVIS_ASSERT(fd >= 0);
    cap::fd_install_special(table.fds[fd], cap::FdKind::DEV_RANDOM,
                            O_WRONLY);
    uint8_t buf[128] = {42};
    int64_t written =
        cap::fd_special_write(table.fds[fd], buf, sizeof(buf));
    table.free_err(fd);
    JARVIS_ASSERT_EQ(static_cast<int64_t>(sizeof(buf)), written);
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: Writing zero bytes to DEV_RANDOM returns zero.
// Input: fd_special_write on DEV_RANDOM with count=0.
// Expect: Returns 0.
JARVIS_TEST(dev_random_write_zero, "PRE: none | POST: none") {
    cap::FdTable table;
    const int fd = table.alloc();
    JARVIS_ASSERT(fd >= 0);
    cap::fd_install_special(table.fds[fd], cap::FdKind::DEV_RANDOM,
                            O_WRONLY);
    int64_t written = cap::fd_special_write(table.fds[fd], nullptr, 0);
    table.free_err(fd);
    JARVIS_ASSERT_EQ(0LL, written);
    JARVIS_TEST_PASS();
}

void register_random_vfs_write_tests() {
    Logger::info("Registering /dev/random VFS write tests");
    JARVIS_REGISTER_TEST(dev_random_write);
    JARVIS_REGISTER_TEST(dev_random_write_zero);
}
