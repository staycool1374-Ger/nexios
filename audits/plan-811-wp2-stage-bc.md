# PLAN: #811 WP2 Stage B+C — mem-mgr reclaim flip (UNTYPED_RETURN 111 / FREE / death donation) + creation flip (retype-only, FRAME_CREATE retirement)

**Revision:** r5 · **Issue:** #811 (milestone v0.6.1) · **Branch:** `main` @ `ea3cb6bc8` (verified from `.git/refs/heads/main`)
**Audit history:** r1 REJECTED — `audits/report-20261231T160246Z-plan-811-wp2-stage-bc.md` (`audits/rejected_plan.diff` applied verbatim); r2 REJECTED — `audits/report-20261231T162257Z-plan-811-wp2-stage-bc-r2.md` (`audits/rejected_plan_r2.diff` applied verbatim); r3 **APPROVED (BLOCKED ON OWNER DECISION Q-4, Q-5)** — `audits/report-20261231T162447Z-plan-811-wp2-stage-bc-r3.md`; r4 REJECTED on Q-4=B v2-tail gaps — `audits/report-20270101T122709Z-plan-811-wp2-stage-bc-r4.md`; r5 REJECTED on `boot_sdf.hpp` exact-budget consistency — `audits/report-20270101T123247Z-plan-811-wp2-stage-bc-r5.md` (fixed in this rewrite).

