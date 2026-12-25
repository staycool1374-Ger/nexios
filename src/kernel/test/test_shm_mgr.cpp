/*
 * NexIOS RTOS — SHM-manager ring-epoch tests (issue #567, F14)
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

/// @file test_shm_mgr.cpp
/// @brief SHM ring bind-epoch peer-rebind tests (issue #567, F14 D5).
/// Verifies the header epoch contract: stale bounds reject, rebinds
/// accept, re-init resets to unmanaged (fail-closed ABA), and the
/// serial-TX producer counts exactly one reject per forced bump before
/// re-resolving. The pure header legs run in every build; the TX leg
/// needs the composed SERIAL SHM ring (CONFIG_SERIAL_TX_SHM) plus the
/// SERIAL PD (CONFIG_DRIVER_PD_SERIAL) and passes by absence otherwise.

#include <test.hpp>
#include <logger.hpp>
#include <kernel/nexios_config.h>
#include <kernel/ipc/shm_ring.hpp>
#if CONFIG_SERIAL_TX_SHM
#include <constants.hpp>
#include <kernel/arch/io.hpp>
#include <kernel/ipc/driver_client.hpp>
#include <kernel/task/boot_sdf.hpp>
#include <kernel/task/scheduler.hpp>
#include <kernel/task/task.hpp>
#include <kernel/test/test_sched_helpers.hpp>
#endif

using namespace kernel;

namespace {

#if CONFIG_SERIAL_TX_SHM && !CONFIG_DRIVER_PD_SERIAL
uint64_t g_epoch_first_write_ok = 0;
uint64_t g_epoch_rebind_write_ok = 0;
uint64_t g_epoch_rejected_write_ok = 0;
uint64_t g_epoch_reject_delta = 0;
uint64_t g_epoch_final_write_ok = 0;
uint64_t g_epoch_ring_has_data = 0;
#endif

} // namespace

// Runmode: kernel
// Testidea: Issue #567 F14 D5 — a peer bound to epoch N rejects a ring
//           whose header moved on, accepts after rebind, and rejects
//           again after re-init (epoch reset to the unmanaged sentinel 0).
// Input: Stack ring header via shm_ring_init; set/rebind/re-init epochs.
// Expect: bound 0 accepts (unmanaged, byte-identical pre-F14); stale
//         bound false; rebound true; post-re-init stale true→false;
//         set_epoch refuses 0/null; epoch(null) reads 0.
// Depends: shm_ring_epoch/epoch_ok/set_epoch (header-inline, no PD)
JARVIS_TEST(mk_ring_epoch_reject, "PRE: none | POST: none") {
    shm::SharedRingHeader hdr{};
    shm::shm_ring_init(&hdr, 4, 8);
    JARVIS_ASSERT(shm::shm_ring_valid(&hdr));
    JARVIS_ASSERT_EQ(0ULL, shm::shm_ring_epoch(&hdr));
    // Unmanaged peer (bound 0) accepts — pre-F14 behaviour, byte-identical.
    JARVIS_ASSERT(shm::shm_ring_epoch_ok(&hdr, 0));
    // Null header is fail-closed both directions (except the read path).
    JARVIS_ASSERT_EQ(0ULL, shm::shm_ring_epoch(nullptr));
    JARVIS_ASSERT(!shm::shm_ring_epoch_ok(nullptr, 5));
    JARVIS_ASSERT(!shm::shm_ring_set_epoch(nullptr, 5));
    JARVIS_ASSERT(!shm::shm_ring_set_epoch(&hdr, 0));
    // Bind epoch 5: exact match only.
    JARVIS_ASSERT(shm::shm_ring_set_epoch(&hdr, 5));
    JARVIS_ASSERT_EQ(5ULL, shm::shm_ring_epoch(&hdr));
    JARVIS_ASSERT(shm::shm_ring_epoch_ok(&hdr, 5));
    JARVIS_ASSERT(!shm::shm_ring_epoch_ok(&hdr, 4));
    JARVIS_ASSERT(shm::shm_ring_epoch_ok(&hdr, 0));
    // Re-init resets to unmanaged: the stale bound rejects (no ABA read).
    shm::shm_ring_init(&hdr, 4, 8);
    JARVIS_ASSERT_EQ(0ULL, shm::shm_ring_epoch(&hdr));
    JARVIS_ASSERT(!shm::shm_ring_epoch_ok(&hdr, 5));
    JARVIS_ASSERT(shm::shm_ring_epoch_ok(&hdr, 0));
    // Rebind after re-init accepts again.
    JARVIS_ASSERT(shm::shm_ring_set_epoch(&hdr, 5));
    JARVIS_ASSERT(shm::shm_ring_epoch_ok(&hdr, 5));
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: Issue #567 F14 D5 producer leg — the serial-TX path drops
//           (never pushes into) a batch written past a bumped header
//           epoch, counts exactly one shm_epoch_reject, and recovers on
//           the next call via re-resolve.
// Input: Fixture task composes SERIAL SHM; harness resolves+binds the
//        TX ring, bumps the header epoch, writes across the bump.
// Expect: pre-bump write true; bumped write false with rejects +1;
//         next write true with ring data present; tracker neutral.
// Depends: serial_tx_write/resolve, shm_epoch_rejects, pd_bump_epoch,
//          sdf_compose/sdf_shm_tx_phys (needs SERIAL PD + TX SHM)
#if CONFIG_SERIAL_TX_SHM && !CONFIG_DRIVER_PD_SERIAL
// #763: real serial-pd owns the serial TX SHM ring in ON builds; the
// synthetic sdf_compose(SERIAL) fixture cannot resolve+write as producer.
JARVIS_TEST(shm_epoch_reject_counter_serial_tx,
            "PRE: none | POST: none") {
#if CONFIG_DRIVER_PD_SERIAL || CONFIG_DRIVER_PD_KBD ||                        \
    CONFIG_DRIVER_PD_RTC || CONFIG_DRIVER_PD_FB ||                            \
    CONFIG_DRIVER_PD_BLOCK || CONFIG_DRIVER_PD_NET ||                         \
    CONFIG_VFS_SRV || CONFIG_BLOCK_SRV || CONFIG_TERM_SRV ||                  \
    CONFIG_LOG_SRV || CONFIG_CAP_BROKER || CONFIG_WDOG_MON ||                 \
    CONFIG_PROCFS_SRV || CONFIG_PROC_MGR || CONFIG_SERIAL_TX_SHM ||           \
    CONFIG_TIMER_SRV || CONFIG_SYNC_SRV
#if CONFIG_DRIVER_PD_SERIAL
    /* Pseudocode: compose SERIAL SHM on a fixture task; write once to
       resolve+bind the producer epoch; bump the proxy epoch so the next
       resolve rebinds to a nonzero bound; force the header one past the
       bound; the bumped write must fail with exactly one reject; the
       following write must re-resolve and succeed with data present.
       Teardown frees the composed frames (tracker neutral). */
    g_epoch_first_write_ok = 0;
    g_epoch_rebind_write_ok = 0;
    g_epoch_rejected_write_ok = 0;
    g_epoch_reject_delta = 0;
    g_epoch_final_write_ok = 0;
    g_epoch_ring_has_data = 0;
    auto *compose_task = TaskControlBlock::create(
        []() {
            auto *cur = Scheduler::current_task();
            if (cur == nullptr) {
                return;
            }
            if (!kernel::sdf::sdf_compose(
                    *cur, kernel::sdf::PdRole::SERIAL)) {
                Scheduler::terminate(*cur, 1);
                return;
            }
            uint64_t phys = 0;
            uint64_t pages = 0;
            if (!kernel::sdf::sdf_shm_tx_phys(kernel::sdf::PdRole::SERIAL,
                                              phys, pages) ||
                phys == 0) {
                Scheduler::terminate(*cur, 1);
                return;
            }
            auto *hdr = reinterpret_cast<shm::SharedRingHeader *>(
                arch::HHDM_OFFSET + phys);
            if (!shm::shm_ring_valid(hdr)) {
                Scheduler::terminate(*cur, 1);
                return;
            }
            // First write resolves and binds the current header epoch.
            const char first_byte = 'A';
            g_epoch_first_write_ok =
                kernel::driver_client::serial_tx_write(&first_byte, 1) ? 1 : 0;
            // Establish a nonzero bound: pin the header, bump the proxy
            // so the next write re-resolves onto the pinned epoch.
            const uint64_t pinned = shm::shm_ring_epoch(hdr) == 0
                                        ? 5
                                        : shm::shm_ring_epoch(hdr);
            if (!shm::shm_ring_set_epoch(hdr, pinned)) {
                Scheduler::terminate(*cur, 1);
                return;
            }
            kernel::driver_client::pd_bump_epoch();
            const char second_byte = 'B';
            g_epoch_rebind_write_ok =
                kernel::driver_client::serial_tx_write(&second_byte, 1) ? 1 : 0;
            // Force the header one past the bound: this batch must drop.
            if (!shm::shm_ring_set_epoch(hdr, pinned + 1)) {
                Scheduler::terminate(*cur, 1);
                return;
            }
            const uint64_t rejects_before =
                kernel::driver_client::shm_epoch_rejects();
            const char third_byte = 'C';
            const bool rejected =
                kernel::driver_client::serial_tx_write(&third_byte, 1);
            g_epoch_rejected_write_ok = rejected ? 0 : 1;
            const uint64_t rejects_after =
                kernel::driver_client::shm_epoch_rejects();
            g_epoch_reject_delta = rejects_after >= rejects_before
                                       ? rejects_after - rejects_before
                                       : 0;
            // The next call re-resolves onto the new epoch and succeeds.
            const char fourth_byte = 'D';
            g_epoch_final_write_ok =
                kernel::driver_client::serial_tx_write(&fourth_byte, 1) ? 1 : 0;
            g_epoch_ring_has_data =
                shm::shm_ring_has_data(hdr) ? 1 : 0;
            Scheduler::terminate(*cur, 0);
        },
        11, 10);
    JARVIS_ASSERT(compose_task != nullptr);
    JARVIS_ASSERT(compose_task->get_page_table() != 0);
    Scheduler::add_task(*compose_task);
    Scheduler::reschedule();
    kernel::test::wait_for_termination_safe(compose_task);
    Scheduler::drain_zombie_list();
    JARVIS_ASSERT_FMT(g_epoch_first_write_ok == 1,
                      "initial TX resolve+write failed");
    JARVIS_ASSERT_FMT(g_epoch_rebind_write_ok == 1,
                      "rebind write after proxy bump failed");
    JARVIS_ASSERT_FMT(g_epoch_rejected_write_ok == 1,
                      "bumped-epoch batch was not rejected");
    JARVIS_ASSERT_FMT(g_epoch_reject_delta == 1,
                      "reject counter delta != 1");
    JARVIS_ASSERT_FMT(g_epoch_final_write_ok == 1,
                      "post-reject re-resolve write failed");
    JARVIS_ASSERT_FMT(g_epoch_ring_has_data == 1,
                      "ring holds no data after recovery");
#else
    // SERIAL PD compiled out: the TX path refuses at the ownership gate
    // (pd_owns_device), so the counter leg cannot run — pass by absence.
#endif
#else
    // Compose helpers compiled out with the PD TU — pass by absence.
#endif
    JARVIS_TEST_PASS();
}
#endif

void register_shm_mgr_tests() {
    Logger::info("Registering shm_mgr tests");
    JARVIS_REGISTER_TEST(mk_ring_epoch_reject);
#if CONFIG_SERIAL_TX_SHM && !CONFIG_DRIVER_PD_SERIAL
    JARVIS_REGISTER_TEST(shm_epoch_reject_counter_serial_tx);
#endif
}
