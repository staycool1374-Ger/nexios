/* Sync externalization PD (issue #565, F12 strangler step a).
 *
 * Single-threaded group server: one sticky-bit group per owner task, static
 * table (INV: no allocation on RT paths). No locks (single loop). No
 * deadlines, so the main loop blocks forever (timeout 0) and is purely
 * message-woken.
 *
 * Protocol (issue #565, mirrors docs/specs/sync-srv.md):
 * - BIND: validate wire version, adopt newer epochs (purge all groups).
 * - SET: apply bits to the target group (created lazily), wake an armed
 *   waiter whose wanted bits are now present (tagged NOTIFY, disarm).
 * - WAIT_ARM: satisfied without parking when bits are already present
 *   (sticky, Dekker-race-free), else store the armed registration.
 * - WAIT_CANCEL / OWNER_DEAD: one-way (no reply expected), best-effort
 *   disarm / purge. A stale armed registration whose waiter is gone is
 *   harmless: the wake carries the dead wait's token and the kernel
 *   rejects it (token check), and the next SET re-keys the group.
 * - Unknown op on a reply path: typed -ENOSYS, never silence (the kernel
 *   burns its RPC guard waiting). Table-full: -EAGAIN, counted.
 */

#include <stdint.h>
#include <unistd.h>
#include <string.h>
#include <stdlib.h>
#include <syscall.h>
#include <ipc.h>

#define MSG_DAEMON_READY 0xF0000001
#define MSG_TYPE_REPLY 0xF0000002

/* Group table bound (mirrors kernel CONFIG_SYNC_SRV_MAX_GROUPS, itself
 * derived from CONFIG_MAX_TASKS (64); the kernel `#error`s if the two
 * diverge, so this pin must move in lockstep — the check_groups assert
 * below traps a silent edit). */
#define SYNC_MAX_GROUPS 64

/* Wire version (mirrors kernel kSyncSrvWireVersion). */
#define SYNC_WIRE_VERSION 1

/* Wake-word tag (mirrors kernel kSyncSrvWakeTag). */
#define SYNC_WAKE_TAG 0x53594E4300000000ULL

/* Flag bits (mirror kernel kSyncFlag*). */
#define SYNC_FLAG_CLEAR_ON_EXIT 0x01
#define SYNC_FLAG_ARMED 0x02
#define SYNC_FLAG_SATISFIED 0x04

/* Negative errno values used on the wire. */
#define SYNC_EAGAIN 11
#define SYNC_EINVAL 22
#define SYNC_ENOSYS 38
#define SYNC_EPROTO 71

typedef enum {
    SYNC_OP_BIND = 0,
    SYNC_OP_SET = 1,
    SYNC_OP_WAIT_ARM = 2,
    SYNC_OP_WAIT_CANCEL = 3,
    SYNC_OP_OWNER_DEAD = 4,
} sync_srv_op_t;

struct SyncRpc {
    uint8_t op;
    uint8_t flags;
    uint16_t rsvd;
    uint32_t epoch;
    uint32_t owner_id;
    uint32_t owner_gen;
    uint64_t bits;
    uint64_t arg0;
    uint64_t arg1;
    int16_t status;
    uint16_t rsvd2;
};

static void sync_assert_shape(void) {
    char check_wire[sizeof(struct SyncRpc) <= 48 ? 1 : -1];
    (void)check_wire;
    char check_groups[SYNC_MAX_GROUPS == 64 ? 1 : -1];
    (void)check_groups;
    char check_version[SYNC_WIRE_VERSION == 1 ? 1 : -1];
    (void)check_version;
}

struct SyncGroup {
    uint8_t used;
    uint8_t armed;
    uint8_t clear_on_exit;
    uint8_t pad;
    uint32_t owner_id;
    uint32_t owner_gen;
    uint32_t token;
    uint64_t bits;
    uint64_t wanted;
};

