/* Userspace frame/region manager PD (WP2 Stage B / #811 B2, design #193).
 *
 * Static tables only (zero heap, no SYS_BRK), BIND_CAP descriptor intake
 * (map page + client CNode caps), 48 B MemRpc dispatch.  B2 enables the
 * Q-4=B reclaim path: the read-only MemMapPage v2 descriptor tail is drained
 * on doorbell wake (Notify pulse, zero IPC-queue delta) into holes[4],
 * quarantine[4] and unclaimed[4]; FREE folds a matching receipt into the
 * region watermark/hole remainders and releases the client's budget charge.
 * BUDGET_SET stays MEM_ERR_POLICY and C1-only ops stay typed-deny.
 * Fail-closed on a broken map page or identity mismatch; replies go to the
 * masked kernel-stamped requester, never to the payload owner_id.
 */

#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <syscall.h>
#include <ipc.h>
#include "driver_pd.h"

#define MSG_TYPE_REPLY 0xF0000002

#define MEM_MGR_MAX_CLIENTS 16
#define MEM_MGR_MAX_CLIENT_CNODES 16
#define MEM_MGR_MAX_REGIONS 48
#define MEM_MGR_MAX_RUNS 32
#define MEM_MGR_MAX_GRANTS 64
#define MEM_MGR_MAX_ENTRIES 64
#define MEM_MGR_MAX_HOLES 4
#define MEM_MGR_MAX_QUARANTINE 4
#define MEM_MGR_UNCLAIMED 4
#define MEM_GIFT_RING_CAP 12
#define MEM_ORIGIN_CLIENT 0U
#define MEM_ORIGIN_DEATH 1U
#define MEM_PRESSURE_PULSE_BASE 0x4D454D5000000000ULL
#define MEM_PRESSURE_DRY_REASON 8U
#define MEM_MGR_DRAIN_ACK_REASON 9U
#define MEM_MGR_PRESSURE_BADGE 0x4D02U /* composed MEM_PRESSURE_EP badge */
#define MEM_MGR_CLIENT_BUDGET_PAGES 64U
#define MEM_MGR_PAGE_SIZE 4096ULL
#define MEM_MGR_ENTRY_STRIDE 32U
#define MEM_MAP_MAGIC 0x4D454D52UL

#define MEM_OP_BIND 0
#define MEM_OP_ALLOC 1
#define MEM_OP_FREE 2
#define MEM_OP_RETYPE_REQUEST 3
#define MEM_OP_GRANT 4
#define MEM_OP_STATS 5
#define MEM_OP_BUDGET_SET 6
#define MEM_OP_BREAK 7
#define MEM_OP_UNPIN 8
#define MEM_OP_PURGE_EPOCH 9

#define MEM_ERR_OK 0
#define MEM_ERR_EXHAUSTED 1
#define MEM_ERR_BUDGET 2
#define MEM_ERR_FRAGMENTED 3
#define MEM_ERR_GRANTS_FULL 4
#define MEM_ERR_CSLOT 5
#define MEM_ERR_UNTYPED_FULL 6
#define MEM_ERR_QUOTA 7
#define MEM_ERR_PINNED 8
#define MEM_ERR_NOT_YOURS 9
#define MEM_ERR_NO_TARGET 10
#define MEM_ERR_BUSY 11
#define MEM_ERR_POLICY 12
#define MEM_ERR_FAILSAFE 13
#define MEM_ERR_UNSUPPORTED 14
#define MEM_ERR_NO_RECEIPT 15
#define MEM_ERR_STALE_RECEIPT 16
#define MEM_ERR_IDENTITY 17
#define MEM_ERR_STALE_EPOCH 18
#define MEM_ERR_TARGET_UNSUPPORTED 19
#define MEM_ERR_SIZE_MISMATCH 20
#define MEM_ERR_RANGE_EXCEEDED 21
#define MEM_ERR_DEPTH_EXCEEDED 22
#define MEM_ERR_TIMEOUT 23
#define MEM_ERR_PEER_DIED 24

#define MEM_KERNEL_ORIGIN_BIT (1ULL << 63)
#define MEM_SENDER_ID_MASK (~MEM_KERNEL_ORIGIN_BIT)

