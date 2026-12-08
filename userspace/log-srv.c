/* Log-sink PD (issue #51, strangler step a; completed by issue #569, F16).
 *
 * Single-threaded sink/mirror server: a static record mirror, a compiled-in
 * read-window table and a static reply buffer (INV: no allocation on RT
 * paths). No locks (single loop). No deadlines, so the main loop blocks
 * forever (timeout 0) and is purely message-woken.
 *
 * Split (D1, mirrors docs/specs/log-srv.md): this PD owns the record mirror,
 * the read verdict and the meter/drop policy. The kernel keeps the
 * DmesgService/KlogService rings, the renderer, the SMAP-guarded user copy,
 * the clear arm and the panic raw path - the PD is a sink and mirror, never
 * the source of truth for diagnostics. It never sees a caller pointer and
 * never writes a caller buffer.
 *
 * Protocol (wire v2, mirrors docs/specs/log-srv.md):
 * - BIND: validate the wire version (arg0), echo it.
 * - LOOPBACK: echo arg0.
 * - METER: compact counter tuple in arg0/seq/tick/err_code.
 * - INJECT_DROP: counted diagnostic drop.
 * - KLOG_VERDICT: per-owner read window verdict (arg0 = admitted bytes).
 * - SINK_PUSH: one record chunk into the mirror (one-way, no reply).
 * - SINK_DRAIN: one mirrored record chunk at the seq cursor.
 * - OWNER_DEAD: one-way (no reply), purge the owner's window row.
 * - Unknown op on a reply path: typed -ENOSYS, never silence (the kernel
 *   burns its RPC guard waiting).
 *
 * Every reply is sent to req.owner_id (never PID 1) and echoes op, epoch and
 * owner id+gen so the kernel can validate the identity.
 */

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <unistd.h>
#include <string.h>
#include <syscall.h>
#include <ipc.h>

#define MSG_DAEMON_READY 0xF0000001
#define MSG_TYPE_REPLY 0xF0000002

/* Wire version (mirrors kernel kLogSrvWireVersion). Bump both sides in one
 * commit - the static_asserts below and the host parity test are the stop
 * for a silent mirror drift. */
#define LOG_WIRE_VERSION 2

/* Text bytes per chunk and chunks per record (mirrors kernel
 * kLogTextChunkBytes / kLogRecordChunks). */
#define LOG_TEXT_CHUNK_BYTES 28
#define LOG_RECORD_CHUNKS 4

/* Mirror capacity in bytes (mirrors kernel CONFIG_LOG_SRV_MIRROR_BYTES);
 * one 64 B slot per wire message. */
#define LOG_MIRROR_BYTES 8192
#define LOG_MIRROR_SLOTS (LOG_MIRROR_BYTES / 64)

/* Read policy (mirrors kernel CONFIG_LOG_SRV_READ_WINDOW_BYTES and the
 * owner-table bound CONFIG_LOG_SRV_MAX_OWNERS = CONFIG_MAX_TASKS = 64). */
#define LOG_READ_WINDOW_BYTES 65536
#define LOG_MAX_OWNERS 64
#define LOG_READS_PER_EPOCH 64

/* LogRpc::flags bits (mirrors kernel LogFlags). */
#define LOG_FLAG_LAST_CHUNK 0x01
#define LOG_FLAG_TRUNCATED 0x02
#define LOG_FLAG_DEGRADED 0x04

typedef enum {
    LOG_OP_BIND = 0,
    LOG_OP_SINK_PUSH = 1,
    LOG_OP_SINK_DRAIN = 2,
    LOG_OP_METER = 3,
    LOG_OP_INJECT_DROP = 4,
    LOG_OP_KLOG_VERDICT = 5,
    LOG_OP_LOOPBACK = 6,
    LOG_OP_OWNER_DEAD = 7,
} log_srv_op_t;

/* Negative errno values used on the wire. */
#define LOG_EAGAIN 11
#define LOG_EINVAL 22
#define LOG_ENOSYS 38
#define LOG_EPROTO 71
#define LOG_EDQUOT 122
#define LOG_EIO 5

