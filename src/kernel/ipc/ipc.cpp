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

/// @file ipc.cpp
/// @brief Priority-based IPC implementation — message queue, send/recv, sync
/// send, priority inheritance.

#include <kernel/ipc/ipc.hpp>
#include <kernel/ipc/buffer_pool.hpp>
#include <kernel/ipc/net_client.hpp>
#include <kernel/ipc/vfs_client.hpp>
#include <kernel/ipc/vfs_channel_client.hpp>
#include <kernel/ipc/pd_registry.hpp>
#include <kernel/ipc/shm_ring.hpp>
#include <kernel/ipc/driver_client.hpp>
#include <kernel/ipc/block_client.hpp>
#include <kernel/ipc/procfs_client.hpp>
#include <kernel/cap/cap.hpp>
#include <kernel/cap/cap_types.hpp>
#include <kernel/memory/address.hpp>
#include <kernel/sync/spinlock_order.hpp>
#include <kernel/task/boot_sdf.hpp>
#include <kernel/time/timer_wheel.hpp>
#include <kernel/arch/timer.hpp>
#include <kernel/arch/hal/sched_trigger.hpp>
#include <kernel/cap/endpoint.hpp>
#include <kernel/cap/frame.hpp>
#include <kernel/sync/notify.hpp>
#include <kernel/task/tick_watchdog.hpp>
#include <kernel/memory/pmm.hpp>
#include <kernel/proc/proc_svc.hpp>
#include <kernel/ramdisk/ramdiskd.hpp>
#include <kernel/task/scheduler.hpp>
#include <kernel/task/sched_context.hpp>
#include <kernel/debug/ipc_sched_trace.hpp>
#include <kernel/arch/io.hpp>
#include <kernel/arch/hal/irq_guard.hpp>
#include <kernel/sync/spinlock_guard.hpp>
#include <kernel/sync/park_lock.hpp>
#include <assert.hpp>
#include <kernel/task/task.hpp>
#include <kernel/test/test_isolate.hpp>

namespace kernel::shm {
bool shm_ring_wake_is_set(const SharedRingHeader *header) {
    return header &&
           __atomic_load_n(&header->wake_flag, __ATOMIC_ACQUIRE) != 0;
}
uint64_t shm_ring_wake_arm(SharedRingHeader *header) {
    if (!header)
        return 1;
    return __atomic_exchange_n(&header->wake_flag, 1ULL, __ATOMIC_SEQ_CST);
}
void shm_ring_wake_clear(SharedRingHeader *header) {
    if (header)
        __atomic_store_n(&header->wake_flag, 0ULL, __ATOMIC_RELEASE);
}
} // namespace kernel::shm

namespace kernel {

namespace {
/// @brief RAII exit-restore for IPC/VFS wait loops (#776).  Samples the
///        caller's pre-existing IF at construction and restores it on every
///        return (dtor: #513 blocked no-guard restores IF=1): a wait
///        entered under IrqGuard (IF=0) must not leak IF=1
///        back to its caller, while the in-loop sti/hlt/cli yield remains
///        the only temporary widening.  Deliberately does NOT touch
///        irq_guard_depth/irq_guard_owner (park/direct-switch predicates
///        read them) and does NOT mask at entry.  Local to this TU to keep
///        the footprint-pinned arch header unchanged.
class [[nodiscard]] WaitIrqRestore {
  public:
    WaitIrqRestore() noexcept
        : entry_irq_enabled_(arch::interrupts_enabled()),
          entry_under_guard_(arch::irq_guard_depth_own() != 0),
          blocked_(false) {}
    void note_blocked() noexcept { blocked_ = true; }
    ~WaitIrqRestore() noexcept {
        // Restore IF=0 only when the mask came from an IrqGuard (or the
        // caller kept IF=0 without blocking, preserving the old fast-path
        // contract).  Syscall/trap wait loops with no IrqGuard historically
        // restore IRQ-on after a block (#513): a wait loop owns the trap
        // IRQ state and the handler tail expects preemptible IF=1.
        if (entry_irq_enabled_ || (!entry_under_guard_ && blocked_))
            arch::sti();
        else
            arch::cli();
    }

    WaitIrqRestore(const WaitIrqRestore &) = delete;
    WaitIrqRestore &operator=(const WaitIrqRestore &) = delete;
    WaitIrqRestore(WaitIrqRestore &&) = delete;
    WaitIrqRestore &operator=(WaitIrqRestore &&) = delete;

  private:
    bool entry_irq_enabled_;
    bool entry_under_guard_;
    bool blocked_;
};

// M2 follow-up evidence (#545 SILENT, CONFIG_DEBUG only): lost-wakeup
// window probes.  Stores only; no behaviour change.
#if defined(CONFIG_DEBUG)
uint64_t g_ipc_wake_gate_missed = 0;
uint64_t g_ipc_block_with_pending_inbox = 0;
// F1 (#545, INV-4b): in-guard try-once probe outcomes (diagnostic only).
uint64_t g_ipc_probe_hit = 0;
uint64_t g_ipc_probe_contended = 0;
uint64_t g_ipc_reply_dropped = 0;
#endif
} // namespace

// ---------------------------------------------------------------------------
// MessageQueue
// ---------------------------------------------------------------------------

/// @brief Destructor — wake all blocked senders before queue memory is freed.
MessageQueue::~MessageQueue() {
    // Wake any blocked senders before the queue memory is freed,
    // so they can fast-fail instead of blocking on a zombie destination.
    auto *task = blocked_senders_head;
    while (task) {
        auto *next = task->blocked_next;
        task->blocked_next = nullptr;
        task->blocked_on_queue = nullptr;
        // H-3: a cleaned-up task is REAPED, not TERMINATED.  Never feed a
        // freed TCB to set_task_ready (ready-queue corruption / UAF).
        if (task->state != TaskState::TERMINATED &&
            task->state != TaskState::REAPED)
            Scheduler::set_task_ready(*task);
        task = next;
    }
    blocked_senders_head = nullptr;
    blocked_senders_tail = nullptr;

    // M-4 (audit-ipc-cap-syscalls-v0.4.2): undo the priority-inheritance
    // boost applied to the owner by block_sender() — with no blocked senders
    // left the owner must return to its base priority.  Without this the
    // owner kept its elevated priority permanently (priority-inversion
    // residue across repeated block/wake cycles).
    if (owner) {
        TaskControlBlock &owner_task = *owner;
        arch::IrqGuard irq_guard{};
        uint64_t old_prio = Scheduler::effective_priority(&owner_task);
        owner_task.priority = owner_task.base_priority;
        uint64_t new_prio = Scheduler::effective_priority(&owner_task);
        if (old_prio != new_prio && owner_task.in_ready_queue_)
            Scheduler::move_priority(owner_task, old_prio, new_prio);
    }
}

/// @brief Initialise or reset the message queue to empty.
void MessageQueue::init() {
    head = 0;
    tail = 0;
    count = 0;
    prio_bitmap = 0;
    for (size_t i = 0; i < IPC_MAX_QUEUE_MSG; ++i)
        reply_tok[i] = 0;
    blocked_senders_head = nullptr;
    blocked_senders_tail = nullptr;
    lock_.set_rank(sync::LockRank::Queue); // M2 §6.2: queue rank.
    lock_.unlock(); // Ensure SpinLock is unlocked (constructor not called on
                    // MemPool alloc).  Unpaired by design: note_release()
                    // treats an init-time unlock as a silent no-op.
}

/// @brief Locked fullness probe (M2: ParkLockGuard so a contended probe
///        parks instead of spinning behind a preempted holder).
bool MessageQueue::is_full_locked() {
    sync::ParkLockGuard guard(lock_, "mq:is_full_locked");
    return count >= IPC_MAX_QUEUE_MSG;
}

/// @brief Insert a message at the tail of the queue.
/// @return true on success, false if the queue is full.
bool MessageQueue::push(const Message &msg) {
    sync::ParkLockGuard guard(lock_, "mq:push");
    return push_locked(msg);
}

/// @brief push() body with the lock already held (see header contract).
bool MessageQueue::push_locked(const Message &msg, uint32_t tok) {
    if (is_full())
        return false;

    msgs[tail] = msg;
    reply_tok[tail] = tok;
    prio_bitmap |= (1ULL << msg.priority);
    tail = (tail + 1) % IPC_MAX_QUEUE_MSG;
    count = count + 1;
    return true;
}

/// @brief Index of the highest-priority message (FIFO within a priority).
/// @return IPC_MAX_QUEUE_MSG when empty.  Caller MUST hold lock_.
size_t MessageQueue::find_best_index() const {
    size_t best_prio = IPC_PRIORITY_LEVELS + 1;
    size_t best_idx = IPC_MAX_QUEUE_MSG;
    for (size_t i = 0; i < count; ++i) {
        size_t idx = (head + i) % IPC_MAX_QUEUE_MSG;
        if (msgs[idx].priority < best_prio) {
            best_prio = msgs[idx].priority;
            best_idx = idx;
            if (best_prio == 0)
                break;
        }
    }
    return best_idx;
}

/// @brief Remove the message at @p best_idx (compaction + prio_bitmap
///        rebuild).  Caller MUST hold lock_.
void MessageQueue::remove_at(size_t best_idx) {
    if (best_idx == head) {
        reply_tok[head] = 0;
        head = (head + 1) % IPC_MAX_QUEUE_MSG;
    } else {
        size_t pos = best_idx;
        size_t iter = 0;
        for (iter = 0; iter < IPC_MAX_QUEUE_MSG; ++iter) {
            size_t next = (pos + 1) % IPC_MAX_QUEUE_MSG;
            if (next == tail)
                break;
            msgs[pos] = msgs[next];
            reply_tok[pos] = reply_tok[next];
            pos = next;
        }
        ENSURE(iter < IPC_MAX_QUEUE_MSG && "queue compaction: tail not found");
        (void)iter;
        if (tail == 0) {
            tail = IPC_MAX_QUEUE_MSG - 1;
        } else {
            tail = tail - 1;
        }
    }
    count = count - 1;

    // Rebuild priority bitmap
    prio_bitmap = 0;
    for (size_t i = 0; i < count; ++i) {
        size_t idx = (head + i) % IPC_MAX_QUEUE_MSG;
        prio_bitmap |= (1ULL << msgs[idx].priority);
    }
}

/// @brief Remove the highest-priority message (FIFO within same priority).
/// @return true if a message was dequeued.
bool MessageQueue::pop(Message &out) {
    sync::ParkLockGuard guard(lock_, "mq:pop");
    if (is_empty())
        return false;

    size_t best_idx = find_best_index();
    if (best_idx >= IPC_MAX_QUEUE_MSG)
        return false;

    out = msgs[best_idx];
    remove_at(best_idx);
    return true;
}

/// @brief Remove the highest-priority message only if it fits @p max_size.
/// @return true if a fitting message was dequeued; false if the queue is
///         empty OR the best match is oversized (NOT removed — fail-closed,
///         issue #11 paper §3.9).  Callers disambiguate with is_empty().
bool MessageQueue::pop_clamped(Message &msg, uint32_t max_size) {
    sync::ParkLockGuard guard(lock_, "mq:pop_clamped");
    if (is_empty())
        return false;

    size_t best_idx = find_best_index();
    if (best_idx >= IPC_MAX_QUEUE_MSG)
        return false;
    if (msgs[best_idx].data_size > max_size)
        return false;

    msg = msgs[best_idx];
    remove_at(best_idx);
    return true;
}

/// @brief Index of the highest-priority message from @p sender_id (issue
///        #296).  Priority-min with first-index-wins ties — the same order
///        as find_best_index, so selective removal preserves INV-P.
/// @return IPC_MAX_QUEUE_MSG when no message from @p sender_id is queued.
///         Caller MUST hold lock_.
size_t MessageQueue::find_best_from_sender(uint64_t sender_id) const {
    size_t best_prio = IPC_PRIORITY_LEVELS + 1;
    size_t best_idx = IPC_MAX_QUEUE_MSG;
    for (size_t i = 0; i < count; ++i) {
        size_t idx = (head + i) % IPC_MAX_QUEUE_MSG;
        if (msgs[idx].sender_id != sender_id)
            continue;
        if (msgs[idx].priority < best_prio) {
            best_prio = msgs[idx].priority;
            best_idx = idx;
            if (best_prio == 0)
                break;
        }
    }
    return best_idx;
}

/// @brief Remove the highest-priority message from @p sender_id (issue #296).
///        Non-matching messages are never touched.
/// @return true with @p out filled; false when none is queued.
bool MessageQueue::pop_from_sender(Message &out, uint64_t sender_id) {
    sync::ParkLockGuard guard(lock_, "mq:pop_from_sender");
    size_t best_idx = find_best_from_sender(sender_id);
    if (best_idx >= IPC_MAX_QUEUE_MSG)
        return false;

    out = msgs[best_idx];
    remove_at(best_idx);
    return true;
}

/// @brief pop_from_sender with the issue #11 clamp (issue #296): an
///        oversized best matching message stays queued (returns false);
///        non-matching messages never count as oversized and are never
///        consumed.
bool MessageQueue::pop_from_sender_clamped(Message &out, uint32_t max_size,
                                            uint64_t sender_id) {
    sync::ParkLockGuard guard(lock_, "mq:pop_from_sender_clamped");
    size_t best_idx = find_best_from_sender(sender_id);
    if (best_idx >= IPC_MAX_QUEUE_MSG)
        return false;
    if (msgs[best_idx].data_size > max_size)
        return false;

    out = msgs[best_idx];
    remove_at(best_idx);
    return true;
}

/// @brief M3 one-shot reply selectors (F3/Q2): best match additionally
///        requires the one-shot token (sidecar reply_tok == token).
///        Token-less or wrong-token messages from the same sender are
///        never touched — they stay queued for their real consumer.
size_t MessageQueue::find_best_reply_from(uint64_t sender_id,
                                          uint32_t token,
                                          uint64_t reply_type) const {
    size_t best_prio = IPC_PRIORITY_LEVELS + 1;
    size_t best_idx = IPC_MAX_QUEUE_MSG;
    for (size_t i = 0; i < count; ++i) {
        const size_t idx = (head + i) % IPC_MAX_QUEUE_MSG;
        if (msgs[idx].sender_id != sender_id)
            continue;
        if (reply_tok[idx] != token)
            continue;
        // INV-D5: typed replies (reply_type 0 = wildcard, legacy).
        if (reply_type != 0 && msgs[idx].type != reply_type)
            continue;
        if (msgs[idx].priority < best_prio) {
            best_prio = msgs[idx].priority;
            best_idx = idx;
            if (best_prio == 0)
                break;
        }
    }
    return best_idx;
}

bool MessageQueue::pop_reply_from(Message &out, uint64_t sender_id,
                                  uint32_t token, uint64_t reply_type) {
    sync::ParkLockGuard guard(lock_, "mq:pop_reply_from");
    size_t best_idx = find_best_reply_from(sender_id, token, reply_type);
    if (best_idx >= IPC_MAX_QUEUE_MSG)
        return false;

    out = msgs[best_idx];
    remove_at(best_idx);
    return true;
}

bool MessageQueue::pop_reply_from_clamped(Message &out, uint32_t max_size,
                                          uint64_t sender_id, uint32_t token,
                                          uint64_t reply_type) {
    sync::ParkLockGuard guard(lock_, "mq:pop_reply_from_clamped");
    size_t best_idx = find_best_reply_from(sender_id, token, reply_type);
    if (best_idx >= IPC_MAX_QUEUE_MSG)
        return false;
    if (msgs[best_idx].data_size > max_size)
        return false;

    out = msgs[best_idx];
    remove_at(best_idx);
    return true;
}

bool MessageQueue::has_reply_from(uint64_t sender_id, uint32_t token,
                                  uint64_t reply_type) {
    sync::ParkLockGuard guard(lock_, "mq:has_reply_from");
    return find_best_reply_from(sender_id, token, reply_type) <
           IPC_MAX_QUEUE_MSG;
}

/// @brief Stamp sweep body (M3): every queued message from @p sender_id
///        gets @p token, so a reply that arrived before the waiter armed
///        its ticket still matches pop_reply_from (legacy-equivalent:
///        the old pop_from_sender consumed the same messages as replies).
///        Non-blocking try: Contended leaves everything untouched.
bool MessageQueue::stamp_from_try(uint64_t sender_id, uint32_t token,
                                  uint64_t reply_type) {
    if (!lock_.try_lock())
        return false;
    sync::spinlock_annotate_site(&lock_, "mq:stamp_from_try");
    for (size_t i = 0; i < count; ++i) {
        const size_t idx = (head + i) % IPC_MAX_QUEUE_MSG;
        // INV-D5: a typed wait never stamps another message type (an async
        // event from the same sender cannot become an RPC reply).
        if (msgs[idx].sender_id == sender_id &&
            (reply_type == 0 || msgs[idx].type == reply_type))
            reply_tok[idx] = token;
    }
    lock_.unlock();
    return true;
}

/// @brief Try-once probe bodies (F1 #545, INV-4b contract in task.hpp).
///        Single try_lock; every path unlocks exactly once.  Selection
///        reuses find_best_*/remove_at (single source with the blocking
///        pops — no INV-P/#11 semantic drift).
MessageQueue::QueueProbe MessageQueue::probe_pop(Message &out) {
    if (!lock_.try_lock())
        return QueueProbe::Contended;
    sync::spinlock_annotate_site(&lock_, "mq:probe_pop");
    QueueProbe result = QueueProbe::Empty;
    if (!is_empty()) {
        const size_t best_idx = find_best_index();
        if (best_idx < IPC_MAX_QUEUE_MSG) {
            out = msgs[best_idx];
            remove_at(best_idx);
            result = QueueProbe::Consumed;
        }
    }
    lock_.unlock();
    return result;
}

MessageQueue::QueueProbe MessageQueue::probe_pop_clamped(Message &out,
                                                         uint32_t max_size) {
    if (!lock_.try_lock())
        return QueueProbe::Contended;
    sync::spinlock_annotate_site(&lock_, "mq:probe_pop_clamped");
    QueueProbe result = QueueProbe::Empty;
    if (!is_empty()) {
        const size_t best_idx = find_best_index();
        if (best_idx < IPC_MAX_QUEUE_MSG) {
            if (msgs[best_idx].data_size > max_size) {
                result = QueueProbe::PresentOversized;
            } else {
                out = msgs[best_idx];
                remove_at(best_idx);
                result = QueueProbe::Consumed;
            }
        }
    }
    lock_.unlock();
    return result;
}

MessageQueue::QueueProbe
MessageQueue::probe_pop_from_sender(Message &out, uint64_t sender_id) {
    if (!lock_.try_lock())
        return QueueProbe::Contended;
    sync::spinlock_annotate_site(&lock_, "mq:probe_pop_from_sender");
    QueueProbe result = QueueProbe::Empty;
    const size_t best_idx = find_best_from_sender(sender_id);
    if (best_idx < IPC_MAX_QUEUE_MSG) {
        out = msgs[best_idx];
        remove_at(best_idx);
        result = QueueProbe::Consumed;
    }
    lock_.unlock();
    return result;
}

MessageQueue::QueueProbe MessageQueue::probe_pop_from_sender_clamped(
    Message &out, uint32_t max_size, uint64_t sender_id) {
    if (!lock_.try_lock())
        return QueueProbe::Contended;
    sync::spinlock_annotate_site(&lock_, "mq:probe_pop_from_sender_clamped");
    QueueProbe result = QueueProbe::Empty;
    const size_t best_idx = find_best_from_sender(sender_id);
    if (best_idx < IPC_MAX_QUEUE_MSG) {
        if (msgs[best_idx].data_size > max_size) {
            result = QueueProbe::PresentOversized;
        } else {
            out = msgs[best_idx];
            remove_at(best_idx);
            result = QueueProbe::Consumed;
        }
    }
    lock_.unlock();
    return result;
}

/// @brief M3 one-shot reply probes (F3/Q2): probe_pop_from_sender[clamped]
///        additionally restricted to @p token.  Single try_lock; every path
///        unlocks exactly once.
MessageQueue::QueueProbe MessageQueue::probe_pop_reply_from(
    Message &out, uint64_t sender_id, uint32_t token, uint64_t reply_type) {
    if (!lock_.try_lock())
        return QueueProbe::Contended;
    sync::spinlock_annotate_site(&lock_, "mq:probe_pop_reply_from");
    QueueProbe result = QueueProbe::Empty;
    const size_t best_idx =
        find_best_reply_from(sender_id, token, reply_type);
    if (best_idx < IPC_MAX_QUEUE_MSG) {
        out = msgs[best_idx];
        remove_at(best_idx);
        result = QueueProbe::Consumed;
    }
    lock_.unlock();
    return result;
}

MessageQueue::QueueProbe MessageQueue::probe_pop_reply_from_clamped(
    Message &out, uint32_t max_size, uint64_t sender_id, uint32_t token,
    uint64_t reply_type) {
    if (!lock_.try_lock())
        return QueueProbe::Contended;
    sync::spinlock_annotate_site(&lock_, "mq:probe_pop_reply_from_clamped");
    QueueProbe result = QueueProbe::Empty;
    const size_t best_idx =
        find_best_reply_from(sender_id, token, reply_type);
    if (best_idx < IPC_MAX_QUEUE_MSG) {
        if (msgs[best_idx].data_size > max_size) {
            result = QueueProbe::PresentOversized;
        } else {
            out = msgs[best_idx];
            remove_at(best_idx);
            result = QueueProbe::Consumed;
        }
    }
    lock_.unlock();
    return result;
}


/// @brief Non-destructive probe for a queued message from @p sender_id
///        (issue #296, send_sync dest-death path).
bool MessageQueue::has_from(uint64_t sender_id) {
    sync::ParkLockGuard guard(lock_, "mq:has_from");
    return find_best_from_sender(sender_id) < IPC_MAX_QUEUE_MSG;
}

/// @brief Return the highest priority that has at least one message.
/// @return IPC_PRIORITY_LEVELS if empty.
size_t MessageQueue::highest_priority() const {
    if (prio_bitmap == 0)
        return IPC_PRIORITY_LEVELS;
    return static_cast<size_t>(__builtin_ctzll(prio_bitmap));
}

// ---------------------------------------------------------------------------
// IPC
// ---------------------------------------------------------------------------

/// @brief Initialise the IPC subsystem (per-task queues are set up in task
/// creation).
void IPC::init() {
    // Message queues are initialised per-task in create/create_user/clone.
}

// Forward declaration for rollback helper used by send().
static void unblock_sender_rollback(MessageQueue &q,
                                    TaskControlBlock &task) noexcept;

/// @brief Send a message to a destination task (blocks if queue is full, unless
/// IpcFlags::NONBLOCK).
// ---------------------------------------------------------------------------
// M3 (F3/Q3): cap on direct-switch attempts per wait.  A refused or
// lost trigger falls through to the tick path; the cap bounds trap
// traffic (no unbounded self-IPI loop if the receiver never becomes
// dispatchable).
inline constexpr uint64_t kDirectMaxAttempts = 3;

// M3 one-shot reply tokens (F3/Q2)
// ---------------------------------------------------------------------------

namespace {

// M3 (F3/Q2): token sequence, seeded at 1 (0 = no token).  u32: tokens
// are single-outstanding per waiter (a second Call mints only after the
// first resolves), so 32 bits never alias a live token.  Functional in
// all builds (not CONFIG_DEBUG-gated): release builds enforce tokens too.
uint32_t g_reply_token_seq = 1;

uint32_t mint_reply_token() noexcept {
    uint32_t token =
        __atomic_fetch_add(&g_reply_token_seq, 1, __ATOMIC_RELAXED) &
        0x7FFFFFFFu;
    if (token == 0) {
        // 0 is reserved for "no token"; skip it.
        token = (__atomic_fetch_add(&g_reply_token_seq, 1,
                                    __ATOMIC_RELAXED) &
                 0x7FFFFFFFu);
        if (token == 0)
            token = 1;
    }
    return token;
}

// M3 ticket word: high bit = live, low 31 = token.  u32 keeps the TCB
// inside pool8 (see the static_assert); the single atomic word still
// gives one-shot consume semantics via exchange(0).
inline constexpr uint32_t kReplyTicketLive = 0x80000000u;

/// @brief Outcome of the M3 reply-token rule applied to one delivery.
enum class DeliverRule : uint8_t {
    Pushed,      ///< No live ticket naming this sender: pushed untokened.
    PushedReply, ///< Live ticket names this sender: consumed, stamped, pushed.
    Full,        ///< Queue full under the lock: nothing pushed.
};

/// @brief Apply the M3 reply-token rule and push atomically (M3/F3/Q2).
///        Caller must hold NO locks; the rule + push run under the
///        destination queue lock.  The sender id must already be stamped
///        by the caller (kernel current task id — unforgeable).
///        Rule: a live ticket naming this sender — kernel-stamped
///        sender_id plus the sender TCB's generation still equal to the
///        recorded wait tag — is consumed and the token stamped into the
///        parallel reply_tok slot (the reply path); anything else pushes
///        untokened (legacy traffic, grants, pulses, new requests — the
///        token lives only in tickets and stamps, never on the wire, so
///        there is nothing to forge).  Identity is proven on
///        find_task(m.sender_id) — never on dest: dest is the reply
///        recipient (the waiter) while the wait tag was captured from the
///        Call destination (the server) — see INV-MK-3, issue #581.
/// @param dest  Recipient TCB (owns the queue and the ticket).
/// @param m     Message to deliver (never mutated).
/// @return Pushed (pushed untokened), PushedReply (pushed + stamped) or
///         Full (queue full — nothing pushed).
DeliverRule deliver_with_reply_rule(TaskControlBlock &dest,
                                     Message &m,
                                     uint32_t expected_ticket = 0) noexcept {
    sync::ParkLockGuard guard(dest.msg_queue.lock_, "mq:deliver");
    const uint32_t seen =
        __atomic_load_n(&dest.reply_ticket, __ATOMIC_ACQUIRE);
    if (seen != 0) {
        if (expected_ticket != 0 && seen != expected_ticket) {
#if defined(CONFIG_DEBUG)
            __atomic_fetch_add(&g_ipc_reply_dropped, 1, __ATOMIC_RELAXED);
#endif
            return DeliverRule::Full;
        }
        const uint64_t cur_id = m.sender_id;
        const uint64_t want_id =
            __atomic_load_n(&dest.reply_wait_dest_id, __ATOMIC_ACQUIRE);
        if (cur_id != 0 && cur_id == want_id) {
            const uint32_t want_gen =
                __atomic_load_n(&dest.reply_wait_dest_gen, __ATOMIC_ACQUIRE);
            // #581: the waiter (dest) and the server are distinct tasks,
            // so dest.generation can never equal the server-side wait
            // tag — resolve the sender and compare ITS generation.
            // find_task is a lock-free id-table read (no new lock edge
            // under the queue lock).  Null sender (server reaped) or a
            // generation mismatch falls through to legacy untokened
            // delivery below; the ticket stays live for the sweep-stamp
            // recovery, never a forged stamp.
            auto *sender = Scheduler::find_task(cur_id);
            if (sender != nullptr &&
                __atomic_load_n(&sender->generation, __ATOMIC_ACQUIRE) ==
                    want_gen) {
                const uint32_t old =
                    __atomic_exchange_n(&dest.reply_ticket, 0,
                                        __ATOMIC_ACQ_REL);
                if (old == seen) {
                    const uint32_t tok = seen & ~kReplyTicketLive;
                    if (!dest.msg_queue.push_locked(m, tok))
                        return DeliverRule::Full;
                    return DeliverRule::PushedReply;
                }
            }
        }
    }
    if (!dest.msg_queue.push_locked(m, 0))
        return DeliverRule::Full;
    return DeliverRule::Pushed;
}

errors::IpcError map_sc_error(task::SchedContextError err) noexcept {
    switch (err) {
    case task::SchedContextError::NO_CONTEXT:
        return errors::IPC_ERR_NO_SCHED_CONTEXT;
    case task::SchedContextError::DEPTH_EXCEEDED:
        return errors::IPC_ERR_DONATION_DEPTH;
    case task::SchedContextError::TARGET_BUSY:
        return errors::IPC_ERR_DONATION_TARGET_BUSY;
    case task::SchedContextError::SC_REVOKED:
        return errors::IPC_ERR_SCHED_CONTEXT_REVOKED;
    case task::SchedContextError::DONATION_UNWOUND:
        return errors::IPC_ERR_DONATION_UNWOUND;
    default:
        return errors::IPC_ERR_DONATION_REFUSED;
    }
}

void ipc_clear_reply_wait_fields(TaskControlBlock &cur) noexcept {
    __atomic_store_n(&cur.reply_wait, false, __ATOMIC_RELEASE);
    __atomic_store_n(&cur.reply_wait_dest_id, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&cur.reply_wait_dest_gen, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&cur.reply_ticket, 0, __ATOMIC_RELEASE);
}

} // namespace

static bool ipc_send_internal(uint64_t dest_id, const Message &msg,
                              IpcFlags flags,
                              TaskControlBlock *call_donor) noexcept {
    auto *tcb = Scheduler::find_task(dest_id);
    if (!tcb || tcb->state == TaskState::TERMINATED)
        return false;
    if (sched_context_target_is_passive(tcb)) {
        const bool allowed =
            call_donor != nullptr
                ? sched_context_call_send_passive_allowed(tcb, call_donor)
                : sched_context_plain_send_passive_allowed(tcb);
        if (!allowed) {
            return false;
        }
    }

    // If the queue is already full, either return immediately (NONBLOCK)
    // or block the sender until space becomes available.
    if (tcb->msg_queue.is_full_locked()) {
        if ((flags & IpcFlags::NONBLOCK) != IpcFlags::NONE)
            return false;

        auto *cur = Scheduler::current_task();
        if (!cur)
            return false;

        // Self-send to a full queue can never be drained — return immediately.
        if (dest_id == cur->id)
            return false;
        if (sched_context_forbids_blocking_wait(cur))
            return false;

        if (!IPC::block_sender(tcb->msg_queue, *cur))
            return false;
        Scheduler::reschedule();

        // reschedule() is deferred (INV-4) — the current task continues
        // running with state=BLOCKED.  Spin-wait until the timer ISR
        // dispatches the receiver, which drains and wakes us.
        // If interrupts are off (e.g. under IrqGuard) the ISR can't fire,
        // so the receiver can never run — roll back and fail.
        if (arch::interrupts_enabled()) {
            while (cur->state == TaskState::BLOCKED) {
                arch::pause();
            }
        } else {
            unblock_sender_rollback(tcb->msg_queue, *cur);
            return false;
        }

        // Woken up — destination may have been cleaned up while we were
        // blocked.  Re-lookup to avoid accessing a dangling reference.
        tcb = Scheduler::find_task(dest_id);
        if (!tcb || tcb->state == TaskState::TERMINATED)
            return false;

        // Queue should have space now
        if (tcb->msg_queue.is_full())
            return false;
    }

    Message m = msg;
    // M3 (F3/Q2): the sender id is kernel-stamped — unforgeable by a local
    // peer — so token + stamped identity is a sound reply authenticator.
    {
        auto *stamp_cur = Scheduler::current_task();
        const bool ko = (kernel::to_underlying(flags) &
                         kernel::to_underlying(IpcFlags::KERNEL_ORIGIN)) != 0;
        m.sender_id = (stamp_cur ? stamp_cur->id : 0ULL) |
                      (ko ? kIpcKernelOriginBit : 0ULL);
    }
    bool transferred = false;
    if (msg.buf_handle != 0) {
        auto *cur = Scheduler::current_task();
        if (cur) {
            transferred = BufferPool::transfer(msg.buf_handle, *cur, *tcb);
            if (!transferred)
                m.buf_handle = 0; // drop buffer association; keep message
        }
    }

    // M3 (F3/Q2): reply-token rule + push atomically under the queue
    // lock.  A full queue fails as before.
    DeliverRule rule = DeliverRule::Pushed;
    {
        rule = deliver_with_reply_rule(*tcb, m);
        if (rule == DeliverRule::Full) {
            if (transferred) {
                auto *cur = Scheduler::current_task();
                // Best-effort rollback (issue #348-A): on failure the buffer
                // stays with tcb and is reclaimed at task teardown
                // (BufferPool::unmap_all) — never leaked, never double-owned.
                if (cur)
                    (void)BufferPool::transfer(msg.buf_handle, *tcb, *cur);
            }
            return false;
        }
    }
    bool reply_deferred = false;
    if (rule == DeliverRule::PushedReply) {
        auto *server = Scheduler::current_task();
        if (server != nullptr) {
            reply_deferred =
                sched_context_note_reply_delivered(*server, *tcb);
        }
    }
    const bool ok = true;

    IPC_SCHED_TRACE(
        "[SEND]", "to=", dest_id, "from=",
        (Scheduler::current_task() ? Scheduler::current_task()->id : 0),
        "ty=", m.type, "q=", tcb->msg_queue.count);

    // Wake a task blocked in send_sync() waiting for a reply on its own queue.
    // send_sync sets reply_wait and blocks; without this, the reply would sit
    // in the queue and the sender would hang forever (only rescued by a
    // spurious re-dispatch).  This is the reply-delivery wakeup path.
    // M1/F7 (§11.6): ACQUIRE load pairs with the waiter's RELEASE publish.
    if (!reply_deferred &&
        __atomic_load_n(&tcb->reply_wait, __ATOMIC_ACQUIRE)) {
        __atomic_store_n(&tcb->reply_wait, false, __ATOMIC_RELEASE);
        if (tcb->state == TaskState::BLOCKED &&
            sched_context_mark_ready_guarded(*tcb)) {
            IPC_SCHED_TRACE("[WAKE]", "dest=", dest_id,
                            "st=", static_cast<uint64_t>(tcb->state),
                            "inrq=", tcb->in_ready_queue_ ? 1u : 0u,
                            "q=", tcb->msg_queue.count);
            Scheduler::set_task_ready(*tcb);
            tcb->remaining_ticks = tcb->period_ticks;
        }
    }

    // Issue #208: wake ONLY tasks waiting on an IPC channel.  A BLOCKED
    // task may wait in a non-IPC channel (waitpid, pager fault, IRQ,
    // mutex/semaphore/eventgroup/queue) — requeuing it on an unrelated
    // message arrival resumes it with stale wait state (e.g. a waitpid
    // waiter resumes with the -1 block sentinel instead of the child's
    // pid because the waitpid wake protocol never ran).  reply_wait
    // (send_sync) is already handled above; queue-full senders
    // (blocked_on_queue) self-correct on the fullness re-check; receive
    // waiters (blocked_in_recv) consume the arrival.
    if (!reply_deferred && tcb->state == TaskState::BLOCKED &&
        (__atomic_load_n(&tcb->reply_wait, __ATOMIC_ACQUIRE) ||
         tcb->blocked_on_queue != nullptr || tcb->blocked_in_recv) &&
        sched_context_mark_ready_guarded(*tcb)) {
        Scheduler::set_task_ready(*tcb);
        tcb->remaining_ticks = tcb->period_ticks;
    }
#if defined(CONFIG_DEBUG)
    // M2 follow-up evidence (#545 SILENT): a pushed message that leaves
    // the destination BLOCKED with no wait flag set is a lost wakeup.
    if (ok && tcb->state == TaskState::BLOCKED &&
        !__atomic_load_n(&tcb->reply_wait, __ATOMIC_ACQUIRE) &&
        tcb->blocked_on_queue == nullptr && !tcb->blocked_in_recv) {
        __atomic_fetch_add(&g_ipc_wake_gate_missed, 1, __ATOMIC_RELAXED);
    }
#endif
    return ok;
}


bool IPC::send(uint64_t dest_id, const Message &msg, IpcFlags flags) noexcept {
    return ipc_send_internal(dest_id, msg, flags, nullptr);
}

/// @brief Receive a message from the calling task's own queue.
bool IPC::recv(Message &msg) noexcept {
    auto *cur = Scheduler::current_task();
    if (!cur)
        return false;

    bool ok = cur->msg_queue.pop(msg);
    if (ok) {
        // M3 (F3/Q2): record the delivered request's caller identity +
        // token for REPLY_RECV (implicit dest + token, kernel-held).
        note_delivered_request(*cur, msg);
        if (cur->msg_queue.blocked_senders_head) {
            wake_sender(cur->msg_queue, *cur);
        }
    }
    return ok;
}

/// @brief Record a delivered request's caller identity (M3, F3/Q2).
///        No token travels in messages (tokens live only in tickets and
///        sidecar stamps); ticket-liveness plus generation discriminate
///        at REPLY_RECV time.
void IPC::note_delivered_request(TaskControlBlock &receiver,
                                 const Message &msg) noexcept {
    const uint64_t sender_id = msg.sender_id & kIpcSenderIdMask;
    auto *sender = Scheduler::find_task(sender_id);
    receiver.last_caller_id = sender_id;
    receiver.last_caller_gen =
        (sender != nullptr) ? sender->generation : 0;
}

/// @brief Send through a capability-gated endpoint.  The endpoint's message
///        queue is the transport (no task-ID ambient authority).  Blocks on a
///        full queue unless IpcFlags::NONBLOCK; wakes the bound receiver.
bool IPC::send_via_cap(cap::Endpoint *ep, const Message &msg, IpcFlags flags) noexcept {
    if (!ep)
        return false;
    if (ep->revoked())
        return false; // revoked endpoint refuses sends (CSpace revocation)
    if (ep->disposed_)
        return false; // freed mid-flight — never touch ep->q on a freed block

    auto *cur = Scheduler::current_task();

    // M-2 (audit-ipc-cap-syscalls-v0.4.2): a task sending to its OWN bound
    // endpoint would block forever on a full queue it can never drain.  The
    // task-ID self-send guard exists in send() but was missing here.
    TaskControlBlock *bound_check = nullptr;
    {
        sync::ParkLockGuard ep_guard(ep->lock_, "ep:bound_check");
        bound_check = ep->bound_receiver;
    }
    if (cur && bound_check == cur)
        return false;
    // M13 #190: plain-send PASSIVE rule applied directly before the
    // full-queue block / push / wake on the bound receiver.
    if (bound_check != nullptr &&
        !sched_context_plain_send_passive_allowed(bound_check)) {
        return false;
    }

    // M2 follow-up (#545 FIRE, INV-L4): the is_full_locked probe parks on
    // a contended foreign-owned depth instead of spinning with IF=0, so
    // the denied fallback below only triggers for genuine own-guard
    // scopes (fail-closed) — unreachable-by-design on the syscall trap
    // path, which holds no IrqGuard.
    if (ep->q.is_full_locked()) {
        if ((flags & IpcFlags::NONBLOCK) != IpcFlags::NONE)
            return false;
        if (!cur)
            return false;
        if (sched_context_forbids_blocking_wait(cur))
            return false;
        if (!block_sender(ep->q, *cur))
            return false;
        Scheduler::reschedule();
        if (arch::interrupts_enabled()) {
            while (cur->state == TaskState::BLOCKED) {
                arch::pause();
            }
        } else {
            unblock_sender_rollback(ep->q, *cur);
            return false;
        }
        // H-3: dispose() may have run while we were blocked — the endpoint is
        // freed, so never dereference ep->q here.  The disposed_ flag was
        // published under q.lock_ before the wake.
        if (ep->disposed_)
            return false;
        if (ep->q.is_full())
            return false;
    }

    Message m = msg;
    m.sender_id = cur ? cur->id : 0;
    {
        // M3 (F3/Q2): same token rule as IPC::send, applied against the
        // bound receiver (null receiver: no ticket can exist — strip and
        // push).  Drop is not a sender failure.
        TaskControlBlock *rule_recv = nullptr;
        {
            sync::ParkLockGuard guard(ep->lock_, "ep:bound_receiver_rule");
            rule_recv = ep->bound_receiver;
        }
        bool pushed = false;
        bool deferred_reply = false;
        if (rule_recv != nullptr) {
            const DeliverRule rule = deliver_with_reply_rule(*rule_recv, m);
            pushed = (rule != DeliverRule::Full);
            if (pushed && rule == DeliverRule::PushedReply &&
                cur != nullptr) {
                deferred_reply =
                    sched_context_note_reply_delivered(*cur, *rule_recv);
            }
        } else {
            pushed = ep->q.push(m);
        }
        if (!pushed)
            return false;
        if (deferred_reply) {
            // Return-on-reply: client stays BLOCKED; wake is deferred to
            // the server's return-on-receive-block/exit path.
            return true;
        }
    }

    TaskControlBlock *receiver = nullptr;
    {
        sync::ParkLockGuard guard(ep->lock_, "ep:bound_receiver");
        receiver = ep->bound_receiver;
    }
    // Issue #208: same gate as IPC::send — do not requeue a receiver
    // blocked in a non-IPC channel (waitpid, pager, IRQ, ...).  Endpoint
    // receive never blocks, so a BLOCKED bound_receiver waits elsewhere;
    // only IPC-channel waiters (reply_wait, queue-full senders,
    // receive waiters) may wake on message arrival.
    if (receiver && receiver->state == TaskState::BLOCKED &&
        (__atomic_load_n(&receiver->reply_wait, __ATOMIC_ACQUIRE) ||
         receiver->blocked_on_queue != nullptr ||
         receiver->blocked_in_recv) &&
        sched_context_mark_ready_guarded(*receiver)) {
        Scheduler::set_task_ready(*receiver);
        receiver->remaining_ticks = receiver->period_ticks;
    }
    return true;
}

/// @brief Receive from a capability-gated endpoint into the calling task's
///        own queue.  Non-blocking: returns false on an empty endpoint queue.
bool IPC::recv_via_cap(cap::Endpoint *ep, Message &msg) noexcept {
    if (!ep)
        return false;
    if (!ep->q.pop(msg))
        return false;
    // M3 (F3/Q2): endpoint delivery still records the caller for
    // REPLY_RECV (the reply itself goes by task id).
    if (auto *cur = Scheduler::current_task())
        note_delivered_request(*cur, msg);
    if (ep->q.blocked_senders_head) {
        auto *cur = Scheduler::current_task();
        if (cur)
            wake_sender(ep->q, *cur);
    }
    return true;
}

/// @brief Send and block until a reply arrives (client-side synchronous IPC).
///        Reply matching (issue #296): only a message whose sender_id is
///        @p dest_id is ever consumed as the reply.  Non-matching messages
///        (grants, pulses, other senders' traffic) are never touched — they
///        stay queued for their real consumer.  All other dispositions are
///        unchanged from the v1 contract (dest-death reply preservation,
///        #11 oversized-stays-queued clamp, arrival-triggered wake).
errors::IpcError IPC::send_sync_err(uint64_t dest_id, const Message &msg,
                                     Message &reply,
                                     uint32_t reply_max_size) noexcept {
    // #776: exit restores the caller's pre-existing IF; an IrqGuard
    // caller returns masked on every path, while a no-guard trap caller
    // keeps the #513 blocked-wait IRQ-on norm (see WaitIrqRestore).
    WaitIrqRestore wait_irq{};
    // INV-SC-2: PASSIVE target Call order — RUNNING, service, resolve,
    // donate BEFORE token mint / tag arm / publish.  NORMAL targets keep
    // the legacy path byte-identical (no SC required, NO_CONTEXT never).
    bool passive_target = false;
    auto *call_cur = Scheduler::current_task();
    TaskControlBlock *pre_dest = Scheduler::find_task(dest_id);
    if (pre_dest != nullptr && sched_context_target_is_passive(pre_dest)) {
        if (call_cur == nullptr || call_cur->state != TaskState::RUNNING) {
            return errors::IPC_ERR_DONATION_REFUSED;
        }
        sched_context_service_pending();
        pre_dest = Scheduler::find_task(dest_id);
        if (pre_dest == nullptr) {
            return errors::IPC_ERR_NO_REPLY;
        }
        if (pre_dest->state == TaskState::TERMINATED ||
            pre_dest->state == TaskState::REAPED) {
            return errors::IPC_ERR_DONATION_REFUSED;
        }
        if (sched_context_target_is_passive(pre_dest)) {
            const task::SchedContextError sc_err =
                sched_context_donate_for_call_err(*call_cur, *pre_dest);
            if (sc_err != task::SchedContextError::OK) {
                return map_sc_error(sc_err);
            }
            passive_target = true;
        }
    }
    // M3 (F3/Q2): mint the one-shot reply token.  It is armed before the
    // request publish so a server dequeueing the request never observes
    // tag+flag with ticket==0 (transient STALE window); the early ticket
    // is live for the deliver's expected-ticket check.
    const uint32_t token = mint_reply_token();
    // Early ticket arm: publish tag/flag/ticket order before send so the
    // request arrival always sees a live ticket (see step 5 publish block
    // for the second store that re-publishes after tag).
    {
        auto *early_cur = Scheduler::current_task();
        if (early_cur) {
            auto *early_dest = Scheduler::find_task(dest_id);
            if (early_dest != nullptr) {
                // Issue #556 (bench gate find): arm the wait tags BEFORE
                // send, not in the loop publish — a tick can otherwise
                // dispatch the server between send and the loop publish;
                // the server's reply then observes a live ticket with
                // zeroed tags and the token rule falls through to legacy
                // push (reply_recv STALE). The loop re-asserts the same
                // values (idempotent); the send-failure path below
                // disarms (fail-closed).
                __atomic_store_n(&early_cur->reply_wait_dest_id, dest_id,
                                 __ATOMIC_RELEASE);
                __atomic_store_n(&early_cur->reply_wait_dest_gen,
                                 __atomic_load_n(&early_dest->generation,
                                                 __ATOMIC_ACQUIRE),
                                 __ATOMIC_RELEASE);
                __atomic_store_n(&early_cur->reply_wait, true,
                                 __ATOMIC_RELEASE);
            } else {
                __atomic_store_n(&early_cur->reply_wait_dest_id, 0,
                                 __ATOMIC_RELEASE);
                __atomic_store_n(&early_cur->reply_wait_dest_gen, 0,
                                 __ATOMIC_RELEASE);
                __atomic_store_n(&early_cur->reply_wait, false,
                                 __ATOMIC_RELEASE);
            }
            __atomic_store_n(&early_cur->reply_ticket, 0, __ATOMIC_RELEASE);
            __atomic_store_n(&early_cur->reply_ticket, token | kReplyTicketLive, __ATOMIC_RELEASE);
        }
    }
    // Send the request message
    auto *send_cur = Scheduler::current_task();
    if (!ipc_send_internal(dest_id, msg, IpcFlags::NONE, send_cur)) {
        auto *fail_cur = Scheduler::current_task();
        if (fail_cur) {
            ipc_clear_reply_wait_fields(*fail_cur);
            if (passive_target) {
                (void)sched_context_abort_call(*fail_cur, nullptr);
                (void)sched_context_take_abort_code(*fail_cur);
            }
        }
        return errors::IPC_ERR_NO_REPLY;
    }

    // Block waiting for a reply on our own queue
    auto *cur = Scheduler::current_task();
    if (!cur)
        return errors::IPC_ERR_NO_REPLY;

    bool was_blocked = false;
    IPC_SCHED_TRACE("[SYNC]", "cur=", cur->id, "dest=", dest_id,
                    "ty=", msg.type, "q=", cur->msg_queue.count);
    // M3 audit (S2): the direct-switch cap is per wait — reset the
    // attempt counter on wait entry.  Nothing else clears it, so
    // without this the fast path dies after three lifetime waits.
    cur->ipc_direct_attempts = 0;
    for (;;) {
        if (cur->state == TaskState::BLOCKED) {
            // INV-4b: a BLOCKED task takes no locks (F1 gate-denied
            // zombie window).  Go straight back to reschedule +
            // hlt-wait instead of taking.
            Scheduler::reschedule();
            arch::sti();
            arch::hlt();
            arch::cli();
            continue;
        }
        sched_context_service_pending();
        {
            uint32_t latch_err = 0;
            if (sched_context_take_peer_overrun(*cur)) {
                latch_err = static_cast<uint32_t>(
                    errors::IPC_ERR_BUDGET_OVERRUN);
            } else if (sched_context_take_sc_revoked(*cur)) {
                latch_err = static_cast<uint32_t>(
                    errors::IPC_ERR_SCHED_CONTEXT_REVOKED);
            } else if (sched_context_take_abort_code(*cur) ==
                       static_cast<uint8_t>(
                           task::SchedContextError::DONATION_UNWOUND)) {
                latch_err = static_cast<uint32_t>(
                    errors::IPC_ERR_DONATION_UNWOUND);
            }
            if (latch_err != 0) {
                ipc_clear_reply_wait_fields(*cur);
                if (was_blocked) {
                    if (cur->in_ready_queue_) {
                        Scheduler::dequeue_ready(*cur);
                    }
                    cur->state = TaskState::RUNNING;
                }
                sched_context_clear_client_wait(*cur);
                return static_cast<errors::IpcError>(latch_err);
            }
        }
        // Matching reply already queued (covers the reply-arrived-first
        // and peer-died-after-reply cases): consume it without blocking.
        // M3 (F3/Q2): only the one-shot token match counts — other
        // senders' traffic (grants, pulses, stale replies) is never
        // touched.  A clamped oversized match stays queued per #11.
        // M3 sweep: stamp same-sender messages first — a reply pushed
        // between send() and the ticket publish below would otherwise
        // land unstamped and never match (tick-spin until peer death).
        // Try-only: a skip self-heals on the next tick recheck.
        (void)cur->msg_queue.stamp_from_try(dest_id, token);
        bool got = (reply_max_size != 0)
                       ? cur->msg_queue.pop_reply_from_clamped(
                             reply, reply_max_size, dest_id, token)
                       : cur->msg_queue.pop_reply_from(reply, dest_id,
                                                       token);
        if (got) {
            __atomic_store_n(&cur->reply_wait, false, __ATOMIC_RELEASE);
            __atomic_store_n(&cur->reply_wait_dest_id, 0, __ATOMIC_RELEASE);
            __atomic_store_n(&cur->reply_wait_dest_gen, 0, __ATOMIC_RELEASE);
            __atomic_store_n(&cur->reply_ticket, 0, __ATOMIC_RELEASE);
            sched_context_clear_client_wait(*cur);
            if (was_blocked) {
                cur->remaining_ticks = cur->period_ticks;
                // #776: return IF restore is owned by wait_irq.
            }
            return errors::IPC_ERR_OK;
        }
        // Clamped with a matching-but-oversized reply queued: fail closed
        // at once (no block) so the fastpath caller falls back to a full
        // RECEIVE — the pre-#296 immediate-false contract, preserved.
        // M3: the oversized test is token-scoped (a non-token oversized
        // message is somebody else's, never a fail-closed trigger).
        if (reply_max_size != 0 && cur->msg_queue.has_reply_from(dest_id,
                                                                 token)) {
            __atomic_store_n(&cur->reply_wait, false, __ATOMIC_RELEASE);
            __atomic_store_n(&cur->reply_wait_dest_id, 0, __ATOMIC_RELEASE);
            __atomic_store_n(&cur->reply_wait_dest_gen, 0, __ATOMIC_RELEASE);
            __atomic_store_n(&cur->reply_ticket, 0, __ATOMIC_RELEASE);
            if (passive_target) {
                (void)sched_context_abort_call(*cur, nullptr);
                (void)sched_context_take_abort_code(*cur);
            }
            sched_context_clear_client_wait(*cur);
            if (was_blocked) {
                cur->remaining_ticks = cur->period_ticks;
            }
            return errors::IPC_ERR_NO_REPLY;
        }
        // If destination died while we were waiting for a reply, bail out.
        // BUT: a reply may already be queued (the peer delivered its reply
        // and then terminated normally).  In that case the IPC contract is
        // satisfied — pop it above on the next iteration instead of
        // discarding it; only a queue with genuinely nothing from the peer
        // means the peer died before replying.  Non-matching messages are
        // never consumed here, so the queue is left intact on failure.
        auto *dest = Scheduler::find_task(dest_id);
        // M1/F7 (§12.2): a live id whose generation no longer matches the
        // wait tag is a recycled slot — the waited-on task is gone.  The
        // generation check only applies once a wait was armed (was_blocked);
        // the unpublished tag (0) never matches a live generation.
        bool dest_gone =
            !dest || dest->state == TaskState::TERMINATED ||
            dest->state == TaskState::REAPED ||
            (was_blocked &&
             dest->generation !=
                 __atomic_load_n(&cur->reply_wait_dest_gen, __ATOMIC_ACQUIRE));
        if (dest_gone) {
            if (reply_max_size == 0 &&
                cur->msg_queue.has_reply_from(dest_id, token)) {
                continue; // unclamped match present: consume next iteration
            }
            IPC_SCHED_TRACE("[SYNC-FAIL]", "dest-gone cur=", cur->id,
                            "dest=", dest_id, "q=", cur->msg_queue.count,
                            "x=", 0u);
            // Wait is over: never return with a stale BLOCKED marking or a
            // latched reply channel — the caller resumes running now, and a
            // leftover BLOCKED/reply_wait would mislead the next scheduler
            // decision (issue #513 follow-up: stale wait-state livelock).
            __atomic_store_n(&cur->reply_wait, false, __ATOMIC_RELEASE);
            __atomic_store_n(&cur->reply_wait_dest_id, 0, __ATOMIC_RELEASE);
            __atomic_store_n(&cur->reply_wait_dest_gen, 0, __ATOMIC_RELEASE);
            __atomic_store_n(&cur->reply_ticket, 0, __ATOMIC_RELEASE);
            // M1/F7 park-wake bookkeeping (SMP): a cross-CPU
            // wake_reply_waiters_of can READY-mark + enqueue us between
            // the wake observation in reschedule() and this arm — writing
            // RUNNING while still queued would strand a RUNNING task in
            // the runq (briefing §1).  Dequeue first if queued.
            if (was_blocked && cur->in_ready_queue_) {
                Scheduler::dequeue_ready(*cur);
            }
            if (passive_target) {
                (void)sched_context_abort_call(*cur, nullptr);
                (void)sched_context_take_abort_code(*cur);
            }
            sched_context_clear_client_wait(*cur);
            cur->state = TaskState::RUNNING;
            return errors::IPC_ERR_PEER_DIED;
        }

        // M1/F7 (§11.6): publish the wait tag BEFORE the reply_wait flag —
        // RELEASE order lets the death drain observe (tag, flag) atomically.
#if defined(CONFIG_DEBUG)
        // M2 follow-up evidence (#545 SILENT): publishing a reply wait
        // while a matching reply is already queued is the
        // publish-vs-arrival window (the loop-top fast path should have
        // consumed it first).  M3: token-scoped (a non-token message from
        // the peer is somebody else's traffic, not our reply).
        if (cur->msg_queue.has_reply_from(dest_id, token)) {
            __atomic_fetch_add(&g_ipc_block_with_pending_inbox, 1,
                               __ATOMIC_RELAXED);
        }
#endif
        // F1 (#545 SILENT, INV-4b): the post-publish Dekker check as a
        // try-once probe INSIDE the publish guard, AFTER the publish
        // stores (Dekker order: publish then recheck — a probe placed
        // before the publish misses a push+read landing between the two
        // on SMP, losing the wake with no post-publish drain left to
        // catch it).  A reply that arrived between the loop-top empty
        // check and the publish is consumed instead of
        // armed-and-slept-through — and because the probe runs with IF=0
        // while still RUNNING, a tick cannot preempt it mid-take (a
        // preempted take while BLOCKED strands the lock with no INV-C1
        // warning).  A Contended probe means a live holder whose
        // subsequent wake-gate read observes our publish above, so no
        // retry is needed.  A hit unpublishes (never ARMED, never
        // BLOCKED — no waker can be owed one).
        bool late_hit = false;
        bool late_oversized = false;
        {
            arch::IrqGuard publish_guard{};
            __atomic_store_n(&cur->reply_wait_dest_id, dest_id,
                             __ATOMIC_RELEASE);
            __atomic_store_n(&cur->reply_wait_dest_gen,
                             dest->generation, __ATOMIC_RELEASE);
            __atomic_store_n(&cur->reply_wait, true, __ATOMIC_RELEASE);
            // M3 (F3/Q2): arm the one-shot ticket AFTER the tag publish
            // (same RELEASE-ordered window; a delivering reply observes
            // tag + flag + ticket atomically w.r.t. the tick), then sweep
            // (covers the loop-top-check to publish gap).
            __atomic_store_n(&cur->reply_ticket,
                             token | kReplyTicketLive,
                             __ATOMIC_RELEASE);
            (void)cur->msg_queue.stamp_from_try(dest_id, token);
            using QP = MessageQueue::QueueProbe;
            // M3: the Dekker probe is token-scoped — only the one-shot
            // reply counts as a late hit.
            const QP probe =
                (reply_max_size != 0)
                    ? cur->msg_queue.probe_pop_reply_from_clamped(
                          reply, reply_max_size, dest_id, token)
                    : cur->msg_queue.probe_pop_reply_from(reply, dest_id,
                                                          token);
            if (probe == QP::Consumed)
                IPC::ipc_probe_hit_mark();
            else if (probe == QP::Contended)
                IPC::ipc_probe_contended_mark();
            if (probe == QP::Consumed) {
                __atomic_store_n(&cur->reply_wait, false, __ATOMIC_RELEASE);
                __atomic_store_n(&cur->reply_wait_dest_id, 0,
                                 __ATOMIC_RELEASE);
                __atomic_store_n(&cur->reply_wait_dest_gen, 0,
                                 __ATOMIC_RELEASE);
                __atomic_store_n(&cur->reply_ticket, 0, __ATOMIC_RELEASE);
                    late_hit = true;
            } else if (probe == QP::PresentOversized) {
                __atomic_store_n(&cur->reply_wait, false, __ATOMIC_RELEASE);
                __atomic_store_n(&cur->reply_wait_dest_id, 0,
                                 __ATOMIC_RELEASE);
                __atomic_store_n(&cur->reply_wait_dest_gen, 0,
                                 __ATOMIC_RELEASE);
                __atomic_store_n(&cur->reply_ticket, 0, __ATOMIC_RELEASE);
                    late_oversized = true;
            } else {
                cur->state = TaskState::BLOCKED;
                Scheduler::note_block_transition("ipc_send_sync_wait", cur);
                Scheduler::dequeue_ready(*cur);
            }
        }
        if (late_hit) {
            __atomic_store_n(&cur->reply_wait, false, __ATOMIC_RELEASE);
            __atomic_store_n(&cur->reply_wait_dest_id, 0, __ATOMIC_RELEASE);
            __atomic_store_n(&cur->reply_wait_dest_gen, 0, __ATOMIC_RELEASE);
            __atomic_store_n(&cur->reply_ticket, 0, __ATOMIC_RELEASE);
            sched_context_clear_client_wait(*cur);
            cur->remaining_ticks = cur->period_ticks;
            cur->state = TaskState::RUNNING;
            return errors::IPC_ERR_OK;
        }
        if (late_oversized) {
            // Clamped reply present but oversized (same as the loop-top
            // has_reply_from path): fail closed at once, never block.
            __atomic_store_n(&cur->reply_wait, false, __ATOMIC_RELEASE);
            __atomic_store_n(&cur->reply_wait_dest_id, 0, __ATOMIC_RELEASE);
            __atomic_store_n(&cur->reply_wait_dest_gen, 0, __ATOMIC_RELEASE);
            __atomic_store_n(&cur->reply_ticket, 0, __ATOMIC_RELEASE);
            if (passive_target) {
                (void)sched_context_abort_call(*cur, nullptr);
                (void)sched_context_take_abort_code(*cur);
            }
            sched_context_clear_client_wait(*cur);
            cur->remaining_ticks = cur->period_ticks;
            cur->state = TaskState::RUNNING;
            return errors::IPC_ERR_NO_REPLY;
        }
        was_blocked = true;
        wait_irq.note_blocked();
        // M3 (F3/Q3): direct-switch fast path.  The caller is BLOCKED +
        // dequeued with no locks held (INV-C1/INV-4b: the publish guard
        // closed above).  On success the trap applies the arm (no tick
        // wait); on refusal (or a lost trigger) fall through to the
        // classic tick-applied park below.  Bounded attempts, then the
        // tick path unconditionally (no spin, no unbounded trap loop).
        if (cur->ipc_direct_attempts < kDirectMaxAttempts) {
            ++cur->ipc_direct_attempts;
            if (Scheduler::try_direct_switch(*cur)) {
                arch::sti();
                arch::sched_apply_trigger();
                arch::pause();
            }
        }
        if (cur->state != TaskState::BLOCKED) {
            continue; // Direct switch applied (or a wake won the race).
        }
        Scheduler::reschedule();
        // Issue #513 (face A/C hang): the wait yields UNCONDITIONALLY.
        // A kernel task reaching this loop with SIE=0 (inherited IRQ-off
        // window) would sleep through every wakeup source with a bare
        // hlt: no timer IRQ fires, the TimerWheel deadline can never
        // expire, and the bounded wait below degrades to an unexitable
        // wedge.  Trap/IPC entry owns the IRQ state (SIE=0, no locks
        // held), so sti is safe for both flavors (idempotent when SIE
        // is already 1).  Mirrors the sys_receive/sys_recv_fast fix.
        arch::sti();
        arch::hlt();
        arch::cli();
        // Resume (reply arrival or spurious non-matching wake): re-check
        // for the matching reply at the top; otherwise re-block.
    }
}

/// @brief Send and block until a reply arrives (client-side synchronous IPC).
bool IPC::send_sync(uint64_t dest_id, const Message &msg, Message &reply,
                    uint32_t reply_max_size) noexcept {
    return send_sync_err(dest_id, msg, reply, reply_max_size) ==
           errors::IPC_ERR_OK;
}

/// @brief Bounded send_sync for server proxies (issues #241, #48).
errors::IpcError IPC::send_sync_bounded_err(uint64_t dest_id,
                                            const Message &msg,
                                            Message &reply,
                                            uint64_t timeout_ticks,
                                            uint64_t reply_type,
                                            IpcFlags flags) noexcept {
    // #776: exit restores the caller's pre-existing IF (see
    // WaitIrqRestore for the #513 blocked no-guard case).
    WaitIrqRestore wait_irq{};
    // INV-SC-2: PASSIVE target Call order — RUNNING, service, resolve,
    // donate BEFORE token mint / tag arm / publish.
    bool passive_target = false;
    auto *call_cur = Scheduler::current_task();
    TaskControlBlock *pre_dest = Scheduler::find_task(dest_id);
    if (pre_dest != nullptr && sched_context_target_is_passive(pre_dest)) {
        if (call_cur == nullptr || call_cur->state != TaskState::RUNNING) {
            return errors::IPC_ERR_DONATION_REFUSED;
        }
        sched_context_service_pending();
        pre_dest = Scheduler::find_task(dest_id);
        if (pre_dest == nullptr) {
            return errors::IPC_ERR_NO_REPLY;
        }
        if (pre_dest->state == TaskState::TERMINATED ||
            pre_dest->state == TaskState::REAPED) {
            return errors::IPC_ERR_DONATION_REFUSED;
        }
        if (sched_context_target_is_passive(pre_dest)) {
            const task::SchedContextError sc_err =
                sched_context_donate_for_call_err(*call_cur, *pre_dest);
            if (sc_err != task::SchedContextError::OK) {
                return map_sc_error(sc_err);
            }
            passive_target = true;
        }
    }
    // M3 (F3/Q2): mint the token here so the publish below always has
    // one, even when the send itself fails closed early.  The request
    // carries no token (the token lives only in tickets and stamps).
    const uint32_t token = mint_reply_token();
    {
        auto *early_cur = Scheduler::current_task();
        if (early_cur) {
            auto *early_dest = Scheduler::find_task(dest_id);
            if (early_dest != nullptr) {
                // Issue #556: same wait-tag pre-arm as send_sync_err —
                // a tick can dispatch the server between send and the
                // loop publish (see above). Loop re-asserts idempotently.
                __atomic_store_n(&early_cur->reply_wait_dest_id, dest_id,
                                 __ATOMIC_RELEASE);
                __atomic_store_n(&early_cur->reply_wait_dest_gen,
                                 __atomic_load_n(&early_dest->generation,
                                                 __ATOMIC_ACQUIRE),
                                 __ATOMIC_RELEASE);
                __atomic_store_n(&early_cur->reply_wait, true,
                                 __ATOMIC_RELEASE);
            } else {
                __atomic_store_n(&early_cur->reply_wait_dest_id, 0, __ATOMIC_RELEASE);
                __atomic_store_n(&early_cur->reply_wait_dest_gen, 0, __ATOMIC_RELEASE);
                __atomic_store_n(&early_cur->reply_wait, false, __ATOMIC_RELEASE);
            }
            __atomic_store_n(&early_cur->reply_ticket, 0, __ATOMIC_RELEASE);
            __atomic_store_n(&early_cur->reply_ticket, token | kReplyTicketLive, __ATOMIC_RELEASE);
        }
    }
    auto *send_cur = Scheduler::current_task();
    if (!ipc_send_internal(dest_id, msg, flags, send_cur)) {
        auto *fail_cur = Scheduler::current_task();
        if (fail_cur) {
            ipc_clear_reply_wait_fields(*fail_cur);
            if (passive_target) {
                (void)sched_context_abort_call(*fail_cur, nullptr);
                (void)sched_context_take_abort_code(*fail_cur);
            }
        }
        return errors::IPC_ERR_NO_REPLY;
    }
    auto *cur = Scheduler::current_task();
    if (!cur) {
        return errors::IPC_ERR_NO_REPLY;
    }
    if (timeout_ticks != 0) {
        if (!recv_wait_arm(*cur, timeout_ticks)) {
            ipc_clear_reply_wait_fields(*cur);
            if (passive_target) {
                (void)sched_context_abort_call(*cur, nullptr);
                (void)sched_context_take_abort_code(*cur);
            }
            sched_context_clear_client_wait(*cur);
            return errors::IPC_ERR_NO_REPLY; // fail-closed: no arm, no block
        }
    }
    bool was_blocked = false;
    bool armed_here = (timeout_ticks != 0);
    // M3 audit (S2): per-wait attempt budget — reset on wait entry
    // (see send_sync_err; same lifetime-saturation hazard here).
    cur->ipc_direct_attempts = 0;
    for (;;) {
        if (cur->state == TaskState::BLOCKED) {
            // INV-4b: a BLOCKED task takes no locks (F1 gate-denied
            // zombie window).  Go straight back to reschedule +
            // hlt-wait instead of taking.
            Scheduler::reschedule();
            arch::sti();
            arch::hlt();
            arch::cli();
            continue;
        }
        sched_context_service_pending();
        {
            uint32_t latch_err = 0;
            if (sched_context_take_peer_overrun(*cur)) {
                latch_err = static_cast<uint32_t>(
                    errors::IPC_ERR_BUDGET_OVERRUN);
            } else if (sched_context_take_sc_revoked(*cur)) {
                latch_err = static_cast<uint32_t>(
                    errors::IPC_ERR_SCHED_CONTEXT_REVOKED);
            } else if (sched_context_take_abort_code(*cur) ==
                       static_cast<uint8_t>(
                           task::SchedContextError::DONATION_UNWOUND)) {
                latch_err = static_cast<uint32_t>(
                    errors::IPC_ERR_DONATION_UNWOUND);
            }
            if (latch_err != 0) {
                ipc_clear_reply_wait_fields(*cur);
                if (armed_here) {
                    recv_wait_cancel(*cur);
                }
                if (was_blocked) {
                    if (cur->in_ready_queue_) {
                        Scheduler::dequeue_ready(*cur);
                    }
                    cur->state = TaskState::RUNNING;
                }
                sched_context_clear_client_wait(*cur);
                return static_cast<errors::IpcError>(latch_err);
            }
        }
        // M3 sweep (same send-to-publish race as send_sync).
        (void)cur->msg_queue.stamp_from_try(dest_id, token, reply_type);
        bool got = cur->msg_queue.pop_reply_from(reply, dest_id, token,
                                                 reply_type);
        if (got) {
            __atomic_store_n(&cur->reply_wait, false, __ATOMIC_RELEASE);
            __atomic_store_n(&cur->reply_wait_dest_id, 0, __ATOMIC_RELEASE);
            __atomic_store_n(&cur->reply_wait_dest_gen, 0, __ATOMIC_RELEASE);
            __atomic_store_n(&cur->reply_ticket, 0, __ATOMIC_RELEASE);
            sched_context_clear_client_wait(*cur);
            if (armed_here) {
                recv_wait_cancel(*cur);
            }
            if (was_blocked) {
                cur->remaining_ticks = cur->period_ticks;
            }
            return errors::IPC_ERR_OK;
        }
        if (cur->recv_timed_out) {
            __atomic_store_n(&cur->reply_wait, false, __ATOMIC_RELEASE);
            __atomic_store_n(&cur->reply_wait_dest_id, 0, __ATOMIC_RELEASE);
            __atomic_store_n(&cur->reply_wait_dest_gen, 0, __ATOMIC_RELEASE);
            __atomic_store_n(&cur->reply_ticket, 0, __ATOMIC_RELEASE);
            cur->recv_timed_out = false;
            recv_wait_cancel(*cur);
            // Wait over: caller resumes running (see above).
            // M1/F7 park-wake bookkeeping (SMP): dequeue first if a
            // cross-CPU death-drain wake queued us after our own wake
            // observation (same RUNNING-in-runq hazard as send_sync).
            if (was_blocked && cur->in_ready_queue_) {
                Scheduler::dequeue_ready(*cur);
            }
            if (passive_target) {
                (void)sched_context_abort_call(*cur, nullptr);
                (void)sched_context_take_abort_code(*cur);
            }
            sched_context_clear_client_wait(*cur);
            cur->state = TaskState::RUNNING;
            return errors::IPC_ERR_TIMEOUT; // bounded expiry: fail-closed
        }
        auto *dest = Scheduler::find_task(dest_id);
        // M1/F7 (§12.2): generation check gated on armed wait (see send_sync).
        bool dest_gone =
            !dest || dest->state == TaskState::TERMINATED ||
            dest->state == TaskState::REAPED ||
            (was_blocked &&
             dest->generation !=
                 __atomic_load_n(&cur->reply_wait_dest_gen, __ATOMIC_ACQUIRE));
        if (dest_gone) {
            if (cur->msg_queue.has_reply_from(dest_id, token, reply_type)) {
                continue; // unclamped match present: consume next iteration
            }
            if (armed_here) {
                recv_wait_cancel(*cur);
            }
            // Wait is over (see above): clear the channel, restore RUNNING.
            // M1/F7 park-wake bookkeeping (SMP): dequeue first if queued
            // (same RUNNING-in-runq hazard as the send_sync dest-gone arm).
            __atomic_store_n(&cur->reply_wait, false, __ATOMIC_RELEASE);
            __atomic_store_n(&cur->reply_wait_dest_id, 0, __ATOMIC_RELEASE);
            __atomic_store_n(&cur->reply_wait_dest_gen, 0, __ATOMIC_RELEASE);
            __atomic_store_n(&cur->reply_ticket, 0, __ATOMIC_RELEASE);
            if (was_blocked && cur->in_ready_queue_) {
                Scheduler::dequeue_ready(*cur);
            }
            if (passive_target) {
                (void)sched_context_abort_call(*cur, nullptr);
                (void)sched_context_take_abort_code(*cur);
            }
            sched_context_clear_client_wait(*cur);
            cur->state = TaskState::RUNNING;
            return errors::IPC_ERR_PEER_DIED;
        }
        // M1/F7 (§11.6): publish the wait tag BEFORE the reply_wait flag.
        // F1 (#545, INV-4b): the post-publish Dekker check as a try-once
        // probe INSIDE the publish guard, AFTER the publish stores
        // (Dekker order: publish then recheck — a probe placed before
        // the publish misses a push+read landing between the two on
        // SMP).  Contended = live holder whose wake-gate read observes
        // our publish above, so no retry is needed.  A hit unpublishes
        // (never ARMED — no waker can be owed one).
        bool late_hit = false;
        {
            arch::IrqGuard publish_guard{};
            __atomic_store_n(&cur->reply_wait_dest_id, dest_id,
                             __ATOMIC_RELEASE);
            __atomic_store_n(&cur->reply_wait_dest_gen,
                             dest->generation, __ATOMIC_RELAXED);
            __atomic_store_n(&cur->reply_wait, true, __ATOMIC_RELEASE);
            // M3 (F3/Q2): arm the one-shot ticket with the publish, then
            // sweep (covers the loop-top-check to publish gap).
            __atomic_store_n(&cur->reply_ticket,
                             token | kReplyTicketLive,
                             __ATOMIC_RELEASE);
            (void)cur->msg_queue.stamp_from_try(dest_id, token, reply_type);
            using QP = MessageQueue::QueueProbe;
            // M3: token-scoped probe (only the one-shot reply counts).
            const QP probe =
                cur->msg_queue.probe_pop_reply_from(reply, dest_id, token,
                                                    reply_type);
            if (probe == QP::Consumed)
                IPC::ipc_probe_hit_mark();
            else if (probe == QP::Contended)
                IPC::ipc_probe_contended_mark();
            if (probe == QP::Consumed) {
                __atomic_store_n(&cur->reply_wait, false, __ATOMIC_RELEASE);
                __atomic_store_n(&cur->reply_wait_dest_id, 0,
                                 __ATOMIC_RELEASE);
                __atomic_store_n(&cur->reply_wait_dest_gen, 0,
                                 __ATOMIC_RELEASE);
                __atomic_store_n(&cur->reply_ticket, 0, __ATOMIC_RELEASE);
                    late_hit = true;
            } else {
                cur->state = TaskState::BLOCKED;
                Scheduler::note_block_transition("ipc_send_sync_bnd_wait",
                                                 cur);
                Scheduler::dequeue_ready(*cur);
            }
        }
        if (late_hit) {
            __atomic_store_n(&cur->reply_wait, false, __ATOMIC_RELEASE);
            __atomic_store_n(&cur->reply_wait_dest_id, 0, __ATOMIC_RELEASE);
            __atomic_store_n(&cur->reply_wait_dest_gen, 0, __ATOMIC_RELEASE);
            __atomic_store_n(&cur->reply_ticket, 0, __ATOMIC_RELEASE);
            sched_context_clear_client_wait(*cur);
            if (armed_here) {
                recv_wait_cancel(*cur);
            }
            cur->remaining_ticks = cur->period_ticks;
            cur->state = TaskState::RUNNING;
            return errors::IPC_ERR_OK;
        }
        was_blocked = true;
        wait_irq.note_blocked();
        // M3 (F3/Q3): direct-switch fast path (same shape as send_sync;
        // the wheel timeout armed above is NOT re-armed here, so a failed
        // direct attempt can never extend the bounded wait).
        if (cur->ipc_direct_attempts < kDirectMaxAttempts) {
            ++cur->ipc_direct_attempts;
            if (Scheduler::try_direct_switch(*cur)) {
                arch::sti();
                arch::sched_apply_trigger();
                arch::pause();
            }
        }
        if (cur->state != TaskState::BLOCKED) {
            continue; // Direct switch applied (or a wake won the race).
        }
        Scheduler::reschedule();
        // Issue #513 (face A/C hang): unconditional yield (see send_sync
        // above — same SIE=0 wedge through the bounded wait below).
        arch::sti();
        arch::hlt();
        arch::cli();
    }
}

/// @brief Bounded send_sync for server proxies (issues #241, #48).
bool IPC::send_sync_bounded(uint64_t dest_id, const Message &msg,
                            Message &reply, uint64_t timeout_ticks,
                            uint64_t reply_type) noexcept {
    return send_sync_bounded_err(dest_id, msg, reply, timeout_ticks,
                                 reply_type) == errors::IPC_ERR_OK;
}

/// @brief Reply to the recorded caller and wait for the next request
///        (M3, N5: REPLY_RECV fast path body).
///        The reply is validated against the kernel-held triple, stamped
///        with the one-shot token, and delivered through the same
///        token rule as a plain send (atomic consume + stamp + push).
///        The caller triple is NOT cleared on success: a second reply
///        without an intervening new request finds the consumed token
///        and fails REPLY_STALE (one-shot).  A new request overwrites
///        the triple via note_delivered_request.
errors::IpcError IPC::reply_recv_err(Message &reply, uint32_t reply_type,
                                     uint32_t reply_len, Message &msg,
                                     uint64_t next_cap) noexcept {
    // #776: exit restores the caller's pre-existing IF unless a trap wait
    // blocked with no IrqGuard (see WaitIrqRestore).
    WaitIrqRestore wait_irq{};
    (void)next_cap; // Reserved for the cap-gated variant (always 0 today).
    auto *cur = Scheduler::current_task();
    if (!cur)
        return errors::IPC_ERR_REPLY_BAD_ARGS;
    if (reply_len > IPC_MAX_MSG_SIZE)
        return errors::IPC_ERR_REPLY_BAD_ARGS;
    // Validate the kernel-held triple (implicit dest: the server cannot
    // name a foreign caller; the live ticket is the token).
    if (cur->last_caller_id == 0)
        return errors::IPC_ERR_REPLY_NO_TOKEN;
    auto *caller = Scheduler::find_task(cur->last_caller_id);
    if (caller == nullptr || caller->generation != cur->last_caller_gen ||
        __atomic_load_n(&caller->reply_ticket, __ATOMIC_ACQUIRE) == 0) {
        return errors::IPC_ERR_REPLY_STALE;
    }
    // Defensive: reply path never leaves blocked_in_recv true on a RUNNING return
    cur->blocked_in_recv = false;
    // Build the outbound reply and deliver through the token rule (which
    // atomically consumes the ticket, stamps, and pushes; the wake gates
    // run inside deliver's caller path as for a plain send).
    Message out{};
    out.type = reply_type;
    out.data_size = reply_len;
    for (uint32_t i = 0; i < reply_len; ++i)
        out.data[i] = reply.data[i];
    out.sender_id = cur->id;
    bool reply_deferred = false;
    {
        const uint32_t expected = __atomic_load_n(&caller->reply_ticket, __ATOMIC_ACQUIRE);
        const DeliverRule rule = deliver_with_reply_rule(*caller, out, expected);
        if (rule != DeliverRule::PushedReply)
            return errors::IPC_ERR_REPLY_STALE;
        reply_deferred = sched_context_note_reply_delivered(*cur, *caller);
    }
    // Wake the caller exactly like a plain-send arrival (reply-wait flag
    // + #208 channel rule).  Return-on-reply defers the wake to the
    // server's return-on-receive-block/running-exit path.
    if (!reply_deferred &&
        __atomic_load_n(&caller->reply_wait, __ATOMIC_ACQUIRE)) {
        __atomic_store_n(&caller->reply_wait, false, __ATOMIC_RELEASE);
        if (caller->state == TaskState::BLOCKED &&
            sched_context_mark_ready_guarded(*caller)) {
            Scheduler::set_task_ready(*caller);
            caller->remaining_ticks = caller->period_ticks;
        }
    }
    if (!reply_deferred && caller->state == TaskState::BLOCKED &&
        (__atomic_load_n(&caller->reply_wait, __ATOMIC_ACQUIRE) ||
         caller->blocked_on_queue != nullptr ||
         caller->blocked_in_recv) &&
        sched_context_mark_ready_guarded(*caller)) {
        Scheduler::set_task_ready(*caller);
        caller->remaining_ticks = caller->period_ticks;
    }
    // Wait for the next request: the sys_receive forever-leg shape
    // (bounded hlt-wait, INV-4b gated takes, direct-switch entry).
    bool was_blocked = false;
    // M3 audit (S2): per-wait attempt budget — reset on wait entry.
    // A REPLY_RECV server loop would otherwise lose the fast path
    // after three served requests.
    cur->ipc_direct_attempts = 0;
    for (;;) {
        if (cur->state == TaskState::BLOCKED) {
            // INV-4b: a BLOCKED task takes no locks (F1 gate-denied
            // zombie window).  Go straight back to reschedule +
            // hlt-wait instead of taking.
            Scheduler::reschedule();
            arch::sti();
            arch::hlt();
            arch::cli();
            continue;
        }
        sched_context_service_pending();
        if (sched_context_return_pending(cur) &&
            sched_context_return_on_running_exit(*cur, false)) {
            Scheduler::reschedule();
            arch::sti();
            arch::hlt();
            arch::cli();
            continue;
        }
        {
            bool got = cur->msg_queue.pop(msg);
            if (got && sched_context_return_pending(cur) &&
                sched_context_return_on_running_exit(*cur, true)) {
                Scheduler::reschedule();
                arch::sti();
                arch::hlt();
                arch::cli();
                continue;
            }
            if (got) {
                note_delivered_request(*cur, msg);
                if (cur->msg_queue.blocked_senders_head)
                    wake_sender(cur->msg_queue, *cur);
                if (was_blocked) {
                    cur->remaining_ticks = cur->period_ticks;
                }
                cur->blocked_in_recv = false;
                cur->state = TaskState::RUNNING;
                return errors::IPC_ERR_OK;
            }
        }
        bool probe_hit = false;
        {
            arch::IrqGuard publish_guard{};
            cur->blocked_in_recv = true;
            using QP = MessageQueue::QueueProbe;
            const QP probe = cur->msg_queue.probe_pop(msg);
            if (probe == QP::Consumed) {
                IPC::ipc_probe_hit_mark();
                cur->blocked_in_recv = false;
                probe_hit = true;
            } else {
                if (probe == QP::Contended)
                    IPC::ipc_probe_contended_mark();
                cur->state = TaskState::BLOCKED;
                Scheduler::note_block_transition("ipc_recv_probe_wait", cur);
                Scheduler::dequeue_ready(*cur);
            }
        }
        // R1: the first next-request block publish closed above; return
        // the donated SC before the server parks.
        if (!probe_hit && cur->state == TaskState::BLOCKED &&
            cur->blocked_in_recv) {
            (void)sched_context_return_on_receive_block(*cur);
        }
        // wake_sender half runs AFTER the guard (it takes the queue
        // lock itself): mirrors IPC::recv's pop+wake pairing.
        if (probe_hit) {
            if (sched_context_return_pending(cur) &&
                sched_context_return_on_running_exit(*cur, true)) {
                Scheduler::reschedule();
                arch::sti();
                arch::hlt();
                arch::cli();
                continue;
            }
            note_delivered_request(*cur, msg);
            if (cur->msg_queue.blocked_senders_head)
                wake_sender(cur->msg_queue, *cur);
            if (was_blocked) {
                cur->remaining_ticks = cur->period_ticks;
            }
            cur->blocked_in_recv = false;
            cur->state = TaskState::RUNNING;
            return errors::IPC_ERR_OK;
        }
        was_blocked = true;
        wait_irq.note_blocked();
        // M3 (F3/Q3): direct-switch fast path (same shape as send_sync;
        // the waiter owns no timeout arm here — the wait is forever, so
        // no re-arm discipline applies).
        if (cur->ipc_direct_attempts < kDirectMaxAttempts) {
            ++cur->ipc_direct_attempts;
            if (Scheduler::try_direct_switch(*cur)) {
                arch::sti();
                arch::sched_apply_trigger();
                arch::pause();
            }
        }
        if (cur->state != TaskState::BLOCKED) {
            continue; // Direct switch applied (or a wake won the race).
        }
        Scheduler::reschedule();
        arch::sti();
        arch::hlt();
        arch::cli();
        // Resume: recheck the inbox first, gated on non-BLOCKED (INV-4b).
        if (cur->state != TaskState::BLOCKED) {
            bool got2 = cur->msg_queue.pop(msg);
            if (got2 && sched_context_return_pending(cur) &&
                sched_context_return_on_running_exit(*cur, true)) {
                Scheduler::reschedule();
                arch::sti();
                arch::hlt();
                arch::cli();
                continue;
            }
            if (got2) {
                note_delivered_request(*cur, msg);
                if (cur->msg_queue.blocked_senders_head)
                    wake_sender(cur->msg_queue, *cur);
                cur->remaining_ticks = cur->period_ticks;
                cur->blocked_in_recv = false;
                cur->state = TaskState::RUNNING;
                return errors::IPC_ERR_OK;
            }
        }
    }
}

/// @brief Return a reference to a task's message queue (asserts existence).
MessageQueue &IPC::queue(uint64_t task_id) {
    auto *tcb = Scheduler::find_task(task_id);
    ENSURE(tcb != nullptr);
    return tcb->msg_queue;
}

/// @brief Block the current task on a full queue (priority inheritance if
/// sender is more urgent).
///
/// # Scheduling contract (WEDGE-invariant)
///
/// After this call the task's state is `BLOCKED`.  The scheduler's
/// [WEDGE] detector (scheduler.cpp:838) enforces that a BLOCKED task
/// must NEVER have `in_ready_queue_ == true`.  Violating this invariant
/// triggers the [WEDGE] diagnostic and, if an orphan (non-linkable)
/// READY/RUNNING task is also present, a hard halt.
///
/// Every call MUST dequeue the task from the ready queue BEFORE setting
/// state = BLOCKED:
///
///   task.state = TaskState::BLOCKED;
///   kernel::Scheduler::dequeue_ready(task);   // <-- mandatory
///
/// **Precondition:** `task` must be a valid, live TaskControlBlock
/// (magic == TCB_MAGIC).  The caller is typically the current task
/// (established via `Scheduler::set_current()` or RMS dispatch).
///
/// **Postcondition:**
///   - `task.state == TaskState::BLOCKED`
///   - `task.in_ready_queue_ == false`  — ready-queue membership revoked
///   - `task.blocked_on_queue == &q`    — linked into q's sender list
///   - `task.priority` may be lowered by the priority-inheritance boost
///     (owner's priority raised if sender is more urgent).
///
/// **Caller discipline:**
///   - The scheduler lock (`scheduler_lock_`) must NOT be held when
///     entering this function.  Note: `ReadyQueueManager::remove` is
///     lock-free (ready_queue_manager.cpp:75-91) — the section is protected
///     by IRQ exclusion (`arch::IrqGuard`, see docs/irqguard-ledger.md S1),
///     not by a lock; dequeue_ready does not acquire scheduler_lock_.
///     If the caller holds the lock it must release it first, otherwise any
///     later non-lock-free scheduler call will spin-wait on the spinlock
///     until released, which can deadlock if the holder is the same CPU
///     (non-recursive spinlock).
///   - Interrupts: `dequeue_ready` does not disable interrupts.  Callers
///     should ensure IRQ safety is managed externally (e.g., via
///     `arch::IrqGuard` in `IPC::send`).
///   - After return, the caller MUST invoke `Scheduler::reschedule()` to
///     request a deferred context switch (INV-4).  A BLOCKED caller is
///     parked by reschedule() until woken (INV-4a) instead of running on
///     while BLOCKED.  The spin-wait loop in
///     `IPC::send()` handles gate-denied contexts.  Calling `reschedule()` without
///     having dequeued the task first would leave it BLOCKED+inrq and
///     trigger the [WEDGE] invariant violation on the very next tick.
///   - When IPC::send's spin-wait is active, the task's state is temporarily
///     BLOCKED on-CPU — this is the one legitimate case of a BLOCKED task
///     having CPU ownership (INV-4 deferred switch).  The ready-queue
///     invariant is what matters; CPU ownership is separate.
///
/// # WEDGE-avoidance summary
///
/// Every transition to BLOCKED must be atomic with dequeue_ready, and
/// every waiter-list link must precede the BLOCKED transition:
///   | code                                              | invariant |
///   |---------------------------------------------------|-----------|
///   | link; state = BLOCKED; + dequeue_ready();         | OK        |
///   | state = BLOCKED; (no dequeue)                      | WEDGE     |
///   | state = BLOCKED; + dequeue, link after (racy)      | WEDGE     |
///
/// This function implements the correct pattern (link + BLOCKED +
/// dequeue under q.lock_ + IrqGuard).  Callers that set
/// `state = BLOCKED` independently (e.g., `monitor_task_entry`,
/// `Scheduler::terminate`) must also dequeue first.
bool IPC::block_sender(MessageQueue &q, TaskControlBlock &task) {
    if (sched_context_forbids_blocking_wait(&task)) {
        return false;
    }
    // INV-C2 (M2 follow-up #545 SILENT): queue lock first, then the
    // IRQ-atomic publish inside it.  Linking before the BLOCKED transition
    // closes the pop-vs-link lost-wakeup window: dequeue_ready is lock-free
    // (ledger S5), so no scheduler lock nests inside q.lock_.
    sync::ParkLockGuard guard(q.lock_, "mq:block_sender");
    {
        arch::IrqGuard irq_guard{};
        task.blocked_on_queue = &q;
        TaskControlBlock **pp = &q.blocked_senders_head;
        while (*pp && (*pp)->priority >= task.priority)
            pp = &(*pp)->blocked_next;
        task.blocked_next = *pp;
        *pp = &task;
        if (!task.blocked_next)
            q.blocked_senders_tail = &task;

        task.state = TaskState::BLOCKED;
        Scheduler::note_block_transition("ipc_queue_send_wait", &task);
        kernel::Scheduler::dequeue_ready(task);

        // Priority inheritance — boost owner when higher-priority sender
        // blocks. FIX(sched-race): the read-modify-write of q.owner->priority
        // and the move_priority() re-index stay atomic against the timer
        // ISR's deadline demote / sporadic priority changes (same IrqGuard
        // as the publish above).  q.lock_ is a plain spinlock (does not
        // mask IRQs); IrqGuard excludes the ISR so old/new
        // effective_priority snapshots stay consistent.
        if (q.owner && task.priority > q.owner->priority) {
            // G2: q.owner is magic-guarded live here — bind a reference
            // (docs/irqguard-ledger.md §G2-A).  move_priority MUST stay
            // between the old/new effective_priority snapshots.
            TaskControlBlock &owner = *q.owner;
            uint64_t old_prio = Scheduler::effective_priority(&owner);
            owner.priority = task.priority;
            uint64_t new_prio = Scheduler::effective_priority(&owner);
            // Only re-bucket when the owner is a ready-queue member.  A
            // BLOCKED owner has no bucket; enqueueing it here would insert a
            // BLOCKED task into the runq ([WEDGE] INV-2).  The field write
            // above is always correct — set_task_ready() later enqueues it at
            // the boosted priority.  Mirrors Scheduler::set_priority.
            if (old_prio != new_prio && owner.in_ready_queue_)
                Scheduler::move_priority(owner, old_prio, new_prio);
        }
        // F1 (#545, INV-4b): release the queue lock while still under the
        // caller's IrqGuard, so BLOCKED-marking and unlock are one atomic,
        // IF=0 step — a tick cannot preempt between them and strand the
        // lock with the task descheduled (no INV-C1 check on that path).
        guard.release();
    }

    return true;
}

/// @brief Unblock the oldest blocked sender and restore receiver priority.
void IPC::wake_sender(MessageQueue &q, TaskControlBlock &receiver) {
    TaskControlBlock *task;

    // Pop sender from head under the queue lock.  set_task_ready and priority
    // restore run outside the lock (they take scheduler_lock_ internally).
    {
        sync::ParkLockGuard guard(q.lock_, "mq:wake_sender_pop");

        if (!q.blocked_senders_head)
            return;

        task = q.blocked_senders_head;
        q.blocked_senders_head = task->blocked_next;
        if (!q.blocked_senders_head)
            q.blocked_senders_tail = nullptr;
        task->blocked_next = nullptr;
        task->blocked_on_queue = nullptr;
    }

    if (task->state != TaskState::TERMINATED &&
        sched_context_mark_ready_guarded(*task)) {
        Scheduler::set_task_ready(*task);
        task->remaining_ticks = task->period_ticks;
    }

    // Priority inheritance — restore receiver priority after sender removal.
    // FIX(sched-race): same IRQ-safety rationale as block_sender's boost.
    {
        sync::ParkLockGuard guard(q.lock_, "mq:wake_sender_pi");
        uint64_t max_prio = receiver.base_priority;
        auto *cur_bs = q.blocked_senders_head;
        while (cur_bs) {
            if (cur_bs->priority > max_prio)
                max_prio = cur_bs->priority;
            cur_bs = cur_bs->blocked_next;
        }
        arch::IrqGuard irq_guard{};
        uint64_t old_prio = Scheduler::effective_priority(&receiver);
        receiver.priority = max_prio;
        uint64_t new_prio = Scheduler::effective_priority(&receiver);
        // Re-bucket only runq members; a BLOCKED/RUNNING receiver has no
        // bucket to move and is re-enqueued later via effective_priority.
        if (old_prio != new_prio && receiver.in_ready_queue_)
            Scheduler::move_priority(receiver, old_prio, new_prio);
    }
}

/// @brief Wake every reply waiter of a dying task (M1/F7, INV-MK-11).
void IPC::wake_reply_waiters_of(TaskControlBlock &dead) noexcept {
    // No scheduler lock held (set_task_ready takes it on the not-own-CPU
    // branch).  IrqGuard pins the all_tasks_ walk against a concurrent
    // recycle on this CPU; cross-CPU teardown is serialized by the
    // waiter's own loop-top re-check (tag + find_task + state).
    arch::IrqGuard irq_guard{};
    const uint64_t dead_id = dead.id;
    const uint32_t dead_gen = dead.generation;
    Scheduler::TaskIter it{};
    for (TaskControlBlock *w = it.next(&dead); w != nullptr;
         w = it.next(&dead)) {
        // §12.1 dead-state filter: never touch TERMINATED/REAPED TCBs.
        if (w->state == TaskState::TERMINATED || w->state == TaskState::REAPED)
            continue;
        // M1/F7 (§11.6): ACQUIRE the flag first; the tag is only meaningful
        // when the flag was observably set.
        if (!__atomic_load_n(&w->reply_wait, __ATOMIC_ACQUIRE))
            continue;
        if (__atomic_load_n(&w->reply_wait_dest_id, __ATOMIC_ACQUIRE) !=
            dead_id)
            continue;
        if (__atomic_load_n(&w->reply_wait_dest_gen, __ATOMIC_ACQUIRE) !=
            dead_gen)
            continue;
        // Wake-only (never arms a switch, never clears the waiter's flag):
        // the waiter owns its reply_wait clear and re-checks the queued
        // reply first at loop top, so a pre-death reply is never lost (#296).
        Scheduler::set_task_ready(*w);
        w->remaining_ticks = w->period_ticks;
    }
}

uint64_t IPC::ipc_wake_gate_missed_count() noexcept {
#if defined(CONFIG_DEBUG)
    return __atomic_load_n(&g_ipc_wake_gate_missed, __ATOMIC_RELAXED);
#else
    return 0;
#endif
}

uint64_t IPC::ipc_block_with_pending_inbox_count() noexcept {
#if defined(CONFIG_DEBUG)
    return __atomic_load_n(&g_ipc_block_with_pending_inbox, __ATOMIC_RELAXED);
#else
    return 0;
#endif
}

uint64_t IPC::ipc_probe_hit_count() noexcept {
#if defined(CONFIG_DEBUG)
    return __atomic_load_n(&g_ipc_probe_hit, __ATOMIC_RELAXED);
#else
    return 0;
#endif
}

uint64_t IPC::ipc_probe_contended_count() noexcept {
#if defined(CONFIG_DEBUG)
    return __atomic_load_n(&g_ipc_probe_contended, __ATOMIC_RELAXED);
#else
    return 0;
#endif
}

uint64_t IPC::ipc_reply_dropped_count() noexcept {
#if defined(CONFIG_DEBUG)
    return __atomic_load_n(&g_ipc_reply_dropped, __ATOMIC_RELAXED);
#else
    return 0;
#endif
}

#if defined(CONFIG_DEBUG)
void IPC::ipc_probe_hit_mark() noexcept {
    __atomic_fetch_add(&g_ipc_probe_hit, 1, __ATOMIC_RELAXED);
}

void IPC::ipc_probe_contended_mark() noexcept {
    __atomic_fetch_add(&g_ipc_probe_contended, 1, __ATOMIC_RELAXED);
}
#endif

/// @brief Roll back a block_sender() mutation when IPC::send() is called with
///        interrupts disabled and the deferred switch can never apply.
///        Removes @p task from @p q's blocked-senders list, restores its state
///        to RUNNING, and re-enqueues it on the ready queue.
/// @pre task.blocked_on_queue == &q
/// @param q   The message queue whose blocked-senders list contains @p task.
/// @param task The task to unblock.
static void unblock_sender_rollback(MessageQueue &q,
                                    TaskControlBlock &task) noexcept {
    ENSURE(task.blocked_on_queue == &q &&
           "unblock_sender_rollback: task not blocked on this queue");

    // Remove from singly-linked blocked_senders list under the queue lock.
    {
        SpinLockGuard<sync::SpinLock> guard(q.lock_);

        TaskControlBlock **pp = &q.blocked_senders_head;
        while (*pp && *pp != &task)
            pp = &(*pp)->blocked_next;
        if (*pp) {
            *pp = task.blocked_next;
            if (q.blocked_senders_tail == &task) {
                TaskControlBlock *walk = q.blocked_senders_head;
                while (walk && walk->blocked_next)
                    walk = walk->blocked_next;
                q.blocked_senders_tail = walk;
            }
        }

        task.blocked_next = nullptr;
        task.blocked_on_queue = nullptr;
    }

    // Restore pre-block state and re-add to ready queue.
    // Do NOT use set_task_ready() — it sets state=READY and alters
    // remaining_ticks.  The task never actually left the CPU, so restore
    // RUNNING directly and only fix ready-queue membership.
    task.state = TaskState::RUNNING;
    Scheduler::enqueue_ready(task);
}

void IPC::recv_timeout_fire(void *context) noexcept {
    auto *task =
        static_cast<TaskControlBlock *>(context);
    if (!TaskControlBlock::is_valid(task)) {
        return;
    }
    // Issue #738: acquire-load armed before reading plain recv_timeout_gen.
    const bool armed =
        __atomic_load_n(&task->recv_timeout_armed, __ATOMIC_ACQUIRE);
    if (task->generation != task->recv_timeout_gen) {
        return;
    }
    if (!armed) {
        return;
    }
    __atomic_store_n(&task->recv_timed_out, true, __ATOMIC_RELEASE);
}

bool IPC::recv_wait_arm(TaskControlBlock &task,
                        uint64_t timeout_ticks) noexcept {
    if (timeout_ticks == 0) {
        __atomic_store_n(&task.recv_timed_out, false, __ATOMIC_RELEASE);
        return true;
    }
    if (CONFIG_TICK_HZ == 0) {
        __atomic_store_n(&task.recv_timed_out, false, __ATOMIC_RELEASE);
        return false;
    }
    // Issue #738: defensive cancel-first before clearing the expiry flag so
    // a late fire from the cancelled slot cannot re-set it.
    if (__atomic_load_n(&task.recv_timeout_armed, __ATOMIC_ACQUIRE)) {
        recv_wait_cancel(task);
    }
    __atomic_store_n(&task.recv_timed_out, false, __ATOMIC_RELEASE);
    // Ticks to ns without 64-bit overflow (decompose around 1e9).
    const uint64_t whole = timeout_ticks / CONFIG_TICK_HZ;
    const uint64_t part = timeout_ticks % CONFIG_TICK_HZ;
    uint64_t budget_ns = 0;
    if (whole >= 0xFFFFFFFFFFFFFFFFULL / 1000000000ULL) {
        budget_ns = 0xFFFFFFFFFFFFFFFFULL;
    } else {
        budget_ns =
            whole * 1000000000ULL + (part * 1000000000ULL) / CONFIG_TICK_HZ;
    }
    if (budget_ns == 0) {
        budget_ns = 1;
    }
    const uint64_t now_ns = arch::Timer::ns_monotonic();
    // Saturating add: absurd budgets (>= 584M years) clamp to never-expire
    // instead of wrapping into an immediate deadline.
    uint64_t expiry_ns = now_ns + budget_ns;
    if (expiry_ns < now_ns) {
        expiry_ns = 0xFFFFFFFFFFFFFFFFULL;
    }
    task.recv_timeout_gen = task.generation;
    // Issue #738: publish armed=true BEFORE TimerWheel::arm (IF-restore
    // boundary; single-owner invariant).
    __atomic_store_n(&task.recv_timeout_armed, true, __ATOMIC_RELEASE);
    if (!time::TimerWheel::arm(0, expiry_ns, recv_timeout_fire, &task,
                               &task.recv_timeout_handle)) {
        __atomic_store_n(&task.recv_timeout_armed, false, __ATOMIC_RELEASE);
        return false;
    }
    return true;
}

void IPC::recv_wait_cancel(TaskControlBlock &task) noexcept {
    if (!__atomic_load_n(&task.recv_timeout_armed, __ATOMIC_ACQUIRE)) {
        return;
    }
    __atomic_store_n(&task.recv_timeout_armed, false, __ATOMIC_RELEASE);
    time::TimerWheel::cancel(task.recv_timeout_handle);
}

// ---------------------------------------------------------------------------
// Kernel net-PD ring client (issue #476 S3).  Bounded SPSC rings + shared
// packet window only: no register or device access.  Binding is a bounded
// task-context BIND_CAP RPC; steady-state ring ops are lock-free.
// ---------------------------------------------------------------------------
namespace net_client {

namespace {

uint64_t s_rx_phys = 0;
uint64_t s_tx_phys = 0;
uint64_t s_window_phys = 0;
uint64_t s_rx_bound_epoch = 0;
uint64_t s_tx_bound_epoch = 0;
uint32_t s_bind_epoch = 0;
uint32_t s_failed_epoch = 0;
uint64_t s_failed_pid = 0;
bool s_bound = false;
uint64_t s_tx_dropped = 0;
uint64_t s_rx_dropped = 0;
uint64_t s_epoch_rejects = 0;

bool isr_or_invalid_context() noexcept {
    if (Scheduler::current_task() == nullptr) {
        return true;
    }
    if (!arch::interrupts_enabled()) {
        return true;
    }
    if (kernel::isr_nesting_own() != 0) {
        return true;
    }
    if (Scheduler::scheduler_lock_held()) {
        return true;
    }
    if (sync::spinlock_held_by_current_count() != 0) {
        return true;
    }
    return false;
}

void invalidate_bound() noexcept {
    s_bound = false;
    s_rx_phys = 0;
    s_tx_phys = 0;
    s_window_phys = 0;
    s_rx_bound_epoch = 0;
    s_tx_bound_epoch = 0;
    s_bind_epoch = 0;
}

bool fail_latch(uint32_t epoch, uint64_t pid) noexcept {
    s_failed_epoch = epoch;
    s_failed_pid = pid;
    return false;
}

bool find_cap(sdf::CapTag tag, pd_registry::CapRecord &out) noexcept {
    uint64_t idx = 0;
    return pd_registry::find_role_cap_by_tag(sdf::PdRole::NET, tag, idx,
                                             out);
}

bool window_ready() noexcept {
    if (s_window_phys == 0) {
        return false;
    }
    const auto *hdr = reinterpret_cast<const NetSharedHeader *>(
        arch::HHDM_OFFSET + s_window_phys + kWindowHeaderOffset);
    if (__atomic_load_n(&hdr->magic, __ATOMIC_ACQUIRE) != kWindowMagic) {
        return false;
    }
    if (__atomic_load_n(&hdr->version, __ATOMIC_ACQUIRE) !=
        kWindowVersion) {
        return false;
    }
    return __atomic_load_n(&hdr->ready, __ATOMIC_ACQUIRE) != 0;
}

bool ring_ok(uint64_t phys, uint64_t bound_epoch) noexcept {
    if (phys == 0) {
        return false;
    }
    auto *hdr = reinterpret_cast<shm::SharedRingHeader *>(
        arch::HHDM_OFFSET + phys);
    if (!shm::shm_ring_valid(hdr)) {
        return false;
    }
    if (!shm::shm_ring_epoch_ok(hdr, bound_epoch)) {
        __atomic_fetch_add(&s_epoch_rejects, 1ULL, __ATOMIC_RELAXED);
        invalidate_bound();
        return false;
    }
    return __atomic_load_n(&hdr->element_size, __ATOMIC_ACQUIRE) ==
           kRingElemSize;
}

} // namespace

bool ensure_bound() noexcept {
    if (!sdf::pd_owns_device(sdf::PdRole::NET)) {
        return false;
    }
    const uint32_t epoch = pd_registry::epoch();
    if (s_bound && s_bind_epoch == epoch) {
        // A cached binding is valid only while its PD is alive: a dead PD
        // frees its SHM/DMA_REGION frames immediately (before the restart
        // epoch bump), so a blind true would let tx_send/rx_poll access
        // freed physical pages.
        if (pd_registry::role_pid(sdf::PdRole::NET) == 0 ||
            !pd_registry::role_alive(sdf::PdRole::NET)) {
            invalidate_bound();
            return false;
        }
        return true;
    }
    if (isr_or_invalid_context()) {
        return false;
    }
    const uint64_t pid = pd_registry::role_pid(sdf::PdRole::NET);
    if (pid == 0 || !pd_registry::role_alive(sdf::PdRole::NET)) {
        return false;
    }
    if (s_failed_epoch == epoch && s_failed_pid == pid) {
        return false;
    }
    pd_registry::CapRecord mmio{};
    pd_registry::CapRecord irq{};
    pd_registry::CapRecord dma{};
    pd_registry::CapRecord rx{};
    pd_registry::CapRecord tx{};
    pd_registry::CapRecord win{};
    if (!find_cap(sdf::CapTag::NET_MMIO, mmio) ||
        mmio.kind != static_cast<uint8_t>(sdf::CapKind::MMIO) ||
        mmio.addr == 0 || mmio.size == 0) {
        return fail_latch(epoch, pid);
    }
    if (!find_cap(sdf::CapTag::NET_IRQ, irq) ||
        (irq.kind != static_cast<uint8_t>(sdf::CapKind::MSIX) &&
         irq.kind != static_cast<uint8_t>(sdf::CapKind::IRQ))) {
        return fail_latch(epoch, pid);
    }
    if (!find_cap(sdf::CapTag::NET_DMA, dma) ||
        dma.kind != static_cast<uint8_t>(sdf::CapKind::DMA)) {
        return fail_latch(epoch, pid);
    }
    if (!find_cap(sdf::CapTag::NET_RX_RING, rx) ||
        rx.kind != static_cast<uint8_t>(sdf::CapKind::SHM) ||
        rx.addr == 0 || rx.pages < 2) {
        return fail_latch(epoch, pid);
    }
    if (!find_cap(sdf::CapTag::NET_TX_RING, tx) ||
        tx.kind != static_cast<uint8_t>(sdf::CapKind::SHM) ||
        tx.addr == 0 || tx.pages < 2) {
        return fail_latch(epoch, pid);
    }
    if (!find_cap(sdf::CapTag::NET_SHARED_WINDOW, win) ||
        win.kind != static_cast<uint8_t>(sdf::CapKind::DMA_REGION) ||
        win.addr == 0 || win.pages < kWindowPages) {
        return fail_latch(epoch, pid);
    }
    if (!driver_client::pd_bind_caps(sdf::PdRole::NET)) {
        return fail_latch(epoch, pid);
    }
    auto *rx_hdr = reinterpret_cast<shm::SharedRingHeader *>(
        arch::HHDM_OFFSET + rx.addr);
    auto *tx_hdr = reinterpret_cast<shm::SharedRingHeader *>(
        arch::HHDM_OFFSET + tx.addr);
    if (!shm::shm_ring_valid(rx_hdr) || !shm::shm_ring_valid(tx_hdr) ||
        __atomic_load_n(&rx_hdr->element_size, __ATOMIC_ACQUIRE) !=
            kRingElemSize ||
        __atomic_load_n(&tx_hdr->element_size, __ATOMIC_ACQUIRE) !=
            kRingElemSize) {
        return fail_latch(epoch, pid);
    }
    s_rx_phys = rx.addr;
    s_tx_phys = tx.addr;
    s_window_phys = win.addr;
    s_rx_bound_epoch = shm::shm_ring_epoch(rx_hdr);
    s_tx_bound_epoch = shm::shm_ring_epoch(tx_hdr);
    s_bind_epoch = epoch;
    s_failed_epoch = 0;
    s_failed_pid = 0;
    s_bound = true;
    if (!window_ready()) {
        invalidate_bound();
        return fail_latch(epoch, pid);
    }
    return true;
}

bool tx_send(const uint8_t *data, size_t len) noexcept {
    if (!sdf::pd_owns_device(sdf::PdRole::NET) || data == nullptr ||
        len == 0 || len > kMaxPacketBytes || len + kFrameOffset > kSlotBytes) {
        return false;
    }
    if (!ensure_bound()) {
        return false;
    }
    if (!window_ready() || !ring_ok(s_tx_phys, s_tx_bound_epoch)) {
        return false;
    }
    auto *hdr = reinterpret_cast<shm::SharedRingHeader *>(
        arch::HHDM_OFFSET + s_tx_phys);
    const uint64_t head =
        __atomic_load_n(&hdr->head, __ATOMIC_RELAXED);
    const uint64_t tail =
        __atomic_load_n(&hdr->tail, __ATOMIC_ACQUIRE);
    if (head < tail ||
        (head - tail) >= kRingMaxInFlight * kRingElemSize) {
        __atomic_fetch_add(&s_tx_dropped, 1ULL, __ATOMIC_RELAXED);
        return false;
    }
    const uint64_t seq = head / kRingElemSize;
    const uint16_t slot =
        static_cast<uint16_t>(seq % kRingMaxInFlight);
    uint8_t *slot_base = reinterpret_cast<uint8_t *>(
        arch::HHDM_OFFSET + s_window_phys + kWindowTxOffset +
        static_cast<uint64_t>(slot) * kSlotBytes);
    for (uint64_t i = 0; i < kFrameOffset; ++i) {
        slot_base[i] = 0;
    }
    for (size_t i = 0; i < len; ++i) {
        slot_base[kFrameOffset + i] = data[i];
    }
    NetPacketDesc desc{};
    desc.slot = slot;
    desc.len = static_cast<uint16_t>(len);
    desc.flags = 0;
    uint8_t raw[kRingElemSize] = {};
    __builtin_memcpy(raw, &desc, sizeof(desc));
    uint8_t *data_base = reinterpret_cast<uint8_t *>(
        arch::HHDM_OFFSET + s_tx_phys + arch::PAGE_SIZE);
    if (!shm::shm_ring_push(hdr, data_base, raw)) {
        __atomic_fetch_add(&s_tx_dropped, 1ULL, __ATOMIC_RELAXED);
        return false;
    }
    // #750: task-context ring wake (bounded idle wait is the backstop).
    if (driver_client::wake_allowed()) {
        if (shm::shm_ring_wake_arm(hdr) == 0ULL) {
            (void)driver_client::pd_wake(sdf::PdRole::NET);
        }
    }
    return true;
}

bool rx_poll(uint8_t *buf, size_t &len) noexcept {
    if (!sdf::pd_owns_device(sdf::PdRole::NET) || buf == nullptr) {
        return false;
    }
    if (!ensure_bound()) {
        return false;
    }
    if (!window_ready() || !ring_ok(s_rx_phys, s_rx_bound_epoch)) {
        return false;
    }
    auto *hdr = reinterpret_cast<shm::SharedRingHeader *>(
        arch::HHDM_OFFSET + s_rx_phys);
    const uint64_t cap =
        __atomic_load_n(&hdr->capacity, __ATOMIC_ACQUIRE);
    const uint64_t esz =
        __atomic_load_n(&hdr->element_size, __ATOMIC_ACQUIRE);
    if (cap == 0 || esz != kRingElemSize) {
        return false;
    }
    const uint64_t head =
        __atomic_load_n(&hdr->head, __ATOMIC_ACQUIRE);
    const uint64_t tail =
        __atomic_load_n(&hdr->tail, __ATOMIC_RELAXED);
    if (head == tail) {
        return false;
    }
    uint8_t *data_base = reinterpret_cast<uint8_t *>(
        arch::HHDM_OFFSET + s_rx_phys + arch::PAGE_SIZE);
    const uint64_t elem_off = (tail & (cap - 1));
    uint8_t raw[kRingElemSize] = {};
    for (uint64_t i = 0; i < kRingElemSize; ++i) {
        raw[i] = data_base[elem_off + i];
    }
    NetPacketDesc desc{};
    __builtin_memcpy(&desc, raw, sizeof(desc));
    if (desc.slot >= kRingMaxInFlight || desc.flags != 0 ||
        desc.len > kMaxPacketBytes ||
        desc.len + kFrameOffset > kSlotBytes) {
        __atomic_store_n(&hdr->tail, tail + kRingElemSize,
                         __ATOMIC_RELEASE);
        __atomic_fetch_add(&s_rx_dropped, 1ULL, __ATOMIC_RELAXED);
        return false;
    }
    const uint8_t *slot_base = reinterpret_cast<const uint8_t *>(
        arch::HHDM_OFFSET + s_window_phys + kWindowRxDeliveryOffset +
        static_cast<uint64_t>(desc.slot) * kSlotBytes);
    for (uint64_t i = 0; i < desc.len; ++i) {
        buf[i] = slot_base[kFrameOffset + i];
    }
    __atomic_store_n(&hdr->tail, tail + kRingElemSize, __ATOMIC_RELEASE);
    len = desc.len;
    return len > 0;
}

bool mac(uint8_t out[6]) noexcept {
    if (!sdf::pd_owns_device(sdf::PdRole::NET) || out == nullptr) {
        return false;
    }
    if (!ensure_bound() || !window_ready()) {
        return false;
    }
    const auto *hdr = reinterpret_cast<const NetSharedHeader *>(
        arch::HHDM_OFFSET + s_window_phys + kWindowHeaderOffset);
    for (uint64_t i = 0; i < 6; ++i) {
        out[i] = hdr->mac[i];
    }
    return true;
}

bool tx_live() noexcept {
    if (!sdf::pd_owns_device(sdf::PdRole::NET)) {
        return false;
    }
    if (!s_bound || s_bind_epoch != pd_registry::epoch()) {
        return false;
    }
    return window_ready() && ring_ok(s_tx_phys, s_tx_bound_epoch);
}

bool rx_live() noexcept {
    if (!sdf::pd_owns_device(sdf::PdRole::NET)) {
        return false;
    }
    if (!s_bound || s_bind_epoch != pd_registry::epoch()) {
        return false;
    }
    return window_ready() && ring_ok(s_rx_phys, s_rx_bound_epoch);
}

void snapshot_reset() noexcept {
    auto reset_ring = [](uint64_t phys) {
        if (phys == 0) {
            return;
        }
        auto *hdr = reinterpret_cast<shm::SharedRingHeader *>(
            arch::HHDM_OFFSET + phys);
        if (!shm::shm_ring_valid(hdr)) {
            return;
        }
        __atomic_store_n(&hdr->head, 0ULL, __ATOMIC_RELEASE);
        __atomic_store_n(&hdr->tail, 0ULL, __ATOMIC_RELEASE);
        __atomic_store_n(&hdr->wake_flag, 0ULL, __ATOMIC_RELEASE);
        __atomic_store_n(&hdr->drain_hold, 0ULL, __ATOMIC_RELEASE);
    };
    reset_ring(s_rx_phys);
    reset_ring(s_tx_phys);
    invalidate_bound();
    s_failed_epoch = 0;
    s_failed_pid = 0;
}

uint64_t tx_dropped() noexcept {
    return __atomic_load_n(&s_tx_dropped, __ATOMIC_RELAXED);
}

uint64_t rx_dropped() noexcept {
    return __atomic_load_n(&s_rx_dropped, __ATOMIC_RELAXED);
}

uint64_t shm_epoch_rejects() noexcept {
    return __atomic_load_n(&s_epoch_rejects, __ATOMIC_RELAXED);
}

} // namespace net_client



#if CONFIG_BLOCK_SRV
namespace block_srv {
namespace {

uint64_t g_block_srv_pid = 0;
uint32_t g_block_srv_epoch = 1;

struct Tombstone {
    uint32_t owner_id;
    uint32_t owner_gen;
};

Tombstone g_tombstones[16] = {};
uint64_t g_tombstone_count = 0;

/// @brief Bounded wait budget for one server RPC (coarse ticks).
/// Fail-closed `-EAGAIN` past this; never parks a kernel task forever.
constexpr uint64_t kRpcGuardTicks = 5000;

// Bound device state (issue #47 step-b1): cached at bind, valid only
// when g_bound_epoch == block_srv_epoch(). Degraded binds (no backend)
// still latch the epoch so reads fail fast instead of rebinding.
uint32_t g_bound_epoch = 0;
BlkBackend g_backend = BlkBackend::NONE;
uint64_t g_sector_count = 0;
uint64_t g_data_phys = 0;
uint64_t g_data_pages = 0;
// Single in-flight RPC claim: fail-fast (-EAGAIN), never spun on, so
// there is no lock-order edge and no spin-across-reschedule (§11.1).
uint8_t g_claim = 0;
uint64_t g_seq = 0;

void clear_bound();

} // namespace

void set_block_srv_pid(uint64_t pid) {
    g_block_srv_pid = pid;
}

uint64_t get_block_srv_pid() {
    return __atomic_load_n(&g_block_srv_pid, __ATOMIC_RELAXED);
}

bool block_srv_alive() {
    const uint64_t pid = get_block_srv_pid();
    if (pid == 0) {
        return false;
    }
    auto *srv = Scheduler::find_task(pid);
    if (srv == nullptr) {
        return false;
    }
    return srv->state != TaskState::TERMINATED &&
           srv->state != TaskState::REAPED;
}

uint32_t block_srv_epoch() {
    return __atomic_load_n(&g_block_srv_epoch, __ATOMIC_RELAXED);
}

void block_srv_bump_epoch() {
    __atomic_fetch_add(&g_block_srv_epoch, 1U, __ATOMIC_RELAXED);
    __atomic_store_n(&g_tombstone_count, 0, __ATOMIC_RELAXED);
}

void block_srv_on_restart(uint64_t pid) {
    clear_bound();
    set_block_srv_pid(pid);
    block_srv_bump_epoch();
}

void block_srv_note_dead_owner(uint32_t owner_id, uint32_t owner_gen) {
    // Lock-free ring write (teardown context: no locks, no IPC).
    uint64_t count =
        __atomic_load_n(&g_tombstone_count, __ATOMIC_RELAXED);
    if (count >= 16) {
        return; // bounded residual drop (documented, ≤ table size)
    }
    g_tombstones[count].owner_id = owner_id;
    g_tombstones[count].owner_gen = owner_gen;
    __atomic_store_n(&g_tombstone_count, count + 1, __ATOMIC_RELAXED);
}

bool block_srv_rpc(const BlockRpc &req, BlockRpc &reply) {
    const uint64_t pid = get_block_srv_pid();
    if (pid == 0 || !block_srv_alive()) {
        return false;
    }
    auto *cur = Scheduler::current_task();
    if (cur == nullptr) {
        return false;
    }
    Message msg{};
    msg.type = static_cast<uint64_t>(req.op);
    msg.priority = cur->priority;
    __builtin_memcpy(msg.data, &req, sizeof(req));
    msg.data_size = sizeof(req);
    Message raw{};
    if (!IPC::send_sync_bounded(pid, msg, raw, kRpcGuardTicks)) {
        return false;
    }
    if (raw.data_size != sizeof(reply)) {
        return false;
    }
    __builtin_memcpy(&reply, raw.data, sizeof(reply));
    // Reply identity: server, epoch, owner (id+gen). A mismatch is
    // dropped by the caller (bounded re-wait), never consumed.
    if (raw.sender_id != pid || reply.epoch != block_srv_epoch() ||
        reply.owner_id != req.owner_id ||
        reply.owner_gen != req.owner_gen) {
        return false;
    }
    return true;
}

int64_t block_srv_fault_loopback() {
    BlockRpc req{};
    req.op = static_cast<uint8_t>(BlockSrvOp::LOOPBACK);
    auto *cur = Scheduler::current_task();
    if (cur == nullptr) {
        return -38; // -ENOSYS: no task context, fail closed
    }
    req.owner_id = static_cast<uint32_t>(cur->id);
    req.owner_gen = cur->generation;
    req.epoch = block_srv_epoch();
    req.arg = 0xA5A5A5A5ULL; // loopback pattern seed
    BlockRpc reply{};
    if (!block_srv_rpc(req, reply)) {
        return -38; // -ENOSYS: server unavailable pre-flip
    }
    return static_cast<int64_t>(static_cast<int16_t>(reply.status));
}

int64_t block_srv_fault_nodomain() {
    BlockRpc req{};
    req.op = static_cast<uint8_t>(BlockSrvOp::DMA_MAP);
    auto *cur = Scheduler::current_task();
    if (cur == nullptr) {
        return -38; // -ENOSYS: no task context, fail closed
    }
    req.owner_id = static_cast<uint32_t>(cur->id);
    req.owner_gen = cur->generation;
    req.epoch = block_srv_epoch();
    req.handle = 0; // zero handle: must fail closed (-EACCES shape)
    BlockRpc reply{};
    if (!block_srv_rpc(req, reply)) {
        return -38; // -ENOSYS: server unavailable pre-flip
    }
    return static_cast<int64_t>(static_cast<int16_t>(reply.status));
}

int64_t block_srv_fault_irq_skip() {
    BlockRpc req{};
    req.op = static_cast<uint8_t>(BlockSrvOp::INJECT_IRQ_SKIP);
    auto *cur = Scheduler::current_task();
    if (cur == nullptr) {
        return -38; // -ENOSYS: no task context, fail closed
    }
    req.owner_id = static_cast<uint32_t>(cur->id);
    req.owner_gen = cur->generation;
    req.epoch = block_srv_epoch();
    BlockRpc reply{};
    if (!block_srv_rpc(req, reply)) {
        return -38; // -ENOSYS: server unavailable pre-flip
    }
    return static_cast<int64_t>(static_cast<int16_t>(reply.status));
}

bool block_srv_irq_stats(BlockIrqStats &out) {
    // SIL3 audit #47 step-b2: §11.6 — window phys is stored atomically.
    const uint64_t window_phys =
        __atomic_load_n(&g_data_phys, __ATOMIC_RELAXED);
    if (window_phys == 0) {
        return false;
    }
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    const auto *stats = reinterpret_cast<const BlockIrqStats *>(
        arch::HHDM_OFFSET + window_phys + kBlockIrqStatsOffset);
    BlockIrqStats local{};
    __builtin_memcpy(&local, stats, sizeof(local));
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    if (local.magic != kBlockIrqStatsMagic ||
        local.version != kBlockIrqStatsVersion) {
        return false;
    }
    out = local;
    return true;
}

namespace {

// Fill the identity envelope shared by every RPC.
void fill_identity(BlockRpc &req) {
    auto *cur = Scheduler::current_task();
    req.owner_id = static_cast<uint32_t>(cur->id);
    req.owner_gen = cur->generation;
    req.epoch = block_srv_epoch();
}

// Encode one row cap for conveyance, cross-checked against the SDF
// record (slot, gen, phys/size). Fail-closed: any mismatch returns 0.
uint64_t encode_row_handle(TaskControlBlock &srv, uint64_t idx,
                           const sdf::CapSpec &spec) {
    int slot = -1;
    uint32_t gen = 0;
    if (!sdf::sdf_role_cap(sdf::PdRole::BLOCK_SRV, idx, slot, gen)) {
        return 0;
    }
    auto *space = srv.get_cspace();
    if (space == nullptr) {
        return 0;
    }
    const uint64_t handle =
        cap::encode_user_handle(space->cspace_id, slot, gen);
    if (handle == static_cast<uint64_t>(-1)) {
        return 0;
    }
    if (spec.kind == sdf::CapKind::DMA_REGION) {
        uint64_t phys = 0;
        uint64_t pages = 0;
        if (!sdf::sdf_role_frame(sdf::PdRole::BLOCK_SRV, idx, phys,
                                 pages) ||
            phys == 0 || pages == 0) {
            return 0;
        }
    } else if (spec.kind == sdf::CapKind::FRAME) {
        if (spec.addr == 0 || spec.size == 0) {
            return 0;
        }
    }
    return handle;
}

void clear_bound() {
    // SIL3 audit #47 step-b1: §11.6 all-or-nothing atomics. The bound
    // cache is read atomically by the accessors, so every store here
    // is atomic (SMP tasks may bind concurrently; values are
    // idempotent but plain/atomic mixing is UB).
    __atomic_store_n(&g_bound_epoch, 0U, __ATOMIC_RELAXED);
    __atomic_store_n(reinterpret_cast<uint8_t *>(&g_backend),
                     static_cast<uint8_t>(BlkBackend::NONE),
                     __ATOMIC_RELAXED);
    __atomic_store_n(&g_sector_count, 0ULL, __ATOMIC_RELAXED);
    __atomic_store_n(&g_data_phys, 0ULL, __ATOMIC_RELAXED);
    __atomic_store_n(&g_data_pages, 0ULL, __ATOMIC_RELAXED);
}

} // namespace

bool block_srv_bind() {
    // S5-A: every failure path leaves bound state cleared (start clear).
    clear_bound();
#if CONFIG_BLOCK_SRV
    (void)sdf::ensure_block_shared_backing();
#endif
    const uint64_t pid = get_block_srv_pid();
    if (pid == 0 || !block_srv_alive()) {
        return false;
    }
    auto *srv = Scheduler::find_task(pid);
    if (srv == nullptr) {
        return false;
    }
    auto *cur = Scheduler::current_task();
    if (cur == nullptr) {
        return false;
    }
    sdf::CapSpec specs[sdf::kMaxCapsPerRole] = {};
    const uint64_t count = sdf::sdf_row(sdf::PdRole::BLOCK_SRV, specs);
    if (count > sdf::kMaxCapsPerRole) {
        return false;
    }
    // CAP_GET rounds convey one cap each (index order): the PD maps and
    // echoes. BIND goes last so the PD probes with every cap present.
    // DMA_REGION rows carry addr=0 by design (fresh frames per compose);
    // the real window phys/pages come from the SDF frame record.
    for (uint64_t i = 0; i < count; ++i) {
        const uint64_t handle = encode_row_handle(*srv, i, specs[i]);
        if (handle == 0) {
            return false;
        }
        uint64_t cap_phys = specs[i].addr;
        uint64_t cap_size = specs[i].size;
        if (specs[i].kind == sdf::CapKind::DMA_REGION) {
            if (!sdf::sdf_role_frame(sdf::PdRole::BLOCK_SRV, i, cap_phys,
                                     cap_size) ||
                cap_phys == 0 || cap_size < kBlockRegionPages) {
                return false;
            }
            cap_size *= arch::PAGE_SIZE;
        } else if (specs[i].kind == sdf::CapKind::FRAME) {
            if (cap_phys == 0 || cap_size == 0) {
                return false;
            }
        }
        BlockRpc get{};
        get.op = static_cast<uint8_t>(BlockSrvOp::CAP_GET);
        fill_identity(get);
        get.flags = static_cast<uint8_t>(count);
        get.handle = static_cast<uint32_t>(i);
        get.arg = handle;
        get.lba = cap_phys;
        get.aux = cap_size;
        get.rsvd = static_cast<uint16_t>(specs[i].io_port);
        get.status_op = static_cast<uint16_t>(specs[i].kind);
        BlockRpc got{};
        if (!block_srv_rpc(get, got)) {
            clear_bound();
            return false;
        }
        if (got.op != get.op || got.epoch != get.epoch ||
            got.owner_id != get.owner_id ||
            got.owner_gen != get.owner_gen || got.handle != get.handle ||
            got.arg != get.arg ||
            got.status_op != static_cast<uint16_t>(specs[i].kind) ||
            got.status != 0) {
            clear_bound();
            return false;
        }
    }
    // BIND carries no cap (flags = row cap count); the PD probes the
    // mapped caps and answers backend + geometry.
    BlockRpc req{};
    req.op = static_cast<uint8_t>(BlockSrvOp::BIND);
    fill_identity(req);
    req.flags = static_cast<uint8_t>(count);
    BlockRpc reply{};
    if (!block_srv_rpc(req, reply)) {
        return false;
    }
    if (reply.op != req.op || reply.epoch != req.epoch ||
        reply.owner_id != req.owner_id ||
        reply.owner_gen != req.owner_gen) {
        return false;
    }
    if (reply.status != 0) {
        return false;
    }
    const auto backend = static_cast<BlkBackend>(reply.status_op);
    if (backend != BlkBackend::NONE && backend != BlkBackend::ATA_PIO &&
        backend != BlkBackend::VIRTIO_MMIO) {
        return false;
    }
    if (reply.flags != count) {
        return false;
    }
    const uint64_t sectors = reply.aux;
    const uint64_t sector_size = reply.arg;
    if (backend != BlkBackend::NONE &&
        (sectors == 0 || sector_size != kBlockSectorSize)) {
        return false;
    }
    // Resolve the shared data window: BLOCK_SHARED FRAME (S5-A) or a
    // retained DMA_REGION row (the shared window is always 4 pages).
    uint64_t data_phys = 0;
    uint64_t data_pages = 0;
    if (count > 0) {
        bool found = false;
        for (uint64_t i = 0; i < count; ++i) {
            if (specs[i].kind == sdf::CapKind::FRAME &&
                specs[i].tag == sdf::CapTag::BLOCK_SHARED) {
                const uint64_t pages =
                    (specs[i].size + arch::PAGE_SIZE - 1) / arch::PAGE_SIZE;
                if (specs[i].addr == 0 || pages < kBlockRegionPages) {
                    clear_bound();
                    return false;
                }
                data_phys = specs[i].addr;
                data_pages = pages;
                found = true;
            } else if (specs[i].kind == sdf::CapKind::DMA_REGION) {
                if (!sdf::sdf_role_frame(sdf::PdRole::BLOCK_SRV, i,
                                         data_phys, data_pages) ||
                    data_phys == 0 || data_pages < kBlockRegionPages) {
                    clear_bound();
                    return false;
                }
                found = true;
            }
        }
        if (!found) {
            clear_bound();
            return false;
        }
    }
    // SIL3 audit #47 step-b1: §11.6 atomic stores pair with the atomic
    // loads in the accessors, ensure_bound() and transfer_sector().
    __atomic_store_n(reinterpret_cast<uint8_t *>(&g_backend),
                     static_cast<uint8_t>(backend), __ATOMIC_RELAXED);
    __atomic_store_n(&g_sector_count,
                     (backend == BlkBackend::NONE) ? 0ULL : sectors,
                     __ATOMIC_RELAXED);
    __atomic_store_n(&g_data_phys, data_phys, __ATOMIC_RELAXED);
    __atomic_store_n(&g_data_pages, data_pages, __ATOMIC_RELAXED);
    __atomic_store_n(&g_bound_epoch, block_srv_epoch(), __ATOMIC_RELAXED);
    return true;
}

uint64_t block_srv_sector_count() {
    return __atomic_load_n(&g_sector_count, __ATOMIC_RELAXED);
}

uint64_t block_srv_sector_size() {
    if (__atomic_load_n(&g_sector_count, __ATOMIC_RELAXED) == 0) {
        return 0;
    }
    return kBlockSectorSize;
}

BlkBackend block_srv_backend() {
    return static_cast<BlkBackend>(
        __atomic_load_n(reinterpret_cast<uint8_t *>(&g_backend),
                        __ATOMIC_RELAXED));
}

namespace {

bool ensure_bound() {
    // SIL3 audit #47 step-b1: §11.6 atomic loads pair with the atomic
    // stores in clear_bound()/block_srv_bind().
    const uint32_t bound_epoch =
        __atomic_load_n(&g_bound_epoch, __ATOMIC_RELAXED);
    const uint8_t bound_backend = __atomic_load_n(
        reinterpret_cast<uint8_t *>(&g_backend), __ATOMIC_RELAXED);
    const uint64_t bound_sectors =
        __atomic_load_n(&g_sector_count, __ATOMIC_RELAXED);
    if (bound_epoch == block_srv_epoch()) {
        return bound_backend != static_cast<uint8_t>(BlkBackend::NONE) &&
               bound_sectors != 0;
    }
    clear_bound();
    if (!block_srv_bind()) {
        return false;
    }
    const uint8_t rebound_backend = __atomic_load_n(
        reinterpret_cast<uint8_t *>(&g_backend), __ATOMIC_RELAXED);
    const uint64_t rebound_sectors =
        __atomic_load_n(&g_sector_count, __ATOMIC_RELAXED);
    return rebound_backend != static_cast<uint8_t>(BlkBackend::NONE) &&
           rebound_sectors != 0;
}

// One transfer through the shared window. Write path pre-copies into
// the frame under a release fence; read path copies out under an
// acquire fence after a validated reply.
int64_t transfer_sector(bool is_write, uint64_t lba,
                        const uint8_t *write_src, uint8_t *read_dst) {
    if (!ensure_bound()) {
        return -38; // -ENOSYS: PD unavailable or degraded
    }
    // SIL3 audit #47 step-b1: §11.6 — the OOB bound is stored
    // atomically, so load it atomically.
    const uint64_t oob_sectors =
        __atomic_load_n(&g_sector_count, __ATOMIC_RELAXED);
    if (lba >= oob_sectors) {
        return -22; // -EINVAL: out of range
    }
    if ((is_write && write_src == nullptr) ||
        (!is_write && read_dst == nullptr)) {
        return -22; // -EINVAL: null window
    }
    if (__atomic_test_and_set(&g_claim, __ATOMIC_ACQUIRE) != 0) {
        return -11; // -EAGAIN: one in-flight RPC only, fail fast
    }
    // SIL3 audit #47 step-b1: §11.6 — window phys is stored atomically.
    const uint64_t window_phys =
        __atomic_load_n(&g_data_phys, __ATOMIC_RELAXED);
    auto *win = reinterpret_cast<uint8_t *>(arch::HHDM_OFFSET + window_phys +
                                            kBlockDataOffset);
    if (!is_write) {
        __builtin_memset(win, 0, kBlockSectorSize);
    } else {
        __builtin_memcpy(win, write_src, kBlockSectorSize);
    }
    __atomic_thread_fence(__ATOMIC_RELEASE);
    const uint64_t seq =
        __atomic_fetch_add(&g_seq, 1ULL, __ATOMIC_RELAXED) + 1ULL;
    BlockRpc req{};
    req.op = static_cast<uint8_t>(is_write ? BlockSrvOp::WRITE_BLOCK
                                           : BlockSrvOp::READ_BLOCK);
    fill_identity(req);
    req.lba = lba;
    req.arg = seq;
    BlockRpc reply{};
    const bool rpc_ok = block_srv_rpc(req, reply);
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    __atomic_clear(&g_claim, __ATOMIC_RELEASE);
    if (!rpc_ok) {
        return -5; // -EIO: transport/timeout, fail closed
    }
    if (reply.epoch != req.epoch) {
        // Restart raced the RPC: drop the stale reply, force a rebind
        // on the next call, report once (-EAGAIN, never retried here).
        clear_bound();
        return -11;
    }
    if (reply.op != req.op || reply.owner_id != req.owner_id ||
        reply.owner_gen != req.owner_gen || reply.arg != seq ||
        reply.status_op != req.op) {
        return -5; // -EIO: mismatched/stale reply, never consumed
    }
    const int16_t code = static_cast<int16_t>(reply.status);
    if (code != 0) {
        return static_cast<int64_t>(code);
    }
    if (!is_write) {
        __builtin_memcpy(read_dst, win, kBlockSectorSize);
    }
    return 0;
}

} // namespace

int64_t block_srv_read_sector(uint64_t lba, uint8_t *buffer) {
    return transfer_sector(false, lba, nullptr, buffer);
}

int64_t block_srv_write_sector(uint64_t lba, const uint8_t *buffer) {
    return transfer_sector(true, lba, buffer, nullptr);
}

} // namespace block_srv
#endif // CONFIG_BLOCK_SRV

#if CONFIG_PROCFS_SRV
namespace procfs_srv {
namespace {

uint64_t g_procfs_srv_pid = 0;
uint32_t g_procfs_srv_epoch = 1;

struct Tombstone {
    uint32_t owner_id;
    uint32_t owner_gen;
};

Tombstone g_tombstones[16] = {};
uint64_t g_tombstone_count = 0;

/// @brief Bounded wait for one server RPC (coarse ticks).
/// Fail-closed `-EAGAIN` past this; never parks a kernel task forever.
constexpr uint64_t kRpcGuardTicks = 5000;

} // namespace

void set_procfs_srv_pid(uint64_t pid) {
    g_procfs_srv_pid = pid;
}

uint64_t get_procfs_srv_pid() {
    return __atomic_load_n(&g_procfs_srv_pid, __ATOMIC_RELAXED);
}

bool procfs_srv_alive() {
    const uint64_t pid = get_procfs_srv_pid();
    if (pid == 0) {
        return false;
    }
    auto *srv = Scheduler::find_task(pid);
    if (srv == nullptr) {
        return false;
    }
    return srv->state != TaskState::TERMINATED &&
           srv->state != TaskState::REAPED;
}

uint32_t procfs_srv_epoch() {
    return __atomic_load_n(&g_procfs_srv_epoch, __ATOMIC_RELAXED);
}

void procfs_srv_bump_epoch() {
    __atomic_fetch_add(&g_procfs_srv_epoch, 1U, __ATOMIC_RELAXED);
    __atomic_store_n(&g_tombstone_count, 0, __ATOMIC_RELAXED);
}

void procfs_srv_on_restart(uint64_t pid) {
    set_procfs_srv_pid(pid);
    procfs_srv_bump_epoch();
}

void procfs_srv_note_dead_owner(uint32_t owner_id, uint32_t owner_gen) {
    // Lock-free ring write (teardown context: no locks, no IPC).
    uint64_t count =
        __atomic_load_n(&g_tombstone_count, __ATOMIC_RELAXED);
    if (count >= 16) {
        return; // bounded residual drop (documented, <= table size)
    }
    g_tombstones[count].owner_id = owner_id;
    g_tombstones[count].owner_gen = owner_gen;
    __atomic_store_n(&g_tombstone_count, count + 1, __ATOMIC_RELAXED);
}

bool procfs_srv_rpc(const ProcfsSrvRpc &req, ProcfsSrvRpc &reply) {
    const uint64_t pid = get_procfs_srv_pid();
    if (pid == 0 || !procfs_srv_alive()) {
        return false;
    }
    auto *cur = Scheduler::current_task();
    if (cur == nullptr) {
        return false;
    }
    Message msg{};
    msg.type = static_cast<uint64_t>(req.op);
    msg.priority = cur->priority;
    __builtin_memcpy(msg.data, &req, sizeof(req));
    msg.data_size = sizeof(req);
    Message raw{};
    if (!IPC::send_sync_bounded(pid, msg, raw, kRpcGuardTicks)) {
        return false;
    }
    if (raw.data_size != sizeof(reply)) {
        return false;
    }
    __builtin_memcpy(&reply, raw.data, sizeof(reply));
    // Reply identity: server, epoch, owner (id+gen). A mismatch is
    // dropped by the caller (bounded re-wait), never consumed.
    if (raw.sender_id != pid || reply.epoch != procfs_srv_epoch() ||
        reply.owner_id != req.owner_id ||
        reply.owner_gen != req.owner_gen) {
        return false;
    }
    return true;
}

namespace {

bool procfs_srv_bind_op(ProcfsSrvOp op, uint64_t arg0, uint64_t *echo_out,
                        int64_t *status_out) {
    ProcfsSrvRpc req{};
    req.op = static_cast<uint8_t>(op);
    req.arg0 = arg0;
    auto *cur = Scheduler::current_task();
    if (cur == nullptr) {
        return false;
    }
    req.owner_id = static_cast<uint32_t>(cur->id);
    req.owner_gen = cur->generation;
    req.epoch = procfs_srv_epoch();
    ProcfsSrvRpc reply{};
    if (!procfs_srv_rpc(req, reply)) {
        return false;
    }
    if (echo_out != nullptr) {
        *echo_out = reply.arg0;
    }
    if (status_out != nullptr) {
        *status_out = reply.status;
    }
    return true;
}

} // namespace

int64_t procfs_srv_probe_bind() {
    int64_t status = -38;
    if (!procfs_srv_bind_op(ProcfsSrvOp::BIND, 0, nullptr, &status)) {
        return -38; // -ENOSYS: server unavailable pre-flip
    }
    return status;
}

int64_t procfs_srv_probe_loopback(uint64_t payload, uint64_t *echo) {
    int64_t status = -38;
    uint64_t got = 0;
    if (!procfs_srv_bind_op(ProcfsSrvOp::LOOPBACK, payload, &got,
                             &status)) {
        return -38; // -ENOSYS: server unavailable pre-flip
    }
    if (status != 0) {
        return status;
    }
    if (echo != nullptr) {
        *echo = got;
    }
    return 0;
}

int64_t procfs_srv_probe_render(uint64_t ino, uint64_t offset,
                                uint64_t size) {
    (void)ino;
    (void)offset;
    (void)size;
    return -38; // -ENOSYS: renders land with the step-b flip, not step-a
}

} // namespace procfs_srv
#endif // CONFIG_PROCFS_SRV

} // namespace kernel

// ---------------------------------------------------------------------------
// Retained VFSD/route/channel client implementations (#476 S5-A): moved
// from the retired kernel/vfs TUs into the S4 ipc home; no .inl/backend
// engine code survives.  These declarations are the internal cross-namespace
// contract for the moved blocks below.
// ---------------------------------------------------------------------------
namespace kernel::vfs_srv {
#if CONFIG_VFS_SRV
void set_vfs_srv_pid(uint64_t pid);
uint64_t get_vfs_srv_pid();
bool vfs_srv_alive();
uint32_t vfs_srv_epoch();
void vfs_srv_bump_epoch();
void vfs_srv_on_restart(uint64_t pid);
void vfs_srv_on_pd_death(uint64_t pid, uint32_t gen);
void vfs_srv_note_dead_owner(uint32_t owner_id, uint32_t owner_gen);
bool vfs_srv_rpc(const VfsRpc &req, VfsRpc &reply);
bool vfs_srv_claim_or_busy(int64_t &rc);
void vfs_srv_release_claim();
int64_t vfs_srv_fault_corrupt();
bool vfs_srv_bind();
uint8_t vfs_srv_backend_mask();
bool vfs_srv_backend_available(VfsBackend backend);
int64_t vfs_srv_open(VfsBackend backend, const char *path, uint64_t flags,
                     uint64_t &handle);
int64_t vfs_srv_close(uint64_t handle);
int64_t vfs_srv_read(uint64_t handle, uint64_t offset, uint8_t *out,
                     uint64_t size);
int64_t vfs_srv_write(uint64_t handle, uint64_t offset, const uint8_t *in,
                      uint64_t size);
int64_t vfs_srv_stat(VfsBackend backend, const char *path,
                     uint64_t &st_size, uint64_t &st_mode);
int64_t vfs_srv_readdir(VfsBackend backend, const char *path,
                        uint64_t &next_ino, char *name_out);
int64_t vfs_srv_create(VfsBackend backend, const char *path, uint64_t mode);
int64_t vfs_srv_unlink(VfsBackend backend, const char *path);
bool vfs_srv_backend_status(VfsBackend backend, VfsBackendStatus &out);
int64_t vfs_srv_fault_backend(VfsBackend backend);
int64_t vfs_srv_resolve(VfsBackend backend, const char *path,
                        VfsResolveResult &out);
int64_t vfs_srv_open_meta(VfsBackend backend, const char *path,
                          uint64_t flags, bool create,
                          uint32_t expected_parent_ino,
                          uint32_t expected_object_ino, VfsOpenMeta &out);
int64_t vfs_srv_stat_meta(VfsBackend backend, const char *path,
                          uint32_t expected_ino, VfsStatMeta &out);
int64_t vfs_srv_readdir_meta(VfsBackend backend, const char *path,
                             uint64_t &next_ino, char *name_out);
int64_t vfs_srv_mkdir(VfsBackend backend, const char *path, uint32_t mode,
                      uint32_t expected_parent_ino,
                      uint32_t expected_object_ino, VfsMutateResult &out);
int64_t vfs_srv_rmdir(VfsBackend backend, const char *path,
                      uint32_t expected_parent_ino,
                      uint32_t expected_object_ino, VfsMutateResult &out);
int64_t vfs_srv_unlink_meta(VfsBackend backend, const char *path,
                            uint32_t expected_parent_ino,
                            uint32_t expected_object_ino,
                            VfsMutateResult &out);
int64_t vfs_srv_channel_bind(uint32_t slot, uint64_t phys,
                             uint64_t frame_handle, uint32_t chan_gen);
int64_t vfs_srv_close_async_task(uint64_t pd_handle);
void vfs_srv_close_enqueue_teardown(uint64_t pd_handle);
void vfs_srv_drain_pending_close();
void vfs_srv_record_pd_identity(uint64_t pid, uint32_t gen, uint32_t epoch);
void vfs_srv_on_pd_death(uint64_t pid, uint32_t gen);
VfsSrvIdentity vfs_srv_capture_identity();
void vfs_srv_restore_identity(const VfsSrvIdentity &identity);
void vfs_srv_snapshot_reset();
VfsRouteStats vfs_srv_route_stats();
void vfs_srv_route_stats_reset();
bool vfs_srv_test_drop_pd_window();
bool build_control_header(VfsControlHeader &hdr) noexcept;
bool publish_control_header(uint64_t control_phys) noexcept;
#endif
} // namespace kernel::vfs_srv

namespace kernel::vfs_route {
#if CONFIG_VFS_SRV
bool vfs_srv_bound_or_rebind();
void vfs_srv_record_bound(uint64_t phys, uint64_t pages, uint8_t mask,
                          uint32_t epoch);
uint8_t vfs_srv_bound_mask(uint32_t epoch);
uint64_t vfs_srv_bound_phys();
uint8_t *vfs_srv_window_base();
void vfs_srv_bound_clear();
void vfs_srv_control_set(uint64_t phys, uint64_t pages);
void vfs_srv_control_clear();
uint64_t vfs_srv_control_phys();
bool vfs_srv_publish_header() noexcept;
bool vfs_route_authorize(uint64_t op, uint64_t pid, const char *path,
                         uint64_t ino);
void vfs_route_note_auth();
void vfs_route_note_dup();
void vfs_route_note_rpc();
void vfs_route_note_channel_wait();
void vfs_route_note_notify();
void vfs_route_note_block_call();
void vfs_route_note_rollback();
vfs_srv::VfsRouteStats vfs_route_stats();
void vfs_route_stats_reset();
void vfs_route_snapshot_reset();
void vfs_route_task_died(TaskControlBlock &task, uint64_t task_id,
                         uint32_t generation);
void vfs_route_finish_close(const vfs::OpenDescRelease &rel, bool allow_ipc);
int64_t vfs_route_open(TaskControlBlock &task, const char *path,
                       uint64_t flags);
int64_t vfs_route_stat(TaskControlBlock &task, const char *path,
                       vfs::VfsStat &out);
int64_t vfs_route_readdir(TaskControlBlock &task, int fd, uint64_t &pos,
                          vfs::Dirent &dent);
int64_t vfs_route_mkdir(TaskControlBlock &task, const char *path,
                        uint16_t mode);
int64_t vfs_route_unlink(TaskControlBlock &task, const char *path,
                         bool rmdir);
int64_t vfs_route_read(cap::FileDescription &f, TaskControlBlock &task,
                       uint8_t *out, uint64_t count);
int64_t vfs_route_write(cap::FileDescription &f, TaskControlBlock &task,
                        const uint8_t *in, uint64_t count);
int64_t vfs_route_lseek(cap::FileDescription &f, int64_t offset, int whence,
                        uint64_t &out_pos);
bool vfs_route_fstat(const cap::FileDescription &f, vfs::VfsStat &out);
bool vfs_route_is_pd_fd(const cap::FileDescription &f);
#endif
} // namespace kernel::vfs_route

namespace kernel::vfs_chan {
#if CONFIG_VFS_SRV
void vfs_chan_init();
vfs_srv::VfsChanStats vfs_chan_stats();
void vfs_chan_stats_reset();
size_t vfs_chan_live_count();
void vfs_chan_notify_pulse(TaskControlBlock &caller, uint64_t target_id,
                           uint64_t value);
void vfs_chan_task_died(TaskControlBlock &task, uint64_t task_id,
                        uint32_t generation);
void vfs_chan_on_pd_death(uint64_t pid, uint32_t gen);
void vfs_chan_snapshot_reset();
void vfs_chan_note_rpc_claim_busy() noexcept;
int64_t vfs_chan_open_local(uint8_t backend, uint32_t &out_slot,
                            uint32_t &out_gen, uint8_t *&out_stage);
int64_t vfs_chan_mint_remote(uint64_t pd_handle, uint64_t file_size,
                             uint32_t mode, uint32_t &out_slot,
                             uint32_t &out_gen, uint64_t &out_phys);
int64_t vfs_chan_bind_remote(uint32_t slot, uint32_t gen);
uint8_t *vfs_chan_local_buffer(uint32_t slot, uint32_t gen);
uint8_t *vfs_chan_scratch_buffer(uint32_t slot);
int64_t vfs_chan_remote_io(uint32_t slot, uint32_t gen, bool is_write,
                           uint64_t offset, uint8_t *buf, uint32_t len,
                           uint32_t &out_len, uint64_t &out_file_size);
int64_t vfs_chan_release(uint32_t slot, uint32_t gen);
void vfs_chan_test_stall_service(bool on) noexcept;
void vfs_chan_test_inject_send_failure(uint32_t count) noexcept;
bool vfs_chan_test_inject_stale_cpl(uint32_t slot, uint32_t gen) noexcept;
bool vfs_chan_test_waiter_present(uint32_t slot, uint32_t gen) noexcept;
#endif
} // namespace kernel::vfs_chan


#if CONFIG_VFS_SRV
namespace kernel::vfs_srv {

namespace {

uint64_t g_vfs_srv_pid = 0;
uint32_t g_pd_gen = 0;
uint32_t g_vfs_srv_epoch = 1;

struct Tombstone {
    uint32_t owner_id;
    uint32_t owner_gen;
};

Tombstone g_tombstones[16] = {};
uint64_t g_tombstone_count = 0;

/// @brief Bounded wait budget for one server RPC (coarse ticks).
constexpr uint64_t kRpcGuardTicks = 5000;

// Single in-flight RPC claim: fail-fast (-EAGAIN), never spun on.
uint8_t g_claim = 0;
uint64_t g_claim_busy = 0;

// Pending-close ring (32): teardown enqueue-only, task-context drain.
constexpr uint32_t kCloseRingCap = 32;
struct CloseEntry {
    uint64_t handle;
    uint32_t epoch;
    uint32_t rsvd;
};
CloseEntry g_close_ring[kCloseRingCap] = {};
uint32_t g_close_head = 0;
uint32_t g_close_tail = 0;
uint32_t g_close_count = 0;
sync::SpinLock g_close_lock{};
uint64_t g_close_drops = 0;
uint64_t g_close_drain_sends = 0;

} // namespace

void set_vfs_srv_pid(uint64_t pid) {
    __atomic_store_n(&g_vfs_srv_pid, pid, __ATOMIC_RELAXED);
    pd_registry::set_role_pid(sdf::PdRole::VFS_SRV, pid);
    auto *srv = pid != 0 ? Scheduler::find_task(pid) : nullptr;
    __atomic_store_n(&g_pd_gen,
                     (srv != nullptr && TaskControlBlock::is_valid(srv))
                         ? srv->generation
                         : 0U,
                     __ATOMIC_RELEASE);
}

uint64_t get_vfs_srv_pid() {
    return __atomic_load_n(&g_vfs_srv_pid, __ATOMIC_RELAXED);
}

bool vfs_srv_alive() {
    const uint64_t pid = get_vfs_srv_pid();
    if (pid == 0) {
        return false;
    }
    auto *srv = Scheduler::find_task(pid);
    if (srv == nullptr || !TaskControlBlock::is_valid(srv)) {
        return false;
    }
    if (srv->state == TaskState::TERMINATED ||
        srv->state == TaskState::REAPED) {
        return false;
    }
    const uint32_t want_gen = __atomic_load_n(&g_pd_gen, __ATOMIC_ACQUIRE);
    if (want_gen != 0 && srv->generation != want_gen) {
        return false;
    }
    return true;
}

uint32_t vfs_srv_epoch() {
    return __atomic_load_n(&g_vfs_srv_epoch, __ATOMIC_ACQUIRE);
}

void vfs_srv_bump_epoch() {
    // Epoch CAS loop skips 0 (never rewind to 0 / unmanaged sentinel).
    uint32_t cur = __atomic_load_n(&g_vfs_srv_epoch, __ATOMIC_RELAXED);
    for (;;) {
        uint32_t next = cur + 1;
        if (next == 0) {
            next = 1;
        }
        if (__atomic_compare_exchange_n(&g_vfs_srv_epoch, &cur, next, false,
                                        __ATOMIC_ACQ_REL,
                                        __ATOMIC_RELAXED)) {
            break;
        }
    }
    __atomic_store_n(&g_tombstone_count, 0, __ATOMIC_RELAXED);
}

void vfs_srv_record_pd_identity(uint64_t pid, uint32_t gen, uint32_t epoch) {
    __atomic_store_n(&g_vfs_srv_pid, pid, __ATOMIC_RELAXED);
    __atomic_store_n(&g_pd_gen, gen, __ATOMIC_RELEASE);
    if (epoch != 0) {
        __atomic_store_n(&g_vfs_srv_epoch, epoch, __ATOMIC_RELEASE);
    }
}

VfsSrvIdentity vfs_srv_capture_identity() {
    VfsSrvIdentity id{};
    id.pid = __atomic_load_n(&g_vfs_srv_pid, __ATOMIC_ACQUIRE);
    id.gen = __atomic_load_n(&g_pd_gen, __ATOMIC_ACQUIRE);
    id.epoch = __atomic_load_n(&g_vfs_srv_epoch, __ATOMIC_ACQUIRE);
    return id;
}

void vfs_srv_restore_identity(const VfsSrvIdentity &identity) {
    __atomic_store_n(&g_vfs_srv_pid, identity.pid, __ATOMIC_RELEASE);
    __atomic_store_n(&g_pd_gen, identity.gen, __ATOMIC_RELEASE);
    uint32_t ep = identity.epoch != 0 ? identity.epoch : 1;
    __atomic_store_n(&g_vfs_srv_epoch, ep, __ATOMIC_RELEASE);
    vfs_route::vfs_srv_bound_clear();
}

void vfs_srv_on_restart(uint64_t pid) {
    const VfsSrvIdentity old = vfs_srv_capture_identity();
    if (old.pid != 0 && old.gen != 0) {
        vfs_chan::vfs_chan_on_pd_death(old.pid, old.gen);
    }
    set_vfs_srv_pid(pid);
    vfs_srv_bump_epoch();
    __atomic_store_n(&g_vfs_srv_epoch, vfs_srv_epoch(), __ATOMIC_RELEASE);
}

void vfs_srv_on_pd_death(uint64_t pid, uint32_t gen) {
    const VfsSrvIdentity id = vfs_srv_capture_identity();
    if (id.pid == 0 || id.pid != pid ||
        (id.gen != 0 && id.gen != gen)) {
        return;
    }
    vfs_chan::vfs_chan_on_pd_death(pid, gen);
    __atomic_store_n(&g_pd_gen, 0U, __ATOMIC_RELEASE);
}

void vfs_srv_note_dead_owner(uint32_t owner_id, uint32_t owner_gen) {
    // Lock-free ring write (teardown context: no locks, no IPC).
    const uint64_t count =
        __atomic_load_n(&g_tombstone_count, __ATOMIC_RELAXED);
    if (count >= 16) {
        return; // bounded residual drop (documented, ≤ table size)
    }
    g_tombstones[count].owner_id = owner_id;
    g_tombstones[count].owner_gen = owner_gen;
    __atomic_store_n(&g_tombstone_count, count + 1, __ATOMIC_RELEASE);
}

bool vfs_srv_rpc(const VfsRpc &req, VfsRpc &reply) {
    vfs_route::vfs_route_note_rpc();
    const uint64_t pid = get_vfs_srv_pid();
    if (pid == 0 || !vfs_srv_alive()) {
        return false;
    }
    auto *cur = Scheduler::current_task();
    if (cur == nullptr) {
        return false;
    }
    Message msg{};
    msg.type = static_cast<uint64_t>(req.op);
    msg.priority = cur->priority;
    msg.sender_id = cur->id;
    __builtin_memcpy(msg.data, &req, sizeof(req));
    msg.data_size = sizeof(req);
    if (!vfs_route::vfs_srv_publish_header()) {
        return false;
    }
    Message raw{};
    if (!IPC::send_sync_bounded(pid, msg, raw, kRpcGuardTicks)) {
        return false;
    }
    if (raw.data_size != sizeof(reply)) {
        return false;
    }
    __builtin_memcpy(&reply, raw.data, sizeof(reply));
    // Reply identity: server, epoch, owner (id+gen), op/status_op table.
    if (raw.sender_id != pid || reply.epoch != vfs_srv_epoch() ||
        reply.owner_id != req.owner_id ||
        reply.owner_gen != req.owner_gen || reply.op != req.op ||
        reply.status_op != vfs_reply_status_op(req.op, req.status_op)) {
        return false;
    }
    return true;
}

bool vfs_srv_claim_or_busy(int64_t &rc) {
    if (__atomic_test_and_set(&g_claim, __ATOMIC_ACQUIRE) != 0) {
        __atomic_fetch_add(&g_claim_busy, 1ULL, __ATOMIC_RELAXED);
        vfs_chan::vfs_chan_note_rpc_claim_busy();
        rc = -static_cast<int64_t>(kVfsErrnoEAGAIN);
        return false;
    }
    rc = 0;
    return true;
}

void vfs_srv_release_claim() {
    __atomic_clear(&g_claim, __ATOMIC_RELEASE);
}

namespace {

bool claim_acquire(int64_t &busy) {
    return vfs_srv_claim_or_busy(busy);
}

void claim_release() {
    vfs_srv_release_claim();
}

void fill_identity(VfsRpc &req) {
    auto *cur = Scheduler::current_task();
    if (cur != nullptr) {
        req.owner_id = static_cast<uint32_t>(cur->id);
        req.owner_gen = cur->generation;
    }
    req.epoch = vfs_srv_epoch();
}

uint64_t encode_row_handle(TaskControlBlock &srv, uint64_t idx,
                           const sdf::CapSpec &spec) {
    int slot = -1;
    uint32_t gen = 0;
    if (!sdf::sdf_role_cap(sdf::PdRole::VFS_SRV, idx, slot, gen)) {
        return 0;
    }
    auto *space = srv.get_cspace();
    if (space == nullptr) {
        return 0;
    }
    const uint64_t handle =
        cap::encode_user_handle(space->cspace_id, slot, gen);
    if (handle == static_cast<uint64_t>(-1)) {
        return 0;
    }
    if (spec.kind == sdf::CapKind::DMA_REGION) {
        uint64_t phys = 0;
        uint64_t pages = 0;
        if (!sdf::sdf_role_frame(sdf::PdRole::VFS_SRV, idx, phys, pages) ||
            phys == 0 || pages == 0) {
            return 0;
        }
    } else if (spec.kind == sdf::CapKind::FRAME) {
        if (spec.addr == 0 || spec.size == 0) {
            return 0;
        }
    }
    return handle;
}

} // namespace

// Window accessors (legacy proxy staging window).
namespace {

uint8_t *window_base() {
    return vfs_route::vfs_srv_window_base();
}

bool stage_name(const char *path) {
    if (path == nullptr) {
        return false;
    }
    uint64_t len = 0;
    while (len < kVfsMaxName && path[len] != '\0') {
        ++len;
    }
    if (len >= kVfsMaxName) {
        return false;
    }
    auto *win = window_base();
    if (win == nullptr) {
        return false;
    }
    __builtin_memcpy(win + kVfsNameOffset, path, len + 1);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    return true;
}

bool stage_bytes_in(const uint8_t *in, uint64_t size) {
    if (size > kVfsDataSize) {
        return false;
    }
    auto *win = window_base();
    if (win == nullptr || (size != 0 && in == nullptr)) {
        return false;
    }
    if (size != 0) {
        __builtin_memcpy(win + kVfsDataOffset, in, size);
    }
    __atomic_thread_fence(__ATOMIC_RELEASE);
    return true;
}

bool fetch_bytes_out(uint8_t *out, uint64_t size) {
    if (size > kVfsDataSize) {
        return false;
    }
    auto *win = window_base();
    if (win == nullptr || (size != 0 && out == nullptr)) {
        return false;
    }
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    if (size != 0) {
        __builtin_memcpy(out, win + kVfsDataOffset, size);
    }
    return true;
}

bool fetch_name_out(char *name_out) {
    auto *win = window_base();
    if (win == nullptr || name_out == nullptr) {
        return false;
    }
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    uint64_t len = 0;
    while (len < kVfsMaxName - 1 && win[kVfsDataOffset + len] != '\0') {
        ++len;
    }
    if (win[kVfsDataOffset + len] != '\0') {
        return false;
    }
    __builtin_memcpy(name_out, win + kVfsDataOffset, len + 1);
    return true;
}

bool stage_dir_region(VfsBackend backend, const char *path) {
    auto *win = window_base();
    if (win == nullptr) {
        return false;
    }
    // #476 S5-A: INITRD/FAT32/RAMDISK/TMPFS/DEVFS/PIPE are parsed by the
    // VFSD itself; only the kernel-side PROCFS render is staged here (the
    // VFSD validates its prefix/digest).  Unknown/non-readable /proc paths
    // clear the render area, never leaving a stale previous render.
    if (backend == VfsBackend::PROCFS) {
        uint64_t len = 0;
        if (!proc::procfs_render_path(path, win + kVfsDataOffset,
                                      kVfsDataSize, len)) {
            __builtin_memset(win + kVfsDataOffset, 0, kVfsDataSize);
        }
        __atomic_thread_fence(__ATOMIC_RELEASE);
    }
    return true;
}

bool rpc_once(VfsRpc &req, VfsRpc &rep) {
    fill_identity(req);
    return vfs_srv_rpc(req, rep);
}

int64_t send_noreply_close_locked(uint64_t handle) {
    auto *cur = Scheduler::current_task();
    if (cur == nullptr) {
        return -static_cast<int64_t>(kVfsErrnoEIO);
    }
    VfsRpc req{};
    req.op = static_cast<uint8_t>(VfsSrvOp::CLOSE);
    req.flags = kVfsFlagNoReply;
    req.owner_id = static_cast<uint32_t>(cur->id);
    req.owner_gen = cur->generation;
    req.epoch = vfs_srv_epoch();
    req.ino = handle;
    Message msg{};
    msg.type = req.op;
    msg.priority = cur->priority;
    msg.sender_id = cur->id;
    msg.data_size = sizeof(req);
    __builtin_memcpy(msg.data, &req, sizeof(req));
    const uint64_t pid = get_vfs_srv_pid();
    if (pid == 0 || !vfs_srv_alive()) {
        return -static_cast<int64_t>(kVfsErrnoEIO);
    }
    if (!vfs_route::vfs_srv_publish_header()) {
        return -static_cast<int64_t>(kVfsErrnoEIO);
    }
    return IPC::send(pid, msg, IpcFlags::NONBLOCK)
               ? 0
               : -static_cast<int64_t>(kVfsErrnoEAGAIN);
}

bool enqueue_close_entry(uint64_t handle) {
    sync::IrqSpinLockGuard guard(g_close_lock);
    if (g_close_count >= kCloseRingCap) {
        __atomic_fetch_add(&g_close_drops, 1ULL, __ATOMIC_RELAXED);
        return false;
    }
    g_close_ring[g_close_tail].handle = handle;
    g_close_ring[g_close_tail].epoch = vfs_srv_epoch();
    g_close_ring[g_close_tail].rsvd = 0;
    g_close_tail = (g_close_tail + 1) % kCloseRingCap;
    g_close_count++;
    return true;
}

// Open-meta rollback close: nonblocking send first, ring fallback when the
// PD queue is full so a failed OPEN never leaks the PD-side handle.
void rollback_close_handle(uint64_t handle) {
    if (handle == 0) {
        return;
    }
    vfs_route::vfs_route_note_rollback();
    if (send_noreply_close_locked(handle) != 0) {
        (void)enqueue_close_entry(handle);
    }
}

} // namespace

bool build_control_header(VfsControlHeader &hdr) noexcept {
    __builtin_memset(&hdr, 0, sizeof(hdr));
    hdr.magic = kVfsControlHeaderMagic;
    hdr.version = kVfsControlHeaderVersion;
    hdr.vfs_epoch = vfs_srv_epoch();
    hdr.ramdiskd_pid = kernel::ramdiskd::get_ramdiskd_pid();
#if CONFIG_BLOCK_SRV
    hdr.block_srv_pid = block_srv::get_block_srv_pid();
    auto *task = hdr.block_srv_pid != 0
                     ? Scheduler::find_task(hdr.block_srv_pid)
                     : nullptr;
    if (task != nullptr && TaskControlBlock::is_valid(task) &&
        task->state != TaskState::TERMINATED &&
        task->state != TaskState::REAPED) {
        hdr.block_srv_gen = task->generation;
    }
    hdr.block_srv_epoch = block_srv::block_srv_epoch();
    hdr.block_backend =
        static_cast<uint32_t>(block_srv::block_srv_backend());
    hdr.block_sectors = block_srv::block_srv_sector_count();
    sdf::CapSpec specs[sdf::kMaxCapsPerRole] = {};
    const uint64_t n = sdf::sdf_row(sdf::PdRole::BLOCK_SRV, specs);
    if (n > sdf::kMaxCapsPerRole) {
        return false;
    }
    for (uint64_t i = 0; i < n; ++i) {
        if (specs[i].kind != sdf::CapKind::FRAME ||
            specs[i].tag != sdf::CapTag::BLOCK_SHARED) {
            continue;
        }
        const uint64_t pages =
            (specs[i].size + arch::PAGE_SIZE - 1) / arch::PAGE_SIZE;
        if (specs[i].addr == 0 || pages == 0) {
            return false;
        }
        pd_registry::CapRecord rec{};
        if (pd_registry::get_role_cap(sdf::PdRole::BLOCK_SRV, i, rec)) {
            if (rec.kind != static_cast<uint8_t>(sdf::CapKind::FRAME) ||
                rec.tag != static_cast<uint8_t>(sdf::CapTag::BLOCK_SHARED) ||
                rec.addr != specs[i].addr || rec.pages != pages) {
                hdr.block_shared_phys = 0;
                hdr.block_shared_pages = 0;
                return false;
            }
        }
        hdr.block_shared_phys = specs[i].addr;
        hdr.block_shared_pages = static_cast<uint32_t>(pages);
        break;
    }
#endif
    return true;
}

bool publish_control_header(uint64_t control_phys) noexcept {
    if (control_phys == 0) {
        return false;
    }
    VfsControlHeader hdr{};
    const bool ok = build_control_header(hdr);
    if (!ok) {
        hdr.block_shared_phys = 0;
        hdr.block_shared_pages = 0;
    }
    auto *dst = reinterpret_cast<void *>(arch::HHDM_OFFSET + control_phys +
                                         kVfsHdrOffset);
    __builtin_memcpy(dst, &hdr, sizeof(hdr));
    __atomic_thread_fence(__ATOMIC_RELEASE);
    return ok;
}

bool vfs_srv_bind() {
    auto fail = [&]() -> bool {
        vfs_route::vfs_srv_bound_clear();
        vfs_route::vfs_srv_control_clear();
        return false;
    };
    const uint64_t pid = get_vfs_srv_pid();
    if (pid == 0 || !vfs_srv_alive()) {
        return fail();
    }
    auto *srv = Scheduler::find_task(pid);
    if (srv == nullptr) {
        return fail();
    }
    auto *cur = Scheduler::current_task();
    if (cur == nullptr) {
        return fail();
    }
#if CONFIG_BLOCK_SRV
    (void)sdf::ensure_block_shared_backing();
    // Map the FRAME block window + device caps once before header publish.
    // Failure leaves block bound fields clear (degraded FAT32 live bit 0).
    (void)block_srv::block_srv_bind();
#endif
    vfs_srv_record_pd_identity(pid, srv->generation, vfs_srv_epoch());
    for (uint64_t attempt = 0; attempt < 2; ++attempt) {
        sdf::CapSpec specs[sdf::kMaxCapsPerRole] = {};
        const uint64_t count = sdf::sdf_row(sdf::PdRole::VFS_SRV, specs);
        if (count > sdf::kMaxCapsPerRole) {
            return fail();
        }
        // (2) Resolve the control cap (phys,pages) directly from the SDF
        // record into the non-bound control cell; bound cache stays empty.
        uint64_t control_phys = 0;
        uint64_t control_pages = 0;
        bool have_control = false;
        for (uint64_t i = 0; i < count; ++i) {
            if (specs[i].kind == sdf::CapKind::DMA_REGION &&
                specs[i].tag == sdf::CapTag::VFS_CONTROL) {
                if (!sdf::sdf_role_frame(sdf::PdRole::VFS_SRV, i,
                                         control_phys, control_pages) ||
                    control_phys == 0 ||
                    control_pages < kVfsRegionPages) {
                    return fail();
                }
                have_control = true;
                break;
            }
        }
        if (!have_control) {
            return fail();
        }
        vfs_route::vfs_srv_control_set(control_phys, control_pages);
        // (4) Publish the control header before the first CAP_GET.
        VfsControlHeader hdr{};
        if (!build_control_header(hdr) ||
            !publish_control_header(control_phys)) {
            return fail();
        }
        // (5) CAP_GET rounds in row index order.
        bool cap_fail = false;
        for (uint64_t i = 0; i < count; ++i) {
            const uint64_t handle = encode_row_handle(*srv, i, specs[i]);
            if (handle == 0) {
                cap_fail = true;
                break;
            }
            uint64_t cap_phys = specs[i].addr;
            uint64_t cap_size = specs[i].size;
            if (specs[i].kind == sdf::CapKind::DMA_REGION) {
                if (!sdf::sdf_role_frame(sdf::PdRole::VFS_SRV, i, cap_phys,
                                         cap_size) ||
                    cap_phys == 0 || cap_size == 0) {
                    cap_fail = true;
                    break;
                }
                cap_size *= arch::PAGE_SIZE;
                if (specs[i].tag == sdf::CapTag::VFS_CONTROL &&
                    cap_size < kVfsRegionPages * arch::PAGE_SIZE) {
                    cap_fail = true;
                    break;
                }
            } else if (specs[i].kind == sdf::CapKind::FRAME) {
                if (cap_phys == 0 || cap_size == 0) {
                    cap_fail = true;
                    break;
                }
            }
            VfsRpc get{};
            get.op = static_cast<uint8_t>(VfsSrvOp::CAP_GET);
            get.owner_id = static_cast<uint32_t>(cur->id);
            get.owner_gen = cur->generation;
            get.epoch = vfs_srv_epoch();
            get.ino = cap_phys;
            get.offset = cap_size;
            get.size = handle;
            get.flags = static_cast<uint8_t>(specs[i].kind);
            get.status_op = static_cast<uint16_t>(i);
            VfsRpc got{};
            if (!vfs_srv_rpc(get, got)) {
                cap_fail = true;
                break;
            }
            if (got.status != 0 || got.ino != get.ino ||
                got.offset != get.offset || got.size != get.size ||
                got.flags != get.flags ||
                got.status_op != get.status_op) {
                cap_fail = true;
                break;
            }
        }
        if (cap_fail) {
            vfs_route::vfs_srv_control_clear();
            vfs_route::vfs_srv_bound_clear();
            if (attempt == 0 &&
                sdf::sdf_rebind(*srv, sdf::PdRole::VFS_SRV)) {
                // Internal retry: re-resolve the row/control cap and
                // republish the header against the fresh control frame.
                continue;
            }
            return false;
        }
        // (6) BIND last (header already valid/published).
        VfsRpc req{};
        req.op = static_cast<uint8_t>(VfsSrvOp::BIND);
        req.owner_id = static_cast<uint32_t>(cur->id);
        req.owner_gen = cur->generation;
        req.epoch = vfs_srv_epoch();
        req.offset = count;
        VfsRpc reply{};
        if (!vfs_srv_rpc(req, reply)) {
            return fail();
        }
        if (reply.status != 0 || reply.offset != count) {
            return fail();
        }
        uint64_t data_phys = 0;
        uint64_t data_pages = 0;
        for (uint64_t i = 0; i < count; ++i) {
            if (specs[i].kind == sdf::CapKind::DMA_REGION &&
                specs[i].tag == sdf::CapTag::VFS_CONTROL) {
                if (!sdf::sdf_role_frame(sdf::PdRole::VFS_SRV, i, data_phys,
                                         data_pages) ||
                    data_phys == 0 || data_pages < kVfsRegionPages) {
                    return fail();
                }
                break;
            }
        }
        if (data_phys == 0) {
            return fail();
        }
        if (!build_control_header(hdr)) {
            return fail();
        }
        uint8_t live = static_cast<uint8_t>(reply.size & 0x7FU);
        bool fat32_live = false;
#if CONFIG_BLOCK_SRV
        auto *btsk = hdr.block_srv_pid != 0
                         ? Scheduler::find_task(hdr.block_srv_pid)
                         : nullptr;
        fat32_live =
            hdr.block_srv_pid != 0 && hdr.block_srv_gen != 0 &&
            btsk != nullptr && TaskControlBlock::is_valid(btsk) &&
            btsk->state != TaskState::TERMINATED &&
            btsk->state != TaskState::REAPED &&
            btsk->generation == hdr.block_srv_gen &&
            hdr.block_backend !=
                static_cast<uint32_t>(block_srv::BlkBackend::NONE) &&
            hdr.block_sectors > 0 && hdr.block_shared_phys != 0 &&
            hdr.block_shared_pages != 0;
#endif
        if (!fat32_live) {
            live &= static_cast<uint8_t>(
                ~(1U << static_cast<uint8_t>(VfsBackend::FAT32)));
        }
        if (hdr.ramdiskd_pid == 0) {
            live &= static_cast<uint8_t>(
                ~(1U << static_cast<uint8_t>(VfsBackend::RAMDISK)));
        }
        vfs_route::vfs_srv_record_bound(data_phys, data_pages, live,
                                        vfs_srv_epoch());
        return true;
    }
    return fail();
}

uint8_t vfs_srv_backend_mask() {
    return vfs_route::vfs_srv_bound_mask(vfs_srv_epoch());
}

bool vfs_srv_backend_available(VfsBackend backend) {
    const uint8_t bit =
        static_cast<uint8_t>(1U << static_cast<uint8_t>(backend));
    return (vfs_srv_backend_mask() & bit) != 0;
}

// ---------------------------------------------------------------------------
// Pending-close ring (teardown enqueue-only; task-context drain)
// ---------------------------------------------------------------------------

void vfs_srv_close_enqueue_teardown(uint64_t pd_handle) {
    (void)enqueue_close_entry(pd_handle);
}

void vfs_srv_drain_pending_close() {
    // Runs under g_claim in task context. Pop ≤2 entries under the leaf
    // lock, then send outside the lock; epoch/dead entries drop+count.
    for (uint32_t budget = 0; budget < 2; ++budget) {
        uint64_t handle = 0;
        bool have = false;
        {
            sync::IrqSpinLockGuard guard(g_close_lock);
            if (g_close_count == 0) {
                return;
            }
            CloseEntry e = g_close_ring[g_close_head];
            g_close_head = (g_close_head + 1) % kCloseRingCap;
            g_close_count--;
            if (e.epoch != vfs_srv_epoch() || !vfs_srv_alive()) {
                __atomic_fetch_add(&g_close_drops, 1ULL, __ATOMIC_RELAXED);
            } else {
                handle = e.handle;
                have = true;
            }
        }
        if (!have) {
            continue;
        }
        const int64_t rc = send_noreply_close_locked(handle);
        if (rc == 0) {
            __atomic_fetch_add(&g_close_drain_sends, 1ULL,
                               __ATOMIC_RELAXED);
        } else if (!enqueue_close_entry(handle)) {
            return; // ring full: close_drops++ already counted, stop
        }
    }
}

int64_t vfs_srv_close_async_task(uint64_t pd_handle) {
    auto *cur = Scheduler::current_task();
    if (cur == nullptr) {
        vfs_srv_close_enqueue_teardown(pd_handle);
        return 0;
    }
    int64_t busy = 0;
    const bool claimed = claim_acquire(busy);
    if (claimed) {
        vfs_srv_drain_pending_close();
    }
    const int64_t rc = send_noreply_close_locked(pd_handle);
    if (rc == 0) {
        if (claimed) {
            vfs_srv::claim_release();
        }
        return 0;
    }
    if (enqueue_close_entry(pd_handle)) {
        if (claimed) {
            vfs_srv::claim_release();
        }
        return 0;
    }
    if (claimed) {
        vfs_srv::claim_release();
    }
    // Ring full: task-context bounded sync CLOSE fallback (outside locks).
    return vfs_srv_close(pd_handle);
}

// ---------------------------------------------------------------------------
// Legacy proxy ops (parity / diagnostics)
// ---------------------------------------------------------------------------

int64_t vfs_srv_fault_corrupt() {
    auto *cur = Scheduler::current_task();
    if (cur == nullptr) {
        return -static_cast<int64_t>(kVfsErrnoENOSYS);
    }
    int64_t busy = 0;
    if (!claim_acquire(busy)) {
        return busy;
    }
    int64_t rc = -static_cast<int64_t>(kVfsErrnoENOSYS);
    do {
        vfs_srv_drain_pending_close();
        VfsRpc req{};
        req.op = static_cast<uint8_t>(VfsSrvOp::INJECT_CORRUPT);
        req.owner_id = static_cast<uint32_t>(cur->id);
        req.owner_gen = cur->generation;
        req.epoch = vfs_srv_epoch();
        VfsRpc reply{};
        if (!vfs_srv_rpc(req, reply)) {
            break;
        }
        rc = static_cast<int64_t>(static_cast<int16_t>(reply.status));
    } while (false);
    vfs_srv::claim_release();
    return rc;
}

int64_t vfs_srv_open(VfsBackend backend, const char *path, uint64_t flags,
                     uint64_t &handle) {
    handle = 0;
    int64_t busy = 0;
    if (!claim_acquire(busy)) {
        return busy;
    }
    int64_t rc = -static_cast<int64_t>(kVfsErrnoENOSYS);
    do {
        vfs_srv_drain_pending_close();
        if (!vfs_route::vfs_srv_bound_or_rebind() || !stage_name(path) ||
            !stage_dir_region(backend, path)) {
            rc = -static_cast<int64_t>(kVfsErrnoENOSYS);
            break;
        }
        VfsRpc req{};
        req.op = static_cast<uint8_t>(VfsSrvOp::OPEN);
        req.offset = static_cast<uint64_t>(backend);
        req.size = flags;
        req.status_op = 0;
        VfsRpc reply{};
        if (!rpc_once(req, reply)) {
            rc = -static_cast<int64_t>(kVfsErrnoENOSYS);
            break;
        }
        rc = static_cast<int64_t>(static_cast<int16_t>(reply.status));
        if (rc == 0) {
            handle = reply.ino;
        }
    } while (false);
    vfs_srv::claim_release();
    return rc;
}

int64_t vfs_srv_close(uint64_t handle) {
    int64_t busy = 0;
    if (!claim_acquire(busy)) {
        return busy;
    }
    int64_t rc = -static_cast<int64_t>(kVfsErrnoENOSYS);
    do {
        vfs_srv_drain_pending_close();
        if (!vfs_route::vfs_srv_bound_or_rebind()) {
            break;
        }
        VfsRpc req{};
        req.op = static_cast<uint8_t>(VfsSrvOp::CLOSE);
        req.ino = handle;
        VfsRpc reply{};
        if (!rpc_once(req, reply)) {
            break;
        }
        rc = static_cast<int64_t>(static_cast<int16_t>(reply.status));
    } while (false);
    vfs_srv::claim_release();
    return rc;
}

int64_t vfs_srv_read(uint64_t handle, uint64_t offset, uint8_t *out,
                     uint64_t size) {
    if (size == 0) {
        return 0;
    }
    int64_t busy = 0;
    if (!claim_acquire(busy)) {
        return busy;
    }
    int64_t rc = -static_cast<int64_t>(kVfsErrnoENOSYS);
    do {
        vfs_srv_drain_pending_close();
        if (!vfs_route::vfs_srv_bound_or_rebind() || out == nullptr ||
            size > kVfsDataSize) {
            break;
        }
        const uint64_t backend = (handle >> 56) & 0x7FU;
        if (backend == static_cast<uint64_t>(VfsBackend::PROCFS)) {
            auto *win = window_base();
            if (win == nullptr) {
                break;
            }
            const bool stat_file =
                (handle & 0x00FFFFFFFFFFFFFFULL) != 0;
            const char *path = stat_file ? "/proc/stat" : "/proc/meminfo";
            uint64_t rendered = 0;
            if (!proc::procfs_render_path(
                    path, win + kVfsDataOffset, kVfsDataSize, rendered)) {
                rc = -static_cast<int64_t>(kVfsErrnoEIO);
                break;
            }
            if (offset >= rendered) {
                rc = 0;
                break;
            }
        }
        VfsRpc req{};
        req.op = static_cast<uint8_t>(VfsSrvOp::READ);
        req.ino = handle;
        req.offset = offset;
        req.size = size;
        VfsRpc reply{};
        if (!rpc_once(req, reply)) {
            break;
        }
        rc = static_cast<int64_t>(static_cast<int16_t>(reply.status));
        if (rc < 0) {
            break;
        }
        const uint64_t got = reply.size;
        if (got > size || got > kVfsDataSize) {
            rc = -static_cast<int64_t>(kVfsErrnoEIO);
            break;
        }
        if (!fetch_bytes_out(out, got)) {
            rc = -static_cast<int64_t>(kVfsErrnoEIO);
            break;
        }
        rc = static_cast<int64_t>(got);
    } while (false);
    vfs_srv::claim_release();
    return rc;
}

int64_t vfs_srv_write(uint64_t handle, uint64_t offset, const uint8_t *in,
                      uint64_t size) {
    int64_t busy = 0;
    if (!claim_acquire(busy)) {
        return busy;
    }
    int64_t rc = -static_cast<int64_t>(kVfsErrnoENOSYS);
    do {
        vfs_srv_drain_pending_close();
        if (!vfs_route::vfs_srv_bound_or_rebind() ||
            !stage_bytes_in(in, size)) {
            break;
        }
        VfsRpc req{};
        req.op = static_cast<uint8_t>(VfsSrvOp::WRITE);
        req.ino = handle;
        req.offset = offset;
        req.size = size;
        VfsRpc reply{};
        if (!rpc_once(req, reply)) {
            break;
        }
        rc = static_cast<int64_t>(static_cast<int16_t>(reply.status));
        if (rc == 0) {
            if (reply.size > size) {
                rc = -static_cast<int64_t>(kVfsErrnoEIO);
            } else {
                rc = static_cast<int64_t>(reply.size);
            }
        }
    } while (false);
    vfs_srv::claim_release();
    return rc;
}

int64_t vfs_srv_stat(VfsBackend backend, const char *path,
                     uint64_t &st_size, uint64_t &st_mode) {
    st_size = 0;
    st_mode = 0;
    int64_t busy = 0;
    if (!claim_acquire(busy)) {
        return busy;
    }
    int64_t rc = -static_cast<int64_t>(kVfsErrnoENOSYS);
    do {
        vfs_srv_drain_pending_close();
        if (!vfs_route::vfs_srv_bound_or_rebind() || !stage_name(path) ||
            !stage_dir_region(backend, path)) {
            break;
        }
        VfsRpc req{};
        req.op = static_cast<uint8_t>(VfsSrvOp::STAT);
        req.offset = static_cast<uint64_t>(backend);
        VfsRpc reply{};
        if (!rpc_once(req, reply)) {
            break;
        }
        rc = static_cast<int64_t>(static_cast<int16_t>(reply.status));
        if (rc == 0) {
            st_size = reply.offset;
            st_mode = reply.size;
        }
    } while (false);
    vfs_srv::claim_release();
    return rc;
}

int64_t vfs_srv_readdir(VfsBackend backend, const char *path,
                        uint64_t &next_ino, char *name_out) {
    int64_t busy = 0;
    if (!claim_acquire(busy)) {
        return busy;
    }
    int64_t rc = -static_cast<int64_t>(kVfsErrnoENOSYS);
    do {
        vfs_srv_drain_pending_close();
        if (!vfs_route::vfs_srv_bound_or_rebind() || !stage_name(path) ||
            !stage_dir_region(backend, path)) {
            break;
        }
        VfsRpc req{};
        req.op = static_cast<uint8_t>(VfsSrvOp::READDIR);
        req.offset = static_cast<uint64_t>(backend);
        req.ino = next_ino;
        VfsRpc reply{};
        if (!rpc_once(req, reply)) {
            break;
        }
        rc = static_cast<int64_t>(static_cast<int16_t>(reply.status));
        if (rc == 0) {
            if (reply.size == 1) {
                rc = 1;
                break;
            }
            if (name_out == nullptr || !fetch_name_out(name_out)) {
                rc = -static_cast<int64_t>(kVfsErrnoEIO);
                break;
            }
            next_ino = reply.ino;
        }
    } while (false);
    vfs_srv::claim_release();
    return rc;
}

int64_t vfs_srv_create(VfsBackend backend, const char *path,
                       uint64_t mode) {
    int64_t busy = 0;
    if (!claim_acquire(busy)) {
        return busy;
    }
    int64_t rc = -static_cast<int64_t>(kVfsErrnoENOSYS);
    do {
        vfs_srv_drain_pending_close();
        if (!vfs_route::vfs_srv_bound_or_rebind() || !stage_name(path)) {
            break;
        }
        VfsRpc req{};
        req.op = static_cast<uint8_t>(VfsSrvOp::CREATE);
        req.offset = static_cast<uint64_t>(backend);
        req.size = mode;
        VfsRpc reply{};
        if (!rpc_once(req, reply)) {
            break;
        }
        rc = static_cast<int64_t>(static_cast<int16_t>(reply.status));
    } while (false);
    vfs_srv::claim_release();
    return rc;
}

int64_t vfs_srv_unlink(VfsBackend backend, const char *path) {
    int64_t busy = 0;
    if (!claim_acquire(busy)) {
        return busy;
    }
    int64_t rc = -static_cast<int64_t>(kVfsErrnoENOSYS);
    do {
        vfs_srv_drain_pending_close();
        if (!vfs_route::vfs_srv_bound_or_rebind() || !stage_name(path)) {
            break;
        }
        VfsRpc req{};
        req.op = static_cast<uint8_t>(VfsSrvOp::UNLINK);
        req.offset = static_cast<uint64_t>(backend);
        VfsRpc reply{};
        if (!rpc_once(req, reply)) {
            break;
        }
        rc = static_cast<int64_t>(static_cast<int16_t>(reply.status));
    } while (false);
    vfs_srv::claim_release();
    return rc;
}

bool vfs_srv_backend_status(VfsBackend backend, VfsBackendStatus &out) {
    __builtin_memset(&out, 0, sizeof(out));
    int64_t busy = 0;
    if (!claim_acquire(busy)) {
        return false;
    }
    bool ok = false;
    do {
        vfs_srv_drain_pending_close();
        if (!vfs_route::vfs_srv_bound_or_rebind()) {
            break;
        }
        const uint64_t phys = vfs_route::vfs_srv_bound_phys();
        if (phys == 0) {
            break;
        }
        VfsRpc req{};
        req.op = static_cast<uint8_t>(VfsSrvOp::BACKEND_STATUS);
        req.offset = static_cast<uint64_t>(backend);
        VfsRpc reply{};
        if (!rpc_once(req, reply) || reply.status != 0) {
            break;
        }
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        const auto *slot = reinterpret_cast<const VfsBackendStatus *>(
            arch::HHDM_OFFSET + phys + kVfsStatsOffset);
        VfsBackendStatus local{};
        __builtin_memcpy(&local, slot, sizeof(local));
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        if (local.magic != kVfsBackendStatusMagic ||
            local.version != kVfsBackendStatusVersion) {
            break;
        }
        out = local;
        ok = true;
    } while (false);
    vfs_srv::claim_release();
    return ok;
}

int64_t vfs_srv_fault_backend(VfsBackend backend) {
    int64_t busy = 0;
    if (!claim_acquire(busy)) {
        return busy;
    }
    int64_t rc = -static_cast<int64_t>(kVfsErrnoENOSYS);
    do {
        vfs_srv_drain_pending_close();
        if (!vfs_route::vfs_srv_bound_or_rebind()) {
            break;
        }
        VfsRpc req{};
        req.op = static_cast<uint8_t>(VfsSrvOp::INJECT_BACKEND_FAULT);
        req.offset = static_cast<uint64_t>(backend);
        VfsRpc reply{};
        if (!rpc_once(req, reply)) {
            break;
        }
        rc = static_cast<int64_t>(static_cast<int16_t>(reply.status));
    } while (false);
    vfs_srv::claim_release();
    return rc;
}

// ---------------------------------------------------------------------------
// #517 Option C control-plane wrappers (claim + bounded one-RPC)
// ---------------------------------------------------------------------------

namespace {

int64_t status_of(const VfsRpc &reply) {
    return static_cast<int64_t>(static_cast<int16_t>(reply.status));
}

bool stage_control_path(VfsBackend backend, const char *path) {
    if (!stage_name(path)) {
        return false;
    }
    // The PROCFS mount root is a virtual directory: no render to stage.
    if (backend == VfsBackend::PROCFS && path != nullptr) {
        const char *p = path;
        if (p[0] == '/') {
            ++p;
        }
        if (p[0] == 'p' && p[1] == 'r' && p[2] == 'o' && p[3] == 'c' &&
            p[4] == '\0') {
            return true;
        }
    }
    return stage_dir_region(backend, path);
}

} // namespace

int64_t vfs_srv_resolve(VfsBackend backend, const char *path,
                        VfsResolveResult &out) {
    __builtin_memset(&out, 0, sizeof(out));
    int64_t busy = 0;
    if (!claim_acquire(busy)) {
        return busy;
    }
    int64_t rc = -static_cast<int64_t>(kVfsErrnoENOSYS);
    do {
        vfs_srv_drain_pending_close();
        if (!vfs_route::vfs_srv_bound_or_rebind()) {
            break;
        }
        if (!stage_control_path(backend, path)) {
            rc = -static_cast<int64_t>(kVfsErrnoENAMETOOLONG);
            break;
        }
        VfsRpc req{};
        req.op = static_cast<uint8_t>(VfsSrvOp::RESOLVE);
        req.offset = static_cast<uint64_t>(backend);
        VfsRpc reply{};
        if (!rpc_once(req, reply)) {
            break;
        }
        rc = status_of(reply);
        if (rc == 0) {
            if ((reply.ino >> 32) != 0 ||
                reply.flags != static_cast<uint8_t>(backend)) {
                rc = -static_cast<int64_t>(kVfsErrnoEIO);
                break;
            }
            out.object_ino = static_cast<uint32_t>(reply.ino);
            out.parent_ino = reply.rsvd2;
            out.size = reply.offset;
            out.mode = static_cast<uint16_t>(reply.size);
            out.backend = reply.flags;
        }
    } while (false);
    vfs_srv::claim_release();
    return rc;
}

int64_t vfs_srv_open_meta(VfsBackend backend, const char *path,
                          uint64_t flags, bool create,
                          uint32_t expected_parent_ino,
                          uint32_t expected_object_ino, VfsOpenMeta &out) {
    __builtin_memset(&out, 0, sizeof(out));
    int64_t busy = 0;
    if (!claim_acquire(busy)) {
        return busy;
    }
    int64_t rc = -static_cast<int64_t>(kVfsErrnoENOSYS);
    do {
        vfs_srv_drain_pending_close();
        if (!vfs_route::vfs_srv_bound_or_rebind()) {
            break;
        }
        if (!stage_control_path(backend, path)) {
            rc = -static_cast<int64_t>(kVfsErrnoENAMETOOLONG);
            break;
        }
        VfsRpc req{};
        req.op = static_cast<uint8_t>(VfsSrvOp::OPEN);
        req.offset = static_cast<uint64_t>(backend);
        req.size = flags;
        if (create) {
            req.flags |= kVfsFlagOpenCreate;
        }
        req.ino = expected_parent_ino;
        req.rsvd2 = expected_object_ino;
        req.status_op = 0;
        VfsRpc reply{};
        if (!rpc_once(req, reply)) {
            break;
        }
        rc = status_of(reply);
        if (rc != 0) {
            break;
        }
        if (reply.flags != static_cast<uint8_t>(backend)) {
            rollback_close_handle(reply.ino);
            rc = -static_cast<int64_t>(kVfsErrnoEIO);
            break;
        }
        out.handle = reply.ino;
        out.object_ino = reply.rsvd2;
        out.perms = static_cast<uint32_t>(reply.size);
        out.size = reply.offset;
        out.backend = reply.flags;
        if (expected_object_ino != 0 &&
            out.object_ino != expected_object_ino) {
            rollback_close_handle(out.handle);
            out.handle = 0;
            rc = -static_cast<int64_t>(kVfsErrnoEAGAIN);
        }
    } while (false);
    vfs_srv::claim_release();
    return rc;
}

int64_t vfs_srv_stat_meta(VfsBackend backend, const char *path,
                          uint32_t expected_ino, VfsStatMeta &out) {
    __builtin_memset(&out, 0, sizeof(out));
    int64_t busy = 0;
    if (!claim_acquire(busy)) {
        return busy;
    }
    int64_t rc = -static_cast<int64_t>(kVfsErrnoENOSYS);
    do {
        vfs_srv_drain_pending_close();
        if (!vfs_route::vfs_srv_bound_or_rebind()) {
            break;
        }
        if (!stage_control_path(backend, path)) {
            rc = -static_cast<int64_t>(kVfsErrnoENAMETOOLONG);
            break;
        }
        VfsRpc req{};
        req.op = static_cast<uint8_t>(VfsSrvOp::STAT);
        req.offset = static_cast<uint64_t>(backend);
        req.ino = expected_ino;
        VfsRpc reply{};
        if (!rpc_once(req, reply)) {
            break;
        }
        rc = status_of(reply);
        if (rc == 0) {
            if (reply.flags != static_cast<uint8_t>(backend)) {
                rc = -static_cast<int64_t>(kVfsErrnoEIO);
                break;
            }
            out.size = reply.offset;
            out.mode = static_cast<uint32_t>(reply.size);
            out.ino = reply.rsvd2;
            out.backend = reply.flags;
            if (expected_ino != 0 && out.ino != expected_ino) {
                rc = -static_cast<int64_t>(kVfsErrnoEAGAIN);
            }
        }
    } while (false);
    vfs_srv::claim_release();
    return rc;
}

int64_t vfs_srv_readdir_meta(VfsBackend backend, const char *path,
                             uint64_t &next_ino, char *name_out) {
    int64_t busy = 0;
    if (!claim_acquire(busy)) {
        return busy;
    }
    int64_t rc = -static_cast<int64_t>(kVfsErrnoENOSYS);
    do {
        vfs_srv_drain_pending_close();
        if (!vfs_route::vfs_srv_bound_or_rebind()) {
            break;
        }
        if (!stage_control_path(backend, path)) {
            rc = -static_cast<int64_t>(kVfsErrnoENAMETOOLONG);
            break;
        }
        VfsRpc req{};
        req.op = static_cast<uint8_t>(VfsSrvOp::READDIR);
        req.offset = static_cast<uint64_t>(backend);
        req.ino = next_ino;
        VfsRpc reply{};
        if (!rpc_once(req, reply)) {
            break;
        }
        rc = status_of(reply);
        if (rc == 0) {
            if (reply.flags != static_cast<uint8_t>(backend)) {
                rc = -static_cast<int64_t>(kVfsErrnoEIO);
                break;
            }
            if (reply.size == 1) {
                rc = 1;
                break;
            }
            if (name_out == nullptr || !fetch_name_out(name_out)) {
                rc = -static_cast<int64_t>(kVfsErrnoEIO);
                break;
            }
            next_ino = reply.ino;
        }
    } while (false);
    vfs_srv::claim_release();
    return rc;
}

namespace {

int64_t mutate_meta(VfsSrvOp op, VfsBackend backend, const char *path,
                    uint32_t mode, uint32_t expected_parent_ino,
                    uint32_t expected_object_ino, VfsMutateResult &out) {
    __builtin_memset(&out, 0, sizeof(out));
    int64_t busy = 0;
    if (!claim_acquire(busy)) {
        return busy;
    }
    int64_t rc = -static_cast<int64_t>(kVfsErrnoENOSYS);
    do {
        vfs_srv_drain_pending_close();
        if (!vfs_route::vfs_srv_bound_or_rebind()) {
            break;
        }
        if (!stage_name(path)) {
            rc = -static_cast<int64_t>(kVfsErrnoENAMETOOLONG);
            break;
        }
        VfsRpc req{};
        req.op = static_cast<uint8_t>(op);
        req.offset = static_cast<uint64_t>(backend);
        req.size = mode;
        req.ino = expected_object_ino;
        req.rsvd2 = expected_parent_ino;
        VfsRpc reply{};
        if (!rpc_once(req, reply)) {
            break;
        }
        rc = status_of(reply);
        if (rc != 0) {
            break;
        }
        if ((reply.ino >> 32) != 0) {
            rc = -static_cast<int64_t>(kVfsErrnoEIO);
            break;
        }
        out.ino = static_cast<uint32_t>(reply.ino);
        out.observed_parent_ino = reply.rsvd2;
        if ((expected_object_ino != 0 &&
             out.ino != expected_object_ino) ||
            (expected_parent_ino != 0 &&
             out.observed_parent_ino != expected_parent_ino)) {
            rc = -static_cast<int64_t>(kVfsErrnoEAGAIN);
        }
    } while (false);
    vfs_srv::claim_release();
    return rc;
}

} // namespace

int64_t vfs_srv_mkdir(VfsBackend backend, const char *path, uint32_t mode,
                      uint32_t expected_parent_ino,
                      uint32_t expected_object_ino,
                      VfsMutateResult &out) {
    return mutate_meta(VfsSrvOp::MKDIR, backend, path, mode,
                       expected_parent_ino, expected_object_ino, out);
}

int64_t vfs_srv_rmdir(VfsBackend backend, const char *path,
                      uint32_t expected_parent_ino,
                      uint32_t expected_object_ino,
                      VfsMutateResult &out) {
    return mutate_meta(VfsSrvOp::RMDIR, backend, path, 0,
                       expected_parent_ino, expected_object_ino, out);
}

int64_t vfs_srv_unlink_meta(VfsBackend backend, const char *path,
                            uint32_t expected_parent_ino,
                            uint32_t expected_object_ino,
                            VfsMutateResult &out) {
    return mutate_meta(VfsSrvOp::UNLINK, backend, path, 0,
                       expected_parent_ino, expected_object_ino, out);
}

int64_t vfs_srv_channel_bind(uint32_t slot, uint64_t phys,
                             uint64_t frame_handle, uint32_t chan_gen) {
    int64_t busy = 0;
    if (!claim_acquire(busy)) {
        return busy;
    }
    int64_t rc = -static_cast<int64_t>(kVfsErrnoENOSYS);
    do {
        vfs_srv_drain_pending_close();
        if (!vfs_route::vfs_srv_bound_or_rebind()) {
            break;
        }
        VfsRpc req{};
        req.op = static_cast<uint8_t>(VfsSrvOp::CHANNEL_BIND);
        // #476 S4: 16-channel budget (CONFIG_VFS_MAX_CHANNELS <= 16) uses
        // the full 4-bit wake-tag slot field; a 2-bit mask aliased 4..15.
        req.flags = static_cast<uint8_t>(slot & 0xFU);
        req.status_op = 0;
        req.rsvd = 0;
        req.ino = phys;
        req.offset = kVfsChanSize;
        req.size = frame_handle;
        req.rsvd2 = chan_gen;
        VfsRpc reply{};
        if (!rpc_once(req, reply)) {
            break;
        }
        rc = status_of(reply);
        if (rc == 0) {
            if (reply.flags != req.flags || reply.ino != req.ino ||
                reply.offset != req.offset || reply.size != req.size ||
                reply.rsvd != req.rsvd || reply.rsvd2 != req.rsvd2) {
                rc = -static_cast<int64_t>(kVfsErrnoEIO);
            }
        }
    } while (false);
    vfs_srv::claim_release();
    return rc;
}

bool vfs_srv_test_drop_pd_window() {
    int64_t busy = 0;
    if (!claim_acquire(busy)) {
        return false;
    }
    bool ok = false;
    do {
        vfs_srv_drain_pending_close();
        if (!vfs_route::vfs_srv_bound_or_rebind()) {
            break;
        }
        VfsRpc req{};
        req.op = static_cast<uint8_t>(VfsSrvOp::TEST_WINDOW_DROP);
        VfsRpc reply{};
        if (!rpc_once(req, reply)) {
            break;
        }
        ok = status_of(reply) == 0;
    } while (false);
    vfs_srv::claim_release();
    return ok;
}

void vfs_srv_snapshot_reset() {
    vfs_route::vfs_route_snapshot_reset();
    vfs_chan::vfs_chan_snapshot_reset();
    {
        sync::IrqSpinLockGuard guard(g_close_lock);
        g_close_head = 0;
        g_close_tail = 0;
        g_close_count = 0;
        __builtin_memset(g_close_ring, 0, sizeof(g_close_ring));
    }
    __atomic_store_n(&g_close_drops, 0ULL, __ATOMIC_RELAXED);
    __atomic_store_n(&g_close_drain_sends, 0ULL, __ATOMIC_RELAXED);
    __atomic_store_n(&g_claim_busy, 0ULL, __ATOMIC_RELAXED);
    vfs_route::vfs_srv_bound_clear();
}

VfsRouteStats vfs_srv_route_stats() {
    VfsRouteStats out = vfs_route::vfs_route_stats();
    out.claim_busy = __atomic_load_n(&g_claim_busy, __ATOMIC_RELAXED);
    out.close_drops = __atomic_load_n(&g_close_drops, __ATOMIC_RELAXED);
    out.close_drain_sends =
        __atomic_load_n(&g_close_drain_sends, __ATOMIC_RELAXED);
    return out;
}

void vfs_srv_route_stats_reset() {
    vfs_route::vfs_route_stats_reset();
    __atomic_store_n(&g_close_drops, 0ULL, __ATOMIC_RELAXED);
    __atomic_store_n(&g_close_drain_sends, 0ULL, __ATOMIC_RELAXED);
    __atomic_store_n(&g_claim_busy, 0ULL, __ATOMIC_RELAXED);
}

} // namespace kernel::vfs_srv
#endif // CONFIG_VFS_SRV

#if CONFIG_VFS_SRV
namespace kernel::vfs_route {

namespace {

uint32_t g_bound_epoch = 0;
uint8_t g_backend_mask = 0;
uint64_t g_data_phys = 0;
uint64_t g_data_pages = 0;
vfs_srv::VfsRouteStats g_stats{};

void inc(uint64_t &v) {
    __atomic_fetch_add(&v, 1ULL, __ATOMIC_RELAXED);
}

bool starts_with_component(const char *path, const char *prefix) {
    if (path == nullptr || prefix == nullptr) {
        return false;
    }
    size_t i = 0;
    while (prefix[i] != '\0' && path[i] == prefix[i]) {
        ++i;
    }
    if (prefix[i] != '\0') {
        return false;
    }
    return path[i] == '\0' || path[i] == '/';
}

bool is_dev_path(const char *canon) {
    return starts_with_component(canon, "/dev");
}

bool str_eq(const char *a, const char *b) {
    while (*a != '\0' && *a == *b) {
        ++a;
        ++b;
    }
    return *a == *b;
}

bool is_mount_root_canon(const char *canon) {
    return str_eq(canon, "/") || str_eq(canon, "/tmp") ||
           str_eq(canon, "/proc") || str_eq(canon, "/mnt") ||
           str_eq(canon, "/mnt/ramdisk") || str_eq(canon, "/dev");
}

vfs_srv::VfsBackend backend_for(const char *canon) {
    if (starts_with_component(canon, "/tmp")) {
        return vfs_srv::VfsBackend::TMPFS;
    }
    if (starts_with_component(canon, "/proc")) {
        return vfs_srv::VfsBackend::PROCFS;
    }
    if (starts_with_component(canon, "/mnt/ramdisk")) {
        return vfs_srv::VfsBackend::RAMDISK;
    }
    if (starts_with_component(canon, "/mnt")) {
        return vfs_srv::VfsBackend::FAT32;
    }
    return vfs_srv::VfsBackend::INITRD;
}

bool append_component(char *out, size_t &len, const char *comp,
                      size_t comp_len, char out_cap) {
    (void)out_cap;
    const size_t need = (len > 1 ? 1 : 0) + comp_len;
    if (len + need >= 64) {
        return false;
    }
    if (len > 1) {
        out[len++] = '/';
    }
    for (size_t i = 0; i < comp_len; ++i) {
        out[len++] = comp[i];
    }
    out[len] = '\0';
    return true;
}

/// @brief Canonicalize an absolute/relative path with cwd, collapsing
///        '.'/'..' and enforcing the 63 B wire bound.
/// @return 0 on success, -ENAMETOOLONG on overflow, -EINVAL on bad input.
int canonicalize(TaskControlBlock &task, const char *path, char *out) {
    if (path == nullptr || path[0] == '\0') {
        return -static_cast<int>(vfs_srv::kVfsErrnoEINVAL);
    }
    char raw[320];
    size_t raw_len = 0;
    if (path[0] != '/') {
        const char *cwd = task.cwd.path;
        if (cwd[0] != '/') {
            raw[raw_len++] = '/';
        }
        size_t ci = 0;
        while (cwd[ci] != '\0' && raw_len + 1 < sizeof(raw)) {
            raw[raw_len++] = cwd[ci++];
        }
        if (raw_len == 0 || raw[raw_len - 1] != '/') {
            if (raw_len + 1 < sizeof(raw)) {
                raw[raw_len++] = '/';
            }
        }
    }
    for (size_t i = 0; path[i] != '\0' && raw_len + 1 < sizeof(raw); ++i) {
        raw[raw_len++] = path[i];
    }
    raw[raw_len] = '\0';

    out[0] = '/';
    out[1] = '\0';
    size_t out_len = 1;
    size_t i = 0;
    while (i < raw_len) {
        while (i < raw_len && raw[i] == '/') {
            ++i;
        }
        if (i >= raw_len) {
            break;
        }
        const size_t start = i;
        while (i < raw_len && raw[i] != '/') {
            ++i;
        }
        const size_t comp_len = i - start;
        if (comp_len == 1 && raw[start] == '.') {
            continue;
        }
        if (comp_len == 2 && raw[start] == '.' && raw[start + 1] == '.') {
            if (out_len > 1) {
                // Pop the last component.
                size_t pop = out_len;
                while (pop > 1 && out[pop - 1] != '/') {
                    --pop;
                }
                if (pop > 1) {
                    out_len = pop - 1;
                } else {
                    out_len = 1;
                }
                out[out_len] = '\0';
            }
            continue;
        }
        if (!append_component(out, out_len, raw + start, comp_len, 64)) {
            return -static_cast<int>(vfs_srv::kVfsErrnoENAMETOOLONG);
        }
    }
    out[out_len] = '\0';
    return 0;
}

void parent_of(const char *canon, char *out) {
    size_t len = 0;
    while (canon[len] != '\0' && len < 63) {
        out[len] = canon[len];
        ++len;
    }
    out[len] = '\0';
    size_t slash = len;
    while (slash > 0 && out[slash - 1] != '/') {
        --slash;
    }
    if (slash <= 1) {
        out[0] = '/';
        out[1] = '\0';
        return;
    }
    out[slash - 1] = '\0';
    if (out[0] == '\0') {
        out[0] = '/';
        out[1] = '\0';
    }
}

int64_t authorize(uint64_t op, uint64_t pid, const char *path, uint64_t ino) {
    if (!vfs_channel_client::authorize(op, pid, path, ino)) {
        return -static_cast<int64_t>(vfs_srv::kVfsErrnoEACCES);
    }
    return 0;
}

bool copy_out(TaskControlBlock &task, uint8_t *out, const uint8_t *src,
              uint64_t len) {
    if (len == 0) {
        return true;
    }
    if (task.is_user_) {
        return safe_copy_to_user(out, src, len);
    }
    __builtin_memcpy(out, src, len);
    return true;
}

bool copy_in(TaskControlBlock &task, uint8_t *dst, const uint8_t *in,
             uint64_t len) {
    if (len == 0) {
        return true;
    }
    if (task.is_user_) {
        return safe_copy_from_user(dst, in, len);
    }
    __builtin_memcpy(dst, in, len);
    return true;
}

} // namespace

// ---------------------------------------------------------------------------
// Bound cache / staging window
// ---------------------------------------------------------------------------

bool vfs_srv_bound_or_rebind() {
    if (__atomic_load_n(&g_bound_epoch, __ATOMIC_ACQUIRE) ==
        vfs_srv::vfs_srv_epoch()) {
        return __atomic_load_n(&g_data_phys, __ATOMIC_ACQUIRE) != 0;
    }
    vfs_srv_bound_clear();
    return vfs_srv::vfs_srv_bind();
}

void vfs_srv_record_bound(uint64_t phys, uint64_t pages, uint8_t mask,
                          uint32_t epoch) {
    __atomic_store_n(&g_data_phys, phys, __ATOMIC_RELEASE);
    __atomic_store_n(&g_data_pages, pages, __ATOMIC_RELAXED);
    __atomic_store_n(&g_backend_mask, mask, __ATOMIC_RELEASE);
    __atomic_store_n(&g_bound_epoch, epoch, __ATOMIC_RELEASE);
}

uint8_t vfs_srv_bound_mask(uint32_t epoch) {
    if (__atomic_load_n(&g_bound_epoch, __ATOMIC_ACQUIRE) != epoch) {
        return 0;
    }
    return __atomic_load_n(&g_backend_mask, __ATOMIC_ACQUIRE);
}

uint64_t vfs_srv_bound_phys() {
    if (__atomic_load_n(&g_bound_epoch, __ATOMIC_ACQUIRE) !=
        vfs_srv::vfs_srv_epoch()) {
        return 0;
    }
    return __atomic_load_n(&g_data_phys, __ATOMIC_ACQUIRE);
}

uint8_t *vfs_srv_window_base() {
    const uint64_t phys = __atomic_load_n(&g_data_phys, __ATOMIC_RELAXED);
    if (phys == 0) {
        return nullptr;
    }
    return reinterpret_cast<uint8_t *>(arch::HHDM_OFFSET + phys);
}

void vfs_srv_bound_clear() {
    __atomic_store_n(&g_data_phys, 0ULL, __ATOMIC_RELAXED);
    __atomic_store_n(&g_data_pages, 0ULL, __ATOMIC_RELAXED);
    __atomic_store_n(&g_backend_mask, 0U, __ATOMIC_RELAXED);
    __atomic_store_n(&g_bound_epoch, 0U, __ATOMIC_RELEASE);
}

// Non-bound control-window cells (#476 S5-A): used only to publish the
// control header before bind/CAP_GET; bound cache stays empty until BIND
// succeeds.
uint64_t g_vfs_control_phys = 0;
uint64_t g_vfs_control_pages = 0;

void vfs_srv_control_set(uint64_t phys, uint64_t pages) {
    __atomic_store_n(&g_vfs_control_pages, pages, __ATOMIC_RELAXED);
    __atomic_store_n(&g_vfs_control_phys, phys, __ATOMIC_RELEASE);
}

void vfs_srv_control_clear() {
    __atomic_store_n(&g_vfs_control_phys, 0ULL, __ATOMIC_RELAXED);
    __atomic_store_n(&g_vfs_control_pages, 0ULL, __ATOMIC_RELAXED);
}

uint64_t vfs_srv_control_phys() {
    return __atomic_load_n(&g_vfs_control_phys, __ATOMIC_ACQUIRE);
}

bool vfs_srv_publish_header() noexcept {
    const uint64_t phys = vfs_srv_control_phys();
    if (phys == 0) {
        return false;
    }
    return vfs_srv::publish_control_header(phys);
}

// ---------------------------------------------------------------------------
// Stats / snapshot / task death
// ---------------------------------------------------------------------------

vfs_srv::VfsRouteStats vfs_route_stats() {
    vfs_srv::VfsRouteStats out{};
    __builtin_memcpy(&out, &g_stats, sizeof(out));
    return out;
}

void vfs_route_stats_reset() {
    __builtin_memset(&g_stats, 0, sizeof(g_stats));
}

void vfs_route_note_auth() {
    inc(g_stats.auth_calls);
}

void vfs_route_note_dup() {
    inc(g_stats.dup_shares);
}

void vfs_route_note_rpc() {
    inc(g_stats.vfs_rpcs);
}

void vfs_route_note_channel_wait() {
    inc(g_stats.channel_waits);
}

void vfs_route_note_notify() {
    inc(g_stats.notifies);
}

void vfs_route_note_block_call() {
    inc(g_stats.block_calls);
}

void vfs_route_note_rollback() {
    inc(g_stats.rollbacks);
}

void vfs_route_snapshot_reset() {
    vfs::open_desc_snapshot_reset();
    vfs_srv_bound_clear();
    vfs_srv_control_clear();
    __builtin_memset(&g_stats, 0, sizeof(g_stats));
}

void vfs_route_finish_close(const vfs::OpenDescRelease &rel, bool allow_ipc) {
    if (rel.chan_slot < vfs_srv::kVfsMaxChannels && rel.chan_gen != 0) {
        (void)vfs_chan::vfs_chan_release(rel.chan_slot, rel.chan_gen);
    }
    if (rel.pd_handle != 0) {
        if (allow_ipc) {
            (void)vfs_srv::vfs_srv_close_async_task(rel.pd_handle);
        } else {
            vfs_srv::vfs_srv_close_enqueue_teardown(rel.pd_handle);
        }
    }
    inc(g_stats.closes);
}

void vfs_route_task_died(TaskControlBlock &task, uint64_t task_id,
                         uint32_t generation) {
    (void)task;
    vfs::OpenDescRelease rel{};
    for (;;) {
        if (!vfs::open_desc_task_died(task_id, generation, rel)) {
            break;
        }
        if (rel.last) {
            if (rel.chan_slot < vfs_srv::kVfsMaxChannels &&
                rel.chan_gen != 0) {
                (void)vfs_chan::vfs_chan_release(rel.chan_slot,
                                                 rel.chan_gen);
            }
            if (rel.pd_handle != 0) {
                vfs_srv::vfs_srv_close_enqueue_teardown(rel.pd_handle);
            }
            inc(g_stats.closes);
        }
    }
}

// ---------------------------------------------------------------------------
// Path operations
// ---------------------------------------------------------------------------

int64_t vfs_route_open(TaskControlBlock &task, const char *path,
                       uint64_t flags) {
    kernel::test::mark_vfs_touched();
    char canon[64];
    const int cr = canonicalize(task, path, canon);
    if (cr < 0) {
        inc(g_stats.open_failures);
        return static_cast<int64_t>(cr);
    }
    if (is_dev_path(canon)) {
        return vfs_channel_client::kRouteKernelLocal;
    }
    const auto backend = backend_for(canon);
    vfs_srv::VfsResolveResult res{};
    int64_t rc = vfs_srv::vfs_srv_resolve(backend, canon, res);
    bool is_create = false;
    uint32_t expected_parent = 0;
    uint32_t expected_object = 0;
    uint16_t type_bits = vfs::S_IFREG;
    if (rc == 0) {
        expected_parent = res.parent_ino;
        expected_object = res.object_ino;
        type_bits = static_cast<uint16_t>(res.mode & 0xF000U);
        if (type_bits == 0) {
            type_bits = vfs::S_IFREG;
        }
        rc = authorize(vfsd::VFS_OPEN, task.id, canon, res.object_ino);
        if (rc < 0) {
            inc(g_stats.open_failures);
            return rc;
        }
    } else if (rc == -static_cast<int64_t>(vfs_srv::kVfsErrnoENOENT) &&
               (flags & vfs::O_CREAT) != 0) {
        if (backend != vfs_srv::VfsBackend::TMPFS) {
            inc(g_stats.open_failures);
            return -static_cast<int64_t>(vfs_srv::kVfsErrnoEROFS);
        }
        char parent[64];
        parent_of(canon, parent);
        vfs_srv::VfsResolveResult pres{};
        const int64_t prc =
            vfs_srv::vfs_srv_resolve(backend, parent, pres);
        if (prc != 0) {
            inc(g_stats.open_failures);
            return prc;
        }
        if ((pres.mode & vfs::S_IFDIR) == 0) {
            inc(g_stats.open_failures);
            return -static_cast<int64_t>(vfs_srv::kVfsErrnoENOTDIR);
        }
        rc = authorize(vfsd::VFS_OPEN_CREATE, task.id, canon,
                       pres.object_ino);
        if (rc < 0) {
            inc(g_stats.open_failures);
            return rc;
        }
        expected_parent = pres.object_ino;
        expected_object = 0;
        type_bits = vfs::S_IFREG;
        is_create = true;
    } else {
        inc(g_stats.open_failures);
        return rc;
    }

    vfs_srv::VfsOpenMeta meta{};
    rc = vfs_srv::vfs_srv_open_meta(backend, canon, flags, is_create,
                                    expected_parent, expected_object,
                                    meta);
    if (rc != 0) {
        inc(g_stats.open_failures);
        return rc;
    }
    const bool remote =
        backend == vfs_srv::VfsBackend::TMPFS &&
        type_bits != static_cast<uint16_t>(vfs::S_IFDIR);
    uint32_t slot = 0;
    uint32_t gen = 0;
    uint64_t phys = 0;
    uint8_t *stage = nullptr;
    if (remote) {
        rc = vfs_chan::vfs_chan_mint_remote(meta.handle, meta.size,
                                            meta.perms, slot, gen, phys);
        if (rc == 0) {
            rc = vfs_chan::vfs_chan_bind_remote(slot, gen);
        }
    } else {
        rc = vfs_chan::vfs_chan_open_local(
            static_cast<uint8_t>(backend), slot, gen, stage);
    }
    if (rc != 0) {
        if (meta.handle != 0) {
            vfs_route_note_rollback();
            (void)vfs_srv::vfs_srv_close_async_task(meta.handle);
        }
        inc(g_stats.open_failures);
        return rc;
    }
    const uint32_t mode =
        static_cast<uint32_t>(type_bits) | (meta.perms & 07777U) |
        (is_create ? static_cast<uint32_t>(vfs::S_IFREG) : 0U);
    const uint32_t oid = vfs::open_desc_alloc(
        remote ? static_cast<uint8_t>(vfs::OpenKind::REMOTE)
               : static_cast<uint8_t>(vfs::OpenKind::LOCAL),
        static_cast<uint8_t>(backend), meta.object_ino, meta.size, mode,
        flags, meta.handle, slot, gen, canon);
    if (oid == 0) {
        vfs_route_note_rollback();
        (void)vfs_chan::vfs_chan_release(slot, gen);
        (void)vfs_srv::vfs_srv_close_async_task(meta.handle);
        inc(g_stats.open_failures);
        return -static_cast<int64_t>(vfs_srv::kVfsErrnoENFILE);
    }
    const int fd = task.fd_table.alloc();
    if (fd < 0) {
        const vfs::OpenDescRelease rel = vfs::open_desc_fd_unref(oid);
        if (rel.last) {
            vfs_route_finish_close(rel, true);
        }
        inc(g_stats.open_failures);
        return -static_cast<int64_t>(vfs_srv::kVfsErrnoENFILE);
    }
    auto &desc = task.fd_table.fds[fd];
    desc.object_id = 0;
    desc.offset = 0;
    desc.flags = flags;
    desc.used = true;
    desc.open_id = oid;
    inc(g_stats.opens);
    if (remote) {
        inc(g_stats.opens_remote);
    } else {
        inc(g_stats.opens_local);
    }
    if (is_create) {
        inc(g_stats.opens_create);
    }
    return fd;
}

int64_t vfs_route_stat(TaskControlBlock &task, const char *path,
                       vfs::VfsStat &out) {
    kernel::test::mark_vfs_touched();
    char canon[64];
    const int cr = canonicalize(task, path, canon);
    if (cr < 0) {
        return static_cast<int64_t>(cr);
    }
    if (is_dev_path(canon)) {
        return vfs_channel_client::kRouteKernelLocal;
    }
    const auto backend = backend_for(canon);
    vfs_srv::VfsResolveResult res{};
    int64_t rc = vfs_srv::vfs_srv_resolve(backend, canon, res);
    if (rc != 0) {
        return rc;
    }
    rc = authorize(vfsd::VFS_STAT, task.id, canon, res.object_ino);
    if (rc < 0) {
        return rc;
    }
    vfs_srv::VfsStatMeta sm{};
    rc = vfs_srv::vfs_srv_stat_meta(backend, canon, res.object_ino, sm);
    if (rc != 0) {
        return rc;
    }
    uint16_t type_bits = static_cast<uint16_t>(res.mode & 0xF000U);
    if (type_bits == 0) {
        type_bits = vfs::S_IFREG;
    }
    out.st_size = sm.size;
    out.st_mode = static_cast<uint16_t>(type_bits |
                                        (sm.mode & 07777U));
    inc(g_stats.stats);
    return 0;
}

int64_t vfs_route_readdir(TaskControlBlock &task, int fd, uint64_t &pos,
                          vfs::Dirent &dent) {
    kernel::test::mark_vfs_touched();
    auto *f = task.fd_table.get(fd);
    if (!f) {
        return -static_cast<int64_t>(vfs_srv::kVfsErrnoENOENT);
    }
    if (!vfs_route_is_pd_fd(*f)) {
        return vfs_channel_client::kRouteKernelLocal;
    }
    vfs::OpenDescription *d = vfs::open_desc_get(f->open_id);
    if (!d) {
        return -static_cast<int64_t>(vfs_srv::kVfsErrnoENOENT);
    }
    const auto backend =
        static_cast<vfs_srv::VfsBackend>(d->backend);
    char name[vfs_srv::kVfsMaxName];
    __builtin_memset(name, 0, sizeof(name));
    int64_t rc = vfs_srv::vfs_srv_readdir_meta(backend, d->path, pos, name);
    if (rc == 1) {
        return 1;
    }
    if (rc != 0) {
        return rc;
    }
    size_t i = 0;
    while (i + 1 < sizeof(dent.d_name) && name[i] != '\0') {
        dent.d_name[i] = name[i];
        ++i;
    }
    dent.d_name[i] = '\0';
    dent.d_ino = pos;
    inc(g_stats.readdirs);
    return 0;
}

int64_t vfs_route_mkdir(TaskControlBlock &task, const char *path,
                        uint16_t mode) {
    kernel::test::mark_vfs_touched();
    char canon[64];
    const int cr = canonicalize(task, path, canon);
    if (cr < 0) {
        return static_cast<int64_t>(cr);
    }
    if (is_mount_root_canon(canon)) {
        return -static_cast<int64_t>(vfs_srv::kVfsErrnoEEXIST);
    }
    if (is_dev_path(canon)) {
        return vfs_channel_client::kRouteKernelLocal;
    }
    const auto backend = backend_for(canon);
    if (backend != vfs_srv::VfsBackend::TMPFS) {
        return -static_cast<int64_t>(vfs_srv::kVfsErrnoEROFS);
    }
    char parent[64];
    parent_of(canon, parent);
    vfs_srv::VfsResolveResult pres{};
    int64_t rc = vfs_srv::vfs_srv_resolve(backend, parent, pres);
    if (rc != 0) {
        return rc;
    }
    rc = authorize(vfsd::VFS_MKDIR, task.id, canon, pres.object_ino);
    if (rc < 0) {
        return rc;
    }
    vfs_srv::VfsMutateResult out{};
    rc = vfs_srv::vfs_srv_mkdir(backend, canon, mode, pres.object_ino, 0,
                                out);
    if (rc == 0) {
        inc(g_stats.mkdirs);
    }
    return rc;
}

int64_t vfs_route_unlink(TaskControlBlock &task, const char *path,
                         bool rmdir) {
    kernel::test::mark_vfs_touched();
    char canon[64];
    const int cr = canonicalize(task, path, canon);
    if (cr < 0) {
        return static_cast<int64_t>(cr);
    }
    if (is_mount_root_canon(canon)) {
        return -static_cast<int64_t>(vfs_srv::kVfsErrnoEBUSY);
    }
    if (is_dev_path(canon)) {
        return vfs_channel_client::kRouteKernelLocal;
    }
    const auto backend = backend_for(canon);
    if (backend != vfs_srv::VfsBackend::TMPFS) {
        return -static_cast<int64_t>(vfs_srv::kVfsErrnoEROFS);
    }
    vfs_srv::VfsResolveResult res{};
    int64_t rc = vfs_srv::vfs_srv_resolve(backend, canon, res);
    if (rc != 0) {
        return rc;
    }
    rc = authorize(rmdir ? vfsd::VFS_RMDIR : vfsd::VFS_UNLINK, task.id,
                   canon, res.parent_ino);
    if (rc < 0) {
        return rc;
    }
    vfs_srv::VfsMutateResult out{};
    rc = rmdir ? vfs_srv::vfs_srv_rmdir(backend, canon, res.parent_ino,
                                        res.object_ino, out)
               : vfs_srv::vfs_srv_unlink_meta(backend, canon,
                                              res.parent_ino,
                                              res.object_ino, out);
    if (rc == 0) {
        if (rmdir) {
            inc(g_stats.rmdirs);
        } else {
            inc(g_stats.unlinks);
        }
    }
    return rc;
}

// ---------------------------------------------------------------------------
// Per-fd data operations (exclusive token; LOCAL/REMOTE)
// ---------------------------------------------------------------------------

bool vfs_route_is_pd_fd(const cap::FileDescription &f) {
    return f.object_id == 0 && f.open_id != 0;
}

int64_t vfs_route_read(cap::FileDescription &f, TaskControlBlock &task,
                       uint8_t *out, uint64_t count) {
    kernel::test::mark_vfs_touched();
    if (!vfs_route_is_pd_fd(f)) {
        return vfs_channel_client::kRouteKernelLocal;
    }
    vfs::OpenDescription *d = vfs::open_desc_get(f.open_id);
    if (!d) {
        return -static_cast<int64_t>(vfs_srv::kVfsErrnoENOENT);
    }
    if (!vfs::open_desc_op_enter(f.open_id, task.id, task.generation)) {
        return -static_cast<int64_t>(vfs_srv::kVfsErrnoEAGAIN);
    }
    const uint8_t kind = d->kind;
    const uint8_t backend = d->backend;
    const uint64_t pd_handle = d->pd_handle;
    const uint32_t slot = d->chan_slot;
    const uint32_t gen = d->chan_gen;
    uint64_t offset = __atomic_load_n(&d->offset, __ATOMIC_ACQUIRE);
    uint64_t file_size = __atomic_load_n(&d->file_size, __ATOMIC_ACQUIRE);
    const uint64_t kMaxTotal = 1ULL << 20;
    const uint64_t limit = count < kMaxTotal ? count : kMaxTotal;
    int64_t result = 0;
    uint64_t done = 0;
    if (limit == 0) {
        result = 0;
        goto exit;
    }
    if (kind == static_cast<uint8_t>(vfs::OpenKind::LOCAL)) {
        uint8_t *stage = vfs_chan::vfs_chan_local_buffer(slot, gen);
        if (stage == nullptr) {
            result = -static_cast<int64_t>(vfs_srv::kVfsErrnoEIO);
            goto exit;
        }
        if (backend == static_cast<uint8_t>(vfs_srv::VfsBackend::PROCFS)) {
            uint64_t rendered = 0;
            if (!proc::procfs_render_path(d->path, stage,
                                          vfs_srv::kVfsChanDataSize,
                                          rendered)) {
                result = -static_cast<int64_t>(vfs_srv::kVfsErrnoEIO);
                goto exit;
            }
            if (offset >= rendered) {
                result = 0;
                goto exit;
            }
            const uint64_t avail = rendered - offset;
            const uint64_t want = limit < avail ? limit : avail;
            uint64_t pos = 0;
            while (pos < want) {
                uint64_t chunk = want - pos;
                if (chunk > vfs_srv::kVfsChanDataSize) {
                    chunk = vfs_srv::kVfsChanDataSize;
                }
                if (!copy_out(task, out + done,
                              stage + offset + pos, chunk)) {
                    result = done == 0
                                 ? -static_cast<int64_t>(
                                       vfs_srv::kVfsErrnoEIO)
                                 : static_cast<int64_t>(done);
                    goto exit;
                }
                pos += chunk;
                done += chunk;
            }
            offset += done;
            __atomic_store_n(&d->offset, offset, __ATOMIC_RELEASE);
            result = static_cast<int64_t>(done);
            goto exit;
        }
        while (done < limit) {
            if (offset >= file_size) {
                break; // EOF clamp
            }
            uint64_t chunk = limit - done;
            if (chunk > vfs_srv::kVfsChanDataSize) {
                chunk = vfs_srv::kVfsChanDataSize;
            }
            if (chunk > file_size - offset) {
                chunk = file_size - offset;
            }
            const int64_t sr = vfs_srv::vfs_srv_read(
                pd_handle, offset, stage, chunk);
            if (sr < 0) {
                result = done == 0 ? sr : static_cast<int64_t>(done);
                goto exit;
            }
            const uint32_t staged = static_cast<uint32_t>(sr);
            if (staged == 0) {
                break;
            }
            if (!copy_out(task, out + done, stage, staged)) {
                result = done == 0
                             ? -static_cast<int64_t>(
                                   vfs_srv::kVfsErrnoEIO)
                             : static_cast<int64_t>(done);
                goto exit;
            }
            offset += staged;
            done += staged;
            if (staged < chunk) {
                break;
            }
        }
        __atomic_store_n(&d->offset, offset, __ATOMIC_RELEASE);
        result = static_cast<int64_t>(done);
        goto exit;
    }
    // REMOTE TMPFS ring chunks: local EOF short-circuit matches LOCAL (no
    // zero-length ring op / PD wake when the offset is already at EOF).
    if (offset >= file_size) {
        result = 0;
        goto exit;
    }
    while (done < limit) {
        uint64_t want = limit - done;
        if (want > vfs_srv::kVfsChanDataSize) {
            want = vfs_srv::kVfsChanDataSize;
        }
        uint8_t *scratch = vfs_chan::vfs_chan_scratch_buffer(slot);
        if (scratch == nullptr) {
            result = done == 0
                         ? -static_cast<int64_t>(vfs_srv::kVfsErrnoEIO)
                         : static_cast<int64_t>(done);
            goto exit;
        }
        uint32_t got = 0;
        uint64_t new_size = file_size;
        const int64_t rr = vfs_chan::vfs_chan_remote_io(
            slot, gen, false, offset, scratch, static_cast<uint32_t>(want),
            got, new_size);
        if (rr < 0) {
            result = done == 0 ? rr : static_cast<int64_t>(done);
            break;
        }
        if (got == 0) {
            break;
        }
        if (!copy_out(task, out + done, scratch, got)) {
            result = done == 0
                         ? -static_cast<int64_t>(vfs_srv::kVfsErrnoEIO)
                         : static_cast<int64_t>(done);
            break;
        }
        offset += got;
        done += got;
        file_size = new_size;
        if (got < want) {
            break; // short transfer
        }
    }
    __atomic_store_n(&d->offset, offset, __ATOMIC_RELEASE);
    if (done > 0 || result > 0) {
        __atomic_store_n(&d->file_size, file_size, __ATOMIC_RELEASE);
    }
    if (result == 0) {
        result = static_cast<int64_t>(done);
    }

exit: {
    const vfs::OpenDescRelease rel =
        vfs::open_desc_op_exit(f.open_id, task.id, task.generation);
    if (rel.last) {
        vfs_route_finish_close(rel, true);
    }
}
    if (result > 0) {
        inc(g_stats.reads);
    }
    return result;
}

int64_t vfs_route_write(cap::FileDescription &f, TaskControlBlock &task,
                        const uint8_t *in, uint64_t count) {
    kernel::test::mark_vfs_touched();
    if (!vfs_route_is_pd_fd(f)) {
        return vfs_channel_client::kRouteKernelLocal;
    }
    vfs::OpenDescription *d = vfs::open_desc_get(f.open_id);
    if (!d) {
        return -static_cast<int64_t>(vfs_srv::kVfsErrnoENOENT);
    }
    if (!vfs::open_desc_op_enter(f.open_id, task.id, task.generation)) {
        return -static_cast<int64_t>(vfs_srv::kVfsErrnoEAGAIN);
    }
    const uint8_t kind = d->kind;
    const uint32_t slot = d->chan_slot;
    const uint32_t gen = d->chan_gen;
    uint64_t offset = __atomic_load_n(&d->offset, __ATOMIC_ACQUIRE);
    uint64_t file_size = __atomic_load_n(&d->file_size, __ATOMIC_ACQUIRE);
    const uint64_t kMaxTotal = 1ULL << 20;
    const uint64_t limit = count < kMaxTotal ? count : kMaxTotal;
    int64_t result = 0;
    uint64_t done = 0;
    if (kind == static_cast<uint8_t>(vfs::OpenKind::LOCAL)) {
        if (limit == 0) {
            result = 0;
            goto exit;
        }
        const uint64_t pd_handle = d->pd_handle;
        while (done < limit) {
            uint64_t want = limit - done;
            if (want > vfs_srv::kVfsChanDataSize) {
                want = vfs_srv::kVfsChanDataSize;
            }
            uint8_t *stage = vfs_chan::vfs_chan_local_buffer(slot, gen);
            if (stage == nullptr) {
                result = done == 0
                             ? -static_cast<int64_t>(
                                   vfs_srv::kVfsErrnoEIO)
                             : static_cast<int64_t>(done);
                goto exit;
            }
            if (!copy_in(task, stage, in + done, want)) {
                result = done == 0
                             ? -static_cast<int64_t>(
                                   vfs_srv::kVfsErrnoEIO)
                             : static_cast<int64_t>(done);
                goto exit;
            }
            const int64_t wr = vfs_srv::vfs_srv_write(pd_handle, offset,
                                                      stage, want);
            if (wr < 0) {
                result = done == 0 ? wr : static_cast<int64_t>(done);
                break;
            }
            if (wr == 0) {
                break;
            }
            offset += static_cast<uint64_t>(wr);
            done += static_cast<uint64_t>(wr);
            if (static_cast<uint64_t>(wr) < want) {
                break;
            }
        }
        __atomic_store_n(&d->offset, offset, __ATOMIC_RELEASE);
        if (result == 0) {
            result = static_cast<int64_t>(done);
        }
        goto exit;
    }
    if (kind != static_cast<uint8_t>(vfs::OpenKind::REMOTE)) {
        result = -static_cast<int64_t>(vfs_srv::kVfsErrnoEROFS);
        goto exit;
    }
    if (limit == 0) {
        result = 0;
        goto exit;
    }
    while (done < limit) {
        uint64_t want = limit - done;
        if (want > vfs_srv::kVfsChanDataSize) {
            want = vfs_srv::kVfsChanDataSize;
        }
        uint8_t *scratch = vfs_chan::vfs_chan_scratch_buffer(slot);
        if (scratch == nullptr) {
            result = done == 0
                         ? -static_cast<int64_t>(vfs_srv::kVfsErrnoEIO)
                         : static_cast<int64_t>(done);
            goto exit;
        }
        if (!copy_in(task, scratch, in + done, want)) {
            result = done == 0
                         ? -static_cast<int64_t>(vfs_srv::kVfsErrnoEIO)
                         : static_cast<int64_t>(done);
            goto exit;
        }
        uint32_t written = 0;
        uint64_t new_size = file_size;
        const int64_t wr = vfs_chan::vfs_chan_remote_io(
            slot, gen, true, offset, scratch, static_cast<uint32_t>(want),
            written, new_size);
        if (wr < 0) {
            result = done == 0 ? wr : static_cast<int64_t>(done);
            break;
        }
        if (written == 0) {
            break;
        }
        offset += written;
        done += written;
        file_size = new_size;
        if (written < want) {
            break;
        }
    }
    __atomic_store_n(&d->offset, offset, __ATOMIC_RELEASE);
    __atomic_store_n(&d->file_size, file_size, __ATOMIC_RELEASE);
    if (result == 0) {
        result = static_cast<int64_t>(done);
    }

exit: {
    const vfs::OpenDescRelease rel =
        vfs::open_desc_op_exit(f.open_id, task.id, task.generation);
    if (rel.last) {
        vfs_route_finish_close(rel, true);
    }
}
    if (result > 0) {
        inc(g_stats.writes);
    }
    return result;
}

int64_t vfs_route_lseek(cap::FileDescription &f, int64_t offset, int whence,
                        uint64_t &out_pos) {
    if (!vfs_route_is_pd_fd(f)) {
        return vfs_channel_client::kRouteKernelLocal;
    }
    vfs::OpenDescription *d = vfs::open_desc_get(f.open_id);
    if (!d) {
        return -static_cast<int64_t>(vfs_srv::kVfsErrnoENOENT);
    }
    const uint64_t cur = __atomic_load_n(&d->offset, __ATOMIC_ACQUIRE);
    const uint64_t size = __atomic_load_n(&d->file_size, __ATOMIC_ACQUIRE);
    int64_t base = 0;
    if (whence == vfs::SEEK_SET) {
        base = 0;
    } else if (whence == vfs::SEEK_CUR) {
        base = static_cast<int64_t>(cur);
    } else if (whence == vfs::SEEK_END) {
        base = static_cast<int64_t>(size);
    } else {
        return -static_cast<int64_t>(vfs_srv::kVfsErrnoEINVAL);
    }
    const int64_t next = base + offset;
    if (next < 0) {
        return -static_cast<int64_t>(vfs_srv::kVfsErrnoEINVAL);
    }
    __atomic_store_n(&d->offset, static_cast<uint64_t>(next),
                     __ATOMIC_RELEASE);
    out_pos = static_cast<uint64_t>(next);
    inc(g_stats.lseeks);
    return next;
}

bool vfs_route_fstat(const cap::FileDescription &f, vfs::VfsStat &out) {
    if (!vfs_route_is_pd_fd(f)) {
        return false;
    }
    vfs::OpenDescription *d = vfs::open_desc_get(f.open_id);
    if (!d) {
        return false;
    }
    out.st_size = __atomic_load_n(&d->file_size, __ATOMIC_ACQUIRE);
    out.st_mode = static_cast<uint16_t>(d->mode);
    inc(g_stats.fstats);
    return true;
}

} // namespace kernel::vfs_route
#endif // CONFIG_VFS_SRV

#if CONFIG_VFS_SRV
inline void *operator new(unsigned long, void *placement) noexcept {
    return placement;
}

namespace kernel::vfs_chan {

namespace {

enum class SlotState : uint8_t {
    FREE = 0,
    MINTING = 1,
    MINTED = 2,
    BINDING = 3,
    BINDING_RPC = 4,
    OPEN = 5,
    CLOSING = 6,
    REVOKED = 7,
    RECLAIMING = 8,
};

constexpr uint8_t kModeNone = 0;
constexpr uint8_t kModeLocal = 1;
constexpr uint8_t kModeRemote = 2;
constexpr uint8_t kBackendTmpfs = 2;

constexpr uint32_t kChanFrames = 4;
constexpr uint64_t kChanElemSize = 32;

struct Slot {
    SlotState state;
    uint8_t mode;
    uint8_t backend;
    uint8_t bind_pin;
    uint8_t fc_op_pin;
    uint8_t revoke_requested;
    uint8_t deferred;
    uint8_t cap_installed;
    uint8_t reserved0;
    uint32_t chan_gen;
    uint32_t op_refs;
    uint32_t op_owner_id;
    uint32_t op_owner_gen;
    uint32_t waiter_id;
    uint32_t waiter_gen;
    uint32_t waiter_seq;
    uint32_t cap_idx;
    uint32_t cap_gen;
    uint64_t pd_pid;
    uint32_t pd_gen;
    uint32_t pd_epoch;
    uint32_t seq_next;
    uint32_t unacked;
    uint32_t pending_wake_needed;
    uint32_t req_seq;
    uint32_t req_len;
    uint64_t req_offset;
    uint8_t req_is_write;
    uint8_t wait_pending;
    uint16_t reserved1;
    uint64_t phys;
    uint64_t shadow_req_head;
    uint64_t shadow_cpl_tail;
    cap::FrameCap *fc;
};

Slot g_slots[vfs_srv::kVfsMaxChannels];
alignas(sync::Notify) uint8_t
    g_notify_storage[vfs_srv::kVfsMaxChannels][sizeof(sync::Notify)] = {};

sync::Notify &notify_of(uint32_t slot) {
    return *reinterpret_cast<sync::Notify *>(g_notify_storage[slot]);
}

sync::SpinLock g_chan_lock{};
uint8_t g_local_stage[vfs_srv::kVfsMaxChannels][vfs_srv::kVfsChanDataSize];
uint32_t g_gen_counter = 0;
vfs_srv::VfsChanStats g_stats{};

/// @brief Issue #517 QE fault-injection seam state (reset on snapshot/init).
struct ChanTestSeam {
    uint32_t stall_service;
    uint32_t send_fail_remaining;
};
ChanTestSeam g_seam{};

struct PdIdent {
    uint64_t pid;
    uint32_t gen;
    uint32_t epoch;
};

void inc(uint64_t &counter) {
    __atomic_fetch_add(&counter, 1ULL, __ATOMIC_RELAXED);
}

uint32_t next_channel_gen() {
    uint32_t gen = ++g_gen_counter;
    if (gen == 0) {
        gen = ++g_gen_counter;
    }
    return gen;
}

bool identity_now(PdIdent &out) {
    const vfs_srv::VfsSrvIdentity id =
        vfs_srv::vfs_srv_capture_identity();
    if (id.pid == 0 || id.gen == 0 || id.epoch == 0) {
        return false;
    }
    out.pid = id.pid;
    out.gen = id.gen;
    out.epoch = id.epoch;
    return true;
}

/// @brief Pin the recorded PD's CSpace with only a short lock-free
///        IrqGuard (find_task + identity + get_cspace + acquire).
bool pin_pd_cspace(const PdIdent &id, cap::CNode *&out_cs) {
    out_cs = nullptr;
    cap::CNode *cs = nullptr;
    {
        arch::IrqGuard irq_guard{};
        TaskControlBlock *srv = Scheduler::find_task(id.pid);
        if (srv == nullptr || !TaskControlBlock::is_valid(srv)) {
            return false;
        }
        if (srv->generation != id.gen) {
            return false;
        }
        if (srv->state == TaskState::TERMINATED ||
            srv->state == TaskState::REAPED) {
            return false;
        }
        cs = srv->get_cspace();
        if (cs == nullptr) {
            return false;
        }
        if (!cs->acquire()) {
            return false;
        }
    }
    // Revalidate recorded identity/epoch after the pin: mismatch/dead/
    // epoch change releases the pin outside locks and skips CNode access.
    PdIdent now{};
    if (!identity_now(now) || now.pid != id.pid || now.gen != id.gen ||
        now.epoch != id.epoch) {
        cs->release();
        return false;
    }
    if (cs->revoked()) {
        cs->release();
        return false;
    }
    out_cs = cs;
    return true;
}

uint8_t *frame_base(uint64_t phys) {
    return reinterpret_cast<uint8_t *>(arch::HHDM_OFFSET + phys);
}

shm::SharedRingHeader *req_hdr_of(uint8_t *base) {
    return reinterpret_cast<shm::SharedRingHeader *>(
        base + vfs_srv::kVfsChanReqHdrOffset);
}

shm::SharedRingHeader *cpl_hdr_of(uint8_t *base) {
    return reinterpret_cast<shm::SharedRingHeader *>(
        base + vfs_srv::kVfsChanCplHdrOffset);
}

vfs_srv::VfsChannelHeader *chan_hdr_of(uint8_t *base) {
    return reinterpret_cast<vfs_srv::VfsChannelHeader *>(
        base + vfs_srv::kVfsChanHdrOffset);
}

bool ring_header_ok(const shm::SharedRingHeader *h, uint32_t epoch) {
    if (h == nullptr) {
        return false;
    }
    if (__atomic_load_n(&h->magic, __ATOMIC_ACQUIRE) !=
        shm::SHM_RING_MAGIC) {
        return false;
    }
    if (__atomic_load_n(&h->version, __ATOMIC_ACQUIRE) !=
        shm::SHM_RING_VERSION) {
        return false;
    }
    if (__atomic_load_n(&h->capacity, __ATOMIC_ACQUIRE) !=
        vfs_srv::kVfsChanRingCapacity) {
        return false;
    }
    if (__atomic_load_n(&h->element_size, __ATOMIC_ACQUIRE) !=
        kChanElemSize) {
        return false;
    }
    if (__atomic_load_n(&h->drain_hold, __ATOMIC_ACQUIRE) != 0) {
        return false;
    }
    return shm::shm_ring_epoch_ok(h, epoch);
}

bool chan_header_ok(const vfs_srv::VfsChannelHeader *h, uint32_t epoch,
                    uint32_t chan_gen, uint8_t want_state) {
    if (h == nullptr) {
        return false;
    }
    if (__atomic_load_n(&h->magic, __ATOMIC_ACQUIRE) !=
        vfs_srv::kVfsChannelMagic) {
        return false;
    }
    if (__atomic_load_n(&h->version, __ATOMIC_ACQUIRE) !=
        vfs_srv::kVfsChannelVersion) {
        return false;
    }
    if (__atomic_load_n(&h->epoch, __ATOMIC_ACQUIRE) != epoch) {
        return false;
    }
    if (__atomic_load_n(&h->chan_gen, __ATOMIC_ACQUIRE) != chan_gen) {
        return false;
    }
    if (__atomic_load_n(&h->backend, __ATOMIC_ACQUIRE) != kBackendTmpfs) {
        return false;
    }
    return __atomic_load_n(&h->state, __ATOMIC_ACQUIRE) == want_state;
}

bool rings_ok(uint8_t *base, uint32_t epoch) {
    return ring_header_ok(req_hdr_of(base), epoch) &&
           ring_header_ok(cpl_hdr_of(base), epoch);
}

void zero_chan_frame(uint8_t *base) {
    __builtin_memset(base, 0, vfs_srv::kVfsChanSize);
}

void init_ring_headers(uint8_t *base, uint32_t epoch) {
    shm::shm_ring_init(req_hdr_of(base), 2, kChanElemSize);
    shm::shm_ring_init(cpl_hdr_of(base), 2, kChanElemSize);
    (void)shm::shm_ring_set_epoch(req_hdr_of(base), epoch);
    (void)shm::shm_ring_set_epoch(cpl_hdr_of(base), epoch);
}

void write_chan_header(uint8_t *base, uint32_t epoch, uint64_t pd_handle,
                       uint64_t file_size, uint32_t mode, uint32_t chan_gen) {
    auto *h = chan_hdr_of(base);
    __builtin_memset(h, 0, sizeof(*h));
    __atomic_store_n(&h->magic, vfs_srv::kVfsChannelMagic, __ATOMIC_RELAXED);
    __atomic_store_n(&h->version, vfs_srv::kVfsChannelVersion,
                     __ATOMIC_RELAXED);
    __atomic_store_n(&h->epoch, epoch, __ATOMIC_RELAXED);
    __atomic_store_n(&h->pd_handle, pd_handle, __ATOMIC_RELAXED);
    __atomic_store_n(&h->file_size, file_size, __ATOMIC_RELAXED);
    __atomic_store_n(&h->mode, mode, __ATOMIC_RELAXED);
    __atomic_store_n(&h->backend, kBackendTmpfs, __ATOMIC_RELAXED);
    __atomic_store_n(&h->chan_gen, chan_gen, __ATOMIC_RELAXED);
    __atomic_store_n(&h->seq_next, 0U, __ATOMIC_RELAXED);
    __atomic_store_n(&h->pd_ack, 0U, __ATOMIC_RELAXED);
    __atomic_store_n(&h->state, vfs_srv::kVfsChanStateOpen,
                     __ATOMIC_RELEASE);
}

void slot_clear_fields(Slot &s) {
    s.state = SlotState::FREE;
    s.mode = kModeNone;
    s.backend = 0;
    s.bind_pin = 0;
    s.fc_op_pin = 0;
    s.revoke_requested = 0;
    s.deferred = 0;
    s.cap_installed = 0;
    s.chan_gen = 0;
    s.op_refs = 0;
    s.op_owner_id = 0;
    s.op_owner_gen = 0;
    s.waiter_id = 0;
    s.waiter_gen = 0;
    s.waiter_seq = 0;
    s.cap_idx = 0;
    s.cap_gen = 0;
    s.pd_pid = 0;
    s.pd_gen = 0;
    s.pd_epoch = 0;
    s.seq_next = 0;
    s.unacked = 0;
    s.pending_wake_needed = 0;
    s.req_seq = 0;
    s.req_len = 0;
    s.req_offset = 0;
    s.req_is_write = 0;
    s.wait_pending = 0;
    s.phys = 0;
    s.shadow_req_head = 0;
    s.shadow_cpl_tail = 0;
    s.fc = nullptr;
}

/// @brief Reclaim a REMOTE slot outside the channel lock: CNode remove_if
///        via a freshly pinned CSpace when the recorded PD identity is
///        still live/matched (skip on dead/mismatch), then revoke and
///        release the registry/bind FrameCap references exactly once.
void reclaim_remote_locked_capture(
    uint32_t slot, uint32_t chan_gen, cap::FrameCap *fc, bool bind_pin,
    uint8_t cap_installed, uint32_t cap_idx, uint32_t cap_gen, uint64_t pd_pid,
    uint32_t pd_gen, uint32_t pd_epoch, bool do_remove) {
    if (fc == nullptr) {
        return;
    }
    uint8_t *base = slot < vfs_srv::kVfsMaxChannels && g_slots[slot].phys != 0
                        ? frame_base(g_slots[slot].phys)
                        : nullptr;
    (void)chan_gen;
    if (base != nullptr) {
        auto *h = chan_hdr_of(base);
        __atomic_store_n(&h->state, vfs_srv::kVfsChanStateClosing,
                         __ATOMIC_RELEASE);
    }
    if (cap_installed && do_remove) {
        PdIdent id{pd_pid, pd_gen, pd_epoch};
        cap::CNode *cs = nullptr;
        if (pin_pd_cspace(id, cs)) {
            (void)cs->remove_if(cap_idx, cap_gen);
            cs->release();
        }
    }
    fc->revoke();
    if (bind_pin) {
        fc->release();
    }
    fc->release();
}

/// @brief Remove one remote slot fully (caller has already transitioned
///        state to RECLAIMING / captured fields under the lock).
void finish_reclaim(uint32_t slot_idx, cap::FrameCap *fc, bool bind_pin,
                    uint8_t cap_installed, uint32_t cap_idx,
                    uint32_t cap_gen, uint64_t pd_pid, uint32_t pd_gen,
                    uint32_t pd_epoch, uint32_t chan_gen, bool do_remove) {
    if (fc != nullptr) {
        reclaim_remote_locked_capture(slot_idx, chan_gen, fc, bind_pin,
                                      cap_installed, cap_idx, cap_gen,
                                      pd_pid, pd_gen, pd_epoch, do_remove);
    }
    // Clear the slot and re-init the Notify outside any lock.
    {
        sync::IrqSpinLockGuard guard(g_chan_lock);
        Slot &s = g_slots[slot_idx];
        const uint32_t next_gen = s.chan_gen;
        slot_clear_fields(s);
        s.chan_gen = next_gen;
        if (s.chan_gen != 0) {
            s.chan_gen = next_gen + 1;
        }
    }
    notify_of(slot_idx).init();
    inc(g_stats.reclaimed);
}

/// @brief Roll back a bind that failed/revoked: consume the bind pin and
///        registry ref uniquely, remove_if via pinned CSpace if alive.
void rollback_bind(uint32_t slot_idx, uint32_t gen) {
    cap::FrameCap *fc = nullptr;
    bool bind_pin = false;
    uint8_t cap_installed = 0;
    uint32_t cap_idx = 0;
    uint32_t cap_gen = 0;
    uint64_t pd_pid = 0;
    uint32_t pd_gen = 0;
    uint32_t pd_epoch = 0;
    uint32_t chan_gen = 0;
    {
        sync::IrqSpinLockGuard guard(g_chan_lock);
        Slot &s = g_slots[slot_idx];
        if (s.state == SlotState::FREE || s.chan_gen != gen) {
            return;
        }
        s.state = SlotState::RECLAIMING;
        fc = s.fc;
        bind_pin = s.bind_pin != 0;
        cap_installed = s.cap_installed;
        cap_idx = s.cap_idx;
        cap_gen = s.cap_gen;
        pd_pid = s.pd_pid;
        pd_gen = s.pd_gen;
        pd_epoch = s.pd_epoch;
        chan_gen = s.chan_gen;
        s.fc = nullptr;
        s.bind_pin = 0;
        s.cap_installed = 0;
    }
    finish_reclaim(slot_idx, fc, bind_pin, cap_installed, cap_idx, cap_gen,
                   pd_pid, pd_gen, pd_epoch, chan_gen, true);
}

bool publish_req_to_ring(uint32_t slot_idx, uint32_t gen, uint8_t is_write,
                         uint64_t offset, const uint8_t *data, uint32_t len,
                         uint32_t &out_seq) {
    Slot &s = g_slots[slot_idx];
    if (s.phys == 0) {
        return false;
    }
    uint8_t *base = frame_base(s.phys);
    const uint32_t epoch = vfs_srv::vfs_srv_epoch();
    if (epoch == 0 || !rings_ok(base, epoch)) {
        return false;
    }
    auto *hdr = chan_hdr_of(base);
    if (!chan_header_ok(hdr, epoch, gen, vfs_srv::kVfsChanStateOpen)) {
        return false;
    }
    auto *req_h = req_hdr_of(base);
    const uint64_t head = __atomic_load_n(&req_h->head, __ATOMIC_ACQUIRE);
    const uint64_t tail = __atomic_load_n(&req_h->tail, __ATOMIC_ACQUIRE);
    if (head != s.shadow_req_head || (tail % kChanElemSize) != 0 ||
        head < tail || (head - tail) > vfs_srv::kVfsChanRingCapacity) {
        return false;
    }
    // Data first (write), then the 32 B request element, then release-
    // store the producer head — never under a lock.
    if (is_write != 0 && len != 0) {
        __builtin_memcpy(base + vfs_srv::kVfsChanDataOffset, data, len);
    }
    uint32_t seq = 0;
    {
        sync::IrqSpinLockGuard guard(g_chan_lock);
        Slot &ls = g_slots[slot_idx];
        if (ls.state != SlotState::OPEN || ls.chan_gen != gen ||
            ls.unacked != 0) {
            return false;
        }
        seq = ls.seq_next;
        if (seq == 0) {
            seq = 1; // never use 0 (reserved for no-op)
        }
        ls.seq_next = seq + 1;
        if (ls.seq_next == 0) {
            ls.seq_next = 1;
        }
        ls.req_seq = seq;
        ls.req_len = len;
        ls.req_offset = offset;
        ls.req_is_write = is_write;
        ls.unacked = 1;
    }
    vfs_srv::VfsChanReq req{};
    req.seq = seq;
    req.op = is_write != 0 ? vfs_srv::kVfsChanOpWrite
                           : vfs_srv::kVfsChanOpRead;
    req.flags = 0;
    req.rsvd = 0;
    req.offset = offset;
    req.len = len;
    req.rsvd2 = 0;
    req.rsvd3 = 0;
    const uint64_t elem_off =
        s.shadow_req_head & (vfs_srv::kVfsChanRingCapacity - 1);
    __builtin_memcpy(base + vfs_srv::kVfsChanReqDataOffset + elem_off, &req,
                     sizeof(req));
    __atomic_thread_fence(__ATOMIC_RELEASE);
    const uint64_t new_head = s.shadow_req_head + kChanElemSize;
    __atomic_store_n(&req_h->head, new_head, __ATOMIC_RELEASE);
    {
        sync::IrqSpinLockGuard guard(g_chan_lock);
        Slot &ls = g_slots[slot_idx];
        if (ls.state == SlotState::OPEN && ls.chan_gen == gen) {
            ls.shadow_req_head = new_head;
            __atomic_store_n(&hdr->seq_next, ls.seq_next, __ATOMIC_RELEASE);
        }
    }
    out_seq = seq;
    return true;
}

/// @brief Consume one completion under the channel lock if present.
/// @return 0 when consumed (out_ready true), 1 when none pending, or a
///         negative errno on malformed/future/mismatch (sets revoke).
int64_t try_consume_cpl_locked(uint32_t slot_idx, uint32_t gen,
                               vfs_srv::VfsChanCpl &out_cpl, bool &got) {
    got = false;
    Slot &s = g_slots[slot_idx];
    if (s.state != SlotState::OPEN || s.chan_gen != gen || s.phys == 0) {
        return 0;
    }
    uint8_t *base = frame_base(s.phys);
    const uint32_t epoch = s.pd_epoch != 0 ? s.pd_epoch
                                           : vfs_srv::vfs_srv_epoch();
    if (!rings_ok(base, epoch)) {
        inc(g_stats.malformed_cpl);
        s.revoke_requested = 1;
        return -vfs_srv::kVfsErrnoEIO;
    }
    auto *cpl_h = cpl_hdr_of(base);
    const uint64_t tail = __atomic_load_n(&cpl_h->tail, __ATOMIC_ACQUIRE);
    const uint64_t head = __atomic_load_n(&cpl_h->head, __ATOMIC_ACQUIRE);
    if (tail != s.shadow_cpl_tail) {
        inc(g_stats.malformed_cpl);
        s.revoke_requested = 1;
        return -vfs_srv::kVfsErrnoEIO;
    }
    if ((head % kChanElemSize) != 0 || head < tail ||
        (head - tail) > vfs_srv::kVfsChanRingCapacity) {
        inc(g_stats.malformed_cpl);
        s.revoke_requested = 1;
        return -vfs_srv::kVfsErrnoEIO;
    }
    if (head == tail) {
        return 0; // nothing posted
    }
    const uint64_t elem_off = tail & (vfs_srv::kVfsChanRingCapacity - 1);
    vfs_srv::VfsChanCpl cpl{};
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    __builtin_memcpy(&cpl, base + vfs_srv::kVfsChanCplDataOffset + elem_off,
                     sizeof(cpl));
    // Always consume the element (tail advance) once inspected.
    const uint64_t new_tail = tail + kChanElemSize;
    __atomic_store_n(&cpl_h->tail, new_tail, __ATOMIC_RELEASE);
    s.shadow_cpl_tail = new_tail;

    const uint32_t cur_seq = s.req_seq;
    if (cpl.seq != cur_seq) {
        const uint32_t diff = cur_seq - cpl.seq;
        if (diff != 0 && diff < 0x80000000U) {
            // Stale older completion: consume/discard, never apply its
            // payload to the current request.
            inc(g_stats.stale_cpl_discards);
            if (s.unacked != 0) {
                s.unacked--;
            }
            return 0;
        }
        inc(g_stats.future_cpl);
        s.revoke_requested = 1;
        return -vfs_srv::kVfsErrnoEIO;
    }
    if (cpl.flags != 0 || cpl.status > 0 ||
        (cpl.status < 0 &&
         (cpl.status < -static_cast<int16_t>(vfs_srv::kVfsErrnoENOTEMPTY))) ||
        cpl.len > s.req_len || cpl.len > vfs_srv::kVfsChanDataSize) {
        inc(g_stats.malformed_cpl);
        s.revoke_requested = 1;
        return -vfs_srv::kVfsErrnoEIO;
    }
    s.unacked = 0;
    out_cpl = cpl;
    got = true;
    return 0;
}

/// @brief Send a CHANNEL_SERVICE NONBLOCK wake to the recorded PD (never
///        under any lock). Returns true when IPC accepted the message.
bool send_service_wake(uint32_t slot_idx, uint32_t chan_gen, uint32_t seq,
                       uint32_t epoch, uint32_t req_op) {
    // (called outside locks)
    const uint64_t pd_pid = vfs_srv::get_vfs_srv_pid();
    if (pd_pid == 0 || !vfs_srv::vfs_srv_alive()) {
        return false;
    }
    auto *cur = Scheduler::current_task();
    if (cur == nullptr) {
        return false;
    }
    Slot &s = g_slots[slot_idx];
    // Issue #517 QE seam: IPC send-failure injection (NEXT count wakes).
    uint32_t fail_left = __atomic_load_n(&g_seam.send_fail_remaining,
                                         __ATOMIC_ACQUIRE);
    while (fail_left != 0) {
        if (__atomic_compare_exchange_n(&g_seam.send_fail_remaining,
                                        &fail_left, fail_left - 1, false,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            inc(g_stats.wake_send_failures);
            inc(g_stats.pending_wakes);
            __atomic_store_n(&s.pending_wake_needed, 1, __ATOMIC_RELAXED);
            return false;
        }
    }
    // Issue #517 QE seam: stall PD service (no IPC delivered; caller waits
    // until timeout; pending_wake_needed forces flush on the next op).
    if (__atomic_load_n(&g_seam.stall_service, __ATOMIC_ACQUIRE) != 0) {
        inc(g_stats.wake_sends);
        inc(g_stats.service_calls);
        inc(g_stats.pending_wakes);
        __atomic_store_n(&s.pending_wake_needed, 1, __ATOMIC_RELAXED);
        return true;
    }
    vfs_srv::VfsRpc rpc{};
    rpc.op = static_cast<uint8_t>(vfs_srv::VfsSrvOp::CHANNEL_SERVICE);
    rpc.flags = vfs_srv::kVfsFlagNoReply;
    rpc.epoch = epoch;
    rpc.owner_id = static_cast<uint32_t>(cur->id);
    rpc.owner_gen = cur->generation;
    rpc.ino = slot_idx;
    rpc.offset = chan_gen;
    rpc.size = seq;
    rpc.status_op = 0;
    rpc.status = 0;
    rpc.rsvd2 = 0; // pinned CHANNEL_SERVICE ABI: rsvd2 is reserved (0)
    (void)req_op;
    Message msg{};
    msg.type = static_cast<uint64_t>(vfs_srv::VfsSrvOp::CHANNEL_SERVICE);
    msg.priority = cur->priority;
    msg.sender_id = cur->id;
    msg.data_size = sizeof(rpc);
    __builtin_memcpy(msg.data, &rpc, sizeof(rpc));
    // Plan-r5 F-2: serialize the 64 B control-header publication with all
    // other VFS direct sends under the VFS claim (bounded fail on busy).
    int64_t claim_busy = 0;
    if (!vfs_srv::claim_acquire(claim_busy)) {
        inc(g_stats.wake_send_failures);
        inc(g_stats.pending_wakes);
        __atomic_store_n(&s.pending_wake_needed, 1, __ATOMIC_RELAXED);
        return false;
    }
    if (!vfs_route::vfs_srv_publish_header()) {
        vfs_srv::claim_release();
        inc(g_stats.wake_send_failures);
        inc(g_stats.pending_wakes);
        __atomic_store_n(&s.pending_wake_needed, 1, __ATOMIC_RELAXED);
        return false;
    }
    const bool ok = IPC::send(pd_pid, msg, IpcFlags::NONBLOCK);
    vfs_srv::claim_release();
    if (ok) {
        inc(g_stats.wake_sends);
        inc(g_stats.service_calls);
        __atomic_store_n(&s.pending_wake_needed, 0, __ATOMIC_RELAXED);
    } else {
        inc(g_stats.wake_send_failures);
        inc(g_stats.pending_wakes);
        __atomic_store_n(&s.pending_wake_needed, 1, __ATOMIC_RELAXED);
    }
    return ok;
}

/// @brief Wait for the current published request's completion with a
///        bounded timeout (kVfsChanWaitTicks), strict waiter tuple and
///        cleanup on every exit.
/// @return 0 on completion (out_cpl filled), negative errno otherwise.
int64_t wait_for_cpl(uint32_t slot_idx, uint32_t gen, uint32_t expect_seq,
                     vfs_srv::VfsChanCpl &out_cpl) {
    auto *cur = Scheduler::current_task();
    if (cur == nullptr) {
        return -static_cast<int64_t>(vfs_srv::kVfsErrnoEIO);
    }
    vfs_route::vfs_route_note_channel_wait();
    const bool irq_on_entry = arch::interrupts_enabled();
    if (!IPC::recv_wait_arm(*cur, vfs_srv::kVfsChanWaitTicks)) {
        inc(g_stats.wait_errors);
        return -static_cast<int64_t>(vfs_srv::kVfsErrnoEIO);
    }
    bool early_bad = false;
    {
        sync::IrqSpinLockGuard guard(g_chan_lock);
        Slot &s = g_slots[slot_idx];
        if (s.state != SlotState::OPEN || s.chan_gen != gen ||
            s.unacked == 0 || s.req_seq != expect_seq) {
            early_bad = true;
        } else {
            s.waiter_id = static_cast<uint32_t>(cur->id);
            s.waiter_gen = cur->generation;
            s.waiter_seq = expect_seq;
        }
    }
    if (early_bad) {
        IPC::recv_wait_cancel(*cur);
        if (cur->in_ready_queue_) {
            Scheduler::dequeue_ready(*cur);
        }
        cur->state = TaskState::RUNNING;
        cur->remaining_ticks = cur->period_ticks;
        if (irq_on_entry && !arch::interrupts_enabled()) {
            arch::sti();
        }
        return -static_cast<int64_t>(vfs_srv::kVfsErrnoEIO);
    }
    bool got = false;
    int64_t rc = 0;
    for (;;) {
        {
            sync::IrqSpinLockGuard guard(g_chan_lock);
            got = false;
            rc = try_consume_cpl_locked(slot_idx, gen, out_cpl, got);
            if (rc < 0) {
                Slot &s = g_slots[slot_idx];
                s.revoke_requested = 1;
                break;
            }
            if (got) {
                break;
            }
            Slot &s = g_slots[slot_idx];
            if (s.state != SlotState::OPEN || s.chan_gen != gen ||
                s.revoke_requested != 0) {
                rc = -static_cast<int64_t>(vfs_srv::kVfsErrnoEIO);
                break;
            }
        }
        if (__atomic_load_n(&cur->recv_timed_out, __ATOMIC_ACQUIRE)) {
            inc(g_stats.wait_timeouts);
            rc = -static_cast<int64_t>(vfs_srv::kVfsErrnoEIO);
            break;
        }
        PdIdent now{};
        if (!identity_now(now)) {
            rc = -static_cast<int64_t>(vfs_srv::kVfsErrnoEIO);
            break;
        }
        if (!arch::interrupts_enabled()) {
            // #776: under an active IrqGuard the PD wait must still yield
            // a tick so VFSD can publish the completion; Notify::wait's
            // IF=0 rollback would busy-spin without letting the tick in.
            // Widening is bounded to this yield (cli immediately after).
            arch::sti();
            arch::hlt();
            arch::cli();
            continue;
        }
        uint64_t value = notify_of(slot_idx).wait();
        (void)notify_of(slot_idx).remove_waiter(*cur);
        (void)value;
    }
    // All exits: cancel timeout outside locks, clear waiter tuple,
    // dequeue-if-queued, RUNNING + remaining_ticks restore.
    IPC::recv_wait_cancel(*cur);
    {
        sync::IrqSpinLockGuard guard(g_chan_lock);
        Slot &s = g_slots[slot_idx];
        if (s.waiter_id == static_cast<uint32_t>(cur->id) &&
            s.waiter_gen == cur->generation &&
            s.waiter_seq == expect_seq) {
            s.waiter_id = 0;
            s.waiter_gen = 0;
            s.waiter_seq = 0;
        }
    }
    (void)notify_of(slot_idx).remove_waiter(*cur);
    if (cur->in_ready_queue_) {
        Scheduler::dequeue_ready(*cur);
    }
    cur->state = TaskState::RUNNING;
    cur->remaining_ticks = cur->period_ticks;
    if (irq_on_entry && !arch::interrupts_enabled()) {
        arch::sti();
    }
    if (!got) {
        return rc < 0 ? rc : -static_cast<int64_t>(vfs_srv::kVfsErrnoEIO);
    }
    return 0;
}

} // namespace

void vfs_chan_init() {
    g_chan_lock.reset();
    for (uint32_t i = 0; i < vfs_srv::kVfsMaxChannels; ++i) {
        new (g_notify_storage[i]) sync::Notify();
        slot_clear_fields(g_slots[i]);
        notify_of(i).init();
    }
    g_gen_counter = 0;
    __builtin_memset(&g_stats, 0, sizeof(g_stats));
    __builtin_memset(&g_seam, 0, sizeof(g_seam));
}

vfs_srv::VfsChanStats vfs_chan_stats() {
    vfs_srv::VfsChanStats out{};
    __builtin_memcpy(&out, &g_stats, sizeof(out));
    return out;
}

void vfs_chan_stats_reset() {
    __builtin_memset(&g_stats, 0, sizeof(g_stats));
}

size_t vfs_chan_live_count() {
    size_t count = 0;
    sync::IrqSpinLockGuard guard(g_chan_lock);
    for (uint32_t i = 0; i < vfs_srv::kVfsMaxChannels; ++i) {
        if (g_slots[i].state != SlotState::FREE) {
            ++count;
        }
    }
    return count;
}

int64_t vfs_chan_open_local(uint8_t backend, uint32_t &out_slot,
                            uint32_t &out_gen, uint8_t *&out_stage) {
    out_slot = 0;
    out_gen = 0;
    out_stage = nullptr;
    int32_t chosen = -1;
    uint32_t gen = 0;
    {
        sync::IrqSpinLockGuard guard(g_chan_lock);
        for (uint32_t i = 0; i < vfs_srv::kVfsMaxChannels; ++i) {
            if (g_slots[i].state == SlotState::FREE) {
                chosen = static_cast<int32_t>(i);
                gen = next_channel_gen();
                g_slots[i].state = SlotState::MINTING;
                g_slots[i].mode = kModeLocal;
                g_slots[i].backend = backend;
                g_slots[i].chan_gen = gen;
                g_slots[i].op_refs = 0;
                g_slots[i].unacked = 0;
                g_slots[i].revoke_requested = 0;
                g_slots[i].deferred = 0;
                break;
            }
        }
    }
    if (chosen < 0) {
        inc(g_stats.mint_failures);
        return -static_cast<int64_t>(vfs_srv::kVfsErrnoENFILE);
    }
    auto idx = static_cast<uint32_t>(chosen);
    // notify.init() outside the lock (new local slot, no waiter).
    notify_of(idx).init();
    __builtin_memset(g_local_stage[idx], 0, vfs_srv::kVfsChanDataSize);
    {
        sync::IrqSpinLockGuard guard(g_chan_lock);
        Slot &s = g_slots[idx];
        if (s.state == SlotState::MINTING && s.chan_gen == gen) {
            s.state = SlotState::OPEN;
        }
    }
    inc(g_stats.opens);
    out_slot = idx;
    out_gen = gen;
    out_stage = g_local_stage[idx];
    return 0;
}

int64_t vfs_chan_mint_remote(uint64_t pd_handle, uint64_t file_size,
                             uint32_t mode, uint32_t &out_slot,
                             uint32_t &out_gen, uint64_t &out_phys) {
    out_slot = 0;
    out_gen = 0;
    out_phys = 0;
    PdIdent id{};
    if (!identity_now(id)) {
        inc(g_stats.mint_failures);
        return -static_cast<int64_t>(vfs_srv::kVfsErrnoEIO);
    }
    int32_t chosen = -1;
    uint32_t gen = 0;
    {
        sync::IrqSpinLockGuard guard(g_chan_lock);
        for (uint32_t i = 0; i < vfs_srv::kVfsMaxChannels; ++i) {
            if (g_slots[i].state == SlotState::FREE) {
                chosen = static_cast<int32_t>(i);
                gen = next_channel_gen();
                g_slots[i].state = SlotState::MINTING;
                g_slots[i].mode = kModeRemote;
                g_slots[i].backend = kBackendTmpfs;
                g_slots[i].chan_gen = gen;
                g_slots[i].op_refs = 0;
                g_slots[i].unacked = 0;
                g_slots[i].seq_next = 0;
                g_slots[i].shadow_req_head = 0;
                g_slots[i].shadow_cpl_tail = 0;
                g_slots[i].revoke_requested = 0;
                g_slots[i].deferred = 0;
                g_slots[i].bind_pin = 0;
                g_slots[i].cap_installed = 0;
                g_slots[i].pd_pid = id.pid;
                g_slots[i].pd_gen = id.gen;
                g_slots[i].pd_epoch = id.epoch;
                break;
            }
        }
    }
    if (chosen < 0) {
        inc(g_stats.mint_failures);
        return -static_cast<int64_t>(vfs_srv::kVfsErrnoENFILE);
    }
    auto idx = static_cast<uint32_t>(chosen);
    notify_of(idx).init();
    const uint64_t phys = PMM::alloc_user_contiguous(kChanFrames);
    if (phys == 0) {
        inc(g_stats.mint_failures);
        finish_reclaim(idx, nullptr, false, 0, 0, 0, 0, 0, 0, gen, false);
        return -static_cast<int64_t>(vfs_srv::kVfsErrnoENOSPC);
    }
    // All four frames must be user-owned; otherwise free all four.
    for (uint32_t i = 0; i < kChanFrames; ++i) {
        if (!PMM::is_user_page(phys + static_cast<uint64_t>(i) *
                                         arch::PAGE_SIZE)) {
            for (uint32_t j = 0; j < kChanFrames; ++j) {
                PMM::free_page(phys + static_cast<uint64_t>(j) *
                                         arch::PAGE_SIZE);
            }
            inc(g_stats.mint_failures);
            finish_reclaim(idx, nullptr, false, 0, 0, 0, 0, 0, 0, gen, false);
            return -static_cast<int64_t>(vfs_srv::kVfsErrnoEIO);
        }
    }
    uint8_t *base = frame_base(phys);
    zero_chan_frame(base);
    init_ring_headers(base, id.epoch);
    write_chan_header(base, id.epoch, pd_handle, file_size, mode, gen);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    cap::FrameCap *fc = cap::FrameCap::create(phys, kChanFrames, true);
    if (fc == nullptr) {
        for (uint32_t i = 0; i < kChanFrames; ++i) {
            PMM::free_page(phys + static_cast<uint64_t>(i) *
                                     arch::PAGE_SIZE);
        }
        inc(g_stats.mint_failures);
        finish_reclaim(idx, nullptr, false, 0, 0, 0, 0, 0, 0, gen, false);
        return -static_cast<int64_t>(vfs_srv::kVfsErrnoENOSPC);
    }
    inc(g_stats.minted);
    {
        sync::IrqSpinLockGuard guard(g_chan_lock);
        Slot &s = g_slots[idx];
        if (s.state != SlotState::MINTING || s.chan_gen != gen) {
            // Slot invalidated concurrently: unwind outside the lock.
            s.state = SlotState::RECLAIMING;
        } else {
            s.phys = phys;
            s.fc = fc;
            s.state = SlotState::MINTED;
        }
    }
    if (g_slots[idx].state == SlotState::RECLAIMING) {
        finish_reclaim(idx, fc, false, 0, 0, 0, 0, 0, 0, gen, false);
        return -static_cast<int64_t>(vfs_srv::kVfsErrnoEIO);
    }
    out_slot = idx;
    out_gen = gen;
    out_phys = phys;
    return 0;
}

int64_t vfs_chan_bind_remote(uint32_t slot, uint32_t gen) {
    if (slot >= vfs_srv::kVfsMaxChannels) {
        return -static_cast<int64_t>(vfs_srv::kVfsErrnoEINVAL);
    }
    cap::FrameCap *fc = nullptr;
    uint64_t phys = 0;
    PdIdent id{};
    uint32_t chan_gen = 0;
    {
        sync::IrqSpinLockGuard guard(g_chan_lock);
        Slot &s = g_slots[slot];
        if (s.state != SlotState::MINTED || s.chan_gen != gen ||
            s.mode != kModeRemote || s.fc == nullptr) {
            return -static_cast<int64_t>(vfs_srv::kVfsErrnoEINVAL);
        }
        if (!identity_now(id) || s.pd_pid != id.pid || s.pd_gen != id.gen ||
            s.pd_epoch != id.epoch) {
            s.revoke_requested = 1;
        } else if (!s.fc->acquire()) {
            s.revoke_requested = 1;
        } else {
            s.bind_pin = 1;
            s.state = SlotState::BINDING;
            fc = s.fc;
            phys = s.phys;
            chan_gen = s.chan_gen;
        }
    }
    if (fc == nullptr) {
        rollback_bind(slot, gen);
        inc(g_stats.bind_failures);
        return -static_cast<int64_t>(vfs_srv::kVfsErrnoEIO);
    }
    cap::CNode *cs = nullptr;
    if (!pin_pd_cspace(id, cs)) {
        inc(g_stats.bind_failures);
        rollback_bind(slot, gen);
        return -static_cast<int64_t>(vfs_srv::kVfsErrnoEIO);
    }
    uint32_t cap_gen = 0;
    const int cap_idx =
        cs->install(fc, cap::CapType::Frame,
                    cap::CapRights::READ | cap::CapRights::WRITE, &cap_gen);
    if (cap_idx < 0) {
        cs->release();
        inc(g_stats.bind_failures);
        rollback_bind(slot, gen);
        return -static_cast<int64_t>(vfs_srv::kVfsErrnoENOSPC);
    }
    const uint64_t frame_handle =
        cap::encode_user_handle(cs->cspace_id, cap_idx, cap_gen);
    cs->release();
    if (frame_handle == static_cast<uint64_t>(-1)) {
        inc(g_stats.bind_failures);
        // Remove the slot we just installed via rollback's pinned reclaim.
        {
            sync::IrqSpinLockGuard guard(g_chan_lock);
            Slot &s = g_slots[slot];
            if (s.state == SlotState::BINDING && s.chan_gen == gen) {
                s.cap_installed = 1;
                s.cap_idx = static_cast<uint32_t>(cap_idx);
                s.cap_gen = cap_gen;
                s.revoke_requested = 1;
            }
        }
        rollback_bind(slot, gen);
        return -static_cast<int64_t>(vfs_srv::kVfsErrnoEIO);
    }
    {
        sync::IrqSpinLockGuard guard(g_chan_lock);
        Slot &s = g_slots[slot];
        if (s.state != SlotState::BINDING || s.chan_gen != gen ||
            s.revoke_requested != 0) {
            // Still record the installed cap so rollback removes it.
            if (s.state == SlotState::BINDING && s.chan_gen == gen) {
                s.cap_installed = 1;
                s.cap_idx = static_cast<uint32_t>(cap_idx);
                s.cap_gen = cap_gen;
            }
        } else {
            s.cap_installed = 1;
            s.cap_idx = static_cast<uint32_t>(cap_idx);
            s.cap_gen = cap_gen;
            s.state = SlotState::BINDING_RPC;
        }
    }
    if (g_slots[slot].state != SlotState::BINDING_RPC ||
        g_slots[slot].chan_gen != gen) {
        inc(g_stats.bind_failures);
        rollback_bind(slot, gen);
        return -static_cast<int64_t>(vfs_srv::kVfsErrnoEIO);
    }
    const int64_t rpc_rc =
        vfs_srv::vfs_srv_channel_bind(slot, phys, frame_handle, chan_gen);
    bool ok = false;
    bool drop_bind = false;
    if (rpc_rc == 0) {
        sync::IrqSpinLockGuard guard(g_chan_lock);
        Slot &s = g_slots[slot];
        PdIdent now{};
        if (s.state == SlotState::BINDING_RPC && s.chan_gen == gen &&
            s.revoke_requested == 0 && identity_now(now) &&
            now.pid == s.pd_pid && now.gen == s.pd_gen &&
            now.epoch == s.pd_epoch && vfs_srv::vfs_srv_alive()) {
            s.state = SlotState::OPEN;
            s.bind_pin = 0;
            drop_bind = true;
            ok = true;
        }
    }
    if (ok) {
        inc(g_stats.binds);
        if (drop_bind) {
            fc->release(); // drop the bind pin (CNode + registry remain)
        }
        return 0;
    }
    inc(g_stats.bind_failures);
    rollback_bind(slot, gen);
    return rpc_rc < 0 ? rpc_rc
                      : -static_cast<int64_t>(vfs_srv::kVfsErrnoEIO);
}

uint8_t *vfs_chan_local_buffer(uint32_t slot, uint32_t gen) {
    if (slot >= vfs_srv::kVfsMaxChannels) {
        return nullptr;
    }
    sync::IrqSpinLockGuard guard(g_chan_lock);
    Slot &s = g_slots[slot];
    if (s.state != SlotState::OPEN || s.mode != kModeLocal ||
        s.chan_gen != gen) {
        return nullptr;
    }
    return g_local_stage[slot];
}

uint8_t *vfs_chan_scratch_buffer(uint32_t slot) {
    if (slot >= vfs_srv::kVfsMaxChannels) {
        return nullptr;
    }
    return g_local_stage[slot];
}

int64_t vfs_chan_remote_io(uint32_t slot, uint32_t gen, bool is_write,
                           uint64_t offset, uint8_t *buf, uint32_t len,
                           uint32_t &out_len, uint64_t &out_file_size) {
    out_len = 0;
    out_file_size = 0;
    if (slot >= vfs_srv::kVfsMaxChannels || len > vfs_srv::kVfsChanDataSize ||
        (len != 0 && buf == nullptr)) {
        return -static_cast<int64_t>(vfs_srv::kVfsErrnoEINVAL);
    }
    auto *cur = Scheduler::current_task();
    if (cur == nullptr) {
        return -static_cast<int64_t>(vfs_srv::kVfsErrnoEIO);
    }
    cap::FrameCap *fc = nullptr;
    uint64_t phys = 0;
    PdIdent id{};
    uint32_t chan_gen = 0;
    {
        sync::IrqSpinLockGuard guard(g_chan_lock);
        Slot &s = g_slots[slot];
        if (s.state != SlotState::OPEN || s.mode != kModeRemote ||
            s.chan_gen != gen || s.fc == nullptr) {
            return -static_cast<int64_t>(vfs_srv::kVfsErrnoEIO);
        }
        if (s.op_refs != 0) {
            return -static_cast<int64_t>(vfs_srv::kVfsErrnoEAGAIN);
        }
        if (!identity_now(id) || s.pd_pid != id.pid || s.pd_gen != id.gen ||
            s.pd_epoch != id.epoch || s.pd_epoch != vfs_srv::vfs_srv_epoch() ||
            !s.fc->acquire()) {
            s.revoke_requested = 1;
            return -static_cast<int64_t>(vfs_srv::kVfsErrnoEIO);
        }
        s.op_refs = 1;
        s.op_owner_id = static_cast<uint32_t>(cur->id);
        s.op_owner_gen = cur->generation;
        s.fc_op_pin = 1;
        fc = s.fc;
        phys = s.phys;
        chan_gen = s.chan_gen;
    }
    int64_t rc = 0;
    bool revoke_now = false;
    if (phys == 0) {
        rc = -static_cast<int64_t>(vfs_srv::kVfsErrnoEIO);
    } else {
        uint8_t *base = frame_base(phys);
        // Flush phase: a previously published request must complete
        // before a new REMOTE op can be issued (unacked gate).
        bool need_flush = false;
        uint32_t pending_seq = 0;
        uint32_t pending_epoch = 0;
        {
            sync::IrqSpinLockGuard guard(g_chan_lock);
            Slot &s = g_slots[slot];
            need_flush = s.unacked != 0;
            pending_seq = s.req_seq;
            pending_epoch = s.pd_epoch;
        }
        if (need_flush) {
            if (g_slots[slot].pending_wake_needed != 0) {
                (void)send_service_wake(slot, chan_gen, pending_seq,
                                        pending_epoch, 0);
            }
            vfs_srv::VfsChanCpl cpl{};
            const int64_t wrc =
                wait_for_cpl(slot, gen, pending_seq, cpl);
            if (wrc < 0) {
                rc = wrc;
                if (g_slots[slot].revoke_requested != 0) {
                    revoke_now = true;
                }
            }
        }
        if (rc == 0 && g_slots[slot].revoke_requested == 0) {
            const uint32_t epoch = vfs_srv::vfs_srv_epoch();
            if (epoch == 0 || !rings_ok(base, epoch) ||
                !chan_header_ok(chan_hdr_of(base), epoch, gen,
                                vfs_srv::kVfsChanStateOpen)) {
                rc = -static_cast<int64_t>(vfs_srv::kVfsErrnoEIO);
                revoke_now = true;
            } else if (!is_write && len != 0) {
                // For READ the payload arrives in the shared data region.
            } else if (is_write && len != 0) {
                __builtin_memcpy(base + vfs_srv::kVfsChanDataOffset, buf,
                                 len);
            }
            if (rc == 0) {
                uint32_t seq = 0;
                if (!publish_req_to_ring(slot, gen, is_write ? 1 : 0,
                                         offset, buf, len, seq)) {
                    rc = -static_cast<int64_t>(vfs_srv::kVfsErrnoEIO);
                } else {
                    const bool sent = send_service_wake(
                        slot, chan_gen, seq, epoch,
                        is_write ? vfs_srv::kVfsChanOpWrite
                                 : vfs_srv::kVfsChanOpRead);
                    vfs_srv::VfsChanCpl cpl{};
                    if (!sent) {
                        // Nonblocking check: the PD may have already
                        // posted the completion despite wake failure.
                        bool got = false;
                        {
                            sync::IrqSpinLockGuard guard(g_chan_lock);
                            got = false;
                            const int64_t crc = try_consume_cpl_locked(
                                slot, gen, cpl, got);
                            if (crc < 0) {
                                rc = crc;
                                revoke_now = true;
                            }
                        }
                        if (rc == 0 && !got) {
                            rc = -static_cast<int64_t>(
                                vfs_srv::kVfsErrnoEAGAIN);
                        }
                    } else {
                        const int64_t wrc =
                            wait_for_cpl(slot, gen, seq, cpl);
                        if (wrc < 0) {
                            rc = wrc;
                        } else if (cpl.status < 0) {
                            rc = static_cast<int64_t>(cpl.status);
                        } else {
                            uint32_t got_len = cpl.len;
                            if (got_len > len) {
                                rc = -static_cast<int64_t>(
                                    vfs_srv::kVfsErrnoEIO);
                                revoke_now = true;
                            } else if (!is_write) {
                                if (got_len != 0) {
                                    __atomic_thread_fence(
                                        __ATOMIC_ACQUIRE);
                                    __builtin_memcpy(
                                        buf,
                                        base + vfs_srv::kVfsChanDataOffset,
                                        got_len);
                                }
                                out_len = got_len;
                                out_file_size = cpl.file_size;
                                inc(g_stats.ops_read);
                                rc = static_cast<int64_t>(got_len);
                            } else {
                                out_len = got_len;
                                out_file_size = cpl.file_size;
                                inc(g_stats.ops_write);
                                rc = static_cast<int64_t>(got_len);
                            }
                        }
                    }
                }
            }
        }
        if (revoke_now || (rc < 0 && g_slots[slot].revoke_requested != 0)) {
            // Malformed/future/revoked channel: revoke the FrameCap
            // outside locks (mapping invalidation) and mark slot state.
            {
                sync::IrqSpinLockGuard guard(g_chan_lock);
                Slot &s = g_slots[slot];
                if (s.chan_gen == gen) {
                    s.revoke_requested = 1;
                    if (s.state == SlotState::OPEN) {
                        s.state = SlotState::REVOKED;
                        inc(g_stats.revoked);
                    }
                }
            }
        }
    }
    // Release the op pin / refcount outside locks; deferred reclaim if
    // the slot is now REVOKED/CLOSING with no active op.
    bool reclaim_deferred = false;
    {
        sync::IrqSpinLockGuard guard(g_chan_lock);
        Slot &s = g_slots[slot];
        if (s.chan_gen == gen) {
            s.op_refs = 0;
            s.op_owner_id = 0;
            s.op_owner_gen = 0;
            s.fc_op_pin = 0;
            if ((s.state == SlotState::CLOSING ||
                 s.state == SlotState::REVOKED) &&
                s.op_refs == 0) {
                s.deferred = 1;
                reclaim_deferred = true;
            }
        }
    }
    if (reclaim_deferred) {
        notify_of(slot).notify(1ULL);
    }
    if (fc != nullptr) {
        fc->release();
    }
    if (reclaim_deferred) {
        (void)vfs_chan_release(slot, gen);
    }
    return rc;
}

void vfs_chan_notify_pulse(TaskControlBlock &caller, uint64_t target_id,
                           uint64_t value) {
    if (!vfs_srv::vfs_wake_is_chan(value)) {
        return;
    }
    PdIdent id{};
    if (!identity_now(id) || caller.id != id.pid ||
        caller.generation != id.gen ||
        caller.state == TaskState::TERMINATED ||
        caller.state == TaskState::REAPED || !vfs_srv::vfs_srv_alive()) {
        inc(g_stats.forged_pulses_dropped);
        return;
    }
    const uint32_t slot = vfs_srv::vfs_wake_slot(value);
    const uint32_t seq = vfs_srv::vfs_wake_seq(value);
    const uint32_t gen_lo = vfs_srv::vfs_wake_gen(value);
    if (slot >= vfs_srv::kVfsMaxChannels) {
        inc(g_stats.forged_pulses_dropped);
        return;
    }
    sync::Notify *notify_obj = nullptr;
    uint32_t expect_gen = 0;
    {
        sync::IrqSpinLockGuard guard(g_chan_lock);
        Slot &s = g_slots[slot];
        const bool ok = s.state == SlotState::OPEN &&
                        s.chan_gen != 0 &&
                        (s.chan_gen & 0xFFFULL) == gen_lo &&
                        s.waiter_id == static_cast<uint32_t>(target_id) &&
                        s.waiter_gen != 0 && s.waiter_seq == seq;
        if (!ok) {
            inc(g_stats.forged_pulses_dropped);
            return;
        }
        notify_obj = &notify_of(slot);
        expect_gen = s.waiter_gen;
    }
    TaskControlBlock *target = Scheduler::find_task(target_id);
    if (target == nullptr || !TaskControlBlock::is_valid(target) ||
        target->generation != expect_gen) {
        inc(g_stats.forged_pulses_dropped);
        return;
    }
    inc(g_stats.notify_pulses);
    vfs_route::vfs_route_note_notify();
    notify_obj->notify(value);
}

void vfs_chan_task_died(TaskControlBlock &task, uint64_t task_id,
                        uint32_t generation) {
    cap::FrameCap *release_ops[vfs_srv::kVfsMaxChannels] = {};
    sync::Notify *notify_list[vfs_srv::kVfsMaxChannels] = {};
    uint32_t release_count = 0;
    uint32_t notify_count = 0;
    {
        sync::IrqSpinLockGuard guard(g_chan_lock);
        for (uint32_t i = 0; i < vfs_srv::kVfsMaxChannels; ++i) {
            Slot &s = g_slots[i];
            if (s.state == SlotState::FREE) {
                continue;
            }
            const bool waiter_match =
                s.waiter_id == static_cast<uint32_t>(task_id) &&
                s.waiter_gen == generation;
            const bool op_match =
                s.op_refs != 0 &&
                s.op_owner_id == static_cast<uint32_t>(task_id) &&
                s.op_owner_gen == generation;
            if (!waiter_match && !op_match) {
                continue;
            }
            if (waiter_match) {
                notify_list[notify_count++] = &notify_of(i);
                s.waiter_id = 0;
                s.waiter_gen = 0;
                s.waiter_seq = 0;
            }
            if (op_match) {
                s.op_refs = 0;
                s.op_owner_id = 0;
                s.op_owner_gen = 0;
                if (s.fc_op_pin != 0 && s.fc != nullptr) {
                    release_ops[release_count++] = s.fc;
                    s.fc_op_pin = 0;
                }
                if ((s.state == SlotState::CLOSING ||
                     s.state == SlotState::REVOKED) &&
                    s.op_refs == 0) {
                    s.deferred = 1;
                }
            }
        }
    }
    // Outside locks: cancel the wheel arm, wake detached waiters, detach
    // the task from each notify, release op pins.
    IPC::recv_wait_cancel(task);
    for (uint32_t i = 0; i < notify_count; ++i) {
        notify_list[i]->notify(1ULL);
        (void)notify_list[i]->remove_waiter(task);
    }
    for (uint32_t i = 0; i < release_count; ++i) {
        if (release_ops[i] != nullptr) {
            release_ops[i]->release();
        }
    }
    if (notify_count != 0 || release_count != 0) {
        inc(g_stats.task_died);
    }
}

void vfs_chan_on_pd_death(uint64_t pid, uint32_t gen) {
    sync::Notify *notify_list[vfs_srv::kVfsMaxChannels] = {};
    uint32_t notify_count = 0;
    cap::FrameCap *revoke_list[vfs_srv::kVfsMaxChannels] = {};
    uint32_t revoke_count = 0;
    bool matched = false;
    {
        sync::IrqSpinLockGuard guard(g_chan_lock);
        for (uint32_t i = 0; i < vfs_srv::kVfsMaxChannels; ++i) {
            Slot &s = g_slots[i];
            if (s.state == SlotState::FREE || s.pd_pid == 0 ||
                s.pd_pid != pid || s.pd_gen != gen) {
                continue;
            }
            matched = true;
            s.revoke_requested = 1;
            if (s.mode == kModeRemote) {
                if (s.state == SlotState::OPEN) {
                    if (s.op_refs != 0) {
                        s.deferred = 1;
                        inc(g_stats.deferred_reclaims);
                    }
                    s.state = SlotState::REVOKED;
                }
                if (s.fc != nullptr) {
                    revoke_list[revoke_count++] = s.fc;
                }
                if (s.waiter_id != 0) {
                    notify_list[notify_count++] = &notify_of(i);
                }
            }
        }
    }
    if (matched) {
        inc(g_stats.pd_deaths);
    }
    for (uint32_t i = 0; i < revoke_count; ++i) {
        if (revoke_list[i] != nullptr) {
            revoke_list[i]->revoke();
        }
    }
    for (uint32_t i = 0; i < notify_count; ++i) {
        notify_list[i]->notify(1ULL);
    }
}

int64_t vfs_chan_release(uint32_t slot, uint32_t gen) {
    if (slot >= vfs_srv::kVfsMaxChannels) {
        return -static_cast<int64_t>(vfs_srv::kVfsErrnoEINVAL);
    }
    bool is_local = false;
    bool deferred = false;
    cap::FrameCap *fc = nullptr;
    bool bind_pin = false;
    uint8_t cap_installed = 0;
    uint32_t cap_idx = 0;
    uint32_t cap_gen = 0;
    uint64_t pd_pid = 0;
    uint32_t pd_gen = 0;
    uint32_t pd_epoch = 0;
    uint32_t chan_gen = 0;
    sync::Notify *notify_obj = nullptr;
    {
        sync::IrqSpinLockGuard guard(g_chan_lock);
        Slot &s = g_slots[slot];
        if (s.state == SlotState::FREE || s.chan_gen != gen) {
            return -static_cast<int64_t>(vfs_srv::kVfsErrnoEINVAL);
        }
        if (s.op_refs != 0) {
            // Defer free/stage zeroing while an op holds a ref.
            if (s.state == SlotState::OPEN) {
                s.state = SlotState::CLOSING;
            }
            s.deferred = 1;
            deferred = true;
        } else {
            is_local = s.mode == kModeLocal;
            if (s.state == SlotState::OPEN) {
                s.state = SlotState::CLOSING;
            }
            s.state = SlotState::RECLAIMING;
            if (s.mode == kModeRemote && s.fc != nullptr) {
                fc = s.fc;
                bind_pin = s.bind_pin != 0;
                cap_installed = s.cap_installed;
                cap_idx = s.cap_idx;
                cap_gen = s.cap_gen;
                pd_pid = s.pd_pid;
                pd_gen = s.pd_gen;
                pd_epoch = s.pd_epoch;
                chan_gen = s.chan_gen;
                s.fc = nullptr;
                s.bind_pin = 0;
                s.cap_installed = 0;
            }
            notify_obj = &notify_of(slot);
        }
    }
    if (deferred) {
        inc(g_stats.deferred_reclaims);
        return 0;
    }
    if (is_local) {
        __builtin_memset(g_local_stage[slot], 0, vfs_srv::kVfsChanDataSize);
    }
    if (fc != nullptr) {
        finish_reclaim(slot, fc, bind_pin, cap_installed, cap_idx, cap_gen,
                       pd_pid, pd_gen, pd_epoch, chan_gen, true);
    } else {
        {
            sync::IrqSpinLockGuard guard(g_chan_lock);
            Slot &s = g_slots[slot];
            if (s.state == SlotState::RECLAIMING && s.chan_gen == gen) {
                const uint32_t next_gen = gen + 1;
                slot_clear_fields(s);
                s.chan_gen = next_gen;
            }
        }
        if (notify_obj != nullptr) {
            notify_obj->init();
        }
        inc(g_stats.reclaimed);
    }
    inc(g_stats.closes);
    return 0;
}

void vfs_chan_snapshot_reset() {
    for (uint32_t i = 0; i < vfs_srv::kVfsMaxChannels; ++i) {
        cap::FrameCap *fc = nullptr;
        bool bind_pin = false;
        uint8_t cap_installed = 0;
        uint32_t cap_idx = 0;
        uint32_t cap_gen = 0;
        uint64_t pd_pid = 0;
        uint32_t pd_gen = 0;
        uint32_t pd_epoch = 0;
        uint32_t chan_gen = 0;
        bool is_remote = false;
        {
            sync::IrqSpinLockGuard guard(g_chan_lock);
            Slot &s = g_slots[i];
            if (s.state == SlotState::FREE) {
                continue;
            }
            is_remote = s.mode == kModeRemote;
            fc = s.fc;
            bind_pin = s.bind_pin != 0;
            cap_installed = s.cap_installed;
            cap_idx = s.cap_idx;
            cap_gen = s.cap_gen;
            pd_pid = s.pd_pid;
            pd_gen = s.pd_gen;
            pd_epoch = s.pd_epoch;
            chan_gen = s.chan_gen;
            s.fc = nullptr;
            s.bind_pin = 0;
            s.cap_installed = 0;
            s.state = SlotState::RECLAIMING;
        }
        if (is_remote) {
            finish_reclaim(i, fc, bind_pin, cap_installed, cap_idx, cap_gen,
                           pd_pid, pd_gen, pd_epoch, chan_gen, true);
        } else {
            __builtin_memset(g_local_stage[i], 0,
                             vfs_srv::kVfsChanDataSize);
            {
                sync::IrqSpinLockGuard guard(g_chan_lock);
                Slot &s = g_slots[i];
                const uint32_t next_gen = s.chan_gen + 1;
                slot_clear_fields(s);
                s.chan_gen = next_gen;
            }
            notify_of(i).init();
        }
    }
    __builtin_memset(g_local_stage, 0, sizeof(g_local_stage));
    __builtin_memset(&g_stats, 0, sizeof(g_stats));
    __builtin_memset(&g_seam, 0, sizeof(g_seam));
    inc(g_stats.snapshot_resets);
}

void vfs_chan_test_stall_service(bool on) noexcept {
    __atomic_store_n(&g_seam.stall_service, on ? 1U : 0U, __ATOMIC_RELEASE);
}

void vfs_chan_test_inject_send_failure(uint32_t count) noexcept {
    __atomic_store_n(&g_seam.send_fail_remaining, count, __ATOMIC_RELEASE);
}

bool vfs_chan_test_inject_stale_cpl(uint32_t slot, uint32_t gen) noexcept {
    if (slot >= vfs_srv::kVfsMaxChannels) {
        return false;
    }
    uint64_t phys = 0;
    uint32_t req_seq = 0;
    uint32_t epoch = 0;
    {
        sync::IrqSpinLockGuard guard(g_chan_lock);
        Slot &s = g_slots[slot];
        if (s.state != SlotState::OPEN || s.mode != kModeRemote ||
            s.chan_gen != gen || s.phys == 0) {
            return false;
        }
        phys = s.phys;
        req_seq = s.req_seq;
        epoch = s.pd_epoch != 0 ? s.pd_epoch : vfs_srv::vfs_srv_epoch();
    }
    if (epoch == 0) {
        return false;
    }
    uint8_t *base = frame_base(phys);
    if (!rings_ok(base, epoch) ||
        !chan_header_ok(chan_hdr_of(base), epoch, gen,
                        vfs_srv::kVfsChanStateOpen)) {
        return false;
    }
    auto *cpl_h = cpl_hdr_of(base);
    const uint64_t head = __atomic_load_n(&cpl_h->head, __ATOMIC_ACQUIRE);
    const uint64_t tail = __atomic_load_n(&cpl_h->tail, __ATOMIC_ACQUIRE);
    if ((head % kChanElemSize) != 0 || (tail % kChanElemSize) != 0 ||
        head < tail ||
        (head - tail) + kChanElemSize > vfs_srv::kVfsChanRingCapacity) {
        return false;
    }
    vfs_srv::VfsChanCpl cpl{};
    cpl.seq = req_seq > 0 ? req_seq - 1 : 0;
    cpl.status = 0;
    cpl.flags = 0;
    cpl.len = 0;
    cpl.rsvd = 0;
    cpl.file_size = 0;
    cpl.rsvd2 = 0;
    const uint64_t elem_off = head & (vfs_srv::kVfsChanRingCapacity - 1);
    __builtin_memcpy(base + vfs_srv::kVfsChanCplDataOffset + elem_off, &cpl,
                     sizeof(cpl));
    __atomic_thread_fence(__ATOMIC_RELEASE);
    __atomic_store_n(&cpl_h->head, head + kChanElemSize, __ATOMIC_RELEASE);
    return true;
}

bool vfs_chan_test_waiter_present(uint32_t slot, uint32_t gen) noexcept {
    if (slot >= vfs_srv::kVfsMaxChannels) {
        return false;
    }
    sync::IrqSpinLockGuard guard(g_chan_lock);
    const Slot &s = g_slots[slot];
    return s.state == SlotState::OPEN && s.chan_gen == gen &&
           s.waiter_id != 0;
}

void vfs_chan_note_rpc_claim_busy() noexcept {
    inc(g_stats.rpc_claim_busy);
}

} // namespace kernel::vfs_chan
#endif // CONFIG_VFS_SRV

namespace kernel {
// ---------------------------------------------------------------------------
// VFSD / per-open channel client homes (issue #476 S4).  The #517 Option C
// implementation lives in the retained kernel/vfs TUs until S5; these
// clients expose the S4 contract from ipc/ without callers including
// kernel/vfs headers.
// ---------------------------------------------------------------------------
namespace vfs_client {

void set_pid(uint64_t pid) noexcept {
#if CONFIG_VFS_SRV
    vfs_srv::set_vfs_srv_pid(pid);
#else
    pd_registry::set_role_pid(sdf::PdRole::VFS_SRV, pid);
#endif
}

uint64_t get_pid() noexcept {
#if CONFIG_VFS_SRV
    return vfs_srv::get_vfs_srv_pid();
#else
    return pd_registry::role_pid(sdf::PdRole::VFS_SRV);
#endif
}

bool alive() noexcept {
#if CONFIG_VFS_SRV
    return vfs_srv::vfs_srv_alive();
#else
    return pd_registry::role_alive(sdf::PdRole::VFS_SRV);
#endif
}

uint32_t epoch() noexcept {
#if CONFIG_VFS_SRV
    return vfs_srv::vfs_srv_epoch();
#else
    return pd_registry::epoch();
#endif
}

void bump_epoch() noexcept {
#if CONFIG_VFS_SRV
    vfs_srv::vfs_srv_bump_epoch();
#else
    pd_registry::bump_epoch();
#endif
}

void on_restart(uint64_t pid) {
#if CONFIG_VFS_SRV
    vfs_srv::vfs_srv_on_restart(pid);
#else
    pd_registry::set_role_pid(sdf::PdRole::VFS_SRV, pid);
    pd_registry::bump_epoch();
#endif
}

void on_pd_death(uint64_t pid, uint32_t gen) {
#if CONFIG_VFS_SRV
    vfs_srv::vfs_srv_on_pd_death(pid, gen);
#else
    (void)pid;
    (void)gen;
#endif
}

void note_dead_owner(uint32_t owner_id, uint32_t owner_gen) {
#if CONFIG_VFS_SRV
    vfs_srv::vfs_srv_note_dead_owner(owner_id, owner_gen);
#else
    pd_registry::note_dead_owner(owner_id, owner_gen);
#endif
}

bool bind() {
#if CONFIG_VFS_SRV
    return vfs_srv::vfs_srv_bind();
#else
    return false;
#endif
}

uint8_t backend_mask() {
#if CONFIG_VFS_SRV
    return vfs_srv::vfs_srv_backend_mask();
#else
    return 0;
#endif
}

bool backend_available(vfs_srv::VfsBackend backend) {
#if CONFIG_VFS_SRV
    return vfs_srv::vfs_srv_backend_available(backend);
#else
    (void)backend;
    return false;
#endif
}

bool rpc(const vfs_srv::VfsRpc &req, vfs_srv::VfsRpc &reply) {
#if CONFIG_VFS_SRV
    return vfs_srv::vfs_srv_rpc(req, reply);
#else
    (void)req;
    (void)reply;
    return false;
#endif
}

int64_t fault_corrupt() {
#if CONFIG_VFS_SRV
    return vfs_srv::vfs_srv_fault_corrupt();
#else
    return -38; // -ENOSYS
#endif
}

vfs_srv::VfsSrvIdentity capture_identity() noexcept {
    vfs_srv::VfsSrvIdentity id{};
#if CONFIG_VFS_SRV
    id = vfs_srv::vfs_srv_capture_identity();
#else
    id.pid = pd_registry::role_pid(sdf::PdRole::VFS_SRV);
    id.gen = 0;
    id.epoch = pd_registry::epoch();
#endif
    return id;
}

void restore_identity(const vfs_srv::VfsSrvIdentity &identity) {
#if CONFIG_VFS_SRV
    vfs_srv::vfs_srv_restore_identity(identity);
#else
    pd_registry::set_role_pid(sdf::PdRole::VFS_SRV, identity.pid);
#endif
}

void snapshot_reset() {
#if CONFIG_VFS_SRV
    vfs_srv::vfs_srv_snapshot_reset();
#else
    pd_registry::reset_for_test();
#endif
}

vfs_srv::VfsRouteStats route_stats() {
#if CONFIG_VFS_SRV
    return vfs_srv::vfs_srv_route_stats();
#else
    return vfs_srv::VfsRouteStats{};
#endif
}

void route_stats_reset() {
#if CONFIG_VFS_SRV
    vfs_srv::vfs_srv_route_stats_reset();
#endif
}

bool test_drop_pd_window() {
#if CONFIG_VFS_SRV
    return vfs_srv::vfs_srv_test_drop_pd_window();
#else
    return false;
#endif
}

} // namespace vfs_client

namespace vfs_channel_client {

#if CONFIG_VFS_SRV
namespace {
inline int64_t route_rc(int64_t rc) noexcept { return rc; }
} // namespace
#endif

int64_t open(TaskControlBlock &task, const char *path, uint64_t flags) {
#if CONFIG_VFS_SRV
    return vfs_route::vfs_route_open(task, path, flags);
#else
    (void)task;
    (void)path;
    (void)flags;
    return kRouteKernelLocal;
#endif
}

int64_t stat_path(TaskControlBlock &task, const char *path,
                  vfs::VfsStat &out) {
#if CONFIG_VFS_SRV
    return vfs_route::vfs_route_stat(task, path, out);
#else
    (void)task;
    (void)path;
    (void)out;
    return kRouteKernelLocal;
#endif
}

int64_t readdir(TaskControlBlock &task, int fd, uint64_t &pos,
                vfs::Dirent &dent) {
#if CONFIG_VFS_SRV
    return vfs_route::vfs_route_readdir(task, fd, pos, dent);
#else
    (void)task;
    (void)fd;
    (void)pos;
    (void)dent;
    return kRouteKernelLocal;
#endif
}

int64_t mkdir(TaskControlBlock &task, const char *path, uint16_t mode) {
#if CONFIG_VFS_SRV
    return vfs_route::vfs_route_mkdir(task, path, mode);
#else
    (void)task;
    (void)path;
    (void)mode;
    return kRouteKernelLocal;
#endif
}

int64_t unlink(TaskControlBlock &task, const char *path, bool rmdir) {
#if CONFIG_VFS_SRV
    return vfs_route::vfs_route_unlink(task, path, rmdir);
#else
    (void)task;
    (void)path;
    (void)rmdir;
    return kRouteKernelLocal;
#endif
}

int64_t read(cap::FileDescription &f, TaskControlBlock &task, uint8_t *out,
             uint64_t count) {
#if CONFIG_VFS_SRV
    return vfs_route::vfs_route_read(f, task, out, count);
#else
    (void)f;
    (void)task;
    (void)out;
    (void)count;
    return -38;
#endif
}

int64_t write(cap::FileDescription &f, TaskControlBlock &task,
              const uint8_t *in, uint64_t count) {
#if CONFIG_VFS_SRV
    return vfs_route::vfs_route_write(f, task, in, count);
#else
    (void)f;
    (void)task;
    (void)in;
    (void)count;
    return -38;
#endif
}

int64_t lseek(cap::FileDescription &f, int64_t offset, int whence,
              uint64_t &out_pos) {
#if CONFIG_VFS_SRV
    return vfs_route::vfs_route_lseek(f, offset, whence, out_pos);
#else
    (void)f;
    (void)offset;
    (void)whence;
    (void)out_pos;
    return -38;
#endif
}

bool fstat(const cap::FileDescription &f, vfs::VfsStat &out) {
#if CONFIG_VFS_SRV
    return vfs_route::vfs_route_fstat(f, out);
#else
    (void)f;
    (void)out;
    return false;
#endif
}

bool is_pd_fd(const cap::FileDescription &f) {
#if CONFIG_VFS_SRV
    return vfs_route::vfs_route_is_pd_fd(f);
#else
    (void)f;
    return false;
#endif
}

void finish_close(const vfs_srv::OpenDescRelease &rel, bool allow_ipc) {
#if CONFIG_VFS_SRV
    vfs_route::vfs_route_finish_close(rel, allow_ipc);
#else
    (void)rel;
    (void)allow_ipc;
#endif
}

void task_died(TaskControlBlock &task, uint64_t task_id,
               uint32_t generation) {
#if CONFIG_VFS_SRV
    vfs_route::vfs_route_task_died(task, task_id, generation);
#else
    (void)task;
    (void)task_id;
    (void)generation;
#endif
}

void snapshot_reset() {
#if CONFIG_VFS_SRV
    vfs_route::vfs_route_snapshot_reset();
    vfs_chan::vfs_chan_snapshot_reset();
#else
    (void)0;
#endif
}

bool route_authorize(uint64_t op, uint64_t pid, const char *path,
                     uint64_t ino) {
    return authorize(op, pid, path, ino);
}

void note_auth() {
#if CONFIG_VFS_SRV
    vfs_route::vfs_route_note_auth();
#endif
}

void note_dup() {
#if CONFIG_VFS_SRV
    vfs_route::vfs_route_note_dup();
#endif
}

void note_rpc() {
#if CONFIG_VFS_SRV
    vfs_route::vfs_route_note_rpc();
#endif
}

void note_channel_wait() {
#if CONFIG_VFS_SRV
    vfs_route::vfs_route_note_channel_wait();
#endif
}

void note_notify() {
#if CONFIG_VFS_SRV
    vfs_route::vfs_route_note_notify();
#endif
}

void note_block_call() {
#if CONFIG_VFS_SRV
    vfs_route::vfs_route_note_block_call();
#endif
}

void note_rollback() {
#if CONFIG_VFS_SRV
    vfs_route::vfs_route_note_rollback();
#endif
}

vfs_srv::VfsRouteStats route_stats() {
#if CONFIG_VFS_SRV
    return vfs_route::vfs_route_stats();
#else
    return vfs_srv::VfsRouteStats{};
#endif
}

void route_stats_reset() {
#if CONFIG_VFS_SRV
    vfs_route::vfs_route_stats_reset();
#endif
}

void chan_init() {
#if CONFIG_VFS_SRV
    vfs_chan::vfs_chan_init();
#endif
}

vfs_srv::VfsChanStats chan_stats() {
#if CONFIG_VFS_SRV
    return vfs_chan::vfs_chan_stats();
#else
    return vfs_srv::VfsChanStats{};
#endif
}

void chan_stats_reset() {
#if CONFIG_VFS_SRV
    vfs_chan::vfs_chan_stats_reset();
#endif
}

size_t chan_live_count() {
#if CONFIG_VFS_SRV
    return vfs_chan::vfs_chan_live_count();
#else
    return 0;
#endif
}

void notify_pulse(TaskControlBlock &caller, uint64_t target_id,
                  uint64_t value) {
#if CONFIG_VFS_SRV
    vfs_chan::vfs_chan_notify_pulse(caller, target_id, value);
#else
    (void)caller;
    (void)target_id;
    (void)value;
#endif
}

void chan_task_died(TaskControlBlock &task, uint64_t task_id,
                    uint32_t generation) {
#if CONFIG_VFS_SRV
    vfs_chan::vfs_chan_task_died(task, task_id, generation);
#else
    (void)task;
    (void)task_id;
    (void)generation;
#endif
}

void chan_on_pd_death(uint64_t pid, uint32_t gen) {
#if CONFIG_VFS_SRV
    vfs_chan::vfs_chan_on_pd_death(pid, gen);
#else
    (void)pid;
    (void)gen;
#endif
}

void chan_snapshot_reset() {
#if CONFIG_VFS_SRV
    vfs_chan::vfs_chan_snapshot_reset();
#endif
}

void chan_note_rpc_claim_busy() noexcept {
#if CONFIG_VFS_SRV
    vfs_chan::vfs_chan_note_rpc_claim_busy();
#endif
}

int64_t open_local(uint8_t backend, uint32_t &out_slot,
                   uint32_t &out_gen, uint8_t *&out_stage) {
#if CONFIG_VFS_SRV
    return vfs_chan::vfs_chan_open_local(backend, out_slot, out_gen,
                                         out_stage);
#else
    (void)backend;
    out_slot = 0;
    out_gen = 0;
    out_stage = nullptr;
    return -38;
#endif
}

int64_t mint_remote(uint64_t pd_handle, uint64_t file_size, uint32_t mode,
                    uint32_t &out_slot, uint32_t &out_gen,
                    uint64_t &out_phys) {
#if CONFIG_VFS_SRV
    return vfs_chan::vfs_chan_mint_remote(pd_handle, file_size, mode,
                                          out_slot, out_gen, out_phys);
#else
    (void)pd_handle;
    (void)file_size;
    (void)mode;
    out_slot = 0;
    out_gen = 0;
    out_phys = 0;
    return -38;
#endif
}

int64_t bind_remote(uint32_t slot, uint32_t gen) {
#if CONFIG_VFS_SRV
    return vfs_chan::vfs_chan_bind_remote(slot, gen);
#else
    (void)slot;
    (void)gen;
    return -38;
#endif
}

uint8_t *local_buffer(uint32_t slot, uint32_t gen) {
#if CONFIG_VFS_SRV
    return vfs_chan::vfs_chan_local_buffer(slot, gen);
#else
    (void)slot;
    (void)gen;
    return nullptr;
#endif
}

uint8_t *scratch_buffer(uint32_t slot) {
#if CONFIG_VFS_SRV
    return vfs_chan::vfs_chan_scratch_buffer(slot);
#else
    (void)slot;
    return nullptr;
#endif
}

int64_t remote_io(uint32_t slot, uint32_t gen, bool is_write,
                  uint64_t offset, uint8_t *buf, uint32_t len,
                  uint32_t &out_len, uint64_t &out_file_size) {
#if CONFIG_VFS_SRV
    return vfs_chan::vfs_chan_remote_io(slot, gen, is_write, offset, buf,
                                        len, out_len, out_file_size);
#else
    (void)slot;
    (void)gen;
    (void)is_write;
    (void)offset;
    (void)buf;
    (void)len;
    out_len = 0;
    out_file_size = 0;
    return -38;
#endif
}

int64_t release(uint32_t slot, uint32_t gen) {
#if CONFIG_VFS_SRV
    return vfs_chan::vfs_chan_release(slot, gen);
#else
    (void)slot;
    (void)gen;
    return -38;
#endif
}

bool bound_or_rebind() {
#if CONFIG_VFS_SRV
    return vfs_route::vfs_srv_bound_or_rebind();
#else
    return false;
#endif
}

void record_bound(uint64_t phys, uint64_t pages, uint8_t mask,
                  uint32_t epoch) {
#if CONFIG_VFS_SRV
    vfs_route::vfs_srv_record_bound(phys, pages, mask, epoch);
#else
    (void)phys;
    (void)pages;
    (void)mask;
    (void)epoch;
#endif
}

uint8_t bound_mask(uint32_t epoch) {
#if CONFIG_VFS_SRV
    return vfs_route::vfs_srv_bound_mask(epoch);
#else
    (void)epoch;
    return 0;
#endif
}

uint64_t bound_phys() {
#if CONFIG_VFS_SRV
    return vfs_route::vfs_srv_bound_phys();
#else
    return 0;
#endif
}

uint8_t *window_base() {
#if CONFIG_VFS_SRV
    return vfs_route::vfs_srv_window_base();
#else
    return nullptr;
#endif
}

void bound_clear() {
#if CONFIG_VFS_SRV
    vfs_route::vfs_srv_bound_clear();
#endif
}

void test_stall_service(bool on) noexcept {
#if CONFIG_VFS_SRV
    vfs_chan::vfs_chan_test_stall_service(on);
#else
    (void)on;
#endif
}

void test_inject_send_failure(uint32_t count) noexcept {
#if CONFIG_VFS_SRV
    vfs_chan::vfs_chan_test_inject_send_failure(count);
#else
    (void)count;
#endif
}

bool test_inject_stale_cpl(uint32_t slot, uint32_t gen) noexcept {
#if CONFIG_VFS_SRV
    return vfs_chan::vfs_chan_test_inject_stale_cpl(slot, gen);
#else
    (void)slot;
    (void)gen;
    return false;
#endif
}

bool test_waiter_present(uint32_t slot, uint32_t gen) noexcept {
#if CONFIG_VFS_SRV
    return vfs_chan::vfs_chan_test_waiter_present(slot, gen);
#else
    (void)slot;
    (void)gen;
    return false;
#endif
}

} // namespace vfs_channel_client


} // namespace kernel