#define MEM_FLAG_PINNED (1u << 1)

struct MemRpc {
    uint8_t op;
    uint8_t flags;
    uint16_t pages;
    uint32_t epoch;
    uint32_t owner_id;
    uint32_t owner_gen;
    uint64_t handle;
    uint64_t phys;
    uint64_t arg;
    int16_t status;
    uint16_t obj_kind;
    uint32_t rsvd;
};

struct MemMapEntry {
    uint64_t phys;
    uint64_t pages;
    uint64_t handle;
    uint32_t slot;
    uint32_t gen;
};

struct MemGiftDesc {
    uint64_t receipt;
    uint64_t handle;
    uint32_t origin;
    uint32_t client_id;
};

struct MemMapPage {
    uint32_t magic;
    uint32_t runs_total;
    uint32_t runs_capped;
    uint64_t pages_handed;
    uint64_t pages_retained;
    uint64_t reserved_pages;
    int32_t handover_result;
    uint32_t return_doorbell_slot;
    uint32_t entry_stride;
    struct MemMapEntry entries[MEM_MGR_MAX_ENTRIES];
    uint32_t gift_head;
    uint32_t gift_tail;
    uint32_t gift_count;
    struct MemGiftDesc gifts[12];
};

struct RegionRec {
    uint64_t phys;
    uint64_t pages;
    uint64_t handle;
    uint32_t slot;
    uint32_t gen;
    uint64_t used_pages;
};

struct ClientRec {
    uint32_t pid;
    uint32_t used;
    uint32_t budget_pages;
    uint32_t used_pages;
};

struct GrantRec {
    uint64_t handle;
    uint64_t phys;
    uint64_t pages;
    uint32_t owner_id;
    uint32_t owner_gen;
    uint32_t used;
    uint32_t pinned;
};

static struct RegionRec g_regions[MEM_MGR_MAX_REGIONS];
static struct ClientRec g_clients[MEM_MGR_MAX_CLIENTS];
static struct GrantRec g_grants[MEM_MGR_MAX_GRANTS];
static uint32_t g_region_count;
static uint32_t g_client_count;
static uint32_t g_grant_count;
static uint32_t g_grant_seq;
static uint64_t g_total_pages;
static uint64_t g_used_pages;
static struct MemMapPage *g_map;
static uint64_t g_map_handle;
static uintptr_t g_map_va;
static uint32_t g_map_ready;

struct HoleRec {
    uint64_t phys;
    uint64_t pages;
    uint32_t used;
};

struct GiftRec {
    uint64_t receipt;
    uint64_t handle;
    uint32_t origin;
    uint32_t client_id;
    uint32_t used;
};

static struct HoleRec g_holes[MEM_MGR_MAX_HOLES];
static struct GiftRec g_quarantine[MEM_MGR_MAX_QUARANTINE];
static struct GiftRec g_unclaimed[MEM_MGR_UNCLAIMED];
static uint64_t g_folded[MEM_GIFT_RING_CAP];
static uint32_t g_hole_count;
static uint32_t g_quarantine_count;
static uint32_t g_folded_count;
static uint32_t g_folded_cursor;
static uint32_t g_gift_cursor;
static uint32_t g_gift_epoch;
static uint32_t g_gift_tail_seen;
static uint32_t g_gift_acked_tail;
static uint64_t g_fold_gen;
static uint32_t g_dry_latched;

static void mem_shape_check(void) {
    char wire[sizeof(struct MemRpc) == 48 ? 1 : -1];
    char entry[sizeof(struct MemMapEntry) == 32 ? 1 : -1];
    char gift[sizeof(struct MemGiftDesc) == 24 ? 1 : -1];
    char page[sizeof(struct MemMapPage) <= MEM_MGR_PAGE_SIZE ? 1 : -1];
    (void)wire;
    (void)entry;
    (void)gift;
    (void)page;
}

void *_sbrk(long increment) {
    (void)increment;
    return (void *)-1;
}

