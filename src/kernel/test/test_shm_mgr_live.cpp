/*
 * NexIOS RTOS — SHM-manager live contract tests (issue #567, F14)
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

/// @file test_shm_mgr_live.cpp
/// @brief shm_mgr_live class (issue #567): 8-test kernel↔PD contract —
/// BIND/LOOPBACK echo, GRANT round-trip, ENFORCE deny, RPC bound,
/// PD-restart FALLBACK-2 with ring epochs unchanged, owner-death bump,
/// revoke bump, max-rings no-leak. Registered unconditionally: OFF legs
/// PASS by construction (each body is CONFIG_SHM_MGR-guarded), ON legs
/// drive the live PD from a dedicated -DCONFIG_SHM_MGR=1 builddir (see
/// nexios_config.h ON recipe; never reconfigure build/meson-<arch>).
/// The grant cache + ring registry are kernel .bss and are not
/// snapshot-restored — every body calls snapshot_reset() at entry.

#include <test.hpp>
#include <logger.hpp>
#include <kernel/nexios_config.h>
#if CONFIG_SHM_MGR
#include <constants.hpp>
#include <kernel/daemon/daemon_mgr.hpp>
#include <kernel/driver/driver_pds.hpp>
#include <kernel/ipc/ipc.hpp>
#include <kernel/ipc/ipc_boot.hpp>
#include <kernel/ipc/shm_mgr.hpp>
#include <kernel/ipc/shm_ring.hpp>
#include <kernel/memory/pmm.hpp>
#include <kernel/task/scheduler.hpp>
#include <kernel/task/task.hpp>
#endif
#include <kernel/arch/io.hpp>
#include <kernel/test/test_sched_helpers.hpp>

using namespace kernel;

namespace {

#if CONFIG_SHM_MGR
#include <string.hpp>

bool shm_serving() {
    return shm::shm_mgr::alive();
}

uint32_t owner_id_of(TaskControlBlock *task) {
    return static_cast<uint32_t>(task->id);
}

// Establish a serving manager. The ON-build PD is boot-spawned, so a
// snapshot_reset() proxy wipe leaves a healthy-but-unpinned daemon:
// ensure_running alone would no-op (no fresh pid cell, no new READY).
// Adopt instead of killing: pin the live daemon entry pid into the
// proxy cell, then BIND-handshake (the server adopts a newer epoch,
// the reply identity proves the channel — no inbox pulse needed).
// Only when no live entry exists, spawn on demand and handshake.
bool ensure_shm_serving() {
    auto *self = Scheduler::current_task();
    if (self == nullptr) {
        return false;
    }
    for (int idx = 0; idx < 16; ++idx) {
        kernel::Message stale{};
        if (self->msg_queue.probe_pop(stale) !=
            kernel::MessageQueue::QueueProbe::Consumed) {
            break;
        }
    }
    for (uint64_t entry_idx = 0;
         entry_idx < daemon::entry_count(); ++entry_idx) {
        const daemon::DaemonEntry &entry =
            daemon::get_entry(entry_idx);
        if (entry.name == nullptr ||
            strcmp(entry.name, "shm-mgr") != 0) {
            continue;
        }
        if (entry.pid == 0) {
            break;
        }
        auto *srv = Scheduler::find_task(entry.pid);
        if (srv == nullptr ||
            srv->state == TaskState::TERMINATED ||
            srv->state == TaskState::REAPED) {
            break;
        }
        shm::shm_mgr::set_pid(entry.pid);
        break;
    }
    if (!shm_serving()) {
        daemon::ensure_running("shm-mgr");
    }
    if (!shm_serving()) {
        return false;
    }
    auto *cur = Scheduler::current_task();
    if (cur == nullptr) {
        return false;
    }
    shm::shm_mgr::ShmRpc bind{};
    bind.op =
        static_cast<uint8_t>(shm::shm_mgr::ShmMgrOp::BIND);
    bind.owner_id = owner_id_of(cur);
    bind.owner_gen = cur->generation;
    bind.epoch = shm::shm_mgr::epoch();
    shm::shm_mgr::ShmRpc bind_reply{};
    return shm::shm_mgr::rpc(bind, bind_reply);
}
#endif

} // namespace

// Runmode: kernel
// Testidea: Issue #567 F14 — BIND adopts the epoch and LOOPBACK echoes
//           the payload with a validated identity (server/pid/epoch).
// Input: ON leg: reset, ensure serving, BIND rpc, LOOPBACK rpc.
// Expect: both rpc true, status 0, echo arg0 intact, epoch current.
// Depends: shm_mgr rpc identity check, shm-mgr PD BIND/LOOPBACK
JARVIS_TEST(shm_mgr_bind_loopback_echo, "PRE: none | POST: none") {
#if CONFIG_SHM_MGR
    shm::shm_mgr::snapshot_reset();
    JARVIS_ASSERT(ensure_shm_serving());
    auto *cur = Scheduler::current_task();
    JARVIS_ASSERT(cur != nullptr);
    shm::shm_mgr::ShmRpc bind_req{};
    bind_req.op =
        static_cast<uint8_t>(shm::shm_mgr::ShmMgrOp::BIND);
    bind_req.owner_id = owner_id_of(cur);
    bind_req.owner_gen = cur->generation;
    bind_req.epoch = shm::shm_mgr::epoch();
    shm::shm_mgr::ShmRpc bind_reply{};
    JARVIS_ASSERT(shm::shm_mgr::rpc(bind_req, bind_reply));
    JARVIS_ASSERT_EQ(0, static_cast<int64_t>(
                            static_cast<int16_t>(bind_reply.status)));
    shm::shm_mgr::ShmRpc loop_req{};
    loop_req.op =
        static_cast<uint8_t>(shm::shm_mgr::ShmMgrOp::LOOPBACK);
    loop_req.owner_id = owner_id_of(cur);
    loop_req.owner_gen = cur->generation;
    loop_req.epoch = shm::shm_mgr::epoch();
    loop_req.arg0 = 0xA5A5A5A5ULL;
    shm::shm_mgr::ShmRpc loop_reply{};
    JARVIS_ASSERT(shm::shm_mgr::rpc(loop_req, loop_reply));
    JARVIS_ASSERT_EQ(0, static_cast<int64_t>(
                            static_cast<int16_t>(loop_reply.status)));
    JARVIS_ASSERT_EQ(loop_req.arg0, loop_reply.arg0);
#endif
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: Issue #567 F14 — GRANT stores the mask, QUERY reads it back,
//           RELEASE forgets it (absent reads fail closed, never default).
// Input: ON leg: QUERY-before (absent), GRANT(ALLOC|MAP), QUERY,
//        gate hit, RELEASE, QUERY-after (absent).
// Expect: absent != 0; GRANT 0 with mask echoed; present 0 + mask;
//         gate true; RELEASE 0; absent again.
// Depends: shm-mgr PD GRANT/QUERY/RELEASE, kernel gate cache fill
JARVIS_TEST(shm_mgr_grant_roundtrip, "PRE: none | POST: none") {
#if CONFIG_SHM_MGR
    shm::shm_mgr::snapshot_reset();
    JARVIS_ASSERT(ensure_shm_serving());
    auto *cur = Scheduler::current_task();
    JARVIS_ASSERT(cur != nullptr);
    const uint32_t want =
        shm::shm_mgr::kShmBitAlloc | shm::shm_mgr::kShmBitMap;
    shm::shm_mgr::ShmRpc query{};
    query.op =
        static_cast<uint8_t>(shm::shm_mgr::ShmMgrOp::QUERY);
    query.owner_id = owner_id_of(cur);
    query.owner_gen = cur->generation;
    query.epoch = shm::shm_mgr::epoch();
    shm::shm_mgr::ShmRpc query_reply{};
    JARVIS_ASSERT(shm::shm_mgr::rpc(query, query_reply));
    JARVIS_ASSERT(static_cast<int64_t>(static_cast<int16_t>(
                      query_reply.status)) != 0);
    shm::shm_mgr::ShmRpc grant{};
    grant.op =
        static_cast<uint8_t>(shm::shm_mgr::ShmMgrOp::GRANT);
    grant.owner_id = owner_id_of(cur);
    grant.owner_gen = cur->generation;
    grant.epoch = shm::shm_mgr::epoch();
    grant.bitmask = want;
    shm::shm_mgr::ShmRpc grant_reply{};
    JARVIS_ASSERT(shm::shm_mgr::rpc(grant, grant_reply));
    JARVIS_ASSERT_EQ(0, static_cast<int64_t>(
                            static_cast<int16_t>(grant_reply.status)));
    JARVIS_ASSERT_EQ(want, grant_reply.bitmask &
                               shm::shm_mgr::kShmMaskKnown);
    query.epoch = shm::shm_mgr::epoch();
    JARVIS_ASSERT(shm::shm_mgr::rpc(query, query_reply));
    JARVIS_ASSERT_EQ(0, static_cast<int64_t>(
                            static_cast<int16_t>(query_reply.status)));
    JARVIS_ASSERT_EQ(want, query_reply.bitmask &
                               shm::shm_mgr::kShmMaskKnown);
    JARVIS_ASSERT(shm::shm_mgr::gate(shm::shm_mgr::kShmBitAlloc));
    shm::shm_mgr::ShmRpc release{};
    release.op =
        static_cast<uint8_t>(shm::shm_mgr::ShmMgrOp::RELEASE);
    release.owner_id = owner_id_of(cur);
    release.owner_gen = cur->generation;
    release.epoch = shm::shm_mgr::epoch();
    shm::shm_mgr::ShmRpc release_reply{};
    JARVIS_ASSERT(shm::shm_mgr::rpc(release, release_reply));
    JARVIS_ASSERT_EQ(0, static_cast<int64_t>(
                            static_cast<int16_t>(release_reply.status)));
    query.epoch = shm::shm_mgr::epoch();
    JARVIS_ASSERT(shm::shm_mgr::rpc(query, query_reply));
    JARVIS_ASSERT(static_cast<int64_t>(static_cast<int16_t>(
                      query_reply.status)) != 0);
#endif
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: Issue #567 F14 INV-S6 — the gate is fail-closed on shape:
//           zero and unknown bits deny with a deny count; the ENFORCE=0
//           build allows by construction (FALLBACK-1).
// Input: ON leg: reset, ensure serving, gate(0), gate(0x10).
// Expect: ENFORCE: both false + deny delta 2. No-ENFORCE: both true.
// Depends: gate shape check, deny counter (ENFORCE leg only)
JARVIS_TEST(shm_mgr_enforce_deny, "PRE: none | POST: none") {
#if CONFIG_SHM_MGR
    shm::shm_mgr::snapshot_reset();
    JARVIS_ASSERT(ensure_shm_serving());
    shm::shm_mgr::stats_reset();
    const bool zero_allowed = shm::shm_mgr::gate(0);
    const bool unknown_allowed = shm::shm_mgr::gate(0x10U);
    if (shm::shm_mgr::enforce_available()) {
        JARVIS_ASSERT(!zero_allowed);
        JARVIS_ASSERT(!unknown_allowed);
        JARVIS_ASSERT_EQ(2ULL, shm::shm_mgr::stats().deny);
    } else {
        JARVIS_ASSERT(zero_allowed);
        JARVIS_ASSERT(unknown_allowed);
    }
#endif
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: Issue #567 F14 — every consult is a single bounded RPC:
//           no server answers immediately fail-closed, and one live
//           consult issues exactly one grant RPC (no retry storm).
// Input: ON leg: reset (pid 0) LOOPBACK (immediate false); ensure
//        serving; stats reset; one gate consult.
// Expect: down-rpc false; live grant_rpc delta exactly 1 (ENFORCE).
// Depends: rpc pid-0 fast path, grant_rpc counter
JARVIS_TEST(shm_mgr_rpc_bound, "PRE: none | POST: none") {
#if CONFIG_SHM_MGR
    shm::shm_mgr::snapshot_reset();
    auto *cur = Scheduler::current_task();
    JARVIS_ASSERT(cur != nullptr);
    shm::shm_mgr::ShmRpc loop{};
    loop.op =
        static_cast<uint8_t>(shm::shm_mgr::ShmMgrOp::LOOPBACK);
    loop.owner_id = owner_id_of(cur);
    loop.owner_gen = cur->generation;
    loop.epoch = shm::shm_mgr::epoch();
    loop.arg0 = 1;
    shm::shm_mgr::ShmRpc loop_reply{};
    JARVIS_ASSERT(!shm::shm_mgr::rpc(loop, loop_reply));
    JARVIS_ASSERT(ensure_shm_serving());
    shm::shm_mgr::stats_reset();
    (void)shm::shm_mgr::gate(shm::shm_mgr::kShmBitAlloc);
    if (shm::shm_mgr::enforce_available()) {
        JARVIS_ASSERT_EQ(1ULL, shm::shm_mgr::stats().grant_rpc);
    }
#endif
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: Issue #567 F14 restart path — a blind proxy (post-reset)
//           falls back to FALLBACK-2 (allow + counted, no hang) while a
//           registered ring epoch stays frozen; the restart hook then
//           re-pins the live daemon, bumps only the proxy epoch (I14:
//           restarts never invalidate rings), and clears the cache.
// Input: ON leg: reset, serve, register a real ring, reset (blind),
//        gate, on_restart(live pid), compare epochs.
// Expect: blind-gate true + fallback 1; hook → proxy +1, header
//         frozen, ring still registered, gate allows again.
// Depends: snapshot_reset, gate fallback, on_restart, ring table
JARVIS_TEST(shm_mgr_restart_fallback_epochs_unchanged,
            "PRE: none | POST: none") {
#if CONFIG_SHM_MGR
    shm::shm_mgr::snapshot_reset();
    JARVIS_ASSERT(ensure_shm_serving());
    const uint64_t run = PMM::alloc_contiguous(2);
    JARVIS_ASSERT_FMT(run != 0, "no 2-page run for restart ring");
    auto *hdr = reinterpret_cast<shm::SharedRingHeader *>(
        arch::HHDM_OFFSET + run);
    shm::shm_ring_init(hdr, 2, 8);
    JARVIS_ASSERT(shm::shm_mgr::register_ring(run, 2));
    const uint64_t header_before = shm::shm_ring_epoch(hdr);
    // Blind the proxy (post-reset state): the live server is
    // unreachable per the proxy, so the gate must fall back.
    shm::shm_mgr::snapshot_reset();
    shm::shm_mgr::stats_reset();
    JARVIS_ASSERT(shm::shm_mgr::gate(shm::shm_mgr::kShmBitAlloc));
    if (shm::shm_mgr::enforce_available()) {
        JARVIS_ASSERT_EQ(1ULL, shm::shm_mgr::stats().fallback);
    }
    // Re-pin the live daemon through the restart hook: proxy moves,
    // the ring header must not.
    uint64_t live_pid = 0;
    for (uint64_t entry_idx = 0;
         entry_idx < daemon::entry_count(); ++entry_idx) {
        const daemon::DaemonEntry &entry =
            daemon::get_entry(entry_idx);
        if (entry.name != nullptr &&
            strcmp(entry.name, "shm-mgr") == 0) {
            live_pid = entry.pid;
            break;
        }
    }
    JARVIS_ASSERT_FMT(live_pid != 0, "shm-mgr has no daemon entry");
    const uint32_t proxy_before = shm::shm_mgr::epoch();
    shm::shm_mgr::on_restart(live_pid);
    JARVIS_ASSERT_EQ(proxy_before + 1, shm::shm_mgr::epoch());
    JARVIS_ASSERT(shm::shm_mgr::alive());
    JARVIS_ASSERT_EQ(header_before, shm::shm_ring_epoch(hdr));
    JARVIS_ASSERT(shm::shm_mgr::gate(shm::shm_mgr::kShmBitAlloc));
    shm::shm_mgr::snapshot_reset();
    PMM::free_page(run);
    PMM::free_page(run + arch::PAGE_SIZE);
#endif
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: Issue #567 F14 D5 — a dead owner purges its cached word
//           (recycled ids never inherit masks) and advances the epoch.
// Input: ON leg: reset, serve, gate-fill the cache for self,
//        note_dead_owner(self), gate again.
// Expect: epoch +1; ENFORCE: second consult re-RPCs (grant delta 1)
//         and still allows (server re-grants the live owner).
// Depends: note_dead_owner purge + bump_epoch, gate cache fill
JARVIS_TEST(shm_mgr_owner_death_bumps_epoch, "PRE: none | POST: none") {
#if CONFIG_SHM_MGR
    shm::shm_mgr::snapshot_reset();
    JARVIS_ASSERT(ensure_shm_serving());
    auto *cur = Scheduler::current_task();
    JARVIS_ASSERT(cur != nullptr);
    (void)shm::shm_mgr::gate(shm::shm_mgr::kShmBitAlloc);
    const uint32_t epoch_before = shm::shm_mgr::epoch();
    shm::shm_mgr::stats_reset();
    shm::shm_mgr::note_dead_owner(owner_id_of(cur), cur->generation);
    JARVIS_ASSERT_EQ(epoch_before + 1, shm::shm_mgr::epoch());
    JARVIS_ASSERT_EQ(1ULL, shm::shm_mgr::stats().epoch_bumps);
    JARVIS_ASSERT(shm::shm_mgr::gate(shm::shm_mgr::kShmBitAlloc));
    if (shm::shm_mgr::enforce_available()) {
        JARVIS_ASSERT_EQ(1ULL, shm::shm_mgr::stats().grant_rpc);
    }
#endif
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: Issue #567 F14 D5 — disposing a ring unregisters it and
//           bumps the epoch (unregister-first, then bump: a racing peer
//           sees a valid ring or the new epoch, never a half entry).
// Input: ON leg: reset, real 2-page ring, register, dispose.
// Expect: register true + count 1 + header stamped; dispose →
//         count 0 + epoch +1; re-register idempotent while live.
// Depends: register_ring/note_ring_disposed/ring_count, PMM pair
JARVIS_TEST(shm_mgr_revoke_bump, "PRE: none | POST: none") {
#if CONFIG_SHM_MGR
    shm::shm_mgr::snapshot_reset();
    const uint64_t run = PMM::alloc_contiguous(2);
    JARVIS_ASSERT_FMT(run != 0, "no 2-page run for revoke ring");
    auto *hdr = reinterpret_cast<shm::SharedRingHeader *>(
        arch::HHDM_OFFSET + run);
    shm::shm_ring_init(hdr, 2, 8);
    JARVIS_ASSERT(shm::shm_mgr::register_ring(run, 2));
    JARVIS_ASSERT_EQ(1ULL, shm::shm_mgr::ring_count());
    JARVIS_ASSERT_EQ(static_cast<uint64_t>(shm::shm_mgr::epoch()),
                     shm::shm_ring_epoch(hdr));
    JARVIS_ASSERT(shm::shm_mgr::register_ring(run, 2));
    JARVIS_ASSERT_EQ(1ULL, shm::shm_mgr::ring_count());
    const uint32_t epoch_before = shm::shm_mgr::epoch();
    shm::shm_mgr::note_ring_disposed(run);
    JARVIS_ASSERT_EQ(0ULL, shm::shm_mgr::ring_count());
    JARVIS_ASSERT_EQ(epoch_before + 1, shm::shm_mgr::epoch());
    PMM::free_page(run);
    PMM::free_page(run + arch::PAGE_SIZE);
#endif
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: Issue #567 F14 — the ring table fails closed at capacity
//           (9th register false + counted) and every slot disposes
//           without leaking frames, counts, or tracker deltas.
// Input: ON leg: reset, 18-page run sliced into 9 pairs, register 9.
// Expect: first 8 true + count 8; 9th false + register_fail 1;
//         dispose all → count 0; PMM fully freed.
// Depends: register_ring capacity, fail counter, PMM run
JARVIS_TEST(shm_mgr_max_rings_no_leak, "PRE: none | POST: none") {
#if CONFIG_SHM_MGR
    shm::shm_mgr::snapshot_reset();
    const uint64_t run = PMM::alloc_contiguous(18);
    JARVIS_ASSERT_FMT(run != 0, "no 18-page run for max-rings");
    uint64_t pair[9] = {};
    for (uint64_t idx = 0; idx < 9; ++idx) {
        pair[idx] = run + idx * 2 * arch::PAGE_SIZE;
        auto *hdr = reinterpret_cast<shm::SharedRingHeader *>(
            arch::HHDM_OFFSET + pair[idx]);
        shm::shm_ring_init(hdr, 2, 8);
    }
    for (uint64_t idx = 0; idx < 8; ++idx) {
        JARVIS_ASSERT_FMT(shm::shm_mgr::register_ring(pair[idx], 2),
                          "register pair failed");
    }
    JARVIS_ASSERT_EQ(8ULL, shm::shm_mgr::ring_count());
    shm::shm_mgr::stats_reset();
    JARVIS_ASSERT(!shm::shm_mgr::register_ring(pair[8], 2));
    JARVIS_ASSERT_EQ(1ULL,
                     shm::shm_mgr::stats().ring_register_fail);
    for (uint64_t idx = 0; idx < 8; ++idx) {
        shm::shm_mgr::note_ring_disposed(pair[idx]);
    }
    JARVIS_ASSERT_EQ(0ULL, shm::shm_mgr::ring_count());
    for (uint64_t idx = 0; idx < 18; ++idx) {
        PMM::free_page(run + idx * arch::PAGE_SIZE);
    }
#endif
    JARVIS_TEST_PASS();
}

void register_shm_mgr_live_tests() {
    Logger::info("Registering shm_mgr_live tests");
    JARVIS_REGISTER_TEST(shm_mgr_bind_loopback_echo);
    JARVIS_REGISTER_TEST(shm_mgr_grant_roundtrip);
    JARVIS_REGISTER_TEST(shm_mgr_enforce_deny);
    JARVIS_REGISTER_TEST(shm_mgr_rpc_bound);
    JARVIS_REGISTER_TEST(shm_mgr_restart_fallback_epochs_unchanged);
    JARVIS_REGISTER_TEST(shm_mgr_owner_death_bumps_epoch);
    JARVIS_REGISTER_TEST(shm_mgr_revoke_bump);
    JARVIS_REGISTER_TEST(shm_mgr_max_rings_no_leak);
}
