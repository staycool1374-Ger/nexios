#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <unistd.h>
#include <string.h>
#include <syscall.h>
#include <ipc.h>

#define MSG_DAEMON_READY 0xF0000001
#define MSG_TYPE_REPLY 0xF0000002

typedef enum {
    CAP_OP_BIND = 0,
    CAP_OP_LOOPBACK = 1,
    CAP_OP_SET_POLICY = 2,
    CAP_OP_GET_POLICY = 3,
    CAP_OP_CLEAR_POLICY = 4,
} cap_broker_op_t;

struct CapBrokerRpc {
    uint8_t op;
    uint8_t flags;
    uint16_t rsvd;
    uint32_t epoch;
    uint32_t owner_id;
    uint32_t owner_gen;
    uint64_t target_id;
    uint32_t mask;
    uint32_t target_gen;
    uint64_t arg0;
    uint16_t status_op;
    uint16_t status;
    uint32_t rsvd3;
};

static void cap_assert_shape(void) {
    char check[sizeof(struct CapBrokerRpc) <= 48 ? 1 : -1];
    (void)check;
}

/* M5 policy store (issue #515): 32 bounded entries. (id, gen) addressed;
 * a generation mismatch reads as absent; a full store refuses with
 * -ENOSPC; CLEAR is idempotent. A request epoch below the last-seen
 * epoch purges everything first (restart invalidation). */
#define POLICY_SLOTS 32
struct PolicyEntry {
    uint64_t target_id;
    uint32_t target_gen;
    uint32_t mask;
    uint8_t valid;
};
static struct PolicyEntry g_policy[POLICY_SLOTS];
static uint32_t g_last_epoch;

int main(void) {
    cap_assert_shape();
    (void)getpid();
    ipc_send(1, MSG_DAEMON_READY, NULL, 0, 0);

    static unsigned char rbuf[64];
    for (;;) {
        int rc = ipc_recv(rbuf, sizeof(rbuf));
        if (rc < 0)
            continue;
        struct CapBrokerRpc req;
        memset(&req, 0, sizeof(req));
        unsigned long copy = sizeof(req) < 48 ? sizeof(req) : 48;
        memcpy(&req, rbuf, copy);
        if ((unsigned long)rc != req.op)
            continue; // torn/stale payload: kernel type must match body op

        struct CapBrokerRpc rep;
        memset(&rep, 0, sizeof(rep));
        rep.op = req.op;
        rep.epoch = req.epoch;
        rep.owner_id = req.owner_id;
        rep.owner_gen = req.owner_gen;
        rep.status_op = (uint16_t)req.op;
        if (req.epoch < g_last_epoch) {
            unsigned i;
            for (i = 0; i < POLICY_SLOTS; ++i)
                g_policy[i].valid = 0;
        }
        g_last_epoch = req.epoch;
        switch (req.op) {
        case CAP_OP_BIND:
            rep.status = 0;
            break;
        case CAP_OP_LOOPBACK:
            rep.arg0 = req.arg0;
            rep.status = 0;
            break;
        case CAP_OP_SET_POLICY: {
            unsigned i, free_slot = POLICY_SLOTS;
            rep.status = (uint16_t)(uint16_t)-28; /* -ENOSPC */
            for (i = 0; i < POLICY_SLOTS; ++i) {
                if (g_policy[i].valid &&
                    g_policy[i].target_id == req.target_id) {
                    g_policy[i].target_gen = req.target_gen;
                    g_policy[i].mask = req.mask;
                    rep.status = 0;
                    break;
                }
                if (!g_policy[i].valid && free_slot == POLICY_SLOTS)
                    free_slot = i;
            }
            if (rep.status != 0 && free_slot != POLICY_SLOTS) {
                g_policy[free_slot].target_id = req.target_id;
                g_policy[free_slot].target_gen = req.target_gen;
                g_policy[free_slot].mask = req.mask;
                g_policy[free_slot].valid = 1;
                rep.status = 0;
            }
            break;
        }
        case CAP_OP_GET_POLICY: {
            unsigned i;
            rep.status = (uint16_t)(uint16_t)-2; /* -ENOENT */
            for (i = 0; i < POLICY_SLOTS; ++i) {
                if (g_policy[i].valid &&
                    g_policy[i].target_id == req.target_id &&
                    g_policy[i].target_gen == req.target_gen) {
                    rep.mask = g_policy[i].mask;
                    rep.status = 0;
                    break;
                }
            }
            break;
        }
        case CAP_OP_CLEAR_POLICY: {
            unsigned i;
            for (i = 0; i < POLICY_SLOTS; ++i) {
                if (g_policy[i].valid &&
                    g_policy[i].target_id == req.target_id)
                    g_policy[i].valid = 0;
            }
            rep.status = 0;
            break;
        }
        default:
            /* Step-a diagnostic shape: policy stays kernel-side. */
            rep.status = (uint16_t)(uint16_t)-38;
            break;
        }
        // Reply to the requester (owner_id carried in the RPC body):
        // send_sync_bounded waits on the REQUESTER's own queue with a
        // sender match, so a reply addressed to PID 1 (init) is a dead
        // letter and every RPC times out (issue #51 step-b evidence).
        // Mirrors the iocd args[0] requester convention (issue #441).
        ipc_send(req.owner_id, MSG_TYPE_REPLY, &rep, sizeof(rep), 0);
    }
    return 0;
}
