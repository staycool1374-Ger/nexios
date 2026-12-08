# PLAN: F16 — log-srv completion: retire PRINT=4 and KLOG=48 (#569)

**Revision r2** — resolves the REJECTED plan audit
(`audits/report-20261208-170000-569-plan.md): **[S2]-1** (fuzz safe-list, blocking),
**[S2]-2** (class names `syscall` -> `syscall_core`/`syscall_fuzz`, blocking), and
**[S3]-3..[S3]-7** (one corrected fact with its arithmetic re-derived, two attribution fixes, the
no-reuse citation, the commit-4 gating restatement, and the ABI-surface retirement pin — none
declined). Everything the audit recorded under *Verified sound* is unchanged. The table below is
the r1 -> r2 changelog.

## AUDIT RESOLUTION (r1 -> r2)

| Finding | Resolution | Where |
|---|---|---|
| **[S2]-1** (blocking) — `test_syscall_fuzz.cpp:73-78` keeps `PRINT` in the fuzz safe-list and asserts `ret == 0 || ret == UINT64_MAX` (:88), so post-retirement `-38` fails the class. | **FIXED.** `syscall_fuzz` is now an explicit member of the QE retirement migration: `PRINT` leaves the safe-list (PAUSE-shaped comment, the `SyscallNumber::PAUSE` exclusion precedent at `test_syscall_fastpath.cpp:121`) **atomically with commit 4** (same rebase, same landing, no tag between). Also recorded as a blocking precondition in S2 and in the commit-4 block. | Baseline fact 13, S2, commit 4 (§14/§18), GATES migration |
| **[S2]-2** (blocking) — the class `syscall` does not exist; the tree has `syscall_core` (`test_syscall.cpp`) and `syscall_fuzz` (`test_syscall_fuzz.cpp`) at `test_registry.cpp:810-811`. | **FIXED.** Every recipe, handoff, invariant and gate reference renamed: `syscall_core` + `syscall_fuzz` (+ `syscall_fastpath`, which needs **no** edit — it derives its membership from `k_syscall_fast[]`, see fact 13). | fact 2/13, S4, AFFECTED FILES, commit 4, GATES (migration + class run list), timeouts |
| **[S3]-3** — "40 B `LogRpc`" vs the tree's 48 B. | **CORRECTED WITH THE DERIVATION.** Verified field-by-field at `log_srv.hpp:48-63`: `sizeof(LogRpc) == 40` (1+1+2 pad to 4; +4+4+4 = 16; two `uint64_t` 16..31; +2+2+4 = 40, align 8 -> 40). The "*48 B*" the audit read is the header's own **label** ("48 B wire struct") and the ceiling in `static_assert(sizeof(LogRpc) <= 48)` — 48 is the `CONFIG_IPC_FAST_PAYLOAD_BYTES` budget, not the size. The plan now states both the measured size and the label so the gate reads unambiguously. | Baseline fact 3 |
| **[S3]-4** — `test_syscall.cpp:406` dispatches PRINT (slot 4), not KLOG. | **FIXED.** Fact 2 now attributes `:869 syscall_klog_read` to slot 48 and names `:406 syscall_dispatch_print_noop` as a slot-4 pin in its own sentence (plus the new fact 13 entry). | Baseline fact 2, fact 13 |
| **[S3]-5** — step 8 `static_cast<uint32_t>(id)` lacked the no-reuse citation. | **FIXED.** Step 8 now carries the verbatim #568 rationale: the cast is the **wire field width**, not a task-table index; ids are monotonic u64 with no reuse (`scheduler_id_table.cpp:73-95`, cited in `task.cpp:3115-3121`), and a wide id fails closed at the S11 guard before it reaches the proxy. | Step 8 |
| **[S3]-6** — "commit 4 gated on QE migration" was incoherent. | **FIXED.** Restated as a **rebase + back-to-back landing** contract: commit 4 rebases onto the merged QE migration, both legs land in the same push, no release tag between commit 4 and commit 5, and both QE legs are green before commit 5. | Commit-4 header, §18, S2 |
| **[S3]-7** — advisory: pin slots 4/48 -> -38 in the ABI surface test. | **FIXED (accepted, QE-owned).** `syscall_abi_surface_mirror_and_version` (`test_syscall.cpp:1046-1101`, already pinning slot 36 -> -38) gains `g_print_ret`/`g_klog_ret` == -38 in the same migration; its existing `KLOG == 48` number assert (:1051) stays valid because the number is preserved. | GATES migration bullet 4 |

Source: planner subagent, dev lane, branch `main` @ `ffb50f17b` (baseline for the OFF-leg
identity gate). #568 sched-policy landed at knob 0 (`PdRole::SCHED_POLICY_SRV`), #566 entropy-srv
likewise; both are the freshest strangler shapes and are copied structurally here.
Issue #569 (F16, milestone v0.6.1 "Transition to full Microkernel", labels `feature` /
`microkernel-transition` / `kernel:log` / `sil3-relevant`).
Normative anchors: `docs/specs/microkernel-transition.md` §3.2 T-1 rows 4 (:128) and 48 (:155),
§8.6 (:706 "retires 4 and 48 into log-srv"), §8.9 (:962-972), §9.3 restartable row (:1070),
§13.3 (:1180 `log_no_block`), §13.4 (:1192 `logging_debug`), §14 M7 row (:1211),
§15 F16 row (:1245), §16 Q5 (:1260 interim 5000-tick guard) and Q6 (:1261).
Strangler step **a** per §8.9: the existing `CONFIG_LOG_SRV` knob (0 = shipped default) is
*widened* — generation-tagged PID cell, FALLBACK tri-state, bounded read RPC, one-way
never-blocking push, mirror + drain, owner-death latch — with routing and retirement landing behind
that knob's `#if` arms. Commit 5 (the flip) is the only default-value change.

**Scope sentence (read this first).** §8.9.1/§8.9.2 are normative and are **not** changed by this
issue: the kernel keeps `log::DmesgService` + `log::KlogService` as the authoritative rings, the
kernel keeps the panic raw path, and log-srv is a **sink and mirror** — never the source of truth
for diagnostics. What F16 adds is (a) the *sink* (a bounded, never-blocking record forward from the
kernel drain task into the PD mirror), (b) the *read verdict* on syscall 48 (policy prefix; the
kernel still performs the ring walk and the user copy), and (c) the **retirement of the two
syscall numbers** into the fail-closed `sys_unimplemented` slot (T-1 rows 4/48, §8.6:706).

---

## RETRIEVAL (audit check-7; query, result count, disposition)

- `graphify query_graph "log service log-srv syscall PRINT KLOG dmesg klog kernel logging path"`
  -> **USED** (653 nodes, BFS depth 3): `log_srv.cpp`, `LogRpc`, `log_srv_rpc()`,
  `log_srv_bind_op()`, `user/log-srv.c`, `KlogService` (`log/ring_buffer.hpp:107`), `RingBuffer`,
  `panic()` (`kernel.cpp:1954`), `printf()` (`libc/stdio.c:181`), `syscall_task()`, `syscall.h`,
  `dmesg.md`, `printf-probe.c`. Used to fix the three seams (proxy, drain task, syscall handlers)
  and to prove printf never reaches slot 4. Scheduler/PMM/APIC node noise **IGNORED** (no
  scheduling, memory or interrupt change here).
- `graphify query_graph "syscall dispatch table PRINT 4 KLOG 48 handler sys_write"`
  -> **USED** (182 nodes): `syscall_table_` (`syscall.hpp:509`), `k_syscall_fast[]` (:227),
  `SYSCALL_FAST_MASK`, `sys_unimplemented`, `handle_fast`, `RingBuffer::read/clear`. Confirms the
  two table rows to be edited (offset 4 -> :514, offset 48 -> :558) and the FAST-mask consequence
  of retiring slot 4.
- `graphify query_graph "log_srv.cpp log_srv.hpp Sink Drain PublishRing LatchSymbols API"`
  -> **USED** (533 nodes): `LogRpc` (`log_srv.hpp:48`), `log_srv_rpc` (:85), `log_srv_bind_op`
  (:119), `send_sync_bounded` (`ipc.hpp:145`), `dmesg_task_main`. Confirms the #51 proxy is
  declaration-complete but *state-incomplete* (baseline fact 3).
- `graphify query_graph "sys_print sys_klog syscall_debug_print serial raw write panic path"`
  -> **USED** (17 nodes, small): `sys_print` (`syscall.hpp:265`), `sys_klog` (:355), `panic()`,
  `Serial`. Confirms PRINT is a no-op and that the panic raw write is a separate `Serial` path,
  not a log-srv client (**kept**, D7).
- `graphify query_graph "TaskControlBlock cleanup latch note_dead_owner entropy sync sched policy teardown"`
  -> **USED** (107 nodes): the four existing latches in `task.cpp:3085/3091/3098/3106` plus
  `sched::sched_policy_srv::note_dead_owner` at `:3122` — the exact insertion point for the log-srv
  latch (step 8) and the "no lock, no IPC, no dmesg" shape they all share.
- `graphify query_graph "test class naming logging_dmesg logging_klog logging_debug testhistory prefix"`
  -> **PARTIALLY USED** (28 nodes): `run_logging_dmesg_group`/`run_logging_klog_group`
  (`test_registry.cpp:653-654`), `register_dmesg_tests`, `ClassSection`. Confirms there is **no**
  `log_srv` class today (#51 shipped shell probes only) — **IGNORED** for the timeout table
  (nothing to read: `log_srv` has no `test-policy.tsv` row yet).
- `obsidian_search_vault` (vault `jarvis`) dispositions:
  - "log-srv" -> **20 hits, USED**: `specs/microkernel-transition.md` :131/158/706/970-975/1073/
    1214/1248, `specs/driver-pds.md:188` ("TERM_SRV + LOG_SRV are policy-only"),
    `audits/plan-191-515-supervisor-m5.md:375` (`sup_restart_cycle` kills log-srv — the restart
    precedent), `audits/plan-564-stageB.md:205` (every policy-only PD uses SS(1,10,0); log-srv is
    named in the list — so the row's priority/period must not move).
  - "log-srv completion M7", "PRINT KLOG logging_debug log_no_block" -> **0 hits**: no prior F16
    design exists; this plan is the first artifact. "SYS_PRINT" -> 2 hits, both historical audit
    snapshots (`audits/report-20260903-*`) recording "sys_print: return 0" — **USED** as
    corroboration of baseline fact 1 (PRINT is a no-op), **IGNORED** as design input.
  - "plan-572" -> **5 hits, USED**: the PAUSE retirement precedent
    (`audits/f20-libc-syscall-audit-572.md`, `audits/report-20261127-572-plan.md`) — the
    slot-to-`sys_unimplemented` shape this plan reuses verbatim for PRINT/KLOG.
- `prompts/LEARNINGS.md` active cautions -> **USED**: #23 (per-function objdump identity — totals
  mislead), #37/#38 (`send_sync` has no reply matching; the in-tree libc writes the reply over the
  request buffer, so the PD answers with plain `ipc_send` to `req.owner_id`), #22 (no pause-spins;
  bounded waits), #31 (a history row per run), #354 (`entries_` is always populated on x86 — a
  retired slot pointing at `sys_unimplemented` keeps `has_handler` semantics intact off-x86).