static struct SyncGroup g_groups[SYNC_MAX_GROUPS];
static uint32_t g_epoch = 1;
/* NOTE (issue #565 audit S3-R3 g): former write-only counters (set/wake
 * counts, table-full/purge drops) were removed — table-full already
 * surfaces typed (-EAGAIN → kernel SYS_ERR_GENERIC_FAIL), purge is
 * implied by the epoch rule, and the kernel SYNC+21/+22 dmesg rows stay
 * the durable evidence channel. A QUERY_COUNTERS op was rejected (wire
 * bump for a debug-only need). */

static int sync_group_index(uint32_t owner_id, uint32_t owner_gen) {
    int i;
    for (i = 0; i < SYNC_MAX_GROUPS; ++i) {
        if (g_groups[i].used && g_groups[i].owner_id == owner_id &&
            g_groups[i].owner_gen == owner_gen)
            return i;
    }
    return -1;
}

static int sync_group_acquire(uint32_t owner_id, uint32_t owner_gen) {
    int idx = sync_group_index(owner_id, owner_gen);
    int i;
    if (idx >= 0)
        return idx;
    for (i = 0; i < SYNC_MAX_GROUPS; ++i) {
        if (!g_groups[i].used) {
            g_groups[i].used = 1;
            g_groups[i].armed = 0;
            g_groups[i].clear_on_exit = 0;
            g_groups[i].owner_id = owner_id;
            g_groups[i].owner_gen = owner_gen;
            g_groups[i].token = 0;
            g_groups[i].bits = 0;
            g_groups[i].wanted = 0;
            return i;
        }
    }
    return -1;
}

/* Purge every group owned by (owner_id, owner_gen). */
static void sync_purge_owner(uint32_t owner_id, uint32_t owner_gen) {
    int i;
    for (i = 0; i < SYNC_MAX_GROUPS; ++i) {
        if (g_groups[i].used && g_groups[i].owner_id == owner_id &&
            g_groups[i].owner_gen == owner_gen) {
            g_groups[i].used = 0;
            g_groups[i].armed = 0;
        }
    }
}

/* Epoch increase: purge everything (same INV as the timer tombstone). */
static void sync_purge_all(void) {
    int i;
    for (i = 0; i < SYNC_MAX_GROUPS; ++i) {
        g_groups[i].used = 0;
        g_groups[i].armed = 0;
    }
}

static void sync_reply(uint32_t dest, struct SyncRpc *rep) {
    ipc_send(dest, MSG_TYPE_REPLY, rep, sizeof(*rep), 0);
}

