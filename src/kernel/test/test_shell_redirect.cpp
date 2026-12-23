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

/// @file test_shell_redirect.cpp
/// @brief Shell I/O redirection tests.

#include <test.hpp>
#include <logger.hpp>
#include <services/shell.hpp>
#include <kernel/log/console_client.hpp>

using namespace kernel;

namespace {

bool redirect_contains(const char *buf, const char *needle) {
    for (size_t i = 0; buf[i] != '\0'; ++i) {
        size_t j = 0;
        while (needle[j] != '\0' && buf[i + j] == needle[j]) {
            ++j;
        }
        if (needle[j] == '\0') {
            return true;
        }
    }
    return false;
}

} // namespace

// Runmode: kernel
// Testidea: Verifies shell redirect with echo > /dev/null diverts the
// command output into the redirect capture (never the outer stream).
// Input: Shell::execute("echo test > /dev/null") under an outer
// Terminal capture.
// Expect: Outer capture holds no "test" (diverted to the redirect
// target); the capture machinery still round-trips afterwards.
// Depends: service::Shell, service::Terminal
JARVIS_TEST(shell_redirect_to_devnull, "PRE: vfsd, iocd | POST: none") {
    char cap[256] = {};
    kernel::console_client::capture_begin(cap, sizeof(cap));
    service::Shell::execute("echo test > /dev/null");
    kernel::console_client::capture_end();
    JARVIS_ASSERT(!redirect_contains(cap, "test"));
    char after[64] = {};
    kernel::console_client::capture_begin(after, sizeof(after));
    kernel::console_client::write("ALIVE");
    kernel::console_client::capture_end();
    JARVIS_ASSERT(redirect_contains(after, "ALIVE"));
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: Verifies shell redirect with no target is handled
// gracefully: ">" without a following word is not a redirect, so
// echo prints its words literally.
// Input: Shell::execute("echo test >") under a Terminal capture.
// Expect: Capture holds "test" and the literal ">"; no crash, no
// file write, capture machinery intact.
// Depends: service::Shell
JARVIS_TEST(shell_redirect_no_target, "PRE: vfsd, iocd | POST: none") {
    char cap[256] = {};
    kernel::console_client::capture_begin(cap, sizeof(cap));
    service::Shell::execute("echo test >");
    kernel::console_client::capture_end();
    JARVIS_ASSERT(redirect_contains(cap, "test"));
    JARVIS_ASSERT(redirect_contains(cap, ">"));
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: Verifies the redirect parser only diverts known commands:
// an unknown command keeps its "Unknown command" report on the
// normal output path even with a redirect suffix, while a known
// command's output is captured away.
// Input: Shell::execute("garbing > /dev/null") then
// Shell::execute("echo HELLO > /dev/null"), each under a capture.
// Expect: Unknown-command report visible with the command name;
// echo output diverted (no "HELLO" outside).
// Depends: service::Shell
JARVIS_TEST(shell_redirect_capture_output, "PRE: vfsd, iocd | POST: none") {
    char cap[256] = {};
    kernel::console_client::capture_begin(cap, sizeof(cap));
    service::Shell::execute("garbing > /dev/null");
    kernel::console_client::capture_end();
    JARVIS_ASSERT(redirect_contains(cap, "Unknown"));
    JARVIS_ASSERT(redirect_contains(cap, "garbing"));
    char cap2[256] = {};
    kernel::console_client::capture_begin(cap2, sizeof(cap2));
    service::Shell::execute("echo HELLO > /dev/null");
    kernel::console_client::capture_end();
    JARVIS_ASSERT(!redirect_contains(cap2, "HELLO"));
    JARVIS_TEST_PASS();
}

void register_shell_redirect_tests() {
    Logger::info("Registering shell redirect tests");
    JARVIS_REGISTER_TEST(shell_redirect_to_devnull);
    JARVIS_REGISTER_TEST(shell_redirect_no_target);
    JARVIS_REGISTER_TEST(shell_redirect_capture_output);
}
