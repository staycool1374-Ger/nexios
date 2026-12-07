/* Entropy externalization PD (issue #566, F13 strangler step a).
 *
 * Single-threaded seed server: one budget row per owner task, static seed
 * pool and owner table (INV: no allocation on RT paths). No locks (single
 * loop). No deadlines, so the main loop blocks forever (timeout 0) and is
 * purely message-woken.
 *
 * Split (D1/D3, mirrors docs/specs/entropy-srv.md): this PD owns the draw
 * decision, the per-owner budget and the seed material. The kernel keeps
 * the CSPRNG and the SMAP-guarded copy into the caller buffer, and mixes
 * every seed with a fresh kernel key (K ^ S) - a zeroed or hostile seed
 * degrades to a plain kernel stream, never weaker. The PD never sees a
 * caller pointer and never generates the returned bytes itself.
 *
 * Protocol (mirrors docs/specs/entropy-srv.md):
 * - BIND: validate the wire version, adopt newer epochs (purge all rows
 *   and the seed pool).
 * - DRAW: charge the owner's budget, hand out the next seed slot. When
 *   the pool is empty it is refilled with ONE self-call to GETRANDOM
 *   (the kernel recognises this PD and serves it from the CSPRNG without
 *   an RPC back into us).
 * - OWNER_DEAD: one-way (no reply), purge the owner's budget row.
 * - LOOPBACK: echo probe (wire/liveness self test).
 * - Unknown op on a reply path: typed -ENOSYS, never silence (the kernel
 *   burns its RPC guard waiting). Table full: -EAGAIN. Budget crossed:
 *   -EDQUOT.
 */

#include <stdint.h>
#include <unistd.h>
#include <string.h>
#include <syscall.h>
#include <ipc.h>

#define MSG_DAEMON_READY 0xF0000001
#define MSG_TYPE_REPLY 0xF0000002

/* Wire version (mirrors kernel kEntropyWireVersion). */
#define ENTROPY_WIRE_VERSION 1

/* Seed bytes per DRAW reply (mirrors kernel kEntropySeedBytes). */
#define ENTROPY_SEED_BYTES 32

/* Owner table bound (mirrors kernel CONFIG_ENTROPY_SRV_MAX_OWNERS, itself
 * CONFIG_MAX_TASKS (64); the kernel `#error`s if the two diverge, so this
 * pin must move in lockstep - the assert below traps a silent edit). */
#define ENTROPY_MAX_OWNERS 64

/* Seed pool depth (static, no allocation). */
#define ENTROPY_SEED_POOL 32

/* Per-owner budget per epoch in bytes (mirrors kernel
 * CONFIG_ENTROPY_SRV_OWNER_BUDGET_BYTES). */
#define ENTROPY_OWNER_BUDGET_BYTES (1ULL << 20)

/* Negative errno values used on the wire. */
#define ENTROPY_EAGAIN 11
#define ENTROPY_EINVAL 22
#define ENTROPY_ENOSYS 38
#define ENTROPY_EPROTO 71
#define ENTROPY_EDQUOT 122
#define ENTROPY_EIO 5

typedef enum {
    ENTROPY_OP_BIND = 0,
    ENTROPY_OP_DRAW = 1,
    ENTROPY_OP_OWNER_DEAD = 2,
    ENTROPY_OP_LOOPBACK = 3,
} entropy_srv_op_t;

struct EntropyRpc {
    uint8_t op;
    uint8_t flags;
    uint16_t rsvd;
    uint32_t epoch;
    uint32_t owner_id;
    uint32_t owner_gen;
    uint32_t arg0;
    int16_t status;
    uint16_t rsvd2;
    uint8_t seed[ENTROPY_SEED_BYTES];
};

struct EntropyOwner {
    uint32_t owner_id;
    uint32_t owner_gen;
    uint32_t used;
    unsigned long long bytes;
};