static int map_header_ok(void) {
    uint32_t magic;
    uint32_t runs;
    if (!g_map)
        return 0;
    magic = __atomic_load_n(&g_map->magic, __ATOMIC_ACQUIRE);
    if (magic != MEM_MAP_MAGIC)
        return 0;
    if (g_map->entry_stride != MEM_MGR_ENTRY_STRIDE)
        return 0;
    if (g_map->handover_result != 0)
        return 0;
    runs = g_map->runs_total;
    if (runs == 0 || runs > MEM_MGR_MAX_RUNS || runs > MEM_MGR_MAX_REGIONS)
        return 0;
    return 1;
}

static int map_load(void) {
    uint32_t i;
    uint32_t runs;
    if (!map_header_ok())
        return 0;
    runs = g_map->runs_total;
    g_region_count = 0;
    g_total_pages = 0;
    g_used_pages = 0;
    for (i = 0; i < runs; ++i) {
        struct MemMapEntry e = g_map->entries[i];
        if (e.phys == 0 || e.pages == 0 || e.handle == 0) {
            g_map_ready = 0;
            return 0;
        }
        g_regions[i].phys = e.phys;
        g_regions[i].pages = e.pages;
        g_regions[i].handle = e.handle;
        g_regions[i].slot = e.slot;
        g_regions[i].gen = e.gen;
        g_regions[i].used_pages = 0;
        g_total_pages += e.pages;
        g_region_count = i + 1;
    }
    g_map_ready = 1;
    return 1;
}

/* B2 step 13: one latched supervisor dry pulse at any drain stall
 * (unclaimed full / quarantine full / fragmented hole table).  The pulse
 * is addressed to the composed MEM_PRESSURE_EP badge (0x4D02); sys_notify
 * routes it to the composed supervisor's Notify via pd_registry::role_pid —
 * no hardcoded PID, no kernel-origin IPC gift send. */
static void dry_pulse(void) {
    if (g_dry_latched)
        return;
    g_dry_latched = 1;
    (void)__syscall5(SYS_NOTIFY, (long)MEM_MGR_PRESSURE_BADGE,
                     (long)(MEM_PRESSURE_PULSE_BASE | MEM_PRESSURE_DRY_REASON),
                     0L, 0L);
}

/* #811 C1 item 2: bounded drained-up-to-tail cursor over the same composed
 * SYS_NOTIFY badge (reason 9, bits 8..31).  Kernel releases receipt slots,
 * strong refs and ring capacity up to the cursor; no ABI slot growth. */
static void drain_ack(uint32_t cursor) {
    if (cursor <= g_gift_acked_tail)
        return;
    g_gift_acked_tail = cursor;
    (void)__syscall5(SYS_NOTIFY, (long)MEM_MGR_PRESSURE_BADGE,
                     (long)(MEM_PRESSURE_PULSE_BASE |
                            MEM_MGR_DRAIN_ACK_REASON |
                            ((uint64_t)(cursor & 0xFFFFFFU) << 8)),
                     0L, 0L);
}

/* Live occupancy, not a high-water bound: consumption at FREE frees the
 * slot immediately so the drain cannot permanently stall (audit F1). */
static uint32_t unclaimed_used(void) {
    uint32_t i;
    uint32_t n = 0;
    for (i = 0; i < MEM_MGR_UNCLAIMED; ++i)
        if (g_unclaimed[i].used)
            ++n;
    return n;
}

static int gift_seen(uint64_t receipt) {
    uint32_t i;
    for (i = 0; i < MEM_MGR_UNCLAIMED; ++i)
        if (g_unclaimed[i].used && g_unclaimed[i].receipt == receipt)
            return 1;
    for (i = 0; i < MEM_MGR_MAX_QUARANTINE; ++i)
        if (g_quarantine[i].used && g_quarantine[i].receipt == receipt)
            return 1;
    for (i = 0; i < g_folded_count; ++i)
        if (g_folded[i] == receipt)
            return 1;
    return 0;
}

/* Monotonic ring cursor: saturating g_folded_count must not collapse the
 * index to slot 0 and lose dedupe for receipts 13+ (audit F2). */
static void record_folded(uint64_t receipt) {
    g_folded[g_folded_cursor % MEM_GIFT_RING_CAP] = receipt;
    ++g_folded_cursor;
    if (g_folded_count < MEM_GIFT_RING_CAP)
        ++g_folded_count;
}

