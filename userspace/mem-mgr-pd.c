/* Userspace frame/region manager PD (WP2 Stage A, issue #49 / design #193).
 *
 * Skeleton Stage-A server: static tables only (zero heap, no SYS_BRK),
 * BIND_CAP descriptor intake (map page + client CNode caps), 48 B MemRpc
 * dispatch (BIND/ALLOC/STATS served; FREE -> MEM_ERR_UNSUPPORTED; BUDGET_SET
 * -> MEM_ERR_POLICY; everything else typed-deny).  Fail-closed on a broken
 * map page or identity mismatch; replies go to the masked kernel-stamped
 * requester, never to the payload owner_id.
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

static void mem_shape_check(void) {
    char wire[sizeof(struct MemRpc) == 48 ? 1 : -1];
    char entry[sizeof(struct MemMapEntry) == 32 ? 1 : -1];
    char page[sizeof(struct MemMapPage) <= MEM_MGR_PAGE_SIZE ? 1 : -1];
    (void)wire;
    (void)entry;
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
        uint32_t i;
        uint64_t handle;
        if (req.pages == 0) {
            rc = MEM_ERR_SIZE_MISMATCH;
            break;
        }
        for (i = 0; i < g_region_count; ++i) {
            if (g_regions[i].used_pages + req.pages <= g_regions[i].pages) {
                ri = (int)i;
                break;
            }
        }
        if (ri < 0) {
            rc = MEM_ERR_EXHAUSTED;
            break;
        }
        if (ci < 0) {
            rc = MEM_ERR_NO_TARGET;
            break;
        }
        if ((uint64_t)g_clients[ci].used_pages + req.pages >
            g_clients[ci].budget_pages) {
            rc = MEM_ERR_BUDGET;
            break;
        }
        if (g_grant_count >= MEM_MGR_MAX_GRANTS) {
            rc = MEM_ERR_GRANTS_FULL;
            break;
        }
        {
            uint64_t phys = g_regions[ri].phys +
                            g_regions[ri].used_pages * MEM_MGR_PAGE_SIZE;
            g_regions[ri].used_pages += req.pages;
            g_clients[ci].used_pages += req.pages;
            g_used_pages += req.pages;
            ++g_grant_seq;
            handle = (0x4D4DULL << 48) |
                     ((uint64_t)req.owner_id << 32) |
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
        }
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
    case MEM_OP_FREE:
        rc = MEM_ERR_UNSUPPORTED;
        break;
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