/* Byte-identical to the kernel LogRpc v2 (same order/widths, 64 B; the
 * kernel pins offsets 20/24/30/36 with static_asserts). */
struct LogRpc {
    uint32_t epoch;
    uint32_t owner_id;
    uint32_t owner_gen;
    uint32_t seq;
    uint32_t tick;
    uint32_t arg0;
    uint32_t err_code;
    int16_t status;
    uint8_t op;
    uint8_t flags;
    uint8_t subsys;
    uint8_t severity;
    uint8_t chunk_index;
    uint8_t text_len;
    char text[LOG_TEXT_CHUNK_BYTES];
};

/* One owner's read window for the current epoch. */
struct log_owner {
    uint32_t used;
    uint32_t owner_id;
    uint32_t owner_gen;
    uint32_t reads;
};

/* One mirrored record chunk. */
struct log_slot {
    uint32_t tick;
    uint32_t err_code;
    uint8_t flags;
    uint8_t subsys;
    uint8_t severity;
    uint8_t chunk_index;
    uint8_t text_len;
    char text[LOG_TEXT_CHUNK_BYTES];
};

static struct log_owner g_owners[LOG_MAX_OWNERS];
static struct log_slot g_mirror[LOG_MIRROR_SLOTS];
static uint32_t g_mirror_head;   /* absolute index of the oldest slot */
static uint32_t g_mirror_count;
static uint32_t g_mirror_dropped;
static uint32_t g_mirror_partials;
/* In-progress record staging (chunks arrive one message at a time). */
static struct log_slot g_stage[LOG_RECORD_CHUNKS];
static uint32_t g_stage_count;
static uint32_t g_stage_seq;
static uint32_t g_epoch = 1;
static unsigned long g_dropped;

static void log_assert_shape(void) {
    char check_wire[sizeof(struct LogRpc) == 64 ? 1 : -1];
    (void)check_wire;
    char check_wire_ceiling[sizeof(struct LogRpc) <= 64 ? 1 : -1];
    (void)check_wire_ceiling;
    char check_arg0[offsetof(struct LogRpc, arg0) == 20 ? 1 : -1];
    (void)check_arg0;
    char check_err[offsetof(struct LogRpc, err_code) == 24 ? 1 : -1];
    (void)check_err;
    char check_op[offsetof(struct LogRpc, op) == 30 ? 1 : -1];
    (void)check_op;
    char check_text[offsetof(struct LogRpc, text) == 36 ? 1 : -1];
    (void)check_text;
    char check_version[LOG_WIRE_VERSION == 2 ? 1 : -1];
    (void)check_version;
    char check_chunks[LOG_RECORD_CHUNKS * LOG_TEXT_CHUNK_BYTES >= 96 ? 1
                                                                    : -1];
    (void)check_chunks;
    char check_slots[LOG_MIRROR_SLOTS >= 2 ? 1 : -1];
    (void)check_slots;
}

static void log_reply(uint32_t dest, struct LogRpc *rep) {
    ipc_send(dest, MSG_TYPE_REPLY, rep, sizeof(*rep), 0);
}

/* Epoch increase: wipe the tables and the mirror (never rewind on a stale
 * request). A PD restart loses the mirrored records - the kernel counts
 * that as mirror_gap, not as a ring loss. */
static void log_adopt_epoch(uint32_t epoch) {
    int i;
    if (epoch <= g_epoch)
        return;
    for (i = 0; i < LOG_MAX_OWNERS; ++i)
        g_owners[i].used = 0;
    g_mirror_head = 0;
    g_mirror_count = 0;
    g_stage_count = 0;
    g_stage_seq = 0;
    g_epoch = epoch;
}