static int quarantine_gift(const struct MemGiftDesc *d) {
    uint32_t i;
    for (i = 0; i < MEM_MGR_MAX_QUARANTINE; ++i) {
        if (g_quarantine[i].used)
            continue;
        g_quarantine[i].receipt = d->receipt;
        g_quarantine[i].handle = d->handle;
        g_quarantine[i].origin = d->origin;
        g_quarantine[i].client_id = d->client_id;
        g_quarantine[i].used = 1;
        if (g_quarantine_count < MEM_MGR_MAX_QUARANTINE)
            ++g_quarantine_count;
        return 1;
    }
    dry_pulse();
    return 0;
}

/* B2 step 14: single fold point.  A range at the region watermark rewinds
 * it; an interior range becomes a hole remainder (coalesced when abutting),
 * so allocation remains one budget-first path.  Typed FRAGMENTED on hole
 * exhaustion — never a silent inability to reclaim. */
static int fold_range(uint64_t phys, uint64_t pages) {
    uint32_t ri;
    uint32_t i;
    uint64_t end;
    if (pages == 0)
        return MEM_ERR_SIZE_MISMATCH;
    end = phys + pages * MEM_MGR_PAGE_SIZE;
    if (end < phys)
        return MEM_ERR_RANGE_EXCEEDED;
    for (ri = 0; ri < g_region_count; ++ri) {
        uint64_t rend = g_regions[ri].phys +
                        g_regions[ri].pages * MEM_MGR_PAGE_SIZE;
        if (phys < g_regions[ri].phys || end > rend)
            continue;
        if (end == g_regions[ri].phys +
                       g_regions[ri].used_pages * MEM_MGR_PAGE_SIZE) {
            g_regions[ri].used_pages -= (uint32_t)pages;
            /* Coalesce a hole abutting the new watermark. */
            for (i = 0; i < g_hole_count; ++i) {
                if (g_holes[i].used && g_holes[i].phys +
                        g_holes[i].pages * MEM_MGR_PAGE_SIZE == phys) {
                    g_regions[ri].used_pages -= (uint32_t)g_holes[i].pages;
                    g_holes[i].used = 0;
                    break;
                }
            }
            return MEM_ERR_OK;
        }
        for (i = 0; i < MEM_MGR_MAX_HOLES; ++i) {
            if (g_holes[i].used)
                continue;
            g_holes[i].phys = phys;
            g_holes[i].pages = pages;
            g_holes[i].used = 1;
            if (g_hole_count < MEM_MGR_MAX_HOLES)
                ++g_hole_count;
            return MEM_ERR_OK;
        }
        dry_pulse();
        return MEM_ERR_FRAGMENTED;
    }
    return MEM_ERR_NOT_YOURS;
}

/* B2 step 12: drain the read-only Q-4=B descriptor ring on every doorbell
 * wake and RPC entry.  The ring has 12 slots and a monotonic tail; the PD
 * tracks its own cursor and dedupes by packed receipt, so a redriven pulse
 * or a duplicate descriptor can never fold twice.  Client gifts park in
 * unclaimed[4] until FREE presents the receipt; death donations (origin=1)
 * fold on provenance alone.  Never writes to g_map. */
