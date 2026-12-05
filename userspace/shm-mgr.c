/* SHM-manager PD (issue #567, F14 strangler step a).
 *
 * Single-threaded grant server: one static mask per owner task (id + gen
 * keyed), static table (INV: no allocation on RT paths). No locks (single
 * loop). No deadlines, so the main loop blocks forever (timeout 0) and is
 * purely message-woken.
 *
 * Protocol (issue #567, mirrors docs/specs/microkernel-transition.md §8.9):
 * - BIND: adopt newer epochs (purge all grants). No version field on the
 *   wire: the 48 B ShmRpc shape IS the contract (compile-time asserts on
 *   both sides; the kernel static_asserts <= 48, this file == 44).
 * - GRANT: store mask bits for (owner_id, owner_gen). Unknown bits:
 *   -EINVAL; table full: -ENOSPC; no silent eviction (fail closed).
 * - RELEASE: forget the owner's grant (idempotent; unknown owner is a
 *   no-op, never an error).
 * - QUERY: echo the owner's mask; -ENOENT when absent or gen-mismatched.
 * - EPOCH: adopt a newer epoch (purge all grants); answers the epoch.
 *   The PD keeps no ring table and no per-ring state (I15) — rings are
 *   kernel objects; only the epoch travels on this path.
 * - OWNER_DEAD: one-way (no reply expected), purge the owner's grant.
 * - LOOPBACK: echo arg0 (parity probe).
 * - Unknown op on a reply path: typed -ENOSYS, never silence (the kernel
 *   burns its RPC guard waiting).
 *
 * The PD never maps a ring and never writes a SharedRingHeader (I15):
 * its only input is the 48 B request; its only output the 48 B reply.
 */

#include <stdint.h>
#include <stdio.h>
#include <unistd.h>
#include <string.h>
#include <stdlib.h>
#include <syscall.h>
#include <ipc.h>

#define MSG_DAEMON_READY 0xF0000001
#define MSG_TYPE_REPLY 0xF0000002

/* Grant table bound (mirrors kernel kGrantCacheSlots). */
#define SHM_MAX_GRANTS 16

/* Negative errno values used on the wire. */
#define SHM_EAGAIN 11
#define SHM_ENOENT 2
#define SHM_EINVAL 22
#define SHM_ENOSPC 28
#define SHM_ENOSYS 38

typedef enum {
    SHM_OP_BIND = 0,
    SHM_OP_GRANT = 1,
    SHM_OP_RELEASE = 2,
    SHM_OP_QUERY = 3,
    SHM_OP_EPOCH = 4,
    SHM_OP_OWNER_DEAD = 5,
    SHM_OP_LOOPBACK = 6,
} shm_mgr_op_t;

/* Byte-identical to kernel::shm::shm_mgr::ShmRpc (48 B total: 44 payload
 * bytes + 4 tail-pad bytes to 8-byte alignment; rides the 48 B fast
 * payload). Both sides static_assert the size. */
struct ShmRpc {
    uint8_t op;
    uint8_t flags;
    uint16_t rsvd;
    uint32_t epoch;
    uint32_t owner_id;
    uint32_t owner_gen;
    uint64_t arg0;
    uint64_t arg1;
    uint32_t ring_id;
    uint32_t bitmask;
    int16_t status;
    uint16_t rsvd2;
};

static void shm_assert_shape(void) {
    char check_wire[sizeof(struct ShmRpc) == 48 ? 1 : -1];
    (void)check_wire;
}

struct ShmGrant {
    uint8_t used;
    uint8_t pad;
    uint16_t rsvd;
    uint32_t owner_id;
    uint32_t owner_gen;
    uint32_t mask;
};

static struct ShmGrant g_grants[SHM_MAX_GRANTS];
static uint32_t g_epoch = 1;

static int shm_grant_index(uint32_t owner_id, uint32_t owner_gen) {
    int i;
    for (i = 0; i < SHM_MAX_GRANTS; ++i) {
        if (g_grants[i].used && g_grants[i].owner_id == owner_id &&
            g_grants[i].owner_gen == owner_gen)
            return i;
    }
    return -1;
}

static int shm_grant_acquire(uint32_t owner_id, uint32_t owner_gen) {
    int idx = shm_grant_index(owner_id, owner_gen);
    int i;
    if (idx >= 0)
        return idx;
    for (i = 0; i < SHM_MAX_GRANTS; ++i) {
        if (!g_grants[i].used) {
            g_grants[i].used = 1;
            g_grants[i].owner_id = owner_id;
            g_grants[i].owner_gen = owner_gen;
            g_grants[i].mask = 0;
            return i;
        }
    }
    return -1;
}