static unsigned char g_seeds[ENTROPY_SEED_POOL][ENTROPY_SEED_BYTES];
static unsigned char g_seed_used[ENTROPY_SEED_POOL];
static unsigned char g_pool_tmp[ENTROPY_SEED_POOL * ENTROPY_SEED_BYTES];
static struct EntropyOwner g_owners[ENTROPY_MAX_OWNERS];
static uint32_t g_epoch = 1;

static void entropy_assert_shape(void) {
    char check_wire[sizeof(struct EntropyRpc) == 56 ? 1 : -1];
    (void)check_wire;
    char check_wire_ceiling[sizeof(struct EntropyRpc) <= 64 ? 1 : -1];
    (void)check_wire_ceiling;
    char check_seed[ENTROPY_SEED_BYTES == 32 ? 1 : -1];
    (void)check_seed;
    char check_owners[ENTROPY_MAX_OWNERS == 64 ? 1 : -1];
    (void)check_owners;
    char check_version[ENTROPY_WIRE_VERSION == 1 ? 1 : -1];
    (void)check_version;
}

static int entropy_owner_index(uint32_t owner_id, uint32_t owner_gen) {
    int i;
    for (i = 0; i < ENTROPY_MAX_OWNERS; ++i) {
        if (g_owners[i].used && g_owners[i].owner_id == owner_id &&
            g_owners[i].owner_gen == owner_gen)
            return i;
    }
    return -1;
}

static int entropy_owner_acquire(uint32_t owner_id, uint32_t owner_gen) {
    int idx = entropy_owner_index(owner_id, owner_gen);
    int i;
    if (idx >= 0)
        return idx;
    for (i = 0; i < ENTROPY_MAX_OWNERS; ++i) {
        if (!g_owners[i].used) {
            g_owners[i].used = 1;
            g_owners[i].owner_id = owner_id;
            g_owners[i].owner_gen = owner_gen;
            g_owners[i].bytes = 0;
            return i;
        }
    }
    return -1;
}

/* Purge every row owned by (owner_id, owner_gen). */
static void entropy_purge_owner(uint32_t owner_id, uint32_t owner_gen) {
    int i;
    for (i = 0; i < ENTROPY_MAX_OWNERS; ++i) {
        if (g_owners[i].used && g_owners[i].owner_id == owner_id &&
            g_owners[i].owner_gen == owner_gen) {
            g_owners[i].used = 0;
        }
    }
}

/* Epoch increase: purge everything (rows + seed pool). */
static void entropy_purge_all(void) {
    int i;
    for (i = 0; i < ENTROPY_MAX_OWNERS; ++i)
        g_owners[i].used = 0;
    for (i = 0; i < ENTROPY_SEED_POOL; ++i)
        g_seed_used[i] = 0;
}

/* Refill the whole pool with ONE self-call to GETRANDOM. The kernel
 * recognises this PD (self leg) and serves it from the CSPRNG without an
 * RPC back into this loop.
 * @return 0 on success, -ENTROPY_EIO when the kernel refused. */
static int entropy_refill_pool(void) {
    long got = sys_getrandom(g_pool_tmp, sizeof(g_pool_tmp), 0);
    int i;
    if (got < 0 || (unsigned long)got != sizeof(g_pool_tmp))
        return -ENTROPY_EIO;
    for (i = 0; i < ENTROPY_SEED_POOL; ++i) {
        memcpy(g_seeds[i], g_pool_tmp + i * ENTROPY_SEED_BYTES,
               ENTROPY_SEED_BYTES);
        g_seed_used[i] = 0;
    }
    memset(g_pool_tmp, 0, sizeof(g_pool_tmp));
    return 0;
}

/* Take the next unused seed slot; -1 when the pool is exhausted. */
static int entropy_take_seed(unsigned char *out) {
    int i;
    for (i = 0; i < ENTROPY_SEED_POOL; ++i) {
        if (!g_seed_used[i]) {
            memcpy(out, g_seeds[i], ENTROPY_SEED_BYTES);
            memset(g_seeds[i], 0, ENTROPY_SEED_BYTES);
            g_seed_used[i] = 1;
            return i;
        }
    }
    return -1;
}