**STATUS: OWNER DECISIONS RESOLVED (2027-01-01, #811 comment 8280913177) — READY FOR B1 IMPLEMENTATION.**
- **Q-4 = Option B:** read-only descriptor ring in the reserved `MemMapPage` v2 tail + existing `Notify` doorbell pulse (keeps §8.3 gate 4 IPC-queue delta literally 0, preserves §7.4 / gate-6 event-driven retry, no new kernel-origin send primitive; `MemMapPage` v2 wire bump + QE wire-parity pin in B1).
- **Q-5 = Option B:** staged audited increments B1 → B2/B3 → B4 → C1 → C2 inside #811, each with its own code audit and 3-arch gate, profile rows `PENDING:WP2` until C2; #811 DoD unchanged and delivered in full.
**Owner-blocking:** none. **Resolved:** Q-1…Q-6 + all r1/r2 factual/safety defects (REVISION LOG).
**Normative design:** `audits/design-193-memmgr.md` §2, §3.3, §3.4, §4, §5.2–§5.6, §6, §6.1, §7.3, §7.4, §8.3, §9.
**Stage-A contract (landed) + its recorded deviations:** `docs/specs/mem-mgr.md` §2–§5 (errors/wire structs live in `src/kernel/task/boot_sdf.hpp`, pinned by `tools/meson/tests/test_mem_mgr_wire_parity.py`).

## REVISION LOG (every defect from the rejected report)

1. **F-1 footprint facts corrected** — every headroom figure was re-measured live at `2f81d3b2d` (table in `FOOTPRINT ACCOUNTING`); the two previously mis-stated headroom figures (`elf_loader.cpp`, `vmm.cpp`) are corrected to `1993/1993` and `735/735`; every zero-headroom touched file has an **exact named delta** or an **exact headroom-served cap**; no placeholder line budget remains in this document.
2. **F-2/F-13** — no duplicate `CONFIG_STATIC_POOLS_ONLY` release-profile row: it already exists at `tools/meson/release-profile.tsv:31` (`memory|CONFIG_STATIC_POOLS_ONLY|any|0|0|1|PENDING:WP2|...`). Stage C flips rows 30/31/32 **in place**; exactly one new row is added for the new master switch `CONFIG_MEM_MGR_APPS` — in the **B1 commit that adds the knob** (not at C2: `check-config.py` `main()` runs `validate_release_profile` unconditionally, so a labelled master switch with no manifest row fails `make check-config`), with target `1` (`validate_release_profile` rejects `release_default == target` on a PENDING row, `check-config.py:654-656`), and deleted with the knob at C2.
3. **F-6 API** — `pd_pid_mem_mgr()` is a **TU-internal daemon-table accessor only** (`src/kernel/task/taskdefs.cpp:245`, `#if CONFIG_MEM_MGR_SRV`, table use `:624`, no header declaration; it forwards to `pd_registry::role_pid(PdRole::MEM_MGR)`), not a kernel API and never wired into a new call site. Real APIs: `kernel::sdf::pd_registry::role_pid(sdf::PdRole)` (`src/kernel/ipc/pd_registry.hpp:85`) and `kernel::sdf::mem_mgr_srv::get_pid()` (`src/kernel/task/boot_sdf.hpp:281`).
4. **F-3 ABI** — the macros are `NEXIOS_ABI_MAJOR 1` / `NEXIOS_ABI_MINOR 0` (`src/libc/syscall.h:431-432`); the bump is **minor `0 → 1`** (`0x10000 → 0x10001`, "ABI v1.0 → v1.1"), the #746 golden/changelog contract applies, and QE regenerates the golden record in the same cycle.
5. **F-17 citations** — the two previously cited artifacts that do not exist in the tree have been removed; every remaining citation is a file read and verified this pass (listed in CURRENT-SOURCE FACTS and RETRIEVAL DISPOSITIONS).
6. **F-7/F-15 death path** — ring-full donation **retains** the frames with typed `MEM_RETURN_SLOT_FULL` (no drops, §7.4 arm 3 / §8.3 gate 6); the hook is **one** concrete site inside `latch_task_death`, which covers the fused and every split removal path; exactly-once comes from a self-claiming `donate_on_death` (per-TCB-generation claim), **not** from the `note_death_cause` CAS — the cause is recorded before latch on the watchdog/deferred-kill paths (`scheduler_watchdog.cpp:346`/`:515`, `scheduler_lifecycle.cpp:1207`/`:1227`; `CONFIG_WATCHDOG_ACTION` default 3 = KILL), so a CAS-gated hook would skip the donation for every watchdog/deadline-killed client (see INV-811-2(b)).
7. **F-5 slot arithmetic** — two separate budgets (CSpace slot table vs Untyped live bound); quarantine / unclaimed / donation ring are **not** CNode slots and are never folded into the 45 summands.
8. **F-10/F-11 creation path** — `FRAME_CREATE` (63) retires to `sys_unimplemented` permanently (not knob-gated); BRK/rlimits are **not** freeze-denied under `CONFIG_MEM_MGR_APPS=0`.
9. **F-14 gate command** — the invalid `qemu_test.py -Dconfig_defs` form is replaced by the canonical two-step (`meson setup ... -Dconfig_defs=...` then `qemu_test.py --builddir`); certified legs come from header defaults only.
10. **Q-1/Q-2/Q-3/Q-6 resolved**; **Q-4/Q-5 owner-decided 2027-01-01** (option B for both, #811 comment 8280913177; see OPEN QUESTIONS).
11. **[r4/r5, Q-4=B audit fixes]** step 5a defines the `MemMapPage` v2 gift tail (`MemGiftDesc` 24 B, `gift_head`/`gift_tail`/`gift_count`/`gifts[kMemMapPageGiftCap]`, ≤4096 B, offsets 2104/2108/2112/2120, sizeof 2408), the `0x4D454D52` magic bump (`0x4D454D52u` in `boot_sdf.hpp:268`, `0x4D454D52UL` in `userspace/mem-mgr-pd.c:30`), and the QE `test_mem_mgr_wire_parity.py` pin item (both literal suffixes; `gift_count <= cap` belongs in the kernel test leg); `boot_sdf.hpp` delta 8→22 (exact +14: constexpr 2 + struct 7 + assert 1 + tail 4; inline magic comment 0), Σ(B) 179→193, Σ=943, `ALLOWANCE_LINES` 10293, `TOTAL_CEILING` 156024. `death_notify.cpp` delta 6 is an **allowance-only ceiling** under Q-4=B (origin tag lives in `MemGiftDesc.origin`; `DeathNotify::latch_death` unchanged).

## RETRIEVAL DISPOSITIONS (mandatory, recorded before the first source read)

- `graphify query "mem_mgr PD handover MemMapPage boot_sdf M4 STATIC_POOLS_ONLY"` — **used**: mem-mgr / PMM / `boot_sdf` / `proc_svc` / `nexios_config` node set for orientation.
- `graphify query "mem_mgr return slot receipt death donation doorbell publish_task_death latch_task_death deliver_task_death"` — **used**: `latch_task_death`/`deliver_task_death`/`publish_task_death` (`task/scheduler.hpp:1461-1476`), `docs/specs/death-notify.md`, `MemPool`, `mgr_epoch`, `return_sc_locked()`; **ignored**: `Slot (ipc.cpp:6144)` and `consumed_donation` (shm/sched-context nodes, different subsystem).
- `obsidian_search_vault(vault=jarvis, query="mem-mgr")` — **used**: `audits/design-193-memmgr.md` §4/§5/§6/§7.4/§8.3/§9/§12 (normative); **ignored**: unrelated vault hits.
- `obsidian_search_vault(vault=jarvis, query="mem-mgr return slot receipt death donation")` — **0 matches** (re-run this pass: the vault content search is a full-text match, so the multi-term query returns nothing); the latch/deliver contract was read in-tree from `docs/specs/death-notify.md`, and the vault note is `specs/death-notify.md` (reachable only via `mode="filename"`).
- **Reads:** `docs/specs/mem-mgr.md` (repo spec, in-tree — not a vault note), `docs/specs/microkernel-transition.md` (`:141-143, 227, 675, 701-706, 1410, 1418`), `docs/specs/death-notify.md`, `audits/design-193-memmgr.md`.
- **Direct source reads (authoritative):** every file:line in CURRENT-SOURCE FACTS.

## CURRENT-SOURCE FACTS THAT SHAPE THIS PLAN (verified at `2f81d3b2d`, not assumed)

- `SyscallNumber::MAX_SYSCALL = 111` (`src/kernel/syscall/syscall.hpp:154`); 0–110 allocated. **107 is live `HEALTH_STATUS`** (`:150`), 108/109/110 are `SC_BIND/SC_UNBIND/SC_DONATE` (`:151-153`). Design §5.4/§8.3 gate 2/§9/§13 writing "107" is stale text; `docs/specs/mem-mgr.md:73-74` already records the deviation. This plan allocates **`UNTYPED_RETURN = 111`, `MAX_SYSCALL = 112`**.
- `FRAME_CREATE = 63` (`syscall.hpp:106`); handler `Syscall::sys_frame_create` (`syscall/syscall_handlers_shm.cpp:51`); table slot `syscall.hpp:589`; `SYS_FRAME_CREATE 63` (`src/libc/syscall.h:93`). Retirement precedent: slot 36 → `sys_unimplemented` (`syscall.hpp:562`, F20/#572); `Syscall::sys_unimplemented` declared `syscall.hpp:521`, implemented `syscall_handlers_misc.cpp:581`.
- `CAP_RETYPE = 56` (`syscall.hpp:99`, `src/libc/syscall.h:86`); handler `Syscall::sys_cap_retype` (`syscall_handlers_cap.cpp:176`), `cap::retype` called at `:199`; the child Untyped is installed into the caller's root CNode today (`:184-185`) — §5.6 adds the arg3 **out-pointer** returning that child handle.
- ABI surface: `NEXIOS_ABI_MAJOR 1` / `NEXIOS_ABI_MINOR 0` (`src/libc/syscall.h:431-432`), `SYS_MAX 111` (`:433`), `SyscallNumber::ABI_VERSION = 84` (`syscall.hpp:127`); golden record `src/kernel/test/test_syscall.cpp:1188` ("Recorded 2026-12-23 with NEXIOS_ABI 1.0 (MAX_SYSCALL = 111)"), mirror `:1199 k_abi_minor_mirror = 0`.
- **Death funnel (`src/kernel/task/scheduler_terminate.cpp`):** `publish_task_death` `:135` = fused `latch_task_death` `:145` + `deliver_task_death` `:146` + `sched_context_on_tcb_death` `:147`; `publish_task_death` holds **no** IRQ guard (its `ENSURE(scheduler_lock_depth_own() == 0)` is `:143`). The IRQ-off windows are **inside** `latch_task_death` (`note_death_cause` CAS `:162`, `arch::IrqGuard` `:163`, `DeathNotify::latch_death` `:164`) and **inside** `deliver_task_death` (`arch::IrqGuard` `:181`). Comment `:130-136` documents the **split form** (latch, then deliver after id-table removal, INV-593-2) and that `latch_task_death` may be called while holding `scheduler_lock_`. `latch_death` only transitions ACTIVE→PENDING, so a repeat delivery finds an empty poke list.
- **Every death passes through `latch_task_death`** (all callers verified): fused `publish_task_death` — `syscall_handlers_misc.cpp:113`, `syscall_handlers_thread.cpp:172`, `scheduler_lifecycle.cpp:1228`; split — `taskdefs.cpp:875`, `scheduler_terminate.cpp:327`+`:386` (deliver `:427`), `:568` (deliver `:598`), `task.cpp:3315` (deliver `:3496`), `task.cpp:3889-3892` (latch+deliver). **No path calls `deliver_task_death` without `latch_task_death`.**
- `kernel::ipc::DeathNotify::latch_death(TaskControlBlock&, DeathPokes&)` / `deliver_death(DeathPokes&)` are `static void` (`src/kernel/ipc/death_notify.hpp:142/150`).
- Mem-mgr identity/control APIs that exist: `sdf::pd_registry::role_pid(sdf::PdRole)` (`src/kernel/ipc/pd_registry.hpp:85`; `set_role_pid` `:83`), `sdf::mem_mgr_srv::{get_pid,alive,epoch,on_restart,ensure_bound,call,probe_bind,snapshot_reset}` (`src/kernel/task/boot_sdf.hpp:280-289`), `sdf::mem_mgr_boot::{handover_to_mem_mgr,publish_map}` (`boot_sdf.hpp:270-277`). **`pd_pid_mem_mgr()` is not an API** — it exists only as the TU-internal daemon-table accessor at `src/kernel/task/taskdefs.cpp:245` (no header declaration); use the `sdf::` accessors above.
- Stage-A budget row: `kMemMgrFixedCaps 3` + `kMemMgrClientCapBudget 16` = `kMemMgrRowMaxCaps 19`; `kMemMgrReservedSlots = 32+4+4+1+1+3 = 45`; `static_assert(19 == … && 45 == … && 19 + 45 == CONFIG_CSLOT_COUNT)` at `src/kernel/task/boot_sdf.hpp:176-192`; knob bounds `MAX_RUNS <= 32`, `MAX_CLIENT_CNODES <= 16` at `:193-195`. Errors `enum MemMgrError` 0..24 (`boot_sdf.hpp:212-223`), `struct MemRpc` 48 B (`:226-239`), `MemRpcOp` BIND..PURGE_EPOCH (`:201-204`), doorbell/pressure badges + pulse (`:196-198`).
- `kMemPressurePulseBase = 0x4D454D5000000000ULL`, `pulse = base | reason` (`src/kernel/memory/mem_pressure_notify.hpp:23-25`); supervisor matches on `& 0xFFFFFFFFFFFF0000ULL` (`daemon/supervisor.cpp:283`).
- Config today: `CONFIG_MEM_MGR_SRV 0` (`nexios_config.h:313-314`), `CONFIG_MEM_MGR_BOOTSTRAP 0` (`:309-310`), `CONFIG_CSLOT_COUNT 64` (`:597-598`), `CONFIG_STATIC_POOLS_ONLY 0` (`:1373-1374`); mem-mgr `#error` block `:1743-1766` (incl. the hardcoded `+ 3 + 45 >` at `:1755-1757`); `CONFIG_STATIC_POOLS_ONLY` bool check `:2487-2488`; mirror `tools/check-config.py:340-364`.
- Release profile: rows **30/31/32** are the memory rows, all `debug 0 | release 0 | target 1 | PENDING:WP2` (`tools/meson/release-profile.tsv:30-32`); **row 31 is `CONFIG_STATIC_POOLS_ONLY`** (no new row may be added for it). Gate: `python3 tools/check-config.py --arch <arch> --build <debug|release> --release-profile tools/meson/release-profile.tsv`; it parses **header defaults only**, never `-Dconfig_defs`, and discovers master switches from `CONFIG_*` comments containing "master switch" / "externalization master" (`tools/check-config.py:474-485`).
- `tools/meson/qemu_test.py` options are `--arch --build --class --builddir --dump-counts --history --no-history` (`:950-959`) — **no `-Dconfig_defs`**. Config-override builddirs are created with `meson setup … -Dconfig_defs=…` (`nexios_config.h:718, 732` precedent).
- `mm_usermgr` is already in all three class lists: `tools/meson/list_tests.py:28` (x86_64), `:39` (aarch64), `:44` (riscv64).
- `userspace/mem-mgr-pd.c` and `src/libc/**` are **outside** the footprint scan roots (`tools/meson/check_footprint.py:24 ROOT_DIRS`), so their line counts are not gated.
- Footprint pins (`check_footprint.py:38-56`): `POST_DELETION_FILES 506`, `POST_DELETION_LINES 145731`, `ALLOWANCE_LINES 9350`, `TOTAL_CEILING 155081`, `CANONICAL_CPP 155`, `OTHER_POOL_CEILING 650`. The manifest's non-named ("other") delta pool is **fully consumed: 650/650**, so every future growth must be a **named** `EXPECTED_DELTAS` file.
- Test seams: `test_isolate.cpp:1428` already reads `sdf::mem_mgr_srv::get_pid()`; `mk_inv_no_kernel_alloc` exists (`test_mem_handover.cpp:663`, registered `:1744`); wire parity pin `tools/meson/tests/test_mem_mgr_wire_parity.py`.
- Design defaults the knobs must carry: `CONFIG_MEM_MGR_MAX_HOLES = 4` (§6.1 "4 hole remainders"), `CONFIG_MEM_MGR_RETURN_SLOTS = 4` (§6.1 "4 client return slots"), `CONFIG_MEM_MGR_MAX_QUARANTINE = 4` (§3.2 line 159), `CONFIG_MEM_MGR_UNCLAIMED = 4` (§3.2 line 160), `CONFIG_MEM_MGR_DONATION_RING = 8` (§7.4 line 632), `CONFIG_MEM_MGR_APPS = 0` (§5.3 residual 2, §12 Q-2).

## FOOTPRINT ACCOUNTING (exact line budgets and pin arithmetic; no placeholder values)

Baseline pins: `POST_DELETION_FILES 506`, `POST_DELETION_LINES 145731`, `ALLOWANCE_LINES 9350`, `TOTAL_CEILING 155081`, `CANONICAL_CPP 155`, `OTHER_POOL_CEILING 650`; named `EXPECTED_DELTAS` = 7 files (8700), other pool 650 (full).

### A. New TUs — baseline-0 rows (precedent: the #770 baseline-0 rows)
| file | baseline | delta | ceiling |
|---|---|---|---|
| `src/kernel/memory/mem_mgr_return.hpp` | 0 | 96 | 96 |
| `src/kernel/memory/mem_mgr_return.cpp` | 0 | 380 | 380 |
| `src/kernel/syscall/syscall_handlers_untyped.cpp` | 0 | 96 | 96 |

Σ(A) = **572**. Design §13 lists `mem_mgr_boot.*` / `mem_mgr_srv.*` as new; in-tree those namespaces already live in `boot_sdf.hpp` (Stage A), so the plan realizes the pair as the single `memory/mem_mgr_return.{hpp,cpp}` — recorded as an §13 deviation in step 34.

### B. Existing zero-headroom files that grow — all become named `EXPECTED_DELTAS` rows
| file | live / ceiling now | delta | new ceiling | pays for |
|---|---|---|---|---|
| `src/kernel/nexios_config.h` | 2586 / 2586 | 41 | 2627 | 6 knob blocks × 4 lines (24) + 7 `#if`/`#error` pairs (14) + the symbolic CSpace identity check (3) |
| `src/kernel/syscall/syscall.hpp` | 662 / 662 | 8 | 670 | enum `UNTYPED_RETURN = 111` (1) + handler decl (2) + table row (1) + 2 slot `static_assert` pairs (4) |
| `src/kernel/task/boot_sdf.hpp` | 433 / 433 | 22 | 455 | knob-driven reserved-slot terms + rewritten identity `static_assert` (4→6) + `static_assert(CONFIG_MEM_MGR_DONATION_RING <= 8)` (2) **[r4, Q-4=B, +14 exact]** = `kMemMapPageGiftCap` constexpr (2, wraps at ColumnLimit 80) + `MemGiftDesc` struct (7) + `static_assert(sizeof(MemGiftDesc)==24)` (1) + v2 `MemMapPage` tail fields `gift_head`/`gift_tail`/`gift_count`/`gifts[]` (4); `kMemMapMagic` v2 comment is an inline edit of `:268` (0 added lines); `static_assert(sizeof(MemMapPage) <= CONFIG_PAGE_SIZE)` retained unchanged |
| `src/kernel/task/boot_sdf.cpp` | 1793 / 1793 | **+24** (delta 300 → **324**) | 1817 | 2 `PENDING` rows (hole / return slot) + donation-ring row + compose-time `CAP_RETYPE` map + slot-walk fix |
| `src/kernel/task/taskdefs.cpp` | 1201 / 1201 | 14 | 1215 | return-slot table bind inside the existing `IrqGuard` + 1 `PENDING` row + death-donation arm |
| `src/kernel/task/scheduler_terminate.cpp` | 640 / 640 | 12 | 652 | the single self-claiming `donate_on_death` hook inside `latch_task_death` (7) + `note_death_cause` → `bool` (3, diagnostic only — **not** the donation gate) + comment (2) |
| `src/kernel/task/scheduler.hpp` | 2304 / 2304 | 6 | 2310 | `note_death_cause` signature + doc |
| `src/kernel/memory/untyped_handover.hpp` | 71 / 71 | 8 | 79 | return-donation publish declaration |
| `src/kernel/memory/untyped_handover.cpp` | 225 / 225 | 16 | 241 | publish the donation to the ring |
| `src/kernel/memory/vmm.cpp` | 735 / 735 | 8 | 743 | §5.5.1 grant request (Stage C1) |
| `src/kernel/elf/elf_loader.cpp` | 1993 / 1993 | 8 | 2001 | §5.5.1 grant request (Stage C1) |
| `src/kernel/cap/cap_types.hpp` | 194 / 194 | 4 | 198 | `MEM_RETURN_{OK,NOT_OWNED,BAD_HANDLE,SLOT_FULL}` return codes |
| `src/kernel/cap/untyped.cpp` | 384 / 384 | 16 | 400 | `retype(…, uint64_t *child_handle)` (§5.6) |
| `src/kernel/ipc/death_notify.cpp` | 328 / 328 | 6 | 334 | allowance-only ceiling under Q-4=B; file expected untouched (origin tag lives in `MemGiftDesc.origin`) |

Σ(B) = 41+8+22+24+14+12+6+8+16+8+8+4+16+6 = **193**

### C. Stage C files that grow — named `EXPECTED_DELTAS` rows
| file | live / ceiling now | delta | new ceiling | pays for |
|---|---|---|---|---|
| `src/kernel/syscall/syscall_handlers_shm.cpp` | 125 / 125 | 20 | 145 | 63 → `sys_unimplemented` arm deletion funds the two slot asserts; the SHM channel-frame migration fits inside the row |
| `src/kernel/syscall/syscall_handlers_misc.cpp` | 598 / 605 | 30 | 635 | 44–46 composed-client dispatch; kernel arm kept (INV-811-11) |
| `src/kernel/elf/elf.cpp` | 991 / 991 | 16 | 1007 | client-path grant migration |
| `src/kernel/elf/elf_shared.cpp` | 1577 / 1577 | 16 | 1593 | client-path grant migration |
| `src/kernel/task/task.cpp` | 3947 / 3948 | +24 | 3972 | task stack / ELF frame grants |
| `src/kernel/cap/frame.cpp` | 121 / 121 | 12 | 133 | donation hook (design §13) |
| `src/kernel/cap/carved_object.cpp` | 126 / 126 | 12 | 138 | donation hook (design §13) |
| `src/kernel/proc/proc_fork_carve.cpp` | 710 / 710 | 40 | 750 | app CSpace / CNode composition (proc-mgr reachability) |
| `src/kernel/memory/vmm_cap.cpp` | 225 / 241 | +8 (delta 16 → 24) | 249 | VSpace map grant path |

Σ(C) = 20+30+16+16+24+12+12+40+8 = **178**

### D. Headroom-served — **no new delta row**, exact cap on the edit
| file | live / ceiling | max lines this plan may add |
|---|---|---|
| `src/kernel/cap/cap.cpp` | 1786 / 1863 | ≤ 77 (CAP_RETYPE arg3 + CSpace bound) |
| `src/kernel/ipc/pd_registry.cpp` | 771 / 833 | ≤ 20 (accessors, only if needed) |
| `src/kernel/ipc/ipc.cpp` | 8395 / 8410 | 0 (Q-4 option A not selected; no kernel-origin send primitive) |
| `src/kernel/proc/proc_svc.cpp` | 1651 / 1917 | ≤ 120 (app compose call path) — **never hosts the new TUs** (Q-1) |
| `src/kernel/proc/proc_tcb_caps.cpp` | 592 / 596 | ≤ 4 |

Untouched, no headroom, no row: `src/kernel/ipc/pager_registry.cpp` 788/788, `src/kernel/ipc/pd_registry.hpp` 158/158, `src/kernel/proc/proc_fork_carve.hpp` 46/46, `src/kernel/ipc/death_notify.hpp`. Outside the scan roots (ungated): `userspace/mem-mgr-pd.c`, `src/libc/syscall.h`, `docs/**`, `audits/**`.

### E. Pin arithmetic (exact; commit-verified)
- Σ new deltas = 572 (A) + 193 (B) + 178 (C) = **943**
- `ALLOWANCE_LINES` 9350 → **10293** (check: named 8700 + 943 = 9643; other 650; 9643 + 650 = 10293 ✓)
- `TOTAL_CEILING` 155081 → **156024** (check: 145731 + 10293 = 156024 ✓)
- `POST_DELETION_FILES` 506 → **509**; `POST_DELETION_LINES` stays **145731** (all new rows baseline 0)
- `CANONICAL_CPP` 155 → **157** (`mem_mgr_return.cpp`, `syscall_handlers_untyped.cpp`)
- `EXPECTED_DELTAS`: add every B/C file with exactly the delta in its row; set `src/kernel/task/boot_sdf.cpp: 324` (was 300); every added row is *named*, so the exhausted 650 "other" pool is untouched.
- Manifest row format is `path baseline delta ceiling` with `ceiling == baseline + delta` (`check_footprint.py:211-229`): new TUs `0 96 96`, `0 380 380`, `0 96 96`; existing files keep their baseline.
- **Rule:** the manifest + pins edit is the last commit of each increment; the coder runs `python3 tools/meson/check_footprint.py --root . --manifest tools/meson/footprint-manifest.txt` and `python3 tools/meson/tests/test_footprint_gate.py`. A file that overshoots its stated delta returns to plan revision — never a silent bump.

## AFFECTED FILES

- `src/kernel/nexios_config.h` — 6 new knobs + `#error` bounds + symbolic CSpace identity check (delta 41).
- `tools/check-config.py` — mirror the 6 knobs after `:364`; keep the release-profile validation path untouched.
- `src/kernel/memory/mem_mgr_return.hpp` / `.cpp` — **NEW**: receipt pack/unpack, client gift ring, kernel donation ring (strong refs), `donate_on_death`, `snapshot_reset`; all static, zero heap.
- `src/kernel/syscall/syscall_handlers_untyped.cpp` — **NEW**: `Syscall::sys_untyped_return` (111).
- `src/kernel/syscall/syscall.hpp` — `UNTYPED_RETURN = 111`, `MAX_SYSCALL = 112`, handler decl + table row, slot 63 → `sys_unimplemented`, two slot asserts (delta 8).
- `src/libc/syscall.h` — `SYS_UNTYPED_RETURN 111`, `SYS_MAX 111 → 112`, `NEXIOS_ABI_MINOR 0 → 1` (outside footprint; ungated).
- `src/kernel/task/boot_sdf.hpp` — knob-driven reserved-slot terms, rewritten identity `static_assert`, donation-ring bound, **[r4/Q-4=B]** `MemGiftDesc` (24 B), `kMemMapPageGiftCap`, v2 `MemMapPage` tail `gift_head`/`gift_tail`/`gift_count`/`gifts[]`, magic `0x4D454D52u` (delta 22).
- `src/kernel/task/boot_sdf.cpp` — 2 `PENDING` rows, donation row, compose-time `CAP_RETYPE` map (delta +24).
- `src/kernel/task/taskdefs.cpp` — return-slot table bind inside the existing `IrqGuard` (`:1119-1130`), 1 `PENDING` row, death-donation arm (delta 14).
- `src/kernel/task/scheduler_terminate.cpp` — the **single** self-claiming `donate_on_death` hook inside `latch_task_death` (delta 12); `note_death_cause` may return `bool` as a diagnostic but never gates the donation. No hook in `publish_task_death`/`deliver_task_death`.
- `src/kernel/task/scheduler.hpp` — `note_death_cause` signature + the funnel comment (delta 6).
- `src/kernel/memory/untyped_handover.{hpp,cpp}` — publish the return-donation capability (deltas 8/16).
- `src/kernel/cap/cap_types.hpp`, `cap/untyped.cpp`, `cap/cap.cpp`, `cap/frame.cpp`, `cap/carved_object.cpp` — `MEM_RETURN_*` codes, §5.6 child-handle out-pointer, donation hooks.
- `src/kernel/syscall/syscall_handlers_cap.cpp` — `sys_cap_retype` arg3 out-pointer (no delta; see D for `cap.cpp`).
- `src/kernel/syscall/syscall_handlers_shm.cpp` — `sys_frame_create` retirement (63 → `sys_unimplemented`), SHM channel frames (delta 20).
- `src/kernel/syscall/syscall_handlers_misc.cpp` — 44–46 composed-client dispatch, kernel arm preserved (delta 30).
- `src/kernel/elf/{elf_loader,elf,elf_shared}.cpp`, `src/kernel/memory/{vmm,vmm_cap}.cpp`, `src/kernel/task/task.cpp` — §5.5.1 grant migration.
- `src/kernel/proc/proc_fork_carve.cpp`, `src/kernel/proc/proc_svc.cpp` — proc-mgr app CSpace/CNode composition (app reachability); `proc_svc.cpp` is a caller, never a host.
- `src/kernel/ipc/death_notify.cpp` — allowance-only ceiling under Q-4=B (expected untouched; origin tag lives in `MemGiftDesc.origin`); `src/kernel/ipc/ipc.cpp` untouched (no kernel-origin send).
- `userspace/mem-mgr-pd.c` — Stage-B tables/state machine, carrier drain (per Q-4), dry pulses, app-client path, `MEMMGR_NO_SBRK`.
- `tools/meson/footprint-manifest.txt`, `tools/meson/check_footprint.py` — the rows and the five pins of §FOOTPRINT ACCOUNTING.
- `tools/meson/release-profile.tsv` — flip rows 30/31/32 in place; **one** new row for `CONFIG_MEM_MGR_APPS` with target `1`, added in B1 with the knob (step 1) and removed with the knob at C2.
- `docs/specs/mem-mgr.md`, `docs/specs/microkernel-transition.md`, `docs/specs/death-notify.md`, `audits/design-193-memmgr.md` — status/deviations only (step 33/34).
- **Test files — QE-owned, DEV MUST NOT EDIT:** `src/kernel/test/**`, `test_expected_counts.hpp`, `test_isolate.cpp`, `test_syscall.cpp`, `tools/meson/tests/**`. DEV writes stub names only.

## INVARIANTS & CONCURRENCY BOUNDARIES

- **INV-811-1 (no kernel allocation on the reclaim/death path, INV-MK-1).** Receipt ring, donation ring, PD quarantine and PD unclaimed tables are static and `static_assert`-bounded; **no** `PMM::alloc_*`, no MemPool draw, no `new`, no dmesg allocation, no fold on either path. Kernel-side: `GiftRecord slot[CONFIG_MEM_MGR_RETURN_SLOTS]` + `mem_mgr_donation_pending[CONFIG_MEM_MGR_DONATION_RING]` (strong refs via `KernelObject::acquire`, §7.4 arm 2). PD-side: `holes[CONFIG_MEM_MGR_MAX_HOLES]`, `quarantine[CONFIG_MEM_MGR_MAX_QUARANTINE]`, `unclaimed[CONFIG_MEM_MGR_UNCLAIMED]`.
- **INV-811-2 (IRQ-off + lock order, INV-PROC-3 shape).** **(a)** Lock order is `scheduler_lock_ → (queue) → leaf`. The return/donation ring spinlock is a **leaf**, taken **only** inside an already-held IRQ-off window: the `latch_task_death` window (`scheduler_terminate.cpp:163`) for the death push and the syscall entry window for `UNTYPED_RETURN` (111). No allocation, no fold, no PMM call, no log under either lock. **(b) Coverage:** the death hook lives **only** in `latch_task_death`, the funnel every death passes through — fused `publish_task_death` (`scheduler_terminate.cpp:135` → `:145`) and the split removal paths (`taskdefs.cpp:875`; `scheduler_terminate.cpp:327/386`, `:568`; `task.cpp:3315`, `:3889-3892`). `publish_task_death:135` holds no IRQ guard of its own; the IRQ-off work stays where it is (`:163`, `:181`). **Exactly-once:** `mem_mgr_return::donate_on_death(dead)` self-claims the donation per TCB generation (first-caller-wins atomic claim, inside the same leaf window), so a repeat publish or a second removal pass donates nothing. The claim must **not** key on the `note_death_cause` CAS (`:162`): the cause is already written before latch on the deferred-kill and watchdog paths (`scheduler_watchdog.cpp:346`, `:515`; `scheduler_lifecycle.cpp:1207`, `:1227` then `publish_task_death` `:1228`; `CONFIG_WATCHDOG_ACTION` default 3 = KILL), so a CAS-gated hook would skip the donation for every deadline/budget/watchdog-killed client and leak its grants. `DeathNotify::latch_death` (`:164`) is unchanged, and no hook is added to `deliver_task_death` (`:172-186`) — a second site would double-donate every split path.
- **INV-811-3 (single fold point, INV-MK-9).** The kernel never folds, frees or retypes a returned region; only the PD folds. The kernel copies descriptors and holds object references.
- **INV-811-4 (static bounds — two budgets, never conflated).** **(a) CSpace slot table** (design §6.1, closes exactly, no slack): `kMemMgrRowMaxCaps (16 client CNODE + 3 fixed row caps) + 32 region remainders + CONFIG_MEM_MGR_MAX_HOLES + CONFIG_MEM_MGR_RETURN_SLOTS + 1 reserved death slot + 1 BIND endpoint + 3 transient == CONFIG_CSLOT_COUNT (64)`; the Stage-A `static_assert` (`boot_sdf.hpp:190-192`) is rewritten with the knob-driven terms keeping the **equality**, and `nexios_config.h` gains the matching `#error` (`:1755-1757`). **(b) Untyped live count** (design §6): 37 (manager: 32 region + 4 hole + 1 in-flight carve) + 4 (region-holding clients) + 4 (reserve: debug/test seams + SRV=0 root) = **45 of the 64** system-wide `CONFIG_CAP_MAX_UNTYPED` — a live bound, not a slot count. **(c)** `CONFIG_MEM_MGR_MAX_QUARANTINE` (4), `CONFIG_MEM_MGR_UNCLAIMED` (4), `CONFIG_MEM_MGR_DONATION_RING` (8) are **not** CNode slots and **not** Untyped: they are PD-private arrays (two) and kernel static memory holding cap-object refs (one). They consume neither (a) nor (b) and must **never** be folded into the 45 summands.
- **INV-811-5 (no authority weakening).** `UNTYPED_RETURN` (111) accepts only a handle the caller already holds in its own CSpace and only of handover origin (design §3.3 steps 1-3): foreign → `MEM_RETURN_NOT_OWNED`, bad handle → `MEM_RETURN_BAD_HANDLE`, no free slot → `MEM_RETURN_SLOT_FULL` with the caller's cap intact. No pid/role allowlist anywhere.
- **INV-811-6 (snapshot/reset order, issue #320).** `mem_mgr_return::snapshot_reset()` drains the donation ring and releases the strong refs **after** the PD tables are reset; `test_isolate` reaches the manager through `sdf::mem_mgr_srv::get_pid()` (`test_isolate.cpp:1428` seam).
- **INV-811-7 (CONFIG cross-check).** Every new knob has a `#error` in `nexios_config.h` **and** a mirror in `tools/check-config.py`; `check-config.py` runs per arch × build, and `--release-profile` after any default flip.
- **INV-811-8 (cross-arch parity).** No arch-specific file is touched; all three arches build, link and run the new legs; the 2×3 matrix is the gate.
- **INV-811-9 (ABI monotonicity).** 111 is appended; 63 becomes `sys_unimplemented` **permanently** and is never reused (design §5.2, F20/#572 precedent at `syscall.hpp:562`); `NEXIOS_ABI_MINOR 0 → 1`.
- **INV-811-10 (death donation retains, never drops).** When the reserved death slot **and** all `CONFIG_MEM_MGR_DONATION_RING` entries are occupied, the funnel answers `MEM_RETURN_SLOT_FULL`, latches the dry report, and **keeps** both the frames and the ring occupancy. `PMM::free_page` is never called on this path, so §8.3 gate 6's co-assertion (typed `MEM_RETURN_SLOT_FULL` **and** PMM delta 0 **and** ring occupancy 8 in the same run) holds by construction (§7.4 arm 3).
- **INV-811-11 (no freeze-deny of 44–46 under `CONFIG_MEM_MGR_APPS=0`, design §5.3).** 44–46 keep their kernel implementation; `CONFIG_STATIC_POOLS_ONLY=1` freezes the PMM entry points for the certified (app-free) composition and never adds a deny to the 44–46 kernel arm. `CONFIG_MEM_MGR_APPS` governs **only** ALLOC/FRAME_MAP reachability for uncomposed app tasks.
- **INV-811-12 (control-path fault isolation).** The donation ring's `IrqGuard`/leaf lock is never taken from `deliver_task_death`'s poke-delivery loop or from an IPC receive path — no nested queue lock.

## STEP-BY-STEP CHANGES

### Increment B1 — kernel reclaim transport (first shippable increment)

1. `src/kernel/nexios_config.h` (after `:331`): add the 6 knobs, each a 4-line block (doc comment + `#ifndef` + `#define` + `#endif`): `CONFIG_MEM_MGR_MAX_HOLES 4`, `CONFIG_MEM_MGR_RETURN_SLOTS 4`, `CONFIG_MEM_MGR_MAX_QUARANTINE 4`, `CONFIG_MEM_MGR_DONATION_RING 8`, `CONFIG_MEM_MGR_UNCLAIMED 4`, `CONFIG_MEM_MGR_APPS 0` — the `APPS` comment must contain the words "master switch" so the profile gate discovers it (`check-config.py:474-485`). Extend the `#error` block (`:1743-1766`) with 7 check pairs (each knob's range, `APPS ∈ {0,1}`, `APPS=1 ⇒ SRV=1`) and replace the hardcoded `+ 3 + 45 >` (`:1755-1757`) with the symbolic identity `MAX_CLIENT_CNODES + 3 + 32 + MAX_HOLES + RETURN_SLOTS + 1 + 1 + 3 > CONFIG_CSLOT_COUNT`. Add the release-profile row for the new labelled master switch in the **same commit**: `memory|CONFIG_MEM_MGR_APPS|any|0|0|1|PENDING:WP2|WP2|PdRole::MEM_MGR|userspace/mem-mgr-pd.c|retained kernel ALLOC/FRAME_MAP fallback for uncomposed app tasks (design §5.3 residual 2)|pending:WP2` (target **1** — `validate_release_profile` rejects `release_default == target` for a PENDING row at `check-config.py:654-656`; without the row `check-config.py` fails on a discovered master switch missing from the manifest, so B1 cannot stay green). Delta 41.
2. `tools/check-config.py` (after `:364`): mirror the same 6 knobs + identity check.
3. NEW `src/kernel/memory/mem_mgr_return.hpp`: `MemReturnStatus` consumption, packed receipt helpers (`handle`, `slot`, `gen`), `install_gift(...)`, `flush_doorbell()`, `donate_on_death(TaskControlBlock &)`, `pending_count()`, `snapshot_reset()`; static storage only, no heap, doc on every entry point that it is reclaim-path safe. The PD owns `gift_head` drain in B2 — no second kernel consumer (`drain_one` removed at B1 code audit r2).
4. NEW `src/kernel/memory/mem_mgr_return.cpp`: the static receipt ring + `mem_mgr_donation_pending[CONFIG_MEM_MGR_DONATION_RING]` (strong refs, `static_assert(CONFIG_MEM_MGR_DONATION_RING <= 8)`), the leaf spinlock guarded by the callers' `IrqGuard`, ring-full → `MEM_RETURN_SLOT_FULL` + frames retained (INV-811-10), no allocation/free/fold/log.
5. NEW `src/kernel/syscall/syscall_handlers_untyped.cpp`: `Syscall::sys_untyped_return` — resolve the caller's own CSpace handle → kind/origin check (handover origin only) → slot install → Option B `MemMapPage` v2 descriptor-ring write + `Notify` doorbell pulse → packed receipt to the caller; typed denies on every failure; no `ENSURE`/`ASSERT` on a reachable-exhaustion branch (§8.3 gate 5).
5a. **[r4, Q-4=B] Define the `MemMapPage` v2 gift tail in B1** (the carrier step 5 writes and B2/B3 drain):
   - `src/kernel/task/boot_sdf.hpp` (after `MemMapEntry` / `MemMapPage` at `:248-270`): `struct MemGiftDesc { uint64_t receipt; uint64_t handle; uint32_t origin; uint32_t client_id; };` (24 B, `static_assert(sizeof(MemGiftDesc) == 24)`); `receipt` is the §3.3 packed `slot:8 | seq:40 | gen:16`; `origin` 0 = client return, 1 = death donation; `client_id` is the originating client PID (0 for death). Add v2 tail fields to `MemMapPage` after `entries[64]`: `uint32_t gift_head`, `uint32_t gift_tail`, `uint32_t gift_count`, `MemGiftDesc gifts[kMemMapPageGiftCap]` with `kMemMapPageGiftCap = CONFIG_MEM_MGR_RETURN_SLOTS + CONFIG_MEM_MGR_DONATION_RING` (default 12); keep `static_assert(sizeof(MemMapPage) <= CONFIG_PAGE_SIZE)` (current 2104 B + 16 B header + 12 × 24 B = 2408 B ≤ 4096). Ring indices monotone mod `kMemMapPageGiftCap`, `gift_count <= kMemMapPageGiftCap`; kernel writes descriptor fields then releases `gift_tail`, PD acquires `gift_tail` before reading and releases `gift_head` after drain.
   - **Version carrier:** bump `kMemMapMagic` (`boot_sdf.hpp:268`) from `0x4D454D51u` ('MEMP'|v1) to `0x4D454D52u` ('MEMP'|v2) and the matching `MEM_MAP_MAGIC` in `userspace/mem-mgr-pd.c:30` (ungated); no v1 fallback path, no dual carrier.
   - **QE parity pin (B1 test handoff):** `tools/meson/tests/test_mem_mgr_wire_parity.py` (QE-owned) must pin both `kMemMapMagic 0x4D454D52u` and `MEM_MAP_MAGIC 0x4D454D52UL` (literal suffixes), `sizeof(MemGiftDesc) == 24`, `offsetof(MemMapPage, gift_head) == 2104`, `gift_tail == 2108`, `gift_count == 2112`, `gifts == 2120`, and `sizeof(MemMapPage) == 2408 <= 4096`; `gift_count <= kMemMapPageGiftCap` is asserted in the kernel test leg (`mm_usermgr_untyped_return_install`), not the Python header-parity script. DEV does not edit that test file (test sanctity).
6. `src/kernel/syscall/syscall.hpp`: add `UNTYPED_RETURN = 111` and set `MAX_SYSCALL = 112` (`:154`); declare `sys_untyped_return`; append the table row in `syscall_table_[]` (`:525-660`); add two `static_assert` pairs pinning slot 63 == `sys_unimplemented` and slot 111 == `sys_untyped_return`. Delta 8.
7. `src/libc/syscall.h`: `#define SYS_UNTYPED_RETURN 111` beside `SYS_HEALTH_STATUS` (`:320`), `SYS_MAX 111 → 112` (`:433`), `NEXIOS_ABI_MINOR 0 → 1` (`:432`).
8. `src/kernel/task/taskdefs.cpp`: inside the existing `arch::IrqGuard` at `:1119-1130`, bind the return-slot table to the manager using **`sdf::mem_mgr_srv::get_pid()`** and the composed-client predicate from **`sdf::pd_registry::role_pid(sdf::PdRole::MEM_MGR)`** (`pd_registry.hpp:85`) — never a hand-rolled role lookup; `pd_pid_mem_mgr()` is only a TU-internal daemon-table accessor (`taskdefs.cpp:245`, no header declaration) and is **not** wired into any new call site. Add 1 `PENDING` row and the death-donation arm call. Delta 14.
9. Footprint bookkeeping per `FOOTPRINT ACCOUNTING` §A/§B rows landed by this increment + the five pin constants; committed last with the gate re-run.
10. `graphify update .` after the code lands (CLI only).

### Increment B2 — PD reclaim path (FREE enabled, receipts, holes, quarantine, unclaimed)
11. `userspace/mem-mgr-pd.c`: static `holes[CONFIG_MEM_MGR_MAX_HOLES]`, `quarantine[CONFIG_MEM_MGR_MAX_QUARANTINE]`, `unclaimed[CONFIG_MEM_MGR_UNCLAIMED]`; the §3.3 wire-state table; **delete the Stage-A `MEM_ERR_UNSUPPORTED` FREE arm and reply in the same change** (design §9 Stage B).
12. `userspace/mem-mgr-pd.c`: the gift drain on the **owner-selected Q-4 Option B** carrier only — read-only descriptor ring in the `MemMapPage` v2 tail + `Notify` doorbell pulse as wake; no dual path, no kernel-origin `MemRpc` gift.
13. `userspace/mem-mgr-pd.c`: unclaimed overflow → stop draining, dry-pulse (`kMemPressurePulseBase | 8`); quarantine full → typed `MEM_ERR_BUSY`.
14. `userspace/mem-mgr-pd.c`: keep the `CONFIG_MEM_MGR_APPS` arm (design §5.3 residual 2) until C2 — do not flip it here.

### Increment B3 — death donation arm
15. `src/kernel/task/scheduler_terminate.cpp`: add **one** call site inside `latch_task_death`'s existing `arch::IrqGuard` (`:163`), after `DeathNotify::latch_death` (`:164`): `mem_mgr_return::donate_on_death(dead);` — **unconditional, never gated on the `note_death_cause` CAS** (`:162` may keep returning `bool` as a diagnostic, but it is not the gate). `donate_on_death` self-claims the donation per TCB generation (first-caller-wins atomic claim on a per-TCB claim cell, 3-4 lines in `mem_mgr_return.cpp`), so the hook is exactly-once without the CAS. The CAS is **not** a valid gate: the cause is pre-recorded before latch on `scheduler_watchdog.cpp:346`/`:515` (watchdog KILL, default `CONFIG_WATCHDOG_ACTION 3`) and `scheduler_lifecycle.cpp:1207`/`:1227` (deferred-kill scan, then `publish_task_death` at `:1228`), so a CAS-gated hook would donate nothing for every watchdog/deadline-killed client. This one site still covers the fused path (`publish_task_death:145`) and every split removal path in INV-811-2(b). No hook in `deliver_task_death` (`:172-186`) or `publish_task_death` (`:135`). Delta 12 (unchanged cap).
16. `src/kernel/task/scheduler.hpp`: `note_death_cause` return type + the funnel comment naming the single B3 hook site. Delta 6.
17. `src/kernel/memory/untyped_handover.{hpp,cpp}`: publish the return-donation capability to the ring (§3.3 step 2). Deltas 8/16.
18. `mem_mgr_return.cpp`: the full-slot path retains frames with `MEM_RETURN_SLOT_FULL` + dry latch + ring occupancy 8 + PMM delta 0, with the doorbell-driven retry (§7.4 arm 3, INV-811-10).
19. `test_isolate` hook — QE-owned; DEV writes the stub name only (`mm_usermgr_snapshot_quiesce`): `snapshot_reset()` drains the ring and drops the strong refs after the PD tables reset.

### Increment B4 — supervisor dry pulse
20. `userspace/mem-mgr-pd.c`: at the four dry points (`MEM_RETURN_SLOT_FULL`, quarantine full, unclaimed full, budget deny) pulse the supervisor's pressure endpoint (`kMemPressurePulseBase | reason`, `memory/mem_pressure_notify.hpp:23-25`).
21. `memory/mem_pressure_notify.cpp` is **not** modified (WARN-1's `<= 2 tick` bound covers the supervisor side).

### Increment C1 — creation flip (FRAME_CREATE retired, retype-only, 44–46, CAP_RETYPE)
22. `src/kernel/syscall/syscall.hpp`: table slot 63 → `&Syscall::sys_unimplemented` (`:589`) — **permanent, never knob-gated** (design §5.2); the enum keeps `FRAME_CREATE = 63` as a retired number, never reused.
23. `src/kernel/syscall/syscall_handlers_shm.cpp`: delete `sys_frame_create` (`:51-92`) and its dead branches in the same commit as step 26's caller migration; the deletion funds the two slot asserts. Delta 20.
24. `src/kernel/cap/untyped.cpp` + `cap/cap.cpp` + `syscall_handlers_cap.cpp`: `CAP_RETYPE` (56) arg3 out-pointer child handle (§5.6) — `cap::retype(…, uint64_t *child_handle)` (`syscall_handlers_cap.cpp:176-204`), the child remains installed in the caller's own root CNode (`:184-185`) **and** its handle is returned in arg3; deltas 16 and ≤ 77 of existing headroom.
25. `src/kernel/syscall/syscall_handlers_misc.cpp`: 44–46 dispatch — a **composed** mem-mgr client goes to the mem-mgr RPC (`BREAK` / `STATS` / `BUDGET_SET`); everyone else keeps the existing kernel arm unchanged (design §5.3 residual 1). No deny is added, and nothing here is keyed on `CONFIG_MEM_MGR_APPS` (INV-811-11). `BUDGET_SET` without a minted authority cap → `MEM_ERR_POLICY`. Delta 30.
26. Client-path migration (§5.5.1, #811 file list): `elf_loader.cpp`, `elf.cpp`, `elf_shared.cpp`, `vmm.cpp`, `vmm_cap.cpp`, `task.cpp`, `syscall_handlers_shm.cpp` (channel frames), `proc_svc.cpp`, `proc_fork_carve.cpp`, `ipc/ipc.cpp` — each per its row in §B/§C/§D. Document the allowed boot/kernel-private allocation list in `docs/specs/mem-mgr.md` §6.
27. `src/kernel/cap/frame.cpp` (+12) and `src/kernel/cap/carved_object.cpp` (+12): the donation hook points (design §13 inventory).
28. Proc-mgr app reachability: `proc_fork_carve.cpp` composes an app CSpace carrying a mem-mgr client `CNODE` cap, with the manager pid from `mem_mgr_srv::get_pid()` and the client predicate from `pd_registry::role_pid`; `proc_svc.cpp` calls it. Fail-closed: a missing/foreign CNODE → typed deny, never a kernel-allocator fallback.
29. `userspace/mem-mgr-pd.c`: `MEMMGR_NO_SBRK` compile-time assert (zero `SYS_BRK` calls) + the app-client CNode path.

### Increment C2 — release profile flips + fallback deletion
30. `tools/meson/release-profile.tsv`: flip rows **30, 31, 32** in place — `PENDING:WP2 → ENFORCED`, `debug_default`/`release_default` set to the header's effective default (1/1 after the flip); **row 31 is `CONFIG_STATIC_POOLS_ONLY` and needs no new row**. **No new row here** — the one new row (the new master switch `CONFIG_MEM_MGR_APPS`) lands in step 1 (B1) with the knob, because `validate_release_profile` fails any discovered master switch missing from the manifest, and a PENDING row must carry `release_default != target` (`check-config.py:654-656`), so target is **1**:
   `memory|CONFIG_MEM_MGR_APPS|any|0|0|1|PENDING:WP2|WP2|PdRole::MEM_MGR|userspace/mem-mgr-pd.c|retained kernel ALLOC/FRAME_MAP fallback for uncomposed app tasks (design §5.3 residual 2)|pending:WP2`
31. Delete the `CONFIG_MEM_MGR_APPS` fallback after the composed app path is green on three arches (Q-6): remove the knob from `nexios_config.h`, its `check-config.py` mirror, the `#if !CONFIG_MEM_MGR_APPS` ALLOC/FRAME_MAP arms, and the release-profile row added in step 1. The 44–46 kernel arms are **not** part of this deletion (INV-811-11).
32. Header defaults for the certified build: `CONFIG_MEM_MGR_BOOTSTRAP 1`, `CONFIG_MEM_MGR_SRV 1`, `CONFIG_STATIC_POOLS_ONLY 1`, in the same commit as the row status flips; then re-run `check-config.py --release-profile` per arch × build.
33. Docs: `docs/specs/mem-mgr.md` §2/§5 (new ops, knobs, carrier), `docs/specs/microkernel-transition.md` rows `141-143` (profile), `227` (63 → RETIRED), `675`/`1410`/`1418` (M4/M12 status), `docs/specs/death-notify.md` if the Q-4 carrier changes the death record.
34. `audits/design-193-memmgr.md`: §13 inventory deviations (`mem_mgr_return.*` in place of `mem_mgr_boot.*`/`mem_mgr_srv.*`; `MEM_RETURN_*` in `cap_types.hpp`; errors in `boot_sdf.hpp`) and §8.3 gate 2 reworded to the in-tree numbers (63 retired, 111 added, `MAX_SYSCALL = 112`).

### Gate commands (canonical — replace the invalid `-Dconfig_defs` form)
- Per class, default profile: `python3 tools/meson/qemu_test.py --arch <arch> --build <debug|release> --class <class>`
- Config-override leg (dev/QE only, **not** certified — the profile gate reads header defaults only): `meson setup build/meson-<arch>-memmgr --cross-file cross/<arch>-elf.txt -Darch=<arch> "-Dconfig_defs=-DCONFIG_MEM_MGR_SRV=1,-DCONFIG_MEM_MGR_BOOTSTRAP=1"` then `python3 tools/meson/qemu_test.py --arch <arch> --build debug --class <class> --builddir build/meson-<arch>-memmgr`
- Certified 2×3 matrix (§8.3 gate 1): `bash scripts/run_all_classes.sh {x86_64,aarch64,riscv64} {debug,release}`
- Config + profile gate: `python3 tools/check-config.py --arch <arch> --build <debug|release> --release-profile tools/meson/release-profile.tsv`
- Footprint gate: `python3 tools/meson/check_footprint.py --root . --manifest tools/meson/footprint-manifest.txt`

## TEST STRATEGY

- **QE owns every test file** (`src/kernel/test/**`, `test_expected_counts.hpp`, `test_isolate.cpp`, `test_syscall.cpp`, `tools/meson/tests/**`). DEV writes stub names only (PROMPT-dev.md test sanctity). `mm_usermgr` is already registered in all three class lists (`list_tests.py:28,39,44`).
- **New legs (stub-first, `test_mm_usermgr.cpp`, class `mm_usermgr`) — Stage B:**
  - `mm_usermgr_untyped_return_install` — 111 with a handover-origin Untyped: receipt, slot, gen; doorbell pulsed once.
  - `mm_usermgr_untyped_return_deny` — bad handle → `MEM_RETURN_BAD_HANDLE`; foreign/descendant → `MEM_RETURN_NOT_OWNED`; caller's cap intact.
  - `mm_usermgr_return_slot_full` — 5th concurrent gift → `MEM_RETURN_SLOT_FULL`, donor cap intact, no frame movement (backpressure, not an error class).
  - `mm_usermgr_free_receipt_fold` — 111 then `FREE{handle, receipt}`: fold inside the manager; receipt consumption is once-only.
  - `mm_usermgr_free_deny_matrix` — no receipt → `MEM_ERR_NO_RECEIPT`; replayed/stale receipt → `MEM_ERR_STALE_RECEIPT`; the §3.3 wire-state table leg by leg.
  - `mm_usermgr_pin_quarantine` — pinned range: install succeeds, drain refuses, quarantine full → `MEM_ERR_BUSY`.
  - `mm_usermgr_dry_pulse` — each of the four dry points emits `kMemPressurePulseBase | reason`.
  - `mm_usermgr_death_reclaim` — donor dies between 111 and `FREE`; tracker delta 0; zero `PMM::free_page` on the death path; **full-slot leg: typed `MEM_RETURN_SLOT_FULL` + PMM delta 0 + ring occupancy 8 co-asserted** (§8.3 gate 6).
  - `mm_usermgr_death_split_path` — a split removal path (latch then deliver) donates exactly once, **including a pre-recorded-cause path** (`note_death_cause` already written at `scheduler_watchdog.cpp:346`/`:515` or `scheduler_lifecycle.cpp:1207`/`:1227` before latch; the leg must cover at least one of these); a double publish donates nothing.
  - `mm_usermgr_snapshot_quiesce` — `snapshot_restore()` after a gift/pin leaves the ring drained and the strong refs released.
  - `mm_usermgr_abi_surface` — `MAX_SYSCALL == 112`, slot 63 == `sys_unimplemented`, slot 111 == `sys_untyped_return`, ABI handler == `0x10001`.
  - `mm_usermgr_arch_parity` — the same assertions on all three arches.
- **Stage C legs:** `mm_usermgr_retype_only` (no `PMM::alloc_*` on any composed client path), `mem_mgr_static_pools_leg` (all 14 PMM entry points deny post-freeze, `CONFIG_STATIC_POOLS_ONLY=1`), `mm_usermgr_app_reachability` (composed app task reaches ALLOC/FRAME_MAP/44–46; uncomposed keeps the kernel arm, INV-811-11), `mk_inv_static_bounds`, `mk_retype_target_types`, and an extension of the existing `mk_inv_no_kernel_alloc` (`test_mem_handover.cpp:663`) to the reclaim/death path.
- **ABI golden (Q-3, same cycle):** QE regenerates the recorded surface at `src/kernel/test/test_syscall.cpp:1188-1201` (`k_abi_minor_mirror 0 → 1`, header line "Recorded … with NEXIOS_ABI 1.1 (MAX_SYSCALL = 112)") and adds the #746 changelog row; DEV does not edit that file.
- **Existing classes to run per increment:** `mm_usermgr` (primary), `core_syscall` (syscall/ABI surface), `capability` (CNode/`CAP_RETYPE`), `ipc` (death notify + queue), `core_memory` (PMM/VMM), `proc_elf` (ELF loader), `core_task` (scheduler funnel), `servers`, `testrunner`.
- **[r4, Q-4=B] B1 wire-parity pin (QE-owned):** `tools/meson/tests/test_mem_mgr_wire_parity.py` pins both literal suffixes `kMemMapMagic 0x4D454D52u` and `MEM_MAP_MAGIC 0x4D454D52UL`, `sizeof(MemGiftDesc) == 24`, `offsetof(MemMapPage, gift_head) == 2104`, `gift_tail == 2108`, `gift_count == 2112`, `gifts == 2120`, `sizeof(MemMapPage) == 2408 <= 4096`; `gift_count <= kMemMapPageGiftCap` belongs in the kernel test leg (`mm_usermgr_untyped_return_install`). DEV hands the v2 layout to QE in the B1 handoff and does not edit that test file.
- **Tool gates:** `check-config.py` × 3 arches × 2 builds incl. `--release-profile`; `check_footprint.py`; `tools/meson/tests/test_mem_mgr_wire_parity.py`, `test_release_profile_gate.py`, `test_flag_parity.py`, `test_footprint_gate.py`.
- **History rows:** one auto row per class run (`python3 tools/meson/test_history.py`, done by `qemu_test.py`).
- **SIL 3 process:** plan audit APPROVED before any code → per-increment code audit on `git diff main -- <files> > audits/pending_patch.diff` → 2×3 matrix before the release-profile flip.

## SIL 3 / SAFETY RISKS

- [S1] **Ring-full drop** — INV-811-10: retain + typed `MEM_RETURN_SLOT_FULL` + dry latch + the §8.3 gate-6 co-assertion. The coder must not add any "free to avoid a leak" arm on the death path.
- [S1] **Double donation on split removal paths** — one hook site, inside `latch_task_death`, self-claiming per TCB generation (never gated on the `note_death_cause` CAS — the deferred-kill/watchdog paths pre-record the cause); none in `deliver_task_death`/`publish_task_death`; proven by `mm_usermgr_death_split_path` covering a pre-recorded-cause path.
- [S1] **IRQ-off / lock-order violation (INV-PROC-3)** — the ring lock is a leaf taken only inside the existing `IrqGuard` windows (`scheduler_terminate.cpp:163`; the 111 entry); no allocation, fold, PMM call or log under the lock.
- [S1] **Receipt forgery → double fold** — receipt is (slot, gen) with a manager-side gen check; replay → `MEM_ERR_STALE_RECEIPT`; the manager folds on provenance alone only for the death path (§3.3 wire-state 2).
- [S1] **Authority weakening on a new syscall entry** — 111 resolves only the caller's own handle and only handover origin; no pid/role allowlist.
- [S1] **ABI number collision / surface drift** — 107 is live `HEALTH_STATUS`; 111 is appended, `MAX_SYSCALL = 112`, `NEXIOS_ABI_MINOR 0→1`, golden regenerated in the same cycle.
- [S1] **Slot-budget arithmetic** — symbolic equality `static_assert` + `#error` + `check-config` mirror; quarantine/unclaimed/donation ring excluded from the 45 (INV-811-4(c)).
- [S1] **Freeze-deny of 44–46 under `APPS=0`** — INV-811-11: `STATIC_POOLS_ONLY` freezes the PMM for the certified app-free composition and never shadows the 44–46 kernel arm.
- [S1] **Footprint pin drift** — the exact delta table (§A/§B/§C) + pin arithmetic (§E), manifest commit last, gate re-run; no placeholder left to "adjust later".
- [S1] **Reclaim-path allocation (INV-MK-1)** — static tables only, `static_assert`-bounded, no MemPool draw; `mk_inv_no_kernel_alloc` extended to this path.
- [S2] **Gift / death-origin carrier (Q-4)** — resolved by owner as Option B (`MemMapPage` v2 tail descriptor ring + doorbell); B1 implements the v2 wire layout and kernel gift writes, B2/B3 consume them.
- [S2] **`FRAME_CREATE` retirement while callers remain** — step order: the table slot flips in the same commit as the caller migration (steps 22/23/26), never earlier.
- [S2] **proc-mgr app reachability has no in-tree precedent** — the composed path is fail-closed (missing/foreign CNODE → typed deny), never a kernel-allocator fallback.
- [S3] **Doc/graph staleness** — `mem-mgr.md`, `microkernel-transition.md`, `death-notify.md`, design §8.3/§13, `graphify update .`.

## OPEN QUESTIONS

### Resolved this revision (no owner action)

- **Q-1 (footprint pin — RESOLVED, in-tree precedent).** Approve the three new production TUs (`memory/mem_mgr_return.{hpp,cpp}`, `syscall/syscall_handlers_untyped.cpp`) as **baseline-0 manifest rows** (`0 96 96`, `0 380 380`, `0 96 96`; precedent: the #770 baseline-0 rows, `check_footprint.py:35-38`) with pins `POST_DELETION_FILES 506→509`, `POST_DELETION_LINES` unchanged `145731`, `CANONICAL_CPP 155→157`, `ALLOWANCE_LINES 9350→10293`, `TOTAL_CEILING 155081→156024`. Every new delta is a **named** `EXPECTED_DELTAS` row because the "other" pool is 650/650 full. **`proc/proc_svc.cpp` is not a host** (Q-1 rejected: it has 266 lines of headroom but cross-subsystem coupling; it only becomes a *caller* in step 28).
- **Q-2 (knob header growth — RESOLVED, exact accounting).** `nexios_config.h` grows by exactly **41 lines** (24 for the 6 knob blocks, 14 for the 7 `#if`/`#error` pairs, 3 for the symbolic CSpace identity check) paid by a named delta (`2586 → 2627`), not by comment condensation. No file in this plan relies on condensation; every zero-headroom file has an exact delta (§B/§C) or an exact headroom cap (§D).
- **Q-3 (ABI surface — RESOLVED).** `NEXIOS_ABI_MAJOR 1` / `NEXIOS_ABI_MINOR 0` (`src/libc/syscall.h:431-432`) → bump **minor `0 → 1`** (`0x10000 → 0x10001`, "v1.0 → v1.1"); `SYS_MAX 111 → 112`; the #746 contract applies — changelog row plus the golden surface record, which **QE regenerates in the same cycle** (`test_syscall.cpp:1188-1201`: `k_abi_minor_mirror 0 → 1`).
- **Q-6 (knob default vs #811 — RESOLVED, both texts satisfied).** `CONFIG_MEM_MGR_APPS` default **0** at B1 (this is the owner action design §12 Q-2 left to the plan pass: "the knob's default at the plan pass" — exercised here, not deferred). #811 requires the fallback **gone** at Stage C: step 1 adds its release-profile row (with the knob; target 1), and step 31 deletes the knob, its mirrors, its `#if` arms and its row once the composed app path is green on three arches. Result: the first release ships with no `CONFIG_MEM_MGR_APPS` fallback and app tasks reach the manager through proc-mgr composition; design §5.3 residual 2 is closed rather than carried. This is the only reading under which design §12 Q-2, design §5.3 and #811's DoD all hold, so it is decided here.
- **Q-5 note (no silent deferral).** Stage C is fully specified (steps 22-34) and remains in-scope for #811 under the owner-confirmed staged-increment schedule (option B).

### OWNER DECISION 1 — Q-4: kernel-origin gift and death-origin carrier (RESOLVED: Option B, #811 comment 8280913177)

**(a) Conflict and evidence.**
- Design §7.4 arms 1-2 (`design-193-memmgr.md:620-635`) install the donation into the reserved death-return slot, then park overflow in the kernel ring `mem_mgr_donation_pending[CONFIG_MEM_MGR_DONATION_RING = 8]`, and "Notify-pulse the doorbell"; §3.3 describes the *client* gift arriving as a kernel-origin `MemRpc` (identity via `Message.sender_id` bit 63, `docs/specs/mem-mgr.md:54-60`). The rejected D-811-1 followed that literally: send a kernel-origin 48-B `MemRpc` gift message + `Notify` pulse.
- **§8.3 gate 4** (`design-193-memmgr.md:683-686`) is evidence, not narrative: "the PMM free count, the window-scoped counter (#639), the task/queue/endpoint counters and **the IPC-queue delta are unchanged**". A kernel-origin message enqueued on the mem-mgr's return endpoint changes the IPC-queue delta while it sits there, and no kernel-side non-blocking origin-send primitive exists today (`ipc/ipc.cpp` has 15 lines of footprint headroom; `Message` is fixed-size `sender_id/type/data/buf_handle`).
- **One 48-B message cannot carry the death-origin record set**: a dying client can hold several grants (the ring holds up to 8 entries, each a strong cap-object ref, §7.4 arm 2), so the death path needs a *batch* record shape that the single-message client gift path does not, and the manager must be able to tell death origin from client origin (it folds death gifts on provenance alone, §3.3 wire-state 2).
- The §8.3 gate-6 full-slot leg (`:689-692`) additionally requires the retry to be **doorbell-driven**, which rules out a polled design.

**(b) Options and consequences.**
- **A — kernel-origin `MemRpc` gift message + `Notify` pulse** (the rejected D-811-1, completed). Requires a bounded kernel-origin send (≤ 15 lines in `ipc.cpp`), one message per gift and up to 8 per death burst, plus an IPC-queue accounting rule. **Consequences:** §8.3 gate 4 must be amended to "IPC-queue delta 0 measured after the drain, transient ≤ 1 per gift" — a design + gate-wording change the auditor must re-review; a new kernel IPC surface on a cap-free path; a full death burst enqueues 8 messages.
- **B — read-only descriptor table in the reserved map page tail (`MemMapPage` v2) + the existing `Notify` doorbell pulse.** The map page is already kernel-written and PD-read-only (`docs/specs/mem-mgr.md:40-50`); its tail after `entries[64]` (64 × 32 B + header in a 4096 B page) holds a small kernel-written ring: `gift_head`, `gift_tail`, and `GiftDesc[CONFIG_MEM_MGR_RETURN_SLOTS + CONFIG_MEM_MGR_DONATION_RING]` with an explicit origin tag (client vs death) and a batch count for death bursts; ACQUIRE/RELEASE ordering on the counters, `static_assert(sizeof(MemMapPage) <= 4096)`. **Consequences:** **no IPC queue item at all, so §8.3 gate 4 stays literally 0**; no new kernel send primitive; the doorbell retry stays event-driven (gate 6); costs a `MemMapPage` version bump + `test_mem_mgr_wire_parity.py` update + one PD drain leg, and the tail layout must be pinned in the wire-parity test.
- **C — no carrier: install into the reserved slot, park the rest in the kernel ring, let the PD discover pending gifts at its next service.** **Consequences:** smallest kernel change and gate 4 unchanged, but §7.4's "event-driven, not polled" and gate 6's doorbell-driven full-slot retry both need design amendments, and a parked gift has no service bound.

**(c) Recommendation: B.** It is the only option that satisfies §8.3 gate 4 (queue delta 0) literally, keeps the §7.4/gate-6 doorbell retry, needs no new kernel send primitive, and uses an already-read-only kernel-written page — at the cost of one wire version bump and one PD drain leg.

**(d) Owner question.** "Which carrier should the kernel use for mem-mgr gifts, for **both** client and death origins: (A) a kernel-origin `MemRpc` gift message plus a §8.3 gate-4 wording amendment for transient queue occupancy, (B) a read-only descriptor table in the `MemMapPage` v2 tail plus the existing `Notify` doorbell — recommended, (C) no carrier (polled parking, with §7.4/gate-6 amended)? If (A), is the gate-4 amendment acceptable?"

### OWNER DECISION 2 — Q-5: cycle and issue scope (RESOLVED: Option B, #811 comment 8280913177)

**(a) Conflict and evidence.** #811's body mandates Stages A–C end to end ("Implement `audits/design-193-memmgr.md` end-to-end (Stages A–C), closing its stated M14 residuals so the first release is not app-exempt"), records **"Effort (eng-weeks): 8–12"**, and carries a **single** Definition-of-done checkbox ("mem-mgr PD live in release …, retype-only creation, no post-init PMM allocation on client paths, typed OOM/budget/quarantine/death-reclaim tracker-zero"). It is a child of #49, has **no child issues** (`has_children: false`), and its milestone is v0.6.1. The SIL 3 pipeline audits one diff at a time (`AGENTS.md`), and the deliverable above is roughly 929 gated production lines plus `userspace/mem-mgr-pd.c` plus a full QE class.

**(b) Options and consequences.**
- **A — single cycle.** One plan audit (this one), one code audit over the whole B1…C2 diff, one 2×3 matrix at the end. **Consequences:** the largest WP2 diff ever handed to the SIL 3 lane; a matrix failure is hard to localise across five increments; DoD met exactly as written; no issue churn.
- **B — staged inside #811 (recommended).** Five landings (B1, B2/B3, B4, C1, C2), each with its own code audit, its own 3-arch gate and a checklist comment on #811; the release-profile rows stay `PENDING:WP2` until C2. **Consequences:** each diff is individually auditable and bisectable; DoD text unchanged and still met in full; no new issue; #811 stays open until C2.
- **C — split Stage C into its own tracked issue**, referenced from #811, with an **owner amendment** to #811's DoD (Stage B-only DoD). **Consequences:** #811 can close earlier; but #811's written DoD ("retype-only creation, no post-init PMM allocation on client paths") would no longer be delivered by #811 itself, so the amendment must be explicit and the new issue must be in the v0.6.1 milestone; a second issue's DoD has to be written.

**(c) Recommendation: B.** It keeps #811's DoD verbatim, avoids a second issue, and gives the auditor one increment per diff. Option C is reasonable only if the owner wants #811 closable before the creation flip.

**(d) Owner question.** "Which schedule and tracking do you want for #811: (A) one cycle for Stages B+C, (B) staged increments B1/B2-B3/B4/C1/C2 inside #811 each with its own audit and gate — recommended, or (C) split Stage C into a new tracked issue with an owner amendment to #811's DoD?"