static int log_owner_acquire(uint32_t owner_id, uint32_t owner_gen) {
    int i;
    for (i = 0; i < LOG_MAX_OWNERS; ++i) {
        if (g_owners[i].used && g_owners[i].owner_id == owner_id &&
            g_owners[i].owner_gen == owner_gen)
            return i;
    }
    for (i = 0; i < LOG_MAX_OWNERS; ++i) {
        if (!g_owners[i].used) {
            g_owners[i].used = 1;
            g_owners[i].owner_id = owner_id;
            g_owners[i].owner_gen = owner_gen;
            g_owners[i].reads = 0;
            return i;
        }
    }
    return -1;
}

/* Purge every row owned by (owner_id, owner_gen). */
static void log_purge_owner(uint32_t owner_id, uint32_t owner_gen) {
    int i;
    for (i = 0; i < LOG_MAX_OWNERS; ++i) {
        if (g_owners[i].used && g_owners[i].owner_id == owner_id &&
            g_owners[i].owner_gen == owner_gen)
            g_owners[i].used = 0;
    }
}

/* Append one chunk to the mirror ring; drop-oldest when full. */
static void log_mirror_append(const struct log_slot *slot) {
    uint32_t index;
    if (g_mirror_count == LOG_MIRROR_SLOTS) {
        g_mirror_head = (g_mirror_head + 1) % LOG_MIRROR_SLOTS;
        g_mirror_count--;
        g_mirror_dropped++;
    }
    index = (g_mirror_head + g_mirror_count) % LOG_MIRROR_SLOTS;
    g_mirror[index] = *slot;
    g_mirror_count++;
}

/* Commit the staged record into the mirror. */
static void log_stage_commit(void) {
    uint32_t i;
    for (i = 0; i < g_stage_count; ++i) {
        if (i + 1 == g_stage_count)
            g_stage[i].flags |= LOG_FLAG_LAST_CHUNK;
        log_mirror_append(&g_stage[i]);
    }
    g_stage_count = 0;
}

/* Discard the staged partial record (counted: it can never be drained). */
static void log_stage_discard(void) {
    if (g_stage_count != 0)
        g_mirror_partials++;
    g_stage_count = 0;
}

/* Reassemble one pushed chunk by (seq, chunk_index). */
static void log_sink_push(const struct LogRpc *req) {
    if (req->seq != g_stage_seq) {
        log_stage_discard();
        g_stage_seq = req->seq;
    }
    if (req->chunk_index != g_stage_count ||
        g_stage_count >= LOG_RECORD_CHUNKS) {
        /* Gap, duplicate or torn chunk: the partial record is unusable. */
        log_stage_discard();
        if (req->chunk_index != 0)
            return;
    }
    {
        struct log_slot *slot = &g_stage[g_stage_count];
        uint32_t len = req->text_len;
        if (len > LOG_TEXT_CHUNK_BYTES)
            len = LOG_TEXT_CHUNK_BYTES;
        slot->tick = req->tick;
        slot->err_code = req->err_code;
        slot->flags = req->flags;
        slot->subsys = req->subsys;
        slot->severity = req->severity;
        slot->chunk_index = req->chunk_index;
        slot->text_len = (uint8_t)len;
        memcpy(slot->text, req->text, len);
        g_stage_count++;
    }
    if ((req->flags & LOG_FLAG_LAST_CHUNK) != 0)
        log_stage_commit();
}