static void entropy_reply(uint32_t dest, struct EntropyRpc *rep) {
    ipc_send(dest, MSG_TYPE_REPLY, rep, sizeof(*rep), 0);
}

int main(void) {
    int i;
    entropy_assert_shape();
    for (i = 0; i < ENTROPY_MAX_OWNERS; ++i)
        g_owners[i].used = 0;
    for (i = 0; i < ENTROPY_SEED_POOL; ++i)
        g_seed_used[i] = 0;
    ipc_send(1, MSG_DAEMON_READY, 0, 0, 0);

    static unsigned char rbuf[64];
    for (;;) {
        int rc = ipc_recv_timeout(rbuf, sizeof(rbuf), 0);
        if (rc < 0)
            continue; /* fail-closed: no reply on transport error */
        {
            struct EntropyRpc req;
            struct EntropyRpc rep;
            memset(&req, 0, sizeof(req));
            {
                unsigned long copy =
                    sizeof(req) < sizeof(rbuf) ? sizeof(req) : sizeof(rbuf);
                memcpy(&req, rbuf, copy);
            }
            if ((unsigned long)rc != req.op)
                continue; /* torn/stale payload: type must match body op */
            if (req.epoch > g_epoch) {
                /* Epoch increase: purge everything (never rewind). */
                entropy_purge_all();
                g_epoch = req.epoch;
            }
            memset(&rep, 0, sizeof(rep));
            rep.op = req.op;
            rep.epoch = g_epoch;
            rep.owner_id = req.owner_id;
            rep.owner_gen = req.owner_gen;
            rep.status = 0;
            switch (req.op) {
            case ENTROPY_OP_BIND:
                if (req.arg0 != ENTROPY_WIRE_VERSION) {
                    rep.status = -(int16_t)ENTROPY_EPROTO;
                }
                rep.arg0 = ENTROPY_WIRE_VERSION;
                entropy_reply(req.owner_id, &rep);
                break;
            case ENTROPY_OP_DRAW: {
                int idx = entropy_owner_acquire(req.owner_id,
                                                req.owner_gen);
                int slot;
                if (idx < 0) {
                    rep.status = -(int16_t)ENTROPY_EAGAIN;
                    rep.arg0 = 0;
                    entropy_reply(req.owner_id, &rep);
                    break;
                }
                if (g_owners[idx].bytes + req.arg0 >
                    ENTROPY_OWNER_BUDGET_BYTES) {
                    rep.status = -(int16_t)ENTROPY_EDQUOT;
                    rep.arg0 = 0;
                    entropy_reply(req.owner_id, &rep);
                    break;
                }
                slot = entropy_take_seed(rep.seed);
                if (slot < 0) {
                    int refill = entropy_refill_pool();
                    if (refill < 0) {
                        rep.status = -(int16_t)ENTROPY_EIO;
                        rep.arg0 = 0;
                        entropy_reply(req.owner_id, &rep);
                        break;
                    }
                    (void)entropy_take_seed(rep.seed);
                }
                g_owners[idx].bytes += req.arg0;
                rep.arg0 = req.arg0;
                entropy_reply(req.owner_id, &rep);
                break;
            }
            case ENTROPY_OP_OWNER_DEAD:
                /* One-way tombstone: purge, no reply. Unknown owner is a
                 * no-op (already purged by epoch or a prior drain). */
                entropy_purge_owner(req.owner_id, req.owner_gen);
                break;
            case ENTROPY_OP_LOOPBACK:
                rep.arg0 = req.arg0;
                entropy_reply(req.owner_id, &rep);
                break;
            default:
                /* Unknown op on a reply path: typed error, never
                 * silence (the kernel burns its RPC guard waiting). */
                rep.status = -(int16_t)ENTROPY_ENOSYS;
                entropy_reply(req.owner_id, &rep);
                break;
            }
        }
    }
    return 0;
}