- **IGNORED (with reason):** `specs/term-srv.md` beyond its log-srv rows (terminal emulation is
  #51-scoped and closed), `docs/specs/dmesg.md` beyond the renderer contract (no change to the ring,
  the catalog format or the renderer), and every `audits/design-*memmgr*` hit (memory subsystem, no
  logging content).
- Prior art read directly, as-is at `ffb50f17b`: `src/kernel/log/log_srv.{hpp,cpp}` (whole),
  `src/kernel/log/dmesg.hpp` (:190-320), `src/kernel/log/dmesg_catalog.hpp` (:40-110, :409-411,
  :615), `src/kernel/task/dmesg_task.cpp` (whole), `src/kernel/task/taskdefs.cpp` (:280-310,
  :480-510, :625-640), `src/kernel/task/boot_sdf.{hpp,cpp}` (role enum, `sdf_row` :690,
  `sdf_zero_caps_allowed`/`sdf_policy_only` :756-776, `pd_owns_device` :981, restart class :1086,
  failsafe :1132, `sdf_role_bounds`/`sdf_check_bounds` :998-1044),
  `src/kernel/syscall/syscall.hpp` (:47, :79, :91, :227-252, :505-560),
  `src/kernel/syscall/syscall_handlers_misc.cpp` (:75-78, :440-499, :502-559),
  `userspace/log-srv.c` (whole), `src/services/shell.cpp` (:420-435, :2790-2801, :2857-2868),
  `src/libc/gen/nexios_syscalls.{c,h}`, `tools/gen_syscall_stubs.py`,
  `docs/specs/microkernel-transition.md` §3.2/§7.1/§8.6/§8.9/§9.3/§13.3/§13.4/§14/§15/§16,
  `audits/plan-568.md` (full), `docs/specs/{sync-srv,entropy-srv}.md`.

**Baseline facts that shape this plan (verified at `ffb50f17b`):**

1. **PRINT (4) is already a no-op.** `Syscall::sys_print` (`syscall_handlers_misc.cpp:75-78`)
   ignores every argument and returns `SYS_ERR_OK`. There is **no** in-tree caller
   (`nexios_sys_print` is an unused generated stub, `src/libc/gen/nexios_syscalls.c:66`; the number
   define is `src/libc/syscall.h:37`). Userspace console output is `write()` -> `SYS_WRITE` (13)
   (`src/libc/picolib_stubs.c:42`, `src/libc/stdio.c:9/14/194`) — it never touches slot 4.
   Consequence: there is no behaviour to migrate or preserve; the slot is dead weight (D3).
2. **KLOG (48) is a live kernel ring read.** `sys_klog` (:502-559) reads `DmesgService` via
   `for_each` + `format_dmesg_entry` into a user buffer, `flags==1` clears the ring, and the user
   copy is SMAP-windowed with `g_user_access_recover_ip` + `NEXIOS_FAULT_RECOVERY_KEEP` (MP-4).
   Zero in-tree userspace callers; **two kernel tests** exercise the two slots through dispatch,
   in **class `syscall_core`** (`test_syscall.cpp`): `:869 syscall_klog_read` drives **slot 48**
   (clear + `dmesg_push_base` + the dispatch read), and `:406 syscall_dispatch_print_noop` drives
   **slot 4** (asserting the no-op returns 0). They are separate pins on separate numbers and must
   be migrated separately (fact 13).
3. **The #51 proxy exists and is state-incomplete.** `log/log_srv.{hpp,cpp}` carries a
   **40 B** `LogRpc` — verified field-by-field at `log_srv.hpp:48-63`: `uint8_t op` +
   `uint8_t flags` + `uint16_t rsvd` (4), three `uint32_t` (:11 bytes -> 16), two `uint64_t`
   (16..31), `uint16_t status_op` + `uint16_t status` + `uint32_t rsvd2` (32..39) = **40 B** at
   align 8. The header's "48 B wire struct" comment and `static_assert(sizeof(LogRpc) <= 48)` are
   the **`CONFIG_IPC_FAST_PAYLOAD_BYTES` budget label**, not the size; the userspace mirror
   (`userspace/log-srv.c:20-32`) declares the same field order and is therefore also 40 B. (Audit
   S3-3 read the label as the size — the arithmetic above is the correction, and v2 deliberately
   *fills* the 64 B message instead of the 48 B fast budget.) It also carries
   `g_log_srv_pid` (**ungenerationed**), `g_log_srv_epoch`, a 16-entry tombstone ring
   with **no drain and no call site** (`log_srv_note_dead_owner` has **zero callers** in the tree),
   `log_srv_rpc` with a hardcoded `kRpcGuardTicks = 5000` and identity checks on
   `sender_id`/`epoch`/`owner_id`/`owner_gen` only (**no op echo check**), no stats, no `is_self`,
   no `snapshot_reset`, no verdict type. Ops are BIND/SINK_PUSH/SINK_DRAIN/METER/INJECT_DROP; the
   PD answers `-ENOSYS` for SINK_PUSH/SINK_DRAIN/METER (`userspace/log-srv.c:73-76`) — a step-a
   placeholder (§8.9 was never completed; T-1 :970 still says "proxy exists").
4. **The SDF row is already correct and needs no enum change.** `PdRole::LOG_SRV` exists at
   position 9 in the 20-role enum; `sdf_row(LOG_SRV)` returns 0 ("empty set by structural rule",
   `boot_sdf.cpp:690-693`), `sdf_zero_caps_allowed`/`sdf_policy_only` include it (:756-776),
   `pd_owns_device` returns false (:981), `sdf_role_restart_class` -> `Restartable` (:1086),
   `sdf_role_failsafe` declares `bit_out = 1` (:1132). `kPdRoleCount` stays **20**; no `-Wswitch`
   arm, no `tcb_control` tripwire and no `server_params_valid` ceiling moves.
5. **The daemon row is already wired at knob 0.** `taskdefs.cpp:495-503` inside `#if
   CONFIG_LOG_SRV`: `{"log-srv", SPORADIC_SERVER, ..., 20, 10, 0, 1, 10, ..., SPORADIC,
   pd_restart_log_srv, 9}`; `pd_restart_log_srv` (:288-296) calls `log_srv_on_restart(pid)`;
   `pd_set_log_srv`/`pd_pid_log_srv` (:298-303). SS(1,10,0) is the policy-only-PD convention
   (`audits/plan-564-stageB.md:205` names log-srv) — **the row is not edited** except its comment.
6. **The knob exists, the ENFORCE leg does not.** `nexios_config.h:2083-2089` `CONFIG_LOG_SRV` (0)
   and `:2097-2101` `CONFIG_LOG_SRV_FAULT_INJECT` (0) with validators at `:1890-1891` and
   `:2064-2071`. There is **no** `CONFIG_LOG_SRV_ENFORCE`, no `_RPC_TIMEOUT_TICKS`, no
   `_MAX_OWNERS`, no mirror/read-window bound — the #566/#568 knob shape is missing here.
7. **The panic path is independent.** `panic()` (`kernel.cpp:1954`) writes through `Serial`/
   `raw_write` (`lib/logger.hpp:58`) and pushes a BASE/FATAL record through `dmesg_push_sev`; it
   never calls `sys_print`, `sys_klog` or any PD. §8.9.2 keeps it (D7).
8. **Two rings, two consumers.** `DmesgService` (structured `LogEntry`, `kMessageCap = 96`,
   `DMESG_RENDER_CAP = 256`, ring `CONFIG_DMESG_CAPACITY`) is popped destructively by
   `dmesg_task_main` (`task/dmesg_task.cpp:29`, prio 1 / period 500, `taskdefs.cpp:632`) and read
   non-destructively by `sys_klog` (`for_each`) and the shell `dmesg`. `KlogService` is the text
   ring behind `Logger`/`putchar`/`puts` (`log/ring_buffer.hpp:107`) and has its own reader tests —
   **no syscall** reads it today. The drain task is the only task-context consumer that can host the
   sink forward (D2).
9. **Message budget.** `CONFIG_IPC_MAX_MSG_SIZE = 64`, `CONFIG_IPC_FAST_PAYLOAD_BYTES = 48`
   (`nexios_config.h:221-228`); `Message::data` is 64 B (`static_assert` in
   `test_buffer_pool_deterministic.cpp:159`). The #51 `LogRpc` is 40 B, so a structured record
   (subsys + severity + code + tick + owner + a 28 B text tail) fits a single message **exactly** at
   64 B — no fragmentation machinery beyond a 4-chunk record for the 96 B `message` field.
