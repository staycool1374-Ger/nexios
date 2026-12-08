/* Placement-policy PD (issue #568, F15 strangler step a).
 *
 * Single-threaded verdict server: one churn-budget row per owner task, a
 * compiled-in per-class envelope table and a static owner table (INV: no
 * allocation on RT paths). No locks (single loop). No deadlines, so the
 * main loop blocks forever (timeout 0) and is purely message-woken.
 *
 * Split (D1/D2, mirrors docs/specs/sched-policy-srv.md): this PD owns the
 * placement verdict only - cross-family placement authority, the per-class
 * mask envelope and the per-owner churn budget. The kernel keeps the
 * up-mask clamp, the user->CPU0 rule, the running-on-another-CPU refusal,
 * the Liu-Leyland admission arithmetic and the actual mutation. The PD is
 * verdict-only: it never sees a kernel pointer or a caller address, and a
 * hostile reply can only remove a placement change, never add authority.
 *
 * Protocol (mirrors docs/specs/sched-policy-srv.md):
 * - BIND: validate the wire version (requested_mask), echo it
 *   (granted_mask).
 * - LOOPBACK: echo requested_mask.
 * - PLACE: find/create the (owner_id, owner_gen) budget row, deny
 *   cross-family placement, deny past the move budget, else grant the
 *   class envelope as granted_mask.
 * - OWNER_DEAD: one-way (no reply), purge the owner's budget row.
 * - QUERY: return the envelope of target_class in granted_mask.
 * - Unknown op or a bad class: typed error, never silence (the kernel
 *   burns its RPC guard waiting).
 *
 * Every reply is sent to req.owner_id (never PID 1) and echoes op, epoch,
 * owner id+gen and target id+gen so the kernel can validate the identity.
 */

#include <stdint.h>
#include <unistd.h>
#include <string.h>
#include <syscall.h>
#include <ipc.h>

#define MSG_DAEMON_READY 0xF0000001
#define MSG_TYPE_REPLY 0xF0000002

/* Wire version (mirrors kernel kSchedPolicyWireVersion). */
#define SCHED_POLICY_WIRE_VERSION 1

/* Owner table bound (mirrors kernel CONFIG_SCHED_POLICY_SRV_MAX_OWNERS,
 * itself CONFIG_MAX_TASKS (64); the kernel `#error`s if the two diverge, so
 * this pin must move in lockstep - the assert below traps a silent edit). */
#define SCHED_POLICY_MAX_OWNERS 64

/* Placement classes (mirrors kernel SchedPolicyClass). */
#define SCHED_POLICY_MAX_CLASSES 4

/* Per-owner churn budget per epoch (mirrors kernel
 * CONFIG_SCHED_POLICY_SRV_OWNER_MOVE_BUDGET). */
#define SCHED_POLICY_OWNER_MOVE_BUDGET 64

#define SCHED_POLICY_CLASS_USER 0
#define SCHED_POLICY_CLASS_KERNEL_RT 1
#define SCHED_POLICY_CLASS_KERNEL 2
#define SCHED_POLICY_CLASS_PD 3

#define SCHED_POLICY_OP_BIND 0
#define SCHED_POLICY_OP_LOOPBACK 1
#define SCHED_POLICY_OP_PLACE 2
#define SCHED_POLICY_OP_OWNER_DEAD 3
#define SCHED_POLICY_OP_QUERY 4

#define SCHED_POLICY_REASON_NONE 0
#define SCHED_POLICY_REASON_CROSS_FAMILY 1
#define SCHED_POLICY_REASON_BUDGET 2
#define SCHED_POLICY_REASON_ENVELOPE 3
#define SCHED_POLICY_REASON_WIRE 4

/* Negative errno values used on the wire. */
#define SCHED_POLICY_EAGAIN 11
#define SCHED_POLICY_EINVAL 22
#define SCHED_POLICY_ENOSYS 38
#define SCHED_POLICY_EPROTO 71
#define SCHED_POLICY_EDQUOT 122
#define SCHED_POLICY_EIO 5

/* Byte-identical to the kernel SchedPolicyRpc (same order/widths, 48 B;
 * the kernel pins offsets 32/40 with static_asserts). */