/* Purge every grant owned by (owner_id, owner_gen). */
static void shm_grant_drop(uint32_t owner_id, uint32_t owner_gen) {
    int i;
    for (i = 0; i < SHM_MAX_GRANTS; ++i) {
        if (g_grants[i].used && g_grants[i].owner_id == owner_id &&
            g_grants[i].owner_gen == owner_gen) {
            g_grants[i].used = 0;
        }
    }
}

/* Purge every grant (epoch adoption). */
static void shm_purge_all(void) {
    int i;
    for (i = 0; i < SHM_MAX_GRANTS; ++i) {
        g_grants[i].used = 0;
    }
}

static void shm_reply(uint32_t dest, struct ShmRpc *rep) {
    ipc_send(dest, MSG_TYPE_REPLY, rep, sizeof(*rep), 0);
}

int main(void) {
    int i;
    shm_assert_shape();
    for (i = 0; i < SHM_MAX_GRANTS; ++i) {
        g_grants[i].used = 0;
    }
    ipc_send(1, MSG_DAEMON_READY, NULL, 0, 0);

    static unsigned char rbuf[64];
    for (;;) {
        int rc = ipc_recv_timeout(rbuf, sizeof(rbuf), 0);
        if (rc < 0)
            continue; /* fail-closed: no reply on transport error */
        {
            struct ShmRpc req;
            struct ShmRpc rep;
            memset(&req, 0, sizeof(req));
            {
                unsigned long copy =
                    sizeof(req) < 48 ? sizeof(req) : 48;
                memcpy(&req, rbuf, copy);
            }
            if ((unsigned long)rc != req.op)
                continue; /* torn/stale payload: type must match body op */
            if (req.epoch > g_epoch) {
                /* Epoch increase: purge every grant. */
                shm_purge_all();
                g_epoch = req.epoch;
            }
            memset(&rep, 0, sizeof(rep));
            rep.op = req.op;
            rep.epoch = g_epoch;
            rep.owner_id = req.owner_id;
            rep.owner_gen = req.owner_gen;
            rep.ring_id = req.ring_id;
            rep.status = 0;
            switch (req.op) {
            case SHM_OP_BIND:
                /* Adopted above; the 48 B shape is the contract. */
                shm_reply(req.owner_id, &rep);
                break;
            case SHM_OP_GRANT: {
                if ((req.bitmask & ~0x0Fu) != 0) {
                    rep.status = -(int16_t)SHM_EINVAL;
                    shm_reply(req.owner_id, &rep);
                    break;
                }
                {
                    int idx = shm_grant_acquire(req.owner_id,
                                                req.owner_gen);
                    if (idx < 0) {
                        rep.status = -(int16_t)SHM_ENOSPC;
                        shm_reply(req.owner_id, &rep);
                        break;
                    }
                    g_grants[idx].mask = req.bitmask & 0x0Fu;
                    rep.bitmask = g_grants[idx].mask;
                    shm_reply(req.owner_id, &rep);
                }
                break;
            }
            case SHM_OP_RELEASE: {
                int idx = shm_grant_index(req.owner_id, req.owner_gen);
                if (idx >= 0) {
                    g_grants[idx].used = 0;
                }
                shm_reply(req.owner_id, &rep);
                break;
            }
            case SHM_OP_QUERY: {
                int idx = shm_grant_index(req.owner_id, req.owner_gen);
                if (idx < 0) {
                    rep.status = -(int16_t)SHM_ENOENT;
                    shm_reply(req.owner_id, &rep);
                    break;
                }
                rep.bitmask = g_grants[idx].mask;
                shm_reply(req.owner_id, &rep);
                break;
            }
            case SHM_OP_EPOCH:
                /* Adopted above; answer the epoch. */
                shm_reply(req.owner_id, &rep);
                break;
            case SHM_OP_OWNER_DEAD:
                /* One-way tombstone: purge, no reply. Unknown owner is a
                 * no-op (already purged by epoch or a prior drain). */
                shm_grant_drop(req.owner_id, req.owner_gen);
                break;
            case SHM_OP_LOOPBACK:
                rep.arg0 = req.arg0;
                shm_reply(req.owner_id, &rep);
                break;
            default:
                /* Unknown op on a reply path: typed error, never
                 * silence (the kernel burns its RPC guard waiting). */
                rep.status = -(int16_t)SHM_ENOSYS;
                shm_reply(req.owner_id, &rep);
                break;
            }
        }
    }
    return 0;
}