10. **`IPC::send` with `IpcFlags::NONBLOCK` exists** (`ipc.hpp:39/120`: "fail immediately when the
    queue is full"), and `send_sync_bounded_err` (:163) is the typed bounded-call core #566/#568
    use. §8.9.3 ("producers never block on log-srv") therefore maps to: **push = one-way NONBLOCK,
    verdict = bounded `send_sync_bounded_err`** (D4).
11. **dmesg catalog tail is `DAEMON + 34`** (`dmesg_catalog.hpp:108`, from #568); `+35..+38` are
    free and `catalog_table_valid` (:615) enforces ascending uniqueness at compile time. Every
    `kDmesgBase_*` is <= 18000 (`dmesg.hpp:105-123`), so a `uint32_t` wire code field is lossless.
12. **Retirement precedent is exact.** `SyscallNumber::PAUSE = 36` carries
    `///< RETIRED (T-1 :150, F20 #572): slot returns ENOSYS; number SHALL NOT be reused.`
    (`syscall.hpp:79`), the table row is `&Syscall::sys_unimplemented, // 36 PAUSE RETIRED` (:546),
    and it was removed from `k_syscall_fast[]` with a comment (:234). D5 reuses it.
13. **Class inventory for the retirement surface (audit S2-1/S2-2).** There is **no** `syscall`
    class: `test_registry.cpp:810-811` registers `syscall_core` (`register_syscall_tests()` ->
    `test_syscall.cpp`) and `syscall_fuzz` (`register_syscall_fuzz_tests()` ->
    `test_syscall_fuzz.cpp`), and `:814` registers `syscall_fastpath` (`test_syscall_fastpath.cpp`).
    The retirement touches all three, in different ways:
    (a) `syscall_core` — `syscall_klog_read` (:869) and `syscall_dispatch_print_noop` (:406) pin
    the two slots' current behaviour, and `syscall_abi_surface_mirror_and_version` (:1046-1101)
    already pins the retired PAUSE slot 36 -> -38, which is the precedent for the new slot 4/48 pin;
    (b) `syscall_fuzz` — `test_syscall_fuzz.cpp:73-78` keeps `PRINT` in its **safe-list** and
    asserts `ret == 0 || ret == UINT64_MAX` (:88), so a post-retirement -38 **fails the class**:
    `PRINT` must leave the safe-list in the same landing as commit 4 (the PAUSE exclusion shape at
    `test_syscall_fastpath.cpp:121`);
    (c) `syscall_fastpath` — needs **no** edit: `fast_mask_matches_config` and `fast_call_correctness`
    iterate `Syscall::k_syscall_fast[]` (`:63-95`, `:117-135`) and never hardcode `PRINT`, so
    removing it from the list keeps both green by construction.

---

## DESIGN DECISIONS (justified, precede the steps)

**D1 — Split: the PD owns the record *sink/mirror* and the read *verdict*; the kernel owns the
rings, the renderer, the user copy and the panic path.** §8.9.1/§8.9.2 are unchanged text: the
kernel rings are authoritative, log-srv is a sink and mirror. Concretely the PD owns (a) the
**mirror** (a bounded static record ring fed by the kernel drain — the reason the PD exists),
(b) the **read verdict** on syscall 48 (per-owner read window + mirror-catch-up policy: a
log-draining storm is an RT perturbation vector, and mirror lag is exactly the state a PD can see),
(c) the **meter/drop policy** for the mirror. The kernel keeps: `DmesgService`/`KlogService`,
`format_dmesg_entry`, the `for_each` walk, the SMAP/MP-4 user copy, the clear (`flags==1`) mechanism
and the panic raw path. Rejected: (i) the PD owning the *bytes* of the read — a policy-only PD has
the empty SDF cap set, hence no foreign-vspace map, so it cannot write a caller buffer at all, and
moving 96 B records through a 64 B payload per byte range is strictly worse than the kernel walk;
(ii) the PD owning the ring — that contradicts §8.9.2 and would put a PD in the panic path (S1-7).

**D2 — The sink forward lives in `dmesg_task_main`, one-way, never blocking.** The only in-tree
task-context consumer of `DmesgService::pop` is `dmesg_task` (baseline fact 8). The forward is
appended to its existing loop: pop -> render to serial (unchanged) -> `log_srv::push_record(entry)`.
Three properties follow for free: (a) no IPC ever enters an IRQ, fault or panic context (the push
runs in a normal kernel task, priority 1, no locks held); (b) producers can never block — the push
is `IPC::send(..., IpcFlags::NONBLOCK)` and a refusal is a counted drop (§8.9.3); (c) the OFF leg is
byte-identical because the whole forward is `#if CONFIG_LOG_SRV`. Rejected: hooking `dmesg_push`
itself (would put IPC behind `panic()`, the fault paths and every driver push — the single worst
placement in the tree).

**D3 — PRINT=4 is retired without a routing phase.** With `sys_print` a no-op and zero callers
(baseline fact 1), a routing phase would ship a user-copy path plus a chunk fan-out for a slot that
is deleted in the same release — throw-away kernel code whose only reader is a test. The
specification's "RETIRE -> log-srv RPC" (T-1 :128) is satisfied by the *destination*: records enter
log-srv through D2 (kernel records) and through the PD's `SINK_PUSH` op (any future producer that
holds a channel); the syscall number itself ends in `sys_unimplemented` (D5). The caller-visible
delta is a return-value change 0 -> -38 on a slot with no callers, documented in the ABI notes and
pinned by a QE test (S1-9). *If the owner wants the demonstration phase anyway it is additive (Q1) —
it changes no other step.*

**D4 — Two failure shapes, chosen per direction.** **Push** (kernel -> PD): one-way
`IPC::send(NONBLOCK)`, at most one message per 28 B chunk, at most 4 chunks per record; a refusal
stops the record and counts `push_refused` + `mirror_gap`. There is no reply, no wait, no timeout,
hence no way for log-srv to slow a producer (§8.9.3/§8.9.4). **Verdict** (syscall 48): one
`IPC::send_sync_bounded_err` per user-task call, `CONFIG_LOG_SRV_RPC_TIMEOUT_TICKS` (5000, the Q5
interim ceiling), single attempt, reply identity fully validated. Kernel-context callers and the
PD's own read never route (S4).

**D5 — Retirement is the PAUSE shape: `sys_unimplemented`, ENOSYS, number never reused.** Both slots
point at `&Syscall::sys_unimplemented` (-38); `SyscallNumber::PRINT`/`KLOG` keep their values with
the RETIRED doc-comment; `sys_print`/`sys_klog` are deleted; `PRINT` leaves `k_syscall_fast[]` (the
PAUSE precedent, :234) because a retired slot must not be advertised as a pointer-free fast path. A
retired slot must never forge success (the S2 "wrong-stub-forges" rule), so ENOSYS — not
`SYS_ERR_OK` — is the only acceptable terminal value (S1-9).

**D6 — Fail contract (FALLBACK-1..3, the #566/#568 tri-state, for the read only).**
1. `ENFORCE=0` (shipped default): a deny, a zero admitted window, a bound expiry, an unreachable PD
   **or a reply failing identity validation** all fall back to the **kernel leg verbatim** (walk +
   copy of the full requested size), counted + `DAEMON+35`. The shipped PD's compiled-in window
   admits the full request for in-family owners, so at `ENFORCE=0` the ON leg is
   **syscall-result-identical** to OFF (same return values, same bytes); only the proxy counters and
   the rate-limited `DAEMON+35` differ.
2. `ENFORCE=1` with the PD live: a deny (or an admitted window of 0) fails the call with the frozen
   `SYS_ERR_GENERIC_FAIL` — never a silent 0-byte success, because a caller must be able to
   distinguish "denied" from "ring empty" (S1-3). Counted + `DAEMON+38`.
3. `ENFORCE=1` with the PD **unreachable** still falls back to the kernel leg: a read may never
   brick on a Restartable PD's death (§8.9.4). Counted + `DAEMON+35`.
4. The reply-identity-mismatch leg is fail-open **at ENFORCE=1 too**: a forged, torn or newer-epoch
   reply is never a verdict.

**D7 — Panic path and `KlogService` are untouched non-goals.** `panic()`'s raw `Serial` write and
its BASE/FATAL `dmesg_push_sev` record stay exactly as they are (§8.9.2). The `KlogService` text
stream is **not** mirrored into the PD in this issue (it is the `Logger` fast path; mirroring it
would put an IPC send behind every `Logger::info`); it is named as a non-goal in the spec with a
follow-up pointer. Stated here so the deliverable is not over-claimed (S3-4).

**D8 — Knob shape: master + ENFORCE + bounds, all 0 at first, `#if`-only, no runtime branch on any
knob.** Exactly the `CONFIG_ENTROPY_SRV`/`CONFIG_SCHED_POLICY_SRV` pair shape; the flip (commit 5)
changes only the default value and status text.

**D9 — Wire version 2, both sides in the same commit.** The 40 B v1 `LogRpc` cannot carry a
structured record; v2 is **64 B exactly** (baseline fact 9) and is the protocol for all three
directions (push, verdict, drain). Kernel struct, `userspace/log-srv.c` struct, the `static_assert`s
and the host parity pytest move in **one commit** (the #568 S2-3 lesson: a mirror drift must be a
build failure, not a runtime mystery).

### Wire v2 layout (pinned)

| off | size | field | meaning |
|---|---|---|---|
| 0 | 4 | `uint32_t epoch` | proxy epoch (server purges on increase) |
| 4 | 4 | `uint32_t owner_id` | calling task id (kernel-stamped) |
| 8 | 4 | `uint32_t owner_gen` | calling task generation (kernel-stamped) |
| 12 | 4 | `uint32_t seq` | record seq (push) / drain cursor (drain) |
| 16 | 4 | `uint32_t tick` | record tick (saturating u32) |
| 20 | 4 | `uint32_t arg0` | per-op u32 (requested / admitted bytes / next cursor) |
| 24 | 4 | `uint32_t err_code` | catalog code (`kDmesgBase_* + n`, lossless in u32) |
| 28 | 2 | `int16_t status` | reply: negated errno (0 = ok) |
| 30 | 1 | `uint8_t op` | `LogSrvOp` |
| 31 | 1 | `uint8_t flags` | bit0 LAST_CHUNK, bit1 TRUNCATED, bit2 DEGRADED |
| 32 | 1 | `uint8_t subsys` | `ErrorSubsystem` id |
| 33 | 1 | `uint8_t severity` | `LogSeverity` |
| 34 | 1 | `uint8_t chunk_index` | 0..3 within one record |
| 35 | 1 | `uint8_t text_len` | bytes valid in `text[]` (<= 28) |
| 36 | 28 | `char text[28]` | message chunk |

`sizeof(LogRpc) == 64`, `offsetof(arg0) == 20`, `offsetof(err_code) == 24`, `offsetof(op) == 30`,
`offsetof(text) == 36`, `sizeof(LogRpc) <= CONFIG_IPC_MAX_MSG_SIZE`.
Ops (v2): `BIND=0, SINK_PUSH=1, SINK_DRAIN=2, METER=3, INJECT_DROP=4, KLOG_VERDICT=5, LOOPBACK=6,
OWNER_DEAD=7`. `kLogSrvWireVersion = 2`.

---

## AFFECTED FILES

- `src/kernel/nexios_config.h` — new `CONFIG_LOG_SRV_ENFORCE` (0), `CONFIG_LOG_SRV_RPC_TIMEOUT_TICKS`
  (5000), `CONFIG_LOG_SRV_MAX_OWNERS` (`CONFIG_MAX_TASKS`), `CONFIG_LOG_SRV_MIRROR_BYTES` (8192),
  `CONFIG_LOG_SRV_READ_WINDOW_BYTES` (65536) after the existing log block (:2101), plus the
  `#ifndef` + value `#error` validator group after the existing log validators (:2064-2071);
  commit 5 edits only the `CONFIG_LOG_SRV` default expression and its doc text.
- `src/kernel/log/log_srv.hpp` — 40 B `LogRpc` -> the pinned 64 B v2 struct + `static_assert`s;
  `kLogSrvWireVersion = 2`; `LogSrvOp` gains `KLOG_VERDICT`/`LOOPBACK`/`OWNER_DEAD`; new
  `enum class LogVerdict : uint8_t { ADMIT=0, KERNEL=1, DENY=2 }`; new `struct LogStats`; new
  declarations: `get_log_srv_generation`, `is_self`, `admit_read`, `push_record`, `snapshot_reset`,
  `stats`, `stats_reset`, `probe_loopback`; the FALLBACK-1..3 contract block verbatim; the TEST-ONLY
  `force_epoch_mismatch(bool)` seam under `#if CONFIG_LOG_SRV_FAULT_INJECT`. Everything stays inside
  `#if CONFIG_LOG_SRV`.
- `src/kernel/log/log_srv.cpp` — the whole proxy rework (generation-tagged PID cell + triple-conjunct
  `alive()`, `is_self()`, bounded `rpc()` with full identity validation, `admit_read()` verdict,
  `push_record()` NONBLOCK chunk fan-out, accepted-prefix tombstone drain, counters, rate-limited
  dmesg, `snapshot_reset()`). Empty TU at knob 0.
- `src/kernel/task/dmesg_task.cpp` — guarded include + the one-line forward inside the existing pop
  loop (`#if CONFIG_LOG_SRV`).
- `src/kernel/task/task.cpp` — guarded include + the owner-death latch after the sched-policy latch
  (:3122-3128), in the exact five-latch shape of the four above it.
- `src/kernel/syscall/syscall_handlers_misc.cpp` — `sys_klog`: the `#if`-split routing block (verdict
  before `checked()`/SMAP arm) with the current lines verbatim in the `#else` arm; commit 4 deletes
  `sys_print` (:75-78) and `sys_klog` (:502-559).
- `src/kernel/syscall/syscall.hpp` — commit 4 only: RETIRED doc-comments on `PRINT` (:47) / `KLOG`
  (:91), removal of `PRINT` from `k_syscall_fast[]` (:230) with the PAUSE-shaped comment, the two
  table rows -> `&Syscall::sys_unimplemented` (:514, :558), removal of the two handler declarations.
- `src/libc/syscall.h` — RETIRED annotations on `SYS_PRINT` (:37) and `SYS_KLOG` (:80) ("(#569):
  slot returns -ENOSYS; number SHALL NOT be reused; log access is a log-srv service"). The generated
  stubs in `src/libc/gen/nexios_syscalls.{c,h}` are **not edited** (verified byte-identical
  regeneration).
- `src/kernel/log/dmesg_catalog.hpp` — four rows after `DAEMON + 34` (:108): `+35` WARN "Log-srv:
  read verdict fallback (kernel ring leg)", `+36` WARN "Log-srv: owner-death notice refused
  (retained)", `+37` WARN "Log-srv: read RPC bound expired", `+38` WARN "Log-srv: read denied".
- `userspace/log-srv.c` — the PD: v2 wire mirror, static mirror ring (`CONFIG_LOG_SRV_MIRROR_BYTES`),
  chunk reassembly, compiled-in read-window table, all eight ops answered with typed errnos, no
  allocation, no locks, static reply buffer. Committed in two halves: the v2 *protocol* half in
  commit 2 (BIND/LOOPBACK/METER real; SINK_PUSH/SINK_DRAIN/KLOG_VERDICT stubbed `-ENOSYS` so the ON
  leg falls back identically), the *policy + mirror* half in commit 3.
- `src/services/shell.hpp` + `src/services/shell.cpp` — `cmd_logprobe` extended (BIND, then LOOPBACK
  echo, then METER tuple, `S LOG op=<x> rc=<n>` lines for `tools/srv-pd-parity.py`); `cmd_logfault`
  unchanged; `logprobe` already registered (:426).
- `docs/specs/log-srv.md` (**new**) — scope/non-goals, the D1 split, the v2 wire table, ops, bounds,
  FALLBACK-1..3, restart/epoch/owner-death, mirror + truncation bound, the retirement ABI note (what
  a caller sees: ENOSYS; where the capability went), the parity table, knobs + ON builddir recipe,
  fault drill, pre-flip status, step-b pointer.
- `docs/specs/microkernel-transition.md` — T-1 row 4 (:128) and row 48 (:155) -> RETIRED (F16 #569,
  ENOSYS; destination log-srv); §8.6 (:706) landing note; §8.9 (:962-972) items 1-5 rewritten to the
  shipped state; §13.3 (:1180) contract row `srv_log`; §13.4 (:1192) class list gains `log_srv`,
  `log_srv_live`; §14 M7 (:1211) row; §15 F16 (:1245) row.
- `audits/plan-569.md` — this plan.
- **QE / `testbed` only (dev writes none):** `src/kernel/test/test_log_srv.cpp` (class `log_srv`),
  `src/kernel/test/test_log_srv_live.cpp` (class `log_srv_live`), `test_registry.cpp` rows,
  `test_expected_counts.hpp` rows, `tools/test-policy.tsv` rows, `src/kernel/test/log-testhistory.txt`
  (new file, prefix `log`, via `test_history.py auto:<class>`), the `syscall_core` +
  `syscall_fuzz` retirement migration (below; `syscall_fastpath` needs no edit), and
  `tools/meson/tests/test_log_srv_wire_parity.py` + its `tests/meson.build` host row.

---

## INVARIANTS & CONCURRENCY BOUNDARIES

- **S1 OFF-leg identity (commits 1-3, compile-time only).** Every production edit is inside
  `#if CONFIG_LOG_SRV` / `#if CONFIG_LOG_SRV_ENFORCE` (both 0 by default); no runtime `if` on any
  knob. Gate: per-function `.text` identity (LEARNINGS #23 — totals mislead) of the release ELFs
  against `ffb50f17b`, split on `^[0-9a-f]+ <.*>:`. **Must be identical:** `Syscall::sys_print`,
  `Syscall::sys_klog`, `Syscall::sys_unimplemented`, `kernel::task::dmesg_task_main`,
  `kernel::TaskControlBlock::cleanup`, `kernel::panic`, `raw_write`, `format_dmesg_entry`, and every
  function outside the four new `dmesg_catalog` rows. **Additive data only:** the four catalog rows
  (unused at 0) and `bin/log-srv.c.elf` (glob-built, staged, never linked into the kernel — no
  `TaskDef` consumer at knob 0). **Symbol-set identity:** `nm` of the OFF release ELF must contain
  **no** `kernel::log_srv::*` symbol and no `pd_restart_log_srv`.
- **S2 Commit-4 allowlist (the retirement is an intentional OFF-leg change).** Commit 4 is the one
  commit where the gate is an **allowlist**, not an identity: the permitted diffs are exactly
  `Syscall::sys_print` (deleted), `Syscall::sys_klog` (deleted), `syscall_table_` (two data words),
  `k_syscall_fast[]`/`SYSCALL_FAST_MASK` (one membership removed), and the `SyscallNumber`
  doc-comments. Every other function must still be identical to `ffb50f17b`; the gate prints the diff
  and fails on any unlisted symbol. Commit 4 is **not** landable on its own: it rebases onto the
  merged QE retirement migration (`syscall_core` repoint/replace + the `syscall_fuzz` safe-list
  drop of `PRINT`) and both legs are pushed together — the test tree and the kernel tree assert the
  same contract from the same commit, with no release tag between commit 4 and commit 5
  (audit S2-1/S3-6).
- **S3 No IPC in an unavailable context.** The push path (`push_record`) is called **only** from
  `dmesg_task_main` (normal task context, no lock held, IRQs enabled). The proxy TU must contain
  **no** `IrqGuard`, `SchedulerLockGuard`, `quiesce_enter` or `scheduler_lock_` reference (audit
  grep). `dmesg_push*`, `panic`, the fault paths, the tick path and the teardown funnel never call
  any `log_srv::` function that can block or send.
- **S4 Routing surface.** Syscall 48 routes only when `syscall_is_user_task() && !is_self()`. Kernel
  tasks (including the `syscall_core` tests and the boot/idle/reaper paths), the PD itself and the
  `flags==1` clear arm never enter the proxy. The clear (destructive) operation stays kernel
  mechanism unconditionally.
- **S5 Bounded RPC.** At most **one** `IPC::send_sync_bounded_err` per routed KLOG,
  `CONFIG_LOG_SRV_RPC_TIMEOUT_TICKS`, single attempt, typed fail-closed past the bound + `DAEMON+37`.
  Reply identity validated in full: `sender_id == pid`, `data_size == sizeof(LogRpc)`,
  `op == req.op`, `epoch == epoch()`, `owner_id`/`owner_gen` echo. Any mismatch (including a *newer*
  epoch — the in-flight restart case) is dropped and counted, never consumed as a verdict; its
  disposition is `fallback++` + `DAEMON+35` -> `KERNEL` (D6-4).
- **S6 Generation-tagged PID cell (§12.2).** `set_log_srv_pid()` captures
  `find_task(pid)->generation` (0 when absent); `log_srv_alive()` requires `pid != 0`,
  `find_task(pid) != nullptr`, `state != TERMINATED && state != REAPED` and a generation match. A
  recycled id can never receive kernel log text (a confidentiality hazard, S1-5); a stale cell fails
  closed to the kernel leg.
- **S7 Never-block push (§8.9.3).** `push_record` issues at most `kLogRecordChunks` (4) one-way
  `IPC::send(NONBLOCK)` calls and returns; it has no wait, no timeout, no reply, no retry. A refusal
  stops the remainder of the record and increments `push_refused`; `mirror_gap` is incremented once
  per record that could not be fully mirrored. It returns in bounded time under any PD state.
- **S8 No recursion through the sink (S1-1).** `push_record` must not call `dmesg_push`, `Logger`,
  `Terminal` or any catalog row: a dmesg push from the drain path re-enters `dmesg_task`'s own loop
  and unboundedly self-feeds. The forward path emits **counters only**; audit grep: the function
  body contains no `dmesg_push`/push call.
- **S9 Restrictive-only read clamp.** The kernel copies at most `min(requested, admitted)` bytes;
  `admitted > requested` is treated as `requested`. No PD reply can widen the user-declared buffer,
  exceed the ring content, or change the clear arm. `checked()` is taken **after** the clamp,
  against the clamped size, so the MP-4 window can never exceed the caller's declared buffer.
- **S10 Zero RT allocation.** Proxy: stack-only locals + file-static counters (no PMM, no
  BufferPool, no kernel heap). PD: static mirror BSS + a static reply buffer + a compiled-in read
  window table; no `malloc`, no `new`, no locks, one dispatch loop.
- **S11 Atomics only (§11.6).** `g_log_srv_pid`, `g_log_srv_gen`, `g_log_srv_epoch`, the tombstone
  ring index, the push seq and every counter: `__atomic_*` on every side, release on publish /
  acquire on read. No mixed plain/atomic access. Ids above 32 bits fail closed to the kernel leg
  rather than truncating into the wire.
- **S12 Teardown is lock-free and IPC-free.** `log_srv_note_dead_owner()` runs inside
  `TaskControlBlock::cleanup()`: an atomic ring append + counter, no lock, no IPC, no dmesg —
  identical in shape to the five latches above it. The drain is piggybacked on the next
  `push_record()`/`admit_read()` (task context) and resets the ring **only over the accepted
  prefix**; the refused remainder stays latched.
- **S13 Cross-arch by construction.** Shared C/C++ only: no arch conditional, no asm, no SIMD, no
  cache-line or CPU-count assumption, no endianness assumption beyond the existing wire practice
  (both sides are the same compiler/ABI; the host parity test pins the layout). All three arches
  build, link, stage `bin/log-srv.c.elf` and run every gate in this cycle.
- **S14 Test sanctity.** Dev writes **zero** files under `src/kernel/test/`, `test_isolate.*`,
  `test_registry.cpp`, `test_expected_counts.hpp`, `tools/test-policy.tsv`. The new classes and the
  `syscall` class migration are QE-owned on `testbed`.
- **S15 SDF demand unchanged.** No role, no `kPdRoleCount`, no tripwire and no daemon-row change;
  the composed description at knob 0 is byte-identical to `ffb50f17b` (§7.3 sums untouched).
- **S16 The panic path is a hard non-goal.** `panic()`, `raw_write` and the BASE/FATAL record are
  not edited at all, on any leg (S1 gate: their objdump identity is in the must-be-identical set;
  the audit diff must contain zero lines in `kernel.cpp`).

---

## STEP-BY-STEP CHANGES

**Commit 1 — structure at knob 0 (no executable behaviour).**

1. `src/kernel/nexios_config.h`. After the existing log block (:2097-2101) insert, in the
   sync-srv/entropy-srv doc-comment form ("0 = kernel ring read path (shipped default;
   syscall-result-identical). 1 = log-srv serves the read verdict; the kernel keeps the rings, the
   renderer, the user copy and the panic path. All log-srv kernel code is `#if
   CONFIG_LOG_SRV`-guarded (empty TU when 0); no runtime `if` on this knob."):
   `CONFIG_LOG_SRV_ENFORCE` (0), `CONFIG_LOG_SRV_RPC_TIMEOUT_TICKS` (5000),
   `CONFIG_LOG_SRV_MAX_OWNERS` (`CONFIG_MAX_TASKS`), `CONFIG_LOG_SRV_MIRROR_BYTES` (8192),
   `CONFIG_LOG_SRV_READ_WINDOW_BYTES` (65536). After the existing log validator group (:2064-2071)
   add the checks: `SRV` in {0,1}; `ENFORCE` in {0,1}; `ENFORCE && !SRV` -> `#error`;
   `RPC_TIMEOUT_TICKS >= 1`; `MAX_OWNERS >= CONFIG_MAX_TASKS`; `MIRROR_BYTES` a multiple of 64 and
   `>= 128`; `READ_WINDOW_BYTES >= 1`. ON recipe in the comment:
   `meson setup build/meson-<arch>-log --cross-file cross/<arch>-elf.txt -Darch=<arch> "-Dconfig_defs=-DCONFIG_LOG_SRV=1"`
   (ENFORCE leg adds `-DCONFIG_LOG_SRV_ENFORCE=1`; never reconfigure `build/meson-<arch>`).
2. `src/kernel/log/dmesg_catalog.hpp`: the four rows `DAEMON+35..+38` from AFFECTED FILES, ascending
   and unique (`catalog_table_valid` enforces it), each WARN, 1-in-64 rate-limited at the call sites.
3. `src/kernel/task/taskdefs.cpp`: comment-only update on the log-srv row (:496-498) naming F16/#569
   and the sink/verdict split. **No row field, priority, role or ceiling change.**

**Commit 2 — proxy + routing + wire v2 (kernel and PD protocol side in one commit).**

4. `src/kernel/log/log_srv.hpp`: replace the 40 B `LogRpc` with the pinned 64 B v2 struct and its
   `static_assert`s; `kLogSrvWireVersion = 2`; extend `LogSrvOp` with `KLOG_VERDICT = 5,
   LOOPBACK = 6, OWNER_DEAD = 7` (BIND/SINK_PUSH/SINK_DRAIN/METER/INJECT_DROP keep 0-4); add
   `enum class LogVerdict : uint8_t { ADMIT = 0, KERNEL = 1, DENY = 2 }`; add `struct LogStats {
   uint64_t push_sent; uint64_t push_refused; uint64_t push_chunks; uint64_t mirror_gap;
   uint64_t read_rpc; uint64_t read_admitted; uint64_t read_narrowed; uint64_t read_deny;
   uint64_t fallback; uint64_t rpc_timeout; uint64_t self_leg; uint64_t owner_dead_sent;
   uint64_t owner_dead_refused; uint64_t tombstone_drops; }`; declare `get_log_srv_generation`,
   `is_self`, `admit_read`, `push_record`, `snapshot_reset`, `stats`, `stats_reset`,
   `probe_loopback`; put the FALLBACK-1..3 contract block in the header verbatim (D6) and the
   TEST-ONLY `force_epoch_mismatch(bool)` seam under `#if CONFIG_LOG_SRV_FAULT_INJECT`. Everything
   remains inside `#if CONFIG_LOG_SRV`.
5. `src/kernel/log/log_srv.cpp` — rework, keeping the #51 function names where they exist:
   (a) `set_log_srv_pid(pid)`: store `pid` and `find_task(pid)->generation` (0 when absent) with
   release stores; `get_log_srv_generation()` acquire;
   (b) `log_srv_alive()`: the S6 triple predicate (one definition, used by every caller);
   (c) `is_self()`: `current_task() != nullptr && get_log_srv_pid() != 0 &&
   cur->id == get_log_srv_pid()`;
   (d) `log_srv_rpc(req, reply)`: false on `pid == 0 || !alive() || cur == nullptr ||
   cur->id == pid`; `msg.type = req.op`; memcpy the 64 B struct; `data_size = sizeof(LogRpc)`;
   `IPC::send_sync_bounded_err(pid, msg, raw, CONFIG_LOG_SRV_RPC_TIMEOUT_TICKS)`;
   `IPC_ERR_TIMEOUT`/`PEER_DIED` -> `rpc_timeout++` + rate-limited `DAEMON+37` + false; then
   `raw.sender_id == pid`, `raw.data_size == sizeof(LogRpc)`, memcpy, and the identity checks of S5
   (`op`, `epoch`, `owner_id`, `owner_gen`). Every false return is mapped by the caller to
   `fallback++` + `DAEMON+35` -> `KERNEL`;
   (e) `drain_tombstones()` (file-static): one-way `IPC::send(pid, msg, IpcFlags::NONBLOCK)` per
   latched `(id, gen)` with `op = OWNER_DEAD`, bounded by the ring size; on refusal stop and reset
   the count **only over the accepted prefix**, `owner_dead_refused++` + rate-limited `DAEMON+36`;
   (f) `log_srv_note_dead_owner(id, gen)`: atomic ring append (bounded by `CONFIG_LOG_SRV_MAX_OWNERS`),
   overflow -> `tombstone_drops++`, no lock/IPC/dmesg (S12);
   (g) `log_srv_on_restart(pid)`: `set_log_srv_pid(pid)`, `__atomic_fetch_add(&g_epoch, 1)`, clear
   the tombstone count (unchanged shape, now generation-correct);
   (h) `admit_read(uint64_t requested, uint64_t &admitted_out)`: `cur == nullptr` -> `KERNEL`;
   `pid == 0 || !alive()` -> `fallback++` + `DAEMON+35` -> `KERNEL`; `is_self()` -> `self_leg++` ->
   `KERNEL`; `requested > 0xFFFFFFFF` -> `fallback++` -> `KERNEL` (S11); else `drain_tombstones()`,
   build `KLOG_VERDICT` (`arg0 = requested`), `log_srv_rpc`; any failure -> `fallback++` +
   `DAEMON+35` -> `KERNEL`; `reply.status != 0 || reply.arg0 == 0` -> `read_deny++` + `DAEMON+38`
   then `return CONFIG_LOG_SRV_ENFORCE ? DENY : KERNEL`; `admitted = (reply.arg0 > requested) ?
   requested : reply.arg0`; `admitted == requested` -> `read_admitted++` else `read_narrowed++`;
   `admitted_out = admitted; return ADMIT`;
   (i) `push_record(const log::LogEntry &e)`: `pid == 0 || !alive()` -> `mirror_gap++`, return false
   (**no IPC issued at all when the PD is down**); else `drain_tombstones()`; split `e.message`
   (96 B cap) into 28 B chunks (`kLogRecordChunks = 4`), each with a record `seq` from a file-static
   monotonic counter, `tick = min<uint64_t>(e.timestamp, 0xFFFFFFFF)`, `err_code =
   static_cast<uint32_t>(e.error_code)`, `subsys`/`severity` casts, `chunk_index`, LAST_CHUNK on the
   final chunk and TRUNCATED when the message exceeded 4 chunks; `IPC::send(pid, msg,
   IpcFlags::NONBLOCK)` per chunk; first refusal -> `push_refused++`, `mirror_gap++`, stop. **No
   dmesg push, no Logger, no Terminal, no lock** (S8);
   (j) `probe_loopback(const LogRpc &, LogRpc &)`, `snapshot_reset()` (pid 0, gen 0, epoch 1,
   tombstone ring + push seq + every counter zeroed — the TU state is `.bss` and is not
   snapshot-restored, so every `log_srv_live` body calls it at entry), `stats()`/`stats_reset()`, and
   the fault-inject accessors.
6. `src/kernel/task/dmesg_task.cpp`: guarded include (`#include <kernel/log/log_srv.hpp>`) and,
   inside the pop loop after the serial render (:31-32), the forward: `#if CONFIG_LOG_SRV`
   `(void)kernel::log_srv::push_record(entry);` `#endif`, with a comment naming S7/S8 ("one-way
   NONBLOCK, counted drop, never blocks a producer; the ring content is consumed by this loop
   exactly as before"). The knob-0 body stays character-for-character identical.
7. `src/kernel/syscall/syscall_handlers_misc.cpp`, `sys_klog` only. Keep :504-515 (flags / empty /
   null checks) verbatim and unmoved. Replace the opening of the `if (syscall_is_user_task())` block
   (:517-518) with:

````cpp
    if (syscall_is_user_task()) {
#if CONFIG_LOG_SRV
        // F16 (#569): log-srv read verdict, strictly BEFORE the SMAP window and
        // before g_user_access_recover_ip is armed. The PD's own read (is_self)
        // stays on the kernel leg. Restrictive-only: the verdict can only
        // narrow user_size, never widen it (S9).
        if (!kernel::log_srv::is_self()) {
            uint64_t admitted = user_size;
            const auto verdict =
                kernel::log_srv::admit_read(user_size, admitted);
            if (verdict == kernel::log_srv::LogVerdict::DENY)
                return static_cast<uint64_t>(
                    errors::SYS_ERR_GENERIC_FAIL);
            if (verdict == kernel::log_srv::LogVerdict::KERNEL ||
                admitted >= user_size)
                admitted = user_size;
            user_size = static_cast<size_t>(admitted);
        }
#endif
        auto buf = checked(user_buf, user_size);
        ... (rest unchanged)
````

   The rest of the function (the `for_each` walk, the SMAP arm, the two recovery labels) is
   unchanged. At knob 0 the whole block compiles away and the function is byte-identical (S1).
8. `src/kernel/task/task.cpp`: after the sched-policy latch (:3122-3128), in the exact five-latch
   shape, `#if CONFIG_LOG_SRV` `log_srv::log_srv_note_dead_owner(static_cast<uint32_t>(id),
   generation);` `#endif` + the guarded include, with the consequence comment ("the dead owner's read
   window returns to the pool on the next drain; the drain itself runs in task context") **and** the
   verbatim #568 truncation rationale for the cast (audit S3-5), copied from
   `task.cpp:3115-3121`: "The uint32_t cast is the wire field width (LogRpc carries u32 ids, the
   proc_wire precedent), NOT a task-table index: task ids are monotonic u64 with no reuse
   (`scheduler_id_table.cpp:73-95`). A wide id fails closed at the S11 guard in `admit_read()` /
   `push_record()` before it can reach the proxy, and because ids are never reused a truncated
   record can never name a recycled live owner." The id is therefore safe to narrow at the same
   boundary the four sibling latches use.
9. `userspace/log-srv.c` (protocol half): the 64 B v2 struct mirror + sizeof check trick,
   `LOG_WIRE_VERSION 2`, the eight op constants, the `-EINVAL/-EAGAIN/-EDQUOT/-EPROTO/-ENOSYS` errno
   set; answer **BIND** (version echo), **LOOPBACK** (echo), **METER** (zeros), **INJECT_DROP**
   (counted, as today), **OWNER_DEAD** (no reply); answer **SINK_PUSH**/**SINK_DRAIN**/
   **KLOG_VERDICT** with `-ENOSYS` (the proxy then falls back identically — the ON leg stays
   syscall-result-identical to OFF at this commit). Reply with
   `ipc_send(req.owner_id, MSG_TYPE_REPLY, &rep, sizeof(rep), 0)` — never to PID 1 (LEARNINGS
   #37/#38; the #51 evidence comment at :79-84 stays).
10. `src/services/shell.cpp` / `.hpp`: extend `cmd_logprobe` (:2793-2800) to BIND -> LOOPBACK ->
    METER, emitting `S LOG op=bind rc=<n>`, `S LOG op=loopback rc=<n>`,
    `S LOG op=meter rec=<n> drop=<n>` (the `procprobe` shape, :2807-2827). No new command;
    `logfault` unchanged.

**Commit 3 — the PD policy + mirror + docs.**

11. `userspace/log-srv.c` (policy half): static mirror ring (`CONFIG_LOG_SRV_MIRROR_BYTES / 64`
    record slots), chunk reassembly by `(seq, chunk_index)` with a partial-record discard counter,
    the compiled-in read policy (`LOG_READ_WINDOW_BYTES 65536`, `LOG_MAX_OWNERS 64`,
    `LOG_READS_PER_EPOCH 64`), an epoch-adopting table wipe (newer epoch only, never rewind),
    **KLOG_VERDICT** (reject `arg0 == 0` -> `-EINVAL`; find/create the `(owner_id, owner_gen)` row,
    table full -> `-EAGAIN`; reads exhausted -> `status = -EDQUOT`, `arg0 = 0`; else
    `arg0 = min(arg0, window)`, `status = 0`), **SINK_PUSH** (reassemble, one record at a time,
    mirror full -> drop-oldest + counter), **SINK_DRAIN** (`seq` = client cursor, reply one chunk +
    `arg0` = next cursor, LAST_CHUNK flagged), **METER** (`arg0 = records`, `seq = dropped`,
    `tick = partials`, `err_code = next_seq` — documented as a compact tuple). No allocation, no
    locks, no `ipc_send_sync`, no reads of caller memory.
12. `docs/specs/log-srv.md` (new), sections: **Scope and non-goals** (rings + panic path stay; the
    clear arm and the user copy stay kernel mechanism; `KlogService` text stream not mirrored);
    **The split (D1)**; **Wire v2** (field table, pinned offsets, both-side `static_assert`s);
    **Ops** (per-op `arg0`/reply contract); **Bounds** (one verdict RPC, 5000 ticks, 4 chunks per
    record, 28 B text per chunk, mirror 8192 B, `MAX_OWNERS` 64, read window); **Failure and the
    tri-state contract** (FALLBACK-1..3 verbatim + the identity-mismatch leg); **Owner death /
    restart / epoch** (accepted-prefix drain, `DAEMON+36`; **no replay of the pre-restart mirror** —
    the mirrored records are lost with the PD and that is the documented, counted `mirror_gap`, not a
    ring loss); **Truncation bound** (96 B message -> 4x28 B, TRUNCATED flag; the kernel ring keeps
    the full record); **Retirement ABI note** (D3/D5: what a caller of slot 4 or 48 sees after the
    retirement — ENOSYS -38, the number never reused, the capability relocated to log-srv);
    **Parity table** (OFF leg comparator, with the counters/dmesg column spelled out); **Knobs** (all
    0, `#if`-only, ON builddir recipe); **Fault drill** (`logprobe`/`logfault`); **Pre-flip status**;
    **Step b (future)** (mirror replay, `KlogService` mirroring, the client-side drain wrapper —
    Q2/Q3/Q4).
13. `docs/specs/microkernel-transition.md`: §8.9 items 1-5 rewritten to the landed state (§8.9.1
    rings in the kernel, log-srv sink+mirror — F16 #569 landed the forward, the read verdict and the
    mirror; §8.9.2 unchanged normatively + the D7 non-goal sentence; §8.9.3 push is one-way NONBLOCK
    and the verdict is one bounded RPC; §8.9.4 PD death drops nothing from the kernel ring and the
    mirror gap is counted, not replayed; §8.9.5 `logging_debug` + `log_no_block` under `logfault`);
    §13.3 gains the `srv_log` contract row; §13.4 gains `log_srv`, `log_srv_live`; §3.2 rows 4/48 and
    §8.6:706 get the "retirement in commit 4" pointer; §14 M7 and §15 F16 land their notes at
    commit 5.

**Commit 4 (separate; rebase-merged with the QE `syscall_core`/`syscall_fuzz` migration) —
retirement, fail-closed.** Landing contract (audit S3-6): commit 4 is developed on this lane, then
rebased onto the merged QE migration and pushed **together with it** — the two halves assert the same
contract from the same commit, no release tag is taken between commit 4 and commit 5, and both QE
legs (`syscall_core`, `syscall_fuzz`) are green before commit 5 starts.

14. `src/kernel/syscall/syscall_handlers_misc.cpp`: delete `Syscall::sys_print` (:75-78) and
    `Syscall::sys_klog` (:502-559) including both recovery labels.
15. `src/kernel/syscall/syscall.hpp`: delete the two handler declarations (:265, :355); table row 4
    and row 48 become `&Syscall::sys_unimplemented` with `// 4 PRINT RETIRED (F16 #569, ENOSYS)` /
    `// 48 KLOG RETIRED (F16 #569, ENOSYS)`; `SyscallNumber::PRINT = 4` and `KLOG = 48` keep their
    values with the PAUSE-shaped RETIRED doc-comment ("T-1 :128 / :155, F16 #569: slot returns
    ENOSYS; number SHALL NOT be reused"); remove `PRINT` from `k_syscall_fast[]` (:230) with
    `// 4 PRINT retired (T-1 / F16 #569): not a FAST member.` (the `SYSCALL_FAST_MASK` change is
    intentional and allowlisted in S2).
16. `src/libc/syscall.h`: `SYS_PRINT` (:37) and `SYS_KLOG` (:80) gain the RETIRED comment
    ("(#569) slot returns -ENOSYS; number SHALL NOT be reused; log access is a log-srv service").
    Verify `python3 tools/gen_syscall_stubs.py` output is byte-identical (no regeneration churn) and
    leave `src/libc/gen/nexios_syscalls.{c,h}` untouched.
17. Docs: T-1 rows 4/48 -> "RETIRED (landed, F16 #569: slot = sys_unimplemented, -ENOSYS; number
    never reused; destination = log-srv)", §8.6:706 note, `docs/specs/log-srv.md` retirement section
    marked landed, and the `syscall.hpp` comment truth (no code).
18. Evidence: the S2 allowlist gate output (the only functions whose objdump differs), the
    `syscall_core` + `syscall_fuzz` + `logging_*` class runs (all three on the same rebased commit as
    the kernel change), a `test_history.py` row per run, the diff to the auditor.

**Commit 5 (separate, last; gated on QE green at knob 1) — the flip.**

19. `src/kernel/nexios_config.h`: `CONFIG_LOG_SRV` default becomes `#if defined(CONFIG_DEBUG) 1 /
    else 0` (the `CONFIG_WDOG_MON`/`CONFIG_PROCFS_SRV` shape at :2119-2129) with "debug 1 /
    release 0 (commit 5; release leg pending Q5)". **No executable change** — every byte of behaviour
    is already committed in 1-4.
20. Status text only: `docs/specs/log-srv.md` pre-flip section, `microkernel-transition.md`
    §8.9/§14 M7/§15 F16, the `taskdefs.cpp` row comment. Rebake the default builddirs on all three
    arches and require the post-flip counts to equal the pre-flip ON-leg counts exactly; retire the
    `-log` builddirs.
21. Evidence: the 2x3 matrix, one `test_history.py` row per class run, the report path + `DECISION:`
    comment on #569.

**Build/verify recipes (verbatim).**

- Style: `python3 tools/validate_style.py` must report `Errors: 0`.
- OFF build: `meson compile -C build/meson-x86_64` (and the aarch64/riscv64 equivalents); ISO/ELF
  artifacts present; `python3 tools/meson/qemu_test.py --arch x86_64 --build release --class all`
  links and runs.
- ON leg (separate builddir per arch, never reconfigure `build/meson-<arch>`):
  `meson setup build/meson-x86_64-log --cross-file cross/x86_64-elf.txt -Darch=x86_64 "-Dconfig_defs=-DCONFIG_LOG_SRV=1"`,
  then `python3 tools/meson/qemu_test.py --arch x86_64 --build debug --class <class> --builddir build/meson-x86_64-log`.
  ENFORCE leg: a second builddir adding `-DCONFIG_LOG_SRV_ENFORCE=1` (deny legs only). Fault-drill
  leg: a third adding `-DCONFIG_LOG_SRV_FAULT_INJECT=1` (verify `logfault`/`logprobe` appear in
  shell help and that `logfault` is absent from the default builddirs).
- OFF-leg identity: `objdump -d --no-show-raw-insn` per-function diff of the release ELFs against
  `ffb50f17b`, split on `^[0-9a-f]+ <.*>:`; the S1 must-be-identical set + the whole symbol set
  (commits 1-3), the S2 allowlist (commit 4), release identity (commit 5).
- One class at a time; no `--class all` and no `run_all_classes.sh` during implementation; a
  `test_history.py` row after **every** run, including failures and timeouts.

---

## GATES / TEST STRATEGY

**Dev writes no tests** (S14). The dev deliverable to QE is: the two class contracts below, the
ON / ENFORCE / FAULT-INJECT builddir recipes, the PD artifact (`bin/log-srv.c.elf`, glob-built and
staged on all three arches), and the observable seams:
`log_srv::{set_log_srv_pid,get_log_srv_pid,get_log_srv_generation,log_srv_alive,log_srv_epoch,log_srv_bump_epoch,log_srv_on_restart,log_srv_note_dead_owner,is_self,admit_read,push_record,stats,stats_reset,snapshot_reset,probe_bind,probe_loopback,fault_drop}`,
`force_epoch_mismatch` (fault-inject leg only), the `LogVerdict` tri-state, the `LogRpc` v2 layout
`static_assert`s, the syscall-48 face, and the `DAEMON+35/36/37/38` dmesg rows.

**New class `log_srv` (QE, `src/kernel/test/test_log_srv.cpp`, 11 tests; stub-first per §13.2:
`JARVIS_TEST_PASS()` stub + `JARVIS_REGISTER_TEST` + a `test_expected_counts.hpp` row, real asserts
in the follow-up commit; house-style // Runmode / // Testidea / // Input / // Expect / // Depends
header per test):**

1. `lsrv_wire_layout` — `sizeof(LogRpc) == 64`, offsets 20/24/30/36, `kLogSrvWireVersion == 2`,
   `<= CONFIG_IPC_MAX_MSG_SIZE` (runtime mirror of the compile-time asserts).
2. `lsrv_row_shape` — `sdf_row(LOG_SRV) == 0`; `sdf_policy_only`/`sdf_zero_caps_allowed` true;
   `pd_owns_device` false; restart class `Restartable`; failsafe declares; `sdf_check_bounds` passes
   with 0 caps; `kPdRoleCount == 20`.
3. `lsrv_pid_cell` — pid 0 / `log_srv_alive() == false` before spawn; set/get round-trip; a
   generation mismatch, and a TERMINATED/REAPED server, both make `log_srv_alive()` false (S6).
4. `lsrv_snapshot_reset` — populate counters/tombstones/epoch/push seq, `snapshot_reset()` -> pid 0,
   epoch 1, tombstone count 0, stats zero (isolation safety for the live bodies).
5. `lsrv_self_leg` — `is_self()` false for a normal caller, true for the log-srv pid.
6. `lsrv_off_leg_parity` — mechanism face only (compiles and asserts on both knob legs): clear + push
   a marker, then the dispatch read returns bytes and the marker is present; an out-of-range buffer
   still fails closed. The body never references the proxy.
7. `lsrv_fallback_counted` (ON) — PID cell unbound: `admit_read()` returns `KERNEL`,
   `stats().fallback` advances, **no IPC is issued**, `admitted == requested` (FALLBACK-1).
8. `lsrv_identity_drop` (ON + FAULT-INJECT) — `force_epoch_mismatch(true)`: `admit_read()` returns
   `KERNEL` (never a verdict), `fallback` advances, no clamp applied (D6-4).
9. `lsrv_read_deny_closed` (ON + ENFORCE) — a forced deny/zero window makes the syscall return the
   frozen `SYS_ERR_GENERIC_FAIL`, **not 0 bytes**, and the ring is untouched (S1-3).
10. `lsrv_tombstone_ring_bounded` — `log_srv_note_dead_owner()` `MAX_OWNERS + 1` times: the ring
    does not overflow, `stats().tombstone_drops` advances by exactly 1, no lock and no IPC (called
    from a simulated teardown context).
11. `lsrv_no_block_push` (ON) — with the PD unbound and with the PD wedged: `push_record()` returns
    in bounded time, `push_refused`/`mirror_gap` advance, no panic, no scheduler interdiction,
    tracker delta 0 (§8.9.3 `log_no_block`).

**New class `log_srv_live` (QE, `src/kernel/test/test_log_srv_live.cpp`, 8 tests; ON-leg-guarded so
the class passes by construction at knob 0; `snapshot_reset()` at every body entry). The server under
test is the real `bin/log-srv.c.elf` spawned by the knob-gated `TaskDef` row; the read verdict is
driven from **user-task** helpers (a kernel test task never routes, S4):**

1. `lsl_bind_loopback` — BIND then LOOPBACK against the live PD: exact echo, epoch echo, wire
   version 2. Also the PD artifact gate (built, staged, admitted by `daemon_mgr`, answers v2).
2. `lsl_meter_counters` — METER returns a self-consistent tuple (`records` >= 0, `dropped` monotonic,
   `next_seq` >= `records`); pins the kernel<->PD counter mirror.
3. `lsl_read_admitted` — a user task reads KLOG: returns > 0 bytes, the marker is present,
   `stats().read_rpc`/`read_admitted` advance, bytes identical to the OFF-leg read (parity at
   ENFORCE=0 and 1).
4. `lsl_read_narrowed` — the PD narrows the window (`LOG_READS_PER_EPOCH` exhausted): returned bytes
   <= the admitted window, `read_narrowed` advances, the buffer beyond the clamp is untouched, and no
   over-read of the user buffer occurs (S9).
5. `lsl_mirror_push` — a scripted dmesg record reaches the mirror: `records_mirrored` advances and
   `SINK_DRAIN` with a cursor returns the record's chunks in order, `err_code`/`subsys`/`severity`
   preserved, LAST_CHUNK on the final chunk (the D2 sink contract).
6. `lsl_rpc_bound` (`logfault` kill) — the read resolves within `CONFIG_LOG_SRV_RPC_TIMEOUT_TICKS`,
   falls back to the kernel leg (return > 0 bytes, ENFORCE=0 and ENFORCE=1 — FALLBACK-3),
   `stats().rpc_timeout`/`fallback` advance, `DAEMON+37` appears, `ResourceTracker` delta 0, and the
   producer path never blocked (`log_no_block`).
7. `lsl_pd_restart_epoch` — `logfault` kill: `epoch()` +1 after the supervisor restart, the new pid is
   adopted (generation re-captured), `mirror_gap` advanced during the outage, the next read is admitted
   again, tracker delta 0 (task / message-queue / notify / cap). The **in-flight** restart race is
   covered by construction (bounded RPC + identity drop, S5) and is deliberately not a timing-flaky
   case.
8. `lsl_kernel_task_stays_kernel` — a kernel-context KLOG dispatch leaves `read_rpc` flat while the
   mechanism result is unchanged, and the PD's own read (`is_self`) likewise (S4).

**QE migration of the existing retirement surface (testbed; rebase-merged with commit 4 — a hard
precondition of commit 5):** the tree has **no** `syscall` class (`test_registry.cpp:810-811`), so
the migration names the three real classes.

1. `syscall_core` (`test_syscall.cpp`) — `syscall_klog_read` (:869, **slot 48**) currently asserts the
   dispatch face: repoint it to the kernel mechanism (clear + `dmesg_push_base` +
   `DmesgService::for_each` walk) or retire it and decrement the class row — QE's call, recorded on
   #569. `syscall_dispatch_print_noop` (:406, **slot 4**) is **replaced** by `syscall_print_retired`
   (`Syscall::handle(PRINT, ...) == static_cast<uint64_t>(-38)`) and a new `syscall_klog_retired` with
   the same assertion for slot 48; the `test_expected_counts.hpp` row for `syscall_core` is updated
   accordingly.
2. `syscall_fuzz` (`test_syscall_fuzz.cpp`; **audit S2-1, blocking**) — `PRINT` must leave the
   safe-list at :73-78, with a PAUSE-shaped comment (the exclusion shape at
   `test_syscall_fastpath.cpp:121`). Otherwise the loop reaches the retired slot, gets -38 instead of
   `0`/`UINT64_MAX` (:88) and the class fails. No class-count change; the row stays 1:1 with the
   remaining safe members.
3. `syscall_core` ABI surface (**audit S3-7**) — extend `syscall_abi_surface_mirror_and_version`
   (:1046-1101`, which already pins slot 36 -> -38) with `g_print_ret` and `g_klog_ret` dispatched
   from the task body and asserted == `static_cast<uint64_t>(-38)`. The existing
   `JARVIS_ASSERT_EQ(48ULL, SyscallNumber::KLOG)` (:1051) stays valid — the **number** is preserved,
   only the handler changes.
4. `syscall_fastpath` — **no edit needed**: both tests iterate `Syscall::k_syscall_fast[]`, so
   removing `PRINT` from the list keeps `fast_mask_matches_config` and `fast_call_correctness` green
   by construction (verified at `:63-95` and `:117-135`). Name it in the handoff so QE does not
   "fix" a green class.
5. `logging_dmesg` (22), `logging_klog` (9), `logging_debug` (36) rows are unchanged unless QE adds.

**Existing classes to run, in this order, one at a time (knob-0 default first, then the ON and
ENFORCE builddirs):** `logging_dmesg` (the ring/renderer oracle — must stay green unmodified),
`logging_klog`, `logging_debug`, `syscall_core` + `syscall_fuzz` + `syscall_fastpath` (the
retirement face, all three, on the rebased commit), `ipc` (the new one-way + bounded paths),
`servers` + `supervisor` (the log-srv daemon row, restart class, watch
quota), `deadline` (a bounded RPC must not blow the SS budget of the drain task), `selftest`; the ON
builddir adds `log_srv`, `log_srv_live`, `servers`, `supervisor`, `logging_debug`. Arch matrix:
`x86_64` + `aarch64` + `riscv64` for knob 0, knob 1 and the ENFORCE leg (shared-code change); the
release leg must stay `all` 84/84 with an identical symbol set at knob 0 (commits 1-3) and the S2
allowlist at commit 4.

**Per-prefix measured timeouts (size from measured walls, never guesses):**
`src/kernel/test/log-testhistory.txt` (**new** file, prefix `log` — covers `log_srv` and
`log_srv_live`), `logging-testhistory.txt`, `syscall-testhistory.txt` (the prefix `syscall`
already covers `syscall_core`, `syscall_fuzz` and `syscall_fastpath`), `ipc-testhistory.txt`,
`servers-testhistory.txt`, `deadline-testhistory.txt`. Last elapsed x 1.5, 60 s when no row exists.
One `test_history.py "auto:<class>" "<row>"` per run, including failures and timeouts.

**Host parity (QE):** `tools/meson/tests/test_log_srv_wire_parity.py` — parse `kLogSrvWireVersion`,
`sizeof(LogRpc)` and the field offsets from `src/kernel/log/log_srv.hpp` and `LOG_WIRE_VERSION`, the
op constants, `LOG_READ_WINDOW_BYTES`, `LOG_MAX_OWNERS` from `userspace/log-srv.c`; assert equality
plus the pinned 64 B / offsets 20 / 24 / 30 / 36; register it in `tests/meson.build` `host_tests`
(the `srv-pd-parity.py` precedent). This is the mechanical stop for kernel<->userspace mirror drift
(S2-3). Optionally extend `tools/srv-pd-parity.py` with a `log` leg (BIND + LOOPBACK + METER lines).

**Flip gate (commit 5, policy-gated):** `log_srv` + `log_srv_live` green on `testbed` at knob 1 on
all three arches; the ON-leg `all` count == the post-flip default `all` count; release `all` 84/84
with release-side identity; the measured ON-leg enabled `SPORADIC_SERVER` count and the supervisor
watch install result recorded on #569 (must be `<= CONFIG_MAX_DAEMONS` = 16, else the flip waits on
F9/#562).

---

## SIL 3 / SAFETY RISKS

- **[S1-1] Sink recursion: a dmesg push from the forward path self-feeds `dmesg_task` forever.**
  `push_record` runs inside the pop loop; any catalog/Logger push there re-enters the loop and can
  starve the scheduler under load. *Mitigation:* S8 — the forward path emits counters only; the audit
  greps the function body for `dmesg_push`/`Logger`/`Terminal` (must be zero) and treats any addition
  there as blocking. Pinned by `lsrv_no_block_push`.
- **[S1-2] Blocking IPC in a producer path (§8.9.3).** A `send_sync` on the forward path would park
  the drain task behind a PD that may be wedged, stalling the whole serial/dmesg pipeline.
  *Mitigation:* S7/D4 — `IPC::send(..., NONBLOCK)` only, bounded chunk count, counted drop, and
  `pid == 0 || !alive()` short-circuits before any IPC. Pinned by `lsrv_no_block_push` and
  `lsl_rpc_bound`.
- **[S1-3] A deny indistinguishable from an empty ring (silent 0-byte success).** `sys_klog` returns
  a byte count, so returning 0 on a policy deny forges "no logs" — a diagnostic lie that would hide a
  fault. *Mitigation:* D6-2 — an admitted window of 0 is a **deny**: ENFORCE=1 returns the frozen
  `SYS_ERR_GENERIC_FAIL`, ENFORCE=0 falls back to the kernel leg (never 0). Pinned by
  `lsrv_read_deny_closed`.
- **[S1-4] User-buffer over-read/write through the clamp.** If `checked()` were taken with the
  pre-clamp size, a copy bound could exceed the caller's declared buffer. *Mitigation:* S9 — the
  verdict RPC runs **before** `checked()` and `user_size` is clamped first; `admitted > requested` is
  clamped to `requested`; the `for_each` copy is already `written + entry_len <= user_size` bounded.
  Pinned by `lsl_read_narrowed`.
- **[S1-5] Kernel log text delivered to a recycled task id.** An ungenerationed PID cell (today's
  `g_log_srv_pid`) means a restarted PD's records can be pushed to whatever task now holds that id — a
  confidentiality leak of kernel diagnostics. *Mitigation:* S6 — generation-tagged cell + the
  triple-conjunct `alive()`; the push path short-circuits on `!alive()` before any send. Pinned by
  `lsrv_pid_cell` and `lsl_pd_restart_epoch`.
- **[S1-6] A forged/stale reply consumed as a verdict.** A torn reply, an old-epoch reply or a reply
  from another sender could narrow or deny reads arbitrarily. *Mitigation:* S5 — `sender_id`,
  `data_size`, op echo, `epoch` and owner id/gen equality; any mismatch is `fallback` -> `KERNEL`
  even at ENFORCE=1 (D6-4). Pinned by `lsrv_identity_drop` (deterministic fault-inject seam, the #361
  precedent).
- **[S1-7] Panic path regression.** Any dependency of `panic()` on the PD or on `sys_print` would make
  a crash unobservable. *Mitigation:* S16/D7 — `kernel.cpp` is not edited on any leg; `panic`/
  `raw_write` are in the S1 identity set; the audit diff must show zero lines in `kernel.cpp` and
  `lib/logger.hpp`.
- **[S1-8] Parked caller on PD death (read leg).** `send_sync_bounded_err` carries the DEATH-1/2 wake
  plus the 5000-tick bound; expiry is typed `IPC_ERR_TIMEOUT` -> fallback. *Mitigation:* S5 +
  `lsl_rpc_bound` (bounded resolution, tracker delta 0, no block).
- **[S1-9] A retired slot forging success.** Retiring `sys_print` to `SYS_ERR_OK` (its current value)
  would let a caller believe output happened. *Mitigation:* D5 — both slots return `-ENOSYS`
  (`sys_unimplemented`), the number is never reused, and the ABI note lives in `libc/syscall.h`,
  T-1 and `docs/specs/log-srv.md`. Pinned by `syscall_print_retired`/`syscall_klog_retired` (QE).
- **[S1-10] Teardown taking a lock or an IPC.** `log_srv_note_dead_owner` runs inside
  `TaskControlBlock::cleanup()`; a lock or send there deadlocks the reaper. *Mitigation:* S12 —
  atomic ring append + counter only, identical in shape to the five latches above it; the drain runs
  later in task context with accepted-prefix semantics. Pinned by `lsrv_tombstone_ring_bounded`.
- **[S2-1] Daemon-table saturation / restart churn.** The `log-srv` row already exists and is knob
  gated (baseline fact 5), so knob 0 is unchanged; the ON leg adds one `SPORADIC_SERVER` slot and one
  supervisor watch. *Mitigation:* measure the enabled-PD count and the watch install on the ON leg
  before the flip; a bound raise belongs to F9/#562.
- **[S2-2] ON-leg perturbation of unrelated classes.** One extra daemon, one extra bounded RPC on the
  KLOG path, and extra `dmesg_task` IPC traffic can move `servers`/`supervisor`/`deadline`/
  `logging_debug` counts and timings. *Mitigation:* knob-0 gates run first and identically; ON legs are
  recorded separately; count-row edits are QE-owned and named in the handoff.
- **[S2-3] Wire mirror drift kernel <-> userspace.** One 64 B struct mirrored in two files.
  *Mitigation:* `static_assert`s on both sides in the same commit (D9), a "bump both in one commit"
  comment, the host parity pytest, and `DAEMON+35/37` making a mismatch visible at runtime instead of
  silent.
- **[S2-4] Read latency/cost regression.** One bounded RPC now precedes the KLOG walk. *Mitigation:*
  reads are rare (0 in-tree userspace callers), the fallback leg keeps the historical cost, the
  5000-tick Q5 interim guard is documented, and `deadline` runs on the ON leg. The 64 B payload is the
  reason no per-record RPC exists on the *push* side (one-way NONBLOCK instead).
- **[S2-5] `shell.cpp` shared-file touch.** `cmd_logprobe` is extended inside the existing `#if
  CONFIG_LOG_SRV` block. *Mitigation:* no new command, no new registration, `logfault` still absent
  from default builddirs (`nm`/help gate).
- **[S2-6] New TU / regenerated stub churn.** Kernel TUs are discovered by `find` (`src/meson.build`);
  the PD by the `userspace/*.c` glob (`packaging/meson.build:86-147`); `gen_syscall_stubs.py` must
  reproduce `nexios_syscalls.{c,h}` byte-identically. *Mitigation:* gate the artifact
  (`bin/log-srv.c.elf` in all three arch builddirs + initrd staging) and the byte-identical
  regeneration.
- **[S2-7] `dmesg_catalog` collision / ordering.** Four new WARN rows. *Mitigation:*
  `catalog_table_valid` fails the build on a duplicate or out-of-order code; rows are appended at
  `+35..+38` and rate-limited 1-in-64 at the call sites.
- **[S2-8] Style/format gate.** *Mitigation:* project file headers, `#pragma once`, descriptive names,
  every variable initialized, no `new`/`delete`/`malloc`, `#ifndef` + value `#error` pairs;
  `python3 tools/validate_style.py` -> `Errors: 0` before every commit.
- **[S3-1] Pre-restart mirror records are not replayed.** §8.9.4's "drain resumes after restart" is
  implemented as *forward* resumption, not backlog replay; the gap is counted (`mirror_gap`) and the
  kernel ring is untouched. Replay would need a second retained kernel ring — declined in D7/Q3.
  *Mitigation:* explicit non-claim in `docs/specs/log-srv.md` and the issue comment; a follow-up is
  filed if the owner wants it.
- **[S3-2] No user-facing replacement reader is shipped.** Retirement removes the read syscall while
  the client-side drain wrapper (pid discovery + `SINK_DRAIN` loop in libc/userspace) lands separately.
  *Mitigation:* zero in-tree userspace callers exist (baseline fact 2); kernel-side diagnostics (shell
  `dmesg`, `dmesg_task`) remain; a follow-up issue is filed in the same session (Q2).
- **[S3-3] Message-text truncation.** The wire carries 28 B chunks (4 per record) against a 96 B
  message field; longer messages are flagged TRUNCATED. The kernel ring keeps the full record.
  *Mitigation:* documented bound + flag; no silent loss of the structured header fields.
- **[S3-4] False completeness claim.** "Logging is externalized" is **not** the claim: the rings, the
  renderer, the clear arm, the user copy and the panic path stay kernel mechanism, and the
  `KlogService` text stream is not mirrored (D7). *Mitigation:* stated as a non-goal in §8.9 and in
  the spec.
- **[S3-5] Flip bundled with behaviour.** *Mitigation:* commit 5 touches only the default value and
  status text; the post-flip default counts must equal the pre-flip ON-leg counts exactly;
  single-revertable.

---

## OPEN QUESTIONS

- **Q1 — Does the owner want a PRINT routing phase before the retirement?** D3 retires slot 4 directly
  (no-op today, zero callers, throw-away user-copy path otherwise). If a demonstration phase is wanted
  it is purely additive: one `#if CONFIG_LOG_SRV` block in `sys_print` that copies the user buffer
  (SMAP-windowed) and fans it out through `push_record`-style chunks with `SYS_ERR_OK` always
  returned, plus two `log_srv_live` cases. **Blocks:** nothing (commit 4 lands the retirement either
  way).
- **Q2 — Who ships the user-facing drain client (pid discovery + `SINK_DRAIN` loop)?** Userspace
  cannot currently learn the log-srv pid without a kernel surface (daemon-table exposure or a
  `get_log_srv_pid` syscall — neither exists). This issue specifies and tests the PD side and retires
  the syscall on the strength of "zero in-tree callers". If the owner wants a shipped reader in
  v0.6.1, it is a new follow-up issue (libc wrapper + a pid-discovery decision) that must land
  **before** commit 4 becomes part of a release tag. **Blocks:** commit 4's release inclusion only.
- **Q3 — Mirror replay across a PD restart?** D7/S3-1 decline backlog replay (it needs a second
  retained kernel ring, i.e. a real memory cost and a second source of truth). If the owner wants
  §8.9.4 read as "the mirror is restored", the design changes materially (retained ring + a RESYNC
  op) and should be its own issue. **Blocks:** nothing.
- **Q4 — Should the `KlogService` text stream be mirrored into the PD?** D7 declines (it would put an
  IPC send behind every `Logger::info`/`putchar`, including early-boot and debug paths). **Blocks:**
  nothing.
- **Q5 — Flip scope.** The plan assumes debug 1 / release 0 in commit 5 after QE green (the
  F12/F13/F15 precedent), with the release leg deferred. If both legs flip here, the gate becomes the
  full 2x3 matrix before commit 5. **Blocks:** commit 5 only.
- **Q6 — Commit-4 ordering vs the flip.** Retirement lands **before** the flip (the requested order),
  so between commit 4 and commit 5 the default builddir has no KLOG/PRINT slot while log-srv is not
  yet serving. Nothing is lost operationally (kernel rings + shell `dmesg` remain, zero callers
  exist), but the two commits must land back-to-back with no release tag between them. If the owner
  prefers the inverse order, commit 5 moves before commit 4 with no other change. **Blocks:** nothing.
