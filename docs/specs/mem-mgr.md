# Mem-mgr PD (issue #193) — Stage A contract (WP2, #49)

Normative design: `audits/design-193-memmgr.md` §2, §4, §6.1, §9 Stage A.
`CONFIG_MEM_MGR_SRV=0` is the shipped default; OFF builds keep the root-task
handover target and add no row, cap, PD task or map page.

## 1. SDF row (`PdRole::MEM_MGR = 20`)

Row (`sdf_row` in `src/kernel/task/boot_sdf.hpp`), capacity-clamped writes:

| index | kind / tag | detail |
|---|---|---|
| 0 | `DMA_REGION` / `MEM_MAP_PAGE` (30) | 1-page read-only `MemMapPage` frame |
| 1 | `ENDPOINT` / `MEM_DOORBELL` (28) | badge `0x4D01` region-return doorbell (dormant Stage A) |
| 2 | `ENDPOINT` / `MEM_PRESSURE_EP` (29) | badge `0x4D02` supervisor pressure endpoint (dormant Stage A) |
| 3.. | `CNODE` / `MEM_CLIENT_CNODE` (31) | one GRANT CNode cap per live composed SDF client |

Client predicate: `PdRole < MEM_MGR`, not `SUPERVISOR`, `pd_registry::role_pid`
nonzero, task live (`magic == TCB_MAGIC`, not `TERMINATED`/`REAPED`).
`kMemMgrRowMaxCaps = 3 + 16 = 19`; `kMemMgrReservedSlots = 45` summands
(32 region remainders, 4 hole remainders, 4 client return slots, 1 reserved
death-path slot, 1 BIND endpoint, 3 transient) → **19 + 45 = 64**
(`CONFIG_CSLOT_COUNT`). `kMaxStoredCapsPerRole` = 20 with SRV=1, 8 (== row
bound) with SRV=0. Bounds: `max_caps=19`, `object_budget=256`
(`CONFIG_MAX_PER_TASK_OBJECTS_INFRA`), `declared_untyped=32`
(`CONFIG_MEM_MGR_MAX_RUNS`). Restart class Critical; fail-safe bit 1; channels 0.

## 2. `MemRpc` wire (48 B, `static_assert(sizeof(MemRpc) == 48)`)

`op` (u8), `flags` (u8), `pages` (u16), `epoch` (u32), `owner_id` (u32),
`owner_gen` (u32), `handle` (u64), `phys` (u64), `arg` (u64), `status` (i16),
`obj_kind` (u16), `rsvd` (u32). Offsets: epoch 4, handle 16, arg 32, status 40.
Ops: BIND 0, ALLOC 1, FREE 2, RETYPE_REQUEST 3, GRANT 4, STATS 5, BUDGET_SET 6,
BREAK 7, UNPIN 8, PURGE_EPOCH 9. Stage-A denials: FREE → `MEM_ERR_UNSUPPORTED`
(Stage-B deletion note: the arm and reply are deleted at the reclaim flip),
BUDGET_SET → `MEM_ERR_POLICY`, other unserved ops typed deny; malformed
identity → `MEM_ERR_IDENTITY` (user) / `MEM_ERR_NO_TARGET` (kernel-origin
unknown owner); broken map page → `MEM_ERR_FAILSAFE`.

## 3. Map page (`MemMapPage`, 1 page)

`MemMapEntry` is 32 B: `phys`, `pages`, `handle`, `slot`, `gen`.
`MemMapPage`: `magic` (`0x4D454D51`, `'MEMP' | v1`), `runs_total`,
`runs_capped`, `pages_handed`, `pages_retained`, `reserved_pages` (= 512,
`CONFIG_MEM_HANDOVER_KERNEL_RESERVE_PAGES`), `handover_result`,
`return_doorbell_slot`, `entry_stride` (32), `entries[64]`.
Publication writes fields/entries, releases `magic` **last** (ACQUIRE read
in the PD), and pulses the task notify doorbell on success only. Transfer
failure publishes a typed failure page: zeroed entries, `runs_total=0`,
`handover_result=e`, magic last, no doorbell.

## 4. Identity and BIND

Kernel-stamped `Message.sender_id` bit 63 is `kIpcKernelOriginBit`
(`IpcFlags::KERNEL_ORIGIN`, kernel-only; pid in bits 0-62). `SYS_RECEIVE`
arg0 is an optional user out-pointer for raw `msg.sender_id`
(`ipc_recv_from`); `note_delivered_request` masks the origin bit for
`last_caller_id`/reply matching. The PD replies to the masked requester,
never to payload `owner_id`. Kernel-origin (`bit63=1`): `owner_id` must name
a composed client (from the client CNODE descriptors), else
`MEM_ERR_NO_TARGET`. User (`bit63=0`): `owner_id == requester`, else
`MEM_ERR_IDENTITY`. `mem_mgr_srv::ensure_bound()` is lazy, single-flight
(0 idle / 1 binding / 2 bound), task-context + interrupts-enabled only;
`on_restart` resets the latch, bumps the epoch and updates pid/TCB cell.
BIND_CAP (`type=12`) conveys 56 B `DriverCapDesc` descriptors; index 0 maps
the map page via `SYS_FRAME_MAP`.

## 5. Deviations and deferrals

- F9 deviation: no `kernel/memory/mem_mgr_errors.hpp`; errors, wire structs
  and map page live in `src/kernel/task/boot_sdf.hpp` (footprint closure) and
  are pinned by `tools/meson/tests/test_mem_mgr_wire_parity.py`.
- Design "107" for `UNTYPED_RETURN` is stale text: 107 is live `HEALTH_STATUS`
  (`MAX_SYSCALL` 111); Stage B allocates a new syscall number then.
- Stage B: `UNTYPED_RETURN`, return slots/receipts, FREE enabled, death
  donation, dry pulse `kMemPressurePulseBase | 8`, quarantine/pin fold.
- Stage C: `FRAME_CREATE` retired, retype-only creation, 44–46, budget
  authority, `CONFIG_STATIC_POOLS_ONLY=1` and release-profile flips.
