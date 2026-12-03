#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <unistd.h>
#include <string.h>
#include <syscall.h>
#include <ipc.h>
#include "cap_broker_policy.h"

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
    char wire[sizeof(struct CapBrokerRpc) == 48 ? 1 : -1];
    char bits[CBP_MASK_KNOWN == 0x1Fu ? 1 : -1];
    char st[sizeof(((struct CapBrokerRpc *)0)->status) == 2 ? 1 : -1];
    (void)check;
    (void)wire;
    (void)bits;
    (void)st;
}

/* Step-a op codes are stable (issue #240 scope; no new op in #515 — the
 * SET/GET/CLEAR verbs already ride the RPC body, so the wire version
 * does not move). */
#define POLICY_SLOTS CBP_SLOTS
static struct CbpStore g_store;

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
        /* Publish gate (issue #515): the kernel fills its cache only on a
         * validated answer, so every reply echoes the request identity.
         * BIND/LOOPBACK send zeroed target fields, so their replies stay
         * zero there — the kernel ignores the echo for those ops. */
        rep.target_id = req.target_id;
        rep.target_gen = req.target_gen;
        (void)cbp_note_epoch(&g_store, req.epoch);
        switch (req.op) {
        case CAP_OP_BIND:
            rep.status = 0;
            break;
        case CAP_OP_LOOPBACK:
            rep.arg0 = req.arg0;
            rep.status = 0;
            break;
        case CAP_OP_SET_POLICY: {
            /* Two's-complement intent (issue #515): the kernel sign-extends
             * this 16-bit field, so a negated errno must be stored narrowed
             * from its signed value. */
            rep.status =
                (uint16_t)(int16_t)cbp_set(&g_store, req.target_id,
                                           req.target_gen, req.mask);
            break;
        }
        case CAP_OP_GET_POLICY: {
            uint32_t got = 0;
            int got_rc =
                cbp_get(&g_store, req.target_id, req.target_gen, &got);
            if (got_rc == 0) {
                rep.mask = got;
            }
            rep.status = (uint16_t)(int16_t)got_rc;
            break;
        }
        case CAP_OP_CLEAR_POLICY: {
            rep.status =
                (uint16_t)(int16_t)cbp_clear(&g_store, req.target_id);
            break;
        }
        default:
            /* Step-a diagnostic shape: policy stays kernel-side. */
            rep.status = (uint16_t)(int16_t)-38;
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
