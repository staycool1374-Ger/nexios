/* NexIOS cap-broker PD policy store (issue #515, F3).
 *
 * Header-only, freestanding store for the SET/GET/CLEAR_POLICY handlers:
 * 32 bounded entries keyed (target_id, target_gen). Split out of
 * cap-broker.c so the host-parity test compiles the real store logic
 * natively (cc -std=c11). Store, not authority — authority stays
 * kernel-side; the masked bits mirror kCapBrokerAllow* (cap.hpp 1<<0..1<<3)
 * plus kCapBrokerAllowVfs (1<<4, cap_broker.hpp). Keep in lockstep with
 * the wire version (cap_assert_shape() in cap-broker.c).
 */
#pragma once

#include <stdint.h>

#define CBP_SLOTS 32
#define CBP_MASK_KNOWN 0x1Fu
#define CBP_BIT_GRANT (1u << 0)
#define CBP_BIT_COPY (1u << 1)
#define CBP_BIT_MINT (1u << 2)
#define CBP_BIT_RETYPE (1u << 3)
#define CBP_BIT_VFS (1u << 4)

struct CbpEntry {
    uint64_t target_id;
    uint32_t target_gen;
    uint32_t mask;
    uint8_t valid;
};

struct CbpStore {
    struct CbpEntry entries[CBP_SLOTS];
    uint32_t last_epoch;
};

static inline void cbp_reset(struct CbpStore *store) {
    uint32_t i = 0;
    for (i = 0; i < (uint32_t)CBP_SLOTS; ++i) {
        store->entries[i].target_id = 0;
        store->entries[i].target_gen = 0;
        store->entries[i].mask = 0;
        store->entries[i].valid = 0;
    }
    store->last_epoch = 0;
}

static inline void cbp_note_epoch(struct CbpStore *store, uint32_t epoch) {
    uint32_t i = 0;
    if (epoch < store->last_epoch) {
        for (i = 0; i < (uint32_t)CBP_SLOTS; ++i) {
            store->entries[i].valid = 0;
        }
    }
    if (epoch > store->last_epoch) {
        store->last_epoch = epoch;
    }
}

static inline int cbp_set(struct CbpStore *store, uint64_t target_id,
                           uint32_t target_gen, uint32_t mask) {
    uint32_t i = 0;
    uint32_t free_slot = (uint32_t)CBP_SLOTS;
    if ((mask & (uint32_t)(~((uint32_t)CBP_MASK_KNOWN))) != 0) {
        return -22;
    }
    for (i = 0; i < (uint32_t)CBP_SLOTS; ++i) {
        if (store->entries[i].valid != 0 &&
            store->entries[i].target_id == target_id) {
            /* Same id: overwrite on gen match, rewrite with the new gen
             * on mismatch (lazy owner-reuse purge — the old mask dies
             * with the old generation). */
            store->entries[i].target_gen = target_gen;
            store->entries[i].mask = mask;
            return 0;
        }
        if (store->entries[i].valid == 0 &&
            free_slot == (uint32_t)CBP_SLOTS) {
            free_slot = i;
        }
    }
    if (free_slot != (uint32_t)CBP_SLOTS) {
        store->entries[free_slot].target_id = target_id;
        store->entries[free_slot].target_gen = target_gen;
        store->entries[free_slot].mask = mask;
        store->entries[free_slot].valid = 1;
        return 0;
    }
    return -28;
}

static inline int cbp_get(const struct CbpStore *store, uint64_t target_id,
                           uint32_t target_gen, uint32_t *mask_out) {
    uint32_t i = 0;
    for (i = 0; i < (uint32_t)CBP_SLOTS; ++i) {
        if (store->entries[i].valid != 0 &&
            store->entries[i].target_id == target_id &&
            store->entries[i].target_gen == target_gen) {
            *mask_out = store->entries[i].mask;
            return 0;
        }
    }
    return -2;
}

static inline int cbp_clear(struct CbpStore *store, uint64_t target_id) {
    uint32_t i = 0;
    for (i = 0; i < (uint32_t)CBP_SLOTS; ++i) {
        if (store->entries[i].valid != 0 &&
            store->entries[i].target_id == target_id) {
            store->entries[i].valid = 0;
        }
    }
    return 0;
}