int main(void) {
    int i;
    sync_assert_shape();
    for (i = 0; i < SYNC_MAX_GROUPS; ++i) {
        g_groups[i].used = 0;
        g_groups[i].armed = 0;
    }
    ipc_send(1, MSG_DAEMON_READY, NULL, 0, 0);

    static unsigned char rbuf[64];
    for (;;) {
        int rc = ipc_recv_timeout(rbuf, sizeof(rbuf), 0);
        if (rc < 0)
            continue; /* fail-closed: no reply on transport error */
        {
            struct SyncRpc req;
            struct SyncRpc rep;
            memset(&req, 0, sizeof(req));
            {
                unsigned long copy =
                    sizeof(req) < 48 ? sizeof(req) : 48;
                memcpy(&req, rbuf, copy);
            }
            if ((unsigned long)rc != req.op)
                continue; /* torn/stale payload: type must match body op */
            if (req.epoch > g_epoch) {
                /* Epoch increase: purge everything. */
                sync_purge_all();
                g_epoch = req.epoch;
            }
            memset(&rep, 0, sizeof(rep));
            rep.op = req.op;
            rep.epoch = g_epoch;
            rep.owner_id = req.owner_id;
            rep.owner_gen = req.owner_gen;
            rep.status = 0;
            switch (req.op) {
            case SYNC_OP_BIND:
                if (req.arg0 != SYNC_WIRE_VERSION) {
                    rep.status = -(int16_t)SYNC_EPROTO;
                }
                rep.arg0 = SYNC_WIRE_VERSION;
                sync_reply(req.owner_id, &rep);
                break;
            case SYNC_OP_SET: {
                /* Target rides arg0/arg1 (owner_* always names the caller,
                 * the M3 reply-routing target). */
                uint32_t target_id = (uint32_t)(req.arg0 & 0xFFFFFFFFULL);
                uint32_t target_gen = (uint32_t)(req.arg1 & 0xFFFFFFFFULL);
                int idx = sync_group_acquire(target_id, target_gen);
                if (idx < 0) {
                    rep.status = -(int16_t)SYNC_EAGAIN;
                    sync_reply(req.owner_id, &rep);
                    break;
                }
                g_groups[idx].bits |= req.bits;
                /* Wake an armed waiter whose wanted bits are present. */
                if (g_groups[idx].armed &&
                    (g_groups[idx].bits & g_groups[idx].wanted) != 0) {
                    if (g_groups[idx].clear_on_exit) {
                        g_groups[idx].bits &= ~g_groups[idx].wanted;
                    }
                    g_groups[idx].armed = 0;
                    ipc_notify(g_groups[idx].owner_id,
                               (unsigned long)(SYNC_WAKE_TAG |
                                               g_groups[idx].token));
                }
                sync_reply(req.owner_id, &rep);
                break;
            }
            case SYNC_OP_WAIT_ARM: {
                int idx = sync_group_acquire(req.owner_id, req.owner_gen);
                if (idx < 0) {
                    rep.status = -(int16_t)SYNC_EAGAIN;
                    sync_reply(req.owner_id, &rep);
                    break;
                }
                /* Sticky satisfaction: bits already present answer
                 * without parking (the kernel's Dekker recheck stays a
                 * fast path, never a lost wake). */
                if ((g_groups[idx].bits & req.bits) != 0) {
                    if (req.flags & SYNC_FLAG_CLEAR_ON_EXIT) {
                        g_groups[idx].bits &= ~req.bits;
                    }
                    rep.flags = SYNC_FLAG_SATISFIED;
                    sync_reply(req.owner_id, &rep);
                    break;
                }
                g_groups[idx].armed = 1;
                g_groups[idx].wanted = req.bits;
                g_groups[idx].clear_on_exit = (req.arg1 != 0) ? 1 : 0;
                g_groups[idx].token = (uint32_t)(req.arg0 & 0xFFFFFFFFULL);
                rep.flags = SYNC_FLAG_ARMED;
                rep.arg0 = req.arg0;
                sync_reply(req.owner_id, &rep);
                break;
            }
            case SYNC_OP_WAIT_CANCEL:
                /* One-way: no reply expected (proxy sent NONBLOCK).
                 * CANCEL is token-checked (issue #565 audit S3-R3 b) — a
                 * late cancel must never disarm a newer wait of the same
                 * owner. The kernel stamps the ARM token in arg0 low32. */
                {
                    int cancel_idx =
                        sync_group_index(req.owner_id, req.owner_gen);
                    if (cancel_idx >= 0 && g_groups[cancel_idx].armed &&
                        g_groups[cancel_idx].token ==
                            (uint32_t)(req.arg0 & 0xFFFFFFFFULL)) {
                        g_groups[cancel_idx].armed = 0;
                    }
                }
                break;
            case SYNC_OP_OWNER_DEAD:
                /* One-way tombstone: purge, no reply. Unknown-group is a
                 * no-op (already purged by epoch or a prior drain). */
                sync_purge_owner(req.owner_id, req.owner_gen);
                break;
            default:
                /* Unknown op on a reply path: typed error, never
                 * silence (the kernel burns its RPC guard waiting). */
                rep.status = -(int16_t)SYNC_ENOSYS;
                sync_reply(req.owner_id, &rep);
                break;
            }
        }
    }
    return 0;
}