static void drain_gifts(void) {
    uint32_t head;
    uint32_t count;
    uint32_t start;
    uint64_t tail;
    uint64_t cur;
    if (!g_map_ready || !map_header_ok())
        return;
    head = __atomic_load_n(&g_map->gift_head, __ATOMIC_ACQUIRE);
    count = __atomic_load_n(&g_map->gift_count, __ATOMIC_ACQUIRE);
    if (count > MEM_GIFT_RING_CAP)
        return;
    tail = (uint64_t)__atomic_load_n(&g_map->gift_tail, __ATOMIC_ACQUIRE);
    /* Active descriptors occupy [tail - count, tail).  If that window
     * starts below our cursor, the kernel rewound the ring (epoch bump),
     * including the cur == tail case after exactly one post-reset gift. */
    start = tail >= count ? (uint32_t)tail - count : 0U;
    cur = g_gift_cursor;
    if (head != g_gift_epoch) {
        uint32_t i;
        g_gift_epoch = head;
        g_folded_count = 0;
        g_folded_cursor = 0;
        g_quarantine_count = 0;
        for (i = 0; i < MEM_MGR_UNCLAIMED; ++i)
            g_unclaimed[i].used = 0;
        for (i = 0; i < MEM_MGR_MAX_QUARANTINE; ++i)
            g_quarantine[i].used = 0;
        g_gift_tail_seen = 0;
    }
    if (start < cur || tail < g_gift_tail_seen || cur > tail) {
        g_gift_cursor = start;
        g_gift_acked_tail = start;
        g_gift_tail_seen = 0;
        cur = start;
    }
    g_gift_tail_seen = (uint32_t)tail;
    for (; cur < tail; ++cur) {
        struct MemGiftDesc d = g_map->gifts[cur % MEM_GIFT_RING_CAP];
        uint32_t i;
        if (d.receipt == 0 || d.origin > MEM_ORIGIN_DEATH) {
            if (!quarantine_gift(&d))
                break;
            if (d.receipt != 0)
                record_folded(d.receipt);
            ++g_gift_cursor;
            continue;
        }
        if (gift_seen(d.receipt)) {
            ++g_gift_cursor;
            continue;
        }
        if (d.origin == MEM_ORIGIN_DEATH) {
            /* Death origin: donor CSpace is gone, no receipt can be
             * presented.  Kernel B1 already validated handover-origin
             * provenance; the PD consumes the descriptor and bumps the
             * authoritative fold generation.  B3 carries phys on the
             * reserved death-path donation for bitmap folding. */
            record_folded(d.receipt);
            ++g_gift_cursor;
            ++g_fold_gen;
            continue;
        }
        if (unclaimed_used() >= MEM_MGR_UNCLAIMED) {
            /* Stop draining; the doorbell stays asserted and the client
             * gets typed MEM_ERR_BUSY on FREE retry. */
            dry_pulse();
            break;
        }
        for (i = 0; i < MEM_MGR_UNCLAIMED; ++i) {
            if (g_unclaimed[i].used)
                continue;
            g_unclaimed[i].receipt = d.receipt;
            g_unclaimed[i].handle = d.handle;
            g_unclaimed[i].origin = d.origin;
            g_unclaimed[i].client_id = d.client_id;
            g_unclaimed[i].used = 1;
            break;
        }
        ++g_gift_cursor;
    }
    drain_ack((uint32_t)g_gift_cursor);
}

static int client_find(uint32_t pid) {
    uint32_t i;
    for (i = 0; i < g_client_count; ++i) {
        if (g_clients[i].used && g_clients[i].pid == pid)
            return (int)i;
    }
    return -1;
}

static void client_add(uint32_t pid) {
    uint32_t i;
    if (pid == 0)
        return;
    if (client_find(pid) >= 0)
        return;
    if (g_client_count >= MEM_MGR_MAX_CLIENTS ||
        g_client_count >= MEM_MGR_MAX_CLIENT_CNODES)
        return;
    i = g_client_count;
    g_clients[i].pid = pid;
    g_clients[i].used = 1;
    g_clients[i].budget_pages = MEM_MGR_CLIENT_BUDGET_PAGES;
    g_clients[i].used_pages = 0;
    ++g_client_count;
}

static void bind_map_page(uint64_t handle) {
    long va;
    g_map_ready = 0;
    if (g_map_va != 0 && g_map_handle == handle) {
        g_map = (struct MemMapPage *)g_map_va;
        (void)map_load();
        return;
    }
    va = __syscall5(SYS_FRAME_MAP, (long)handle, 0, 0, 0);
    if (va <= 0) {
        g_map = 0;
        g_map_va = 0;
        g_map_handle = 0;
        return;
    }
    g_map_va = (uintptr_t)va;
    g_map_handle = handle;
    g_map = (struct MemMapPage *)g_map_va;
    (void)map_load();
}

static void reply_driver(uint32_t dest, struct DriverRpc *rep) {
    uint32_t target = dest != 0 ? dest : 1U;
    (void)ipc_send(target, MSG_TYPE_REPLY, rep, sizeof(*rep), 0);
}