int main(void) {
    int i;
    log_assert_shape();
    for (i = 0; i < LOG_MAX_OWNERS; ++i)
        g_owners[i].used = 0;
    (void)getpid();
    ipc_send(1, MSG_DAEMON_READY, NULL, 0, 0);

    static unsigned char rbuf[64];
    for (;;) {
        int rc = ipc_recv_timeout(rbuf, sizeof(rbuf), 0);
        struct LogRpc req;
        struct LogRpc rep;
        unsigned long copy;
        if (rc < 0)
            continue; /* fail-closed: no reply on transport error */
        memset(&req, 0, sizeof(req));
        copy = sizeof(req) < sizeof(rbuf) ? sizeof(req) : sizeof(rbuf);
        memcpy(&req, rbuf, copy);
        if ((unsigned long)rc != req.op)
            continue; /* torn/stale payload: type must match body op */
        log_adopt_epoch(req.epoch);
        memset(&rep, 0, sizeof(rep));
        rep.op = req.op;
        rep.epoch = g_epoch;
        rep.owner_id = req.owner_id;
        rep.owner_gen = req.owner_gen;
        switch (req.op) {
        case LOG_OP_BIND:
            if (req.arg0 != LOG_WIRE_VERSION)
                rep.status = -(int16_t)LOG_EPROTO;
            rep.arg0 = LOG_WIRE_VERSION;
            log_reply(req.owner_id, &rep);
            break;
        case LOG_OP_LOOPBACK:
            rep.arg0 = req.arg0;
            log_reply(req.owner_id, &rep);
            break;
        case LOG_OP_METER:
            /* Compact tuple: records / dropped / partials / next cursor. */
            rep.arg0 = g_mirror_count;
            rep.seq = g_mirror_dropped;
            rep.tick = g_mirror_partials;
            rep.err_code = g_mirror_head + g_mirror_count;
            log_reply(req.owner_id, &rep);
            break;
        case LOG_OP_INJECT_DROP:
            ++g_dropped;
            log_reply(req.owner_id, &rep);
            break;
        case LOG_OP_KLOG_VERDICT: {
            int idx;
            if (req.arg0 == 0) {
                rep.status = -(int16_t)LOG_EINVAL;
                log_reply(req.owner_id, &rep);
                break;
            }
            idx = log_owner_acquire(req.owner_id, req.owner_gen);
            if (idx < 0) {
                rep.status = -(int16_t)LOG_EAGAIN;
                rep.arg0 = 0;
                log_reply(req.owner_id, &rep);
                break;
            }
            if (g_owners[idx].reads >= LOG_READS_PER_EPOCH) {
                rep.status = -(int16_t)LOG_EDQUOT;
                rep.arg0 = 0;
                log_reply(req.owner_id, &rep);
                break;
            }
            g_owners[idx].reads++;
            rep.arg0 = req.arg0 > LOG_READ_WINDOW_BYTES
                           ? LOG_READ_WINDOW_BYTES
                           : req.arg0;
            log_reply(req.owner_id, &rep);
            break;
        }
        case LOG_OP_SINK_PUSH:
            /* One-way by contract: no reply, ever (a reply would pollute
             * the sender's queue - the kernel never waits for it). */
            log_sink_push(&req);
            break;
        case LOG_OP_SINK_DRAIN: {
            uint32_t cursor = req.seq;
            uint32_t tail = g_mirror_head + g_mirror_count;
            const struct log_slot *slot;
            if (cursor < g_mirror_head)
                cursor = g_mirror_head; /* client fell behind: skip */
            if (cursor >= tail) {
                rep.status = -(int16_t)LOG_EAGAIN;
                rep.arg0 = cursor;
                log_reply(req.owner_id, &rep);
                break;
            }
            slot = &g_mirror[cursor % LOG_MIRROR_SLOTS];
            rep.seq = cursor;
            rep.tick = slot->tick;
            rep.err_code = slot->err_code;
            rep.subsys = slot->subsys;
            rep.severity = slot->severity;
            rep.chunk_index = slot->chunk_index;
            rep.text_len = slot->text_len;
            rep.flags = slot->flags;
            memcpy(rep.text, slot->text, sizeof(rep.text));
            rep.arg0 = cursor + 1;
            log_reply(req.owner_id, &rep);
            break;
        }
        case LOG_OP_OWNER_DEAD:
            /* One-way tombstone: purge, no reply. Unknown owner is a
             * no-op (already purged by epoch or a prior drain). */
            log_purge_owner(req.owner_id, req.owner_gen);
            break;
        default:
            /* Unknown op: typed error, never silence. */
            rep.status = -(int16_t)LOG_ENOSYS;
            log_reply(req.owner_id, &rep);
            break;
        }
    }
    return 0;
}