struct sched_policy_rpc {
    uint8_t op;
    uint8_t flags;
    uint16_t rsvd;
    uint32_t epoch;
    uint32_t owner_id;
    uint32_t owner_gen;
    uint32_t target_id;
    uint32_t target_gen;
    uint32_t target_parent;
    uint8_t target_class;
    uint8_t deny_reason;
    int16_t status;
    uint64_t requested_mask;
    uint64_t granted_mask;
};

struct sched_policy_owner {
    uint32_t used;
    uint32_t owner_id;
    uint32_t owner_gen;
    uint32_t moves;
};

/* Class envelope: the mask ceiling the class may be placed within.
 * USER = CPU0 only (mirrors the shared-TSS rule the kernel also enforces;
 * declaring it here makes the policy explicit and lets a future policy
 * narrow it further). */
static const unsigned long long kEnvelope[SCHED_POLICY_MAX_CLASSES] = {
    0x1ULL, /* USER      */
    ~0ULL,  /* KERNEL_RT */
    ~0ULL,  /* KERNEL    */
    ~0ULL   /* PD        */
};

/* Cross-family placement (owner != target && owner != target parent) is
 * denied outright: today any user task may re-pin any task id. */
#define SCHED_POLICY_CROSS_ALLOWED 0

static struct sched_policy_owner g_owners[SCHED_POLICY_MAX_OWNERS];
static uint32_t g_epoch = 1;

static void sched_policy_assert_shape(void) {
    char check_wire[sizeof(struct sched_policy_rpc) == 48 ? 1 : -1];
    (void)check_wire;
    char check_wire_ceiling[sizeof(struct sched_policy_rpc) <= 64 ? 1 : -1];
    (void)check_wire_ceiling;
    char check_owners[SCHED_POLICY_MAX_OWNERS == 64 ? 1 : -1];
    (void)check_owners;
    char check_classes[SCHED_POLICY_MAX_CLASSES == 4 ? 1 : -1];
    (void)check_classes;
    char check_budget[SCHED_POLICY_OWNER_MOVE_BUDGET == 64 ? 1 : -1];
    (void)check_budget;
    char check_version[SCHED_POLICY_WIRE_VERSION == 1 ? 1 : -1];
    (void)check_version;
}

static void sched_policy_purge_all(void) {
    int i;
    for (i = 0; i < SCHED_POLICY_MAX_OWNERS; ++i)
        g_owners[i].used = 0;
}

static int sched_policy_owner_index(uint32_t owner_id, uint32_t owner_gen) {
    int i;
    for (i = 0; i < SCHED_POLICY_MAX_OWNERS; ++i) {
        if (g_owners[i].used && g_owners[i].owner_id == owner_id &&
            g_owners[i].owner_gen == owner_gen)
            return i;
    }
    return -1;
}

static int sched_policy_owner_acquire(uint32_t owner_id,
                                      uint32_t owner_gen) {
    int idx = sched_policy_owner_index(owner_id, owner_gen);
    int i;
    if (idx >= 0)
        return idx;
    for (i = 0; i < SCHED_POLICY_MAX_OWNERS; ++i) {
        if (!g_owners[i].used) {
            g_owners[i].used = 1;
            g_owners[i].owner_id = owner_id;
            g_owners[i].owner_gen = owner_gen;
            g_owners[i].moves = 0;
            return i;
        }
    }
    return -1;
}

/* Purge every row owned by (owner_id, owner_gen). */
static void sched_policy_purge_owner(uint32_t owner_id, uint32_t owner_gen) {
    int i;
    for (i = 0; i < SCHED_POLICY_MAX_OWNERS; ++i) {
        if (g_owners[i].used && g_owners[i].owner_id == owner_id &&
            g_owners[i].owner_gen == owner_gen) {
            g_owners[i].used = 0;
        }
    }
}

static void sched_policy_reply(uint32_t dest, struct sched_policy_rpc *rep) {
    ipc_send(dest, MSG_TYPE_REPLY, rep, sizeof(*rep), 0);
}