static void handle_bind_cap(const unsigned char *rbuf,
                            unsigned long raw_sender) {
    struct DriverCapDesc desc;
    struct DriverRpc rep;
    (void)raw_sender;
    memset(&desc, 0, sizeof(desc));
    memcpy(&desc, rbuf,
           sizeof(desc) < 64 ? sizeof(desc) : (size_t)64);
    memset(&rep, 0, sizeof(rep));
    rep.op = DRV_OP_BIND_CAP;
    rep.epoch = desc.epoch;
    rep.owner_id = desc.owner_id;
    rep.owner_gen = desc.owner_gen;
    if (desc.op != DRV_OP_BIND_CAP) {
        rep.status = (uint16_t)(uint16_t)-22;
        reply_driver(desc.owner_id, &rep);
        return;
    }
    if (desc.tag == DRV_CAP_TAG_MEM_MAP_PAGE ||
        (desc.index == 0 && desc.kind == DRV_CAP_KIND_DMA_REGION)) {
        bind_map_page(desc.handle);
    } else if (desc.tag == DRV_CAP_TAG_MEM_CLIENT_CNODE) {
        client_add((uint32_t)(desc.phys & 0xFFFFFFFFULL));
    }
    rep.arg0 = 1;
    rep.status = 0;
    reply_driver(desc.owner_id, &rep);
}

static int resolve_identity(unsigned long raw_sender, uint32_t owner_id,
                            uint32_t *requester_out) {
    uint64_t raw = (uint64_t)raw_sender;
    uint64_t pid = raw & MEM_SENDER_ID_MASK;
    int kernel_origin = (raw & MEM_KERNEL_ORIGIN_BIT) != 0;
    if (requester_out)
        *requester_out = (uint32_t)pid;
    if (kernel_origin) {
        if (client_find(owner_id) < 0)
            return MEM_ERR_NO_TARGET;
        return MEM_ERR_OK;
    }
    if ((uint64_t)owner_id != pid)
        return MEM_ERR_IDENTITY;
    if (client_find(owner_id) < 0)
        return MEM_ERR_NO_TARGET;
    return MEM_ERR_OK;
}

static void handle_mem_rpc(uint8_t msg_type, const unsigned char *rbuf,
                           unsigned long raw_sender) {
    struct MemRpc req;
    struct MemRpc rep;
    uint32_t requester = 0;
    int rc = MEM_ERR_OK;
    memset(&req, 0, sizeof(req));
    memcpy(&req, rbuf, sizeof(req));
    if (req.op != msg_type)
        return;
    drain_gifts();
    memset(&rep, 0, sizeof(rep));
    rep.op = req.op;
    rep.epoch = req.epoch;
    rep.owner_id = req.owner_id;
    rep.owner_gen = req.owner_gen;
    if (!g_map_ready || !map_header_ok()) {
        rep.status = (int16_t)MEM_ERR_FAILSAFE;
        (void)ipc_send((raw_sender & MEM_SENDER_ID_MASK) != 0
                           ? (uint32_t)(raw_sender & MEM_SENDER_ID_MASK)
                           : 1U,
                       MSG_TYPE_REPLY, &rep, sizeof(rep), 0);
        return;
    }
    rc = resolve_identity(raw_sender, req.owner_id, &requester);
    if (req.op == MEM_OP_BIND) {
        rc = MEM_ERR_OK;
        rep.status = 0;
        (void)ipc_send(requester != 0 ? requester : 1U, MSG_TYPE_REPLY,
                       &rep, sizeof(rep), 0);
        return;
    }
    if (req.op == MEM_OP_BUDGET_SET) {
        rep.status = (int16_t)MEM_ERR_POLICY;
        (void)ipc_send(requester != 0 ? requester : 1U, MSG_TYPE_REPLY,
                       &rep, sizeof(rep), 0);
        return;
    }
    if (rc != MEM_ERR_OK) {
        rep.status = (int16_t)rc;
        (void)ipc_send(requester != 0 ? requester : 1U, MSG_TYPE_REPLY,
                       &rep, sizeof(rep), 0);
        return;
    }
    switch (req.op) {
    case MEM_OP_ALLOC: {
        int ci = client_find(req.owner_id);
        int ri = -1;
        int hi = -1;
        uint32_t i;
        uint64_t handle;
        uint64_t phys = 0;
        if (req.pages == 0) {
            rc = MEM_ERR_SIZE_MISMATCH;
            break;
        }
        if (ci < 0) {
            rc = MEM_ERR_NO_TARGET;
            break;
        }
        if ((uint64_t)g_clients[ci].used_pages + req.pages >
            g_clients[ci].budget_pages) {
            /* B4 step 20: one latched supervisor dry pulse per fold
             * generation on the budget-deny dry point. */
            dry_pulse();
            rc = MEM_ERR_BUDGET;
            break;
        }
        if (g_grant_count >= MEM_MGR_MAX_GRANTS) {
            dry_pulse();
            rc = MEM_ERR_GRANTS_FULL;
            break;
        }
        /* Hole remainders first so reclaimed interior ranges recycle. */
        for (i = 0; i < g_hole_count; ++i) {
            if (g_holes[i].used && g_holes[i].pages >= req.pages) {
                hi = (int)i;
                break;
            }
        }
        if (hi >= 0) {
            phys = g_holes[hi].phys;
            g_holes[hi].phys += req.pages * MEM_MGR_PAGE_SIZE;
            g_holes[hi].pages -= req.pages;
            if (g_holes[hi].pages == 0)
                g_holes[hi].used = 0;
        } else {
            for (i = 0; i < g_region_count; ++i) {
                if (g_regions[i].used_pages + req.pages <=
                    g_regions[i].pages) {
                    ri = (int)i;
                    break;
                }
            }
            if (ri < 0) {
                dry_pulse();
                rc = MEM_ERR_EXHAUSTED;
                break;
            }
            phys = g_regions[ri].phys +
                   g_regions[ri].used_pages * MEM_MGR_PAGE_SIZE;
            g_regions[ri].used_pages += req.pages;
        }
        g_clients[ci].used_pages += req.pages;
        g_used_pages += req.pages;
        ++g_grant_seq;
        handle = (0x4D4DULL << 48) | ((uint64_t)req.owner_id << 32) |
                 (uint64_t)(g_grant_seq & 0xFFFFU);
        g_grants[g_grant_count].handle = handle;
        g_grants[g_grant_count].phys = phys;
        g_grants[g_grant_count].pages = req.pages;
        g_grants[g_grant_count].owner_id = req.owner_id;
        g_grants[g_grant_count].owner_gen = req.owner_gen;
        g_grants[g_grant_count].used = 1;
        g_grants[g_grant_count].pinned =
            (req.flags & MEM_FLAG_PINNED) != 0 ? 1U : 0U;
        ++g_grant_count;
        rep.handle = handle;
        rep.phys = phys;
        rep.pages = req.pages;
        rc = MEM_ERR_OK;
        break;
    }
    case MEM_OP_STATS: {
        uint64_t free_pages =
            g_total_pages > g_used_pages ? g_total_pages - g_used_pages : 0;
        rep.phys = g_total_pages;
        rep.arg = g_used_pages;
        rep.pages = (uint16_t)(free_pages > 0xFFFFULL ? 0xFFFFULL
                                                      : free_pages);
        rep.handle = (uint64_t)g_grant_count;
        rc = MEM_ERR_OK;
        break;
    }
    case MEM_OP_FREE: {
        uint32_t gi;
        uint32_t ui;
        int found = 0;
        /* §3.3 step 2 order (C1 item 3): identity (above), well-formed
         * receipt, drained item, live grant, validation, one fold point.
         * A second FREE on a released grant therefore answers
         * MEM_ERR_STALE_RECEIPT, not MEM_ERR_NOT_YOURS. */
        if (req.arg == 0) {
            rc = MEM_ERR_NO_RECEIPT;
            break;
        }
        for (ui = 0; ui < MEM_MGR_UNCLAIMED; ++ui) {
            if (g_unclaimed[ui].used &&
                g_unclaimed[ui].receipt == req.arg &&
                g_unclaimed[ui].origin == MEM_ORIGIN_CLIENT &&
                g_unclaimed[ui].client_id == req.owner_id) {
                found = 1;
                break;
            }
        }
        if (!found) {
            rc = unclaimed_used() >= MEM_MGR_UNCLAIMED ? MEM_ERR_BUSY
                                                       : MEM_ERR_STALE_RECEIPT;
            break;
        }
        for (gi = 0; gi < g_grant_count; ++gi) {
            if (g_grants[gi].used &&
                g_grants[gi].handle == req.handle &&
                g_grants[gi].owner_id == req.owner_id) {
                break;
            }
        }
        if (gi >= g_grant_count) {
            rc = MEM_ERR_NOT_YOURS;
            break;
        }
        /* B2 step 14: PINNED (DMA-live) ranges never re-enter the
         * allocatable bitmap; typed PINNED with no state change until
         * UNPIN releases the DMA domain (§3.4, §10). */
        if (g_grants[gi].pinned != 0) {
            rc = MEM_ERR_PINNED;
            break;
        }
        rc = fold_range(g_grants[gi].phys, g_grants[gi].pages);
        rep.phys = g_grants[gi].phys;
        rep.pages = g_grants[gi].pages;
        if (rc != MEM_ERR_OK) {
            /* Typed degradation: never release the grant or budget or
             * consume the receipt when the range could not be folded —
             * park a quarantine record and keep the gift retryable. */
            struct MemGiftDesc d;
            d.receipt = req.arg;
            d.handle = req.handle;
            d.origin = MEM_ORIGIN_CLIENT;
            d.client_id = req.owner_id;
            if (!quarantine_gift(&d))
                rc = MEM_ERR_BUSY;
            break;
        }
        {
            int ci = client_find(req.owner_id);
            if (ci >= 0 &&
                g_clients[ci].used_pages >= g_grants[gi].pages) {
                g_clients[ci].used_pages -= g_grants[gi].pages;
            }
            if (g_used_pages >= g_grants[gi].pages)
                g_used_pages -= g_grants[gi].pages;
        }
        g_grants[gi].used = 0;
        g_unclaimed[ui].used = 0;
        record_folded(req.arg);
        ++g_fold_gen;
        rep.arg = g_fold_gen;
        g_dry_latched = 0;
        break;
    }
    case MEM_OP_GRANT: {
        uint32_t i;
        int found = 0;
        for (i = 0; i < g_grant_count; ++i) {
            if (g_grants[i].used && g_grants[i].handle == req.handle) {
                if (g_grants[i].owner_id == req.owner_id)
                    found = 1;
                break;
            }
        }
        rc = found ? MEM_ERR_UNSUPPORTED : MEM_ERR_NOT_YOURS;
        break;
    }
    case MEM_OP_RETYPE_REQUEST:
    case MEM_OP_BREAK:
    case MEM_OP_UNPIN:
    case MEM_OP_PURGE_EPOCH:
    default:
        rc = MEM_ERR_UNSUPPORTED;
        break;
    }
    rep.status = (int16_t)rc;
    (void)ipc_send(requester != 0 ? requester : 1U, MSG_TYPE_REPLY, &rep,
                   sizeof(rep), 0);
}

int main(void) {
    static unsigned char rbuf[64];
    mem_shape_check();
    (void)getpid();
    ipc_send(1, MSG_DAEMON_READY, 0, 0, 0);
    for (;;) {
        unsigned long raw_sender = 0;
        int type;
        /* Notify doorbell wakes the blocked receive with type < 0; the
         * next loop head drains any newly published gift descriptors. */
        drain_gifts();
        memset(rbuf, 0, sizeof(rbuf));
        type = ipc_recv_from(rbuf, sizeof(rbuf), &raw_sender);
        if (type < 0)
            continue;
        if (type == (int)DRV_OP_BIND_CAP) {
            handle_bind_cap(rbuf, raw_sender);
            continue;
        }
        if (type >= 0 && type <= 9) {
            handle_mem_rpc((uint8_t)type, rbuf, raw_sender);
            continue;
        }
    }
    return 0;
}