int main(void) {
    int i;
    sched_policy_assert_shape();
    for (i = 0; i < SCHED_POLICY_MAX_OWNERS; ++i)
        g_owners[i].used = 0;
    ipc_send(1, MSG_DAEMON_READY, 0, 0, 0);

    static unsigned char rbuf[64];
    for (;;) {
        int rc = ipc_recv_timeout(rbuf, sizeof(rbuf), 0);
        if (rc < 0)
            continue; /* fail-closed: no reply on transport error */
        {
            struct sched_policy_rpc req;
            struct sched_policy_rpc rep;
            memset(&req, 0, sizeof(req));
            {
                unsigned long copy = sizeof(req) < sizeof(rbuf)
                                         ? sizeof(req)
                                         : sizeof(rbuf);
                memcpy(&req, rbuf, copy);
            }
            if ((unsigned long)rc != req.op)
                continue; /* torn/stale payload: type must match body op */
            if (req.epoch > g_epoch) {
                /* Epoch increase: purge everything (never rewind). */
                sched_policy_purge_all();
                g_epoch = req.epoch;
            }
            memset(&rep, 0, sizeof(rep));
            rep.op = req.op;
            rep.epoch = g_epoch;
            rep.owner_id = req.owner_id;
            rep.owner_gen = req.owner_gen;
            rep.target_id = req.target_id;
            rep.target_gen = req.target_gen;
            rep.deny_reason = SCHED_POLICY_REASON_NONE;
            rep.status = 0;
            switch (req.op) {
            case SCHED_POLICY_OP_BIND:
                if (req.requested_mask != SCHED_POLICY_WIRE_VERSION) {
                    rep.status = -(int16_t)SCHED_POLICY_EPROTO;
                }
                rep.granted_mask = SCHED_POLICY_WIRE_VERSION;
                sched_policy_reply(req.owner_id, &rep);
                break;
            case SCHED_POLICY_OP_LOOPBACK:
                rep.granted_mask = req.requested_mask;
                sched_policy_reply(req.owner_id, &rep);
                break;
            case SCHED_POLICY_OP_PLACE: {
                int idx;
                if (req.target_class >= SCHED_POLICY_MAX_CLASSES) {
                    rep.status = -(int16_t)SCHED_POLICY_EPROTO;
                    rep.deny_reason = SCHED_POLICY_REASON_WIRE;
                    rep.granted_mask = 0;
                    sched_policy_reply(req.owner_id, &rep);
                    break;
                }
                idx = sched_policy_owner_acquire(req.owner_id,
                                                 req.owner_gen);
                if (idx < 0) {
                    rep.status = -(int16_t)SCHED_POLICY_EAGAIN;
                    rep.granted_mask = 0;
                    sched_policy_reply(req.owner_id, &rep);
                    break;
                }
                if (!SCHED_POLICY_CROSS_ALLOWED &&
                    req.owner_id != req.target_id &&
                    req.owner_id != req.target_parent) {
                    rep.status = -(int16_t)SCHED_POLICY_EDQUOT;
                    rep.deny_reason = SCHED_POLICY_REASON_CROSS_FAMILY;
                    rep.granted_mask = 0;
                    sched_policy_reply(req.owner_id, &rep);
                    break;
                }
                if (g_owners[idx].moves + 1 >
                    SCHED_POLICY_OWNER_MOVE_BUDGET) {
                    rep.status = -(int16_t)SCHED_POLICY_EDQUOT;
                    rep.deny_reason = SCHED_POLICY_REASON_BUDGET;
                    rep.granted_mask = 0;
                    sched_policy_reply(req.owner_id, &rep);
                    break;
                }
                g_owners[idx].moves++;
                rep.granted_mask = kEnvelope[req.target_class];
                rep.deny_reason = SCHED_POLICY_REASON_NONE;
                sched_policy_reply(req.owner_id, &rep);
                break;
            }
            case SCHED_POLICY_OP_OWNER_DEAD:
                /* One-way tombstone: purge, no reply. Unknown owner is a
                 * no-op (already purged by epoch or a prior drain). */
                sched_policy_purge_owner(req.owner_id, req.owner_gen);
                break;
            case SCHED_POLICY_OP_QUERY:
                rep.granted_mask =
                    kEnvelope[req.target_class < SCHED_POLICY_MAX_CLASSES
                                  ? req.target_class
                                  : 0];
                sched_policy_reply(req.owner_id, &rep);
                break;
            default:
                /* Unknown op on a reply path: typed error, never
                 * silence (the kernel burns its RPC guard waiting). */
                rep.status = -(int16_t)SCHED_POLICY_ENOSYS;
                sched_policy_reply(req.owner_id, &rep);
                break;
            }
        }
    }
    return 0;
}
