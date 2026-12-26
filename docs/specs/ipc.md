# IPC, Synchronisation & Deferred-Switch Contracts

**Semantics:** binding contracts for message-passing IPC, the sync primitives,
and the deferred context-switch machinery that carries IPC blocking.
Synthesis of the historical IPC papers (sync audit fix-spec, ipc_blocking
analysis with H1 fixed / H2 resolved, deferred-switch root-cause) whose
originals were removed 2026-11 after extraction — see git history for the
source papers — and the IPC rows of `specs/scheduler.md`.  Audit fix status
is code-verified where marked.

## 1. Message-Queue Model

```
 task A ── IPC::send(ty,msg) ──▶ q (MessageQueue) ── IPC::recv(...) ──▶ task B
             │  push(msg)                         pop(msg)  │
             ▼                                               ▼
        if q full + block:                     wake_sender → set_task_ready
        block_sender → BLOCKED + dequeue_ready
        PI boost: q.owner->priority = task.priority → move_priority
```

- Queue state (`push/pop`) is protected by `SpinLockGuard<sync::SpinLock> lock_`.
- `blocked_senders_head/tail/blocked_next` MUST also be mutated under `q.lock_`
  (VULN-IPC-02).  Lock ordering: `scheduler_lock_` first, then the queue lock.
- `is_full()` reads must be `is_full_locked()` (acquire the lock) to avoid a
  TOCTOU with a concurrent `push` (VULN-IPC-02).
- **Exactly-once across test-snapshot restore (issue #321):** the suite
  isolation snapshot captures each task's embedded `MessageQueue` byte-exact
  (`test_isolate.cpp` MemPool capture).  To keep delivery exactly-once the
  baseline MUST be IPC-quiescent — every inbox empty when `snapshot_create()`
  runs — otherwise the restored queue resurrects the in-flight message on every
  `snapshot_restore`.  The boot path settles all inboxes before the snapshot
  (`kernel.cpp` `init_task_main`); the invariant is asserted by
  `ipc_snapshot_baseline_inbox_quiescent`.

### 1.1 Send-path rollback (VULN-IPC-01) [IMPLEMENTED]
When `IPC::send()` blocks while interrupts are disabled, `block_sender()` has
already mutated the caller's TCB (BLOCKED + dequeued + linked into the dest's
blocked-senders list).  The caller must roll back via
`unblock_sender_rollback()`:
1. remove `task` from `q.blocked_senders_head/tail`;
2. `blocked_on_queue = nullptr; blocked_next = nullptr;`
3. `state = RUNNING`;
4. `Scheduler::enqueue_ready(task)`.
Entry guard: `ENSURE(task.blocked_on_queue == &q)`.

## 2. `send_sync` Contract

**Semantics:** `send_sync` delivers a message and blocks until the reply arrives.

- **dequeue before block [CHANGED, IMPLEMENTED]:** `send_sync` MUST call
  `Scheduler::dequeue_ready(*cur)` immediately before `cur->state = BLOCKED`
  (VULN-IPC-03).  A BLOCKED task must NEVER have `in_ready_queue_ == true`
  (WEDGE orphan).  This supersedes the historical "BLOCKED without dequeue"
  INV-5 exception.
- **Reply-before-peer-gone (H1, FIXED):** if the peer terminates, `send_sync`
  may only `return false` when the sender's own reply queue is genuinely empty.
  A delivered reply (`IPC::send` → WAKE into the sender's queue) must be
  consumed by the existing `pop(reply)` — "reply in own queue ⇒ success".
- **Reply matching by sender (issue #296, IMPLEMENTED):** only a queued
  message whose `sender_id` is the `send_sync` destination is ever consumed
  as the reply (priority-min, FIFO within a priority among matching —
  INV-P preserved). Non-matching messages (grants, pulses, other senders'
  traffic, stale replies from anyone else) are never touched and stay
  queued for their real consumer. Match key is `sender_id` only; type,
  payload, and syscall signatures are untouched (no wire/task ABI change).
  Same-sender stale replies remain indistinguishable by construction and
  are accepted as current — declared residual; callers keep strict 1:1
  request/reply pairing (e.g. vfsd authorize). A clamped oversized
  matching reply stays queued with immediate `false` (issue #11 rule,
  no block); dest death with nothing matching returns `false` with the
  queue intact; spurious wakeups on non-matching arrivals re-block.
- **Reply matching by one-shot token (M3, F3/Q2, IMPLEMENTED):** a Call
  carries a kernel-minted generation-tagged token; the server's reply is
  stamped at delivery only when a live ticket names that sender
  (`reply_ticket` consumed atomically, `sender_id` kernel-stamped so a
  peer cannot forge it, and the sender task's generation still equals the
  waiter's recorded wait tag — identity is proven on the sender TCB, never
  on the waiter; an unresolvable sender falls back to untokened delivery,
  issue #581). A reply without a live token is dropped, never
  queued (counter `ipc_reply_dropped_count`); a consumed token never
  matches again. Closes the same-sender-stale residual above for Calls.
- **Reply + wait (REPLY_RECV, N5 = syscall 97, M3 #556, IMPLEMENTED):** the server replies to its kernel-held last-caller triple (never a peer-named destination; missing triple ⇒ REPLY_NO_TOKEN, stale generation or consumed ticket ⇒ REPLY_STALE before any queue mutation) and immediately re-blocks for the next request. The reply rides the same one-shot token rule (atomic consume + stamp + push) and mirrors the plain-send wake gates; the triple is not cleared on success, so a second reply without an intervening request fails STALE. Both legs enter the direct-switch fast path (`Scheduler::try_direct_switch`).
- **Spin-wait:** the reply wait is a `hlt()` loop (not a bare pause-spin).
- **Wait entry-IF restore (issue #776, IMPLEMENTED):** an IPC/VFS wait
  (`send_sync_err`, `send_sync_bounded_err`, `reply_recv_err`) restores
  the caller's pre-existing interrupt state via the TU-local
  `WaitIrqRestore` RAII helper (`src/kernel/ipc/ipc.cpp`).  A caller
  entered with IF=0 inside an active `arch::IrqGuard` therefore returns
  with IF=0 and never leaks an unmasked window back into its guarded
  scope, whether the wait took the fast path or blocked.  An IF=1 caller
  returns with IF=1.  A syscall-trap/fast-path caller with no IrqGuard
  keeps the #513 contract: a fast (non-blocking) path preserves its IF=0
  entry, while a blocked wait restores the task-context IRQ-on norm
  before returning to the handler.  The in-loop `sti(); hlt(); cli();`
  yield remains the only temporary widening and is bounded to the wait;
  the helper does not touch guard depth/owner or mask at entry.  The
  channel completion wait (`wait_for_cpl`) uses the same bounded yield
  (`sti(); hlt(); cli();`) when entered with IRQ masked so a caller under
  an `IrqGuard` still lets the VFSD completion tick in.  Callers must
  still not treat an `IrqGuard` around blocking VFS I/O as exclusion from
  preemption during the wait.
- **Userspace reply buffer (issue #317 option b, IMPLEMENTED):** the
  `SYS_SEND_SYNC` syscall threads a real reply-buffer address through the 5th
  argument register — x86_64 `rdi` (frame[5]), aarch64 `x4` (frame[4]),
  riscv64 `a4` (frame[13]); no entry-stub change (the register is already in
  the trap frame the handler receives). The kernel writes the reply PAYLOAD
  into that buffer (bounded by the REQUEST size; a non-null `reply_buf` must
  be ≥ the request size, NULL = no reply payload) and returns the reply TYPE.
  It **no longer** writes the reply over the request buffer — the old
  unclamped `copy_size = reply.data_size` overwrite is gone. In-tree libc
  `ipc_send_sync` passes `reply_buf` via `__syscall5r`; callers that pass the
  request buffer as `reply_buf` (xmodem/ramdisk) keep the same-buffer
  behaviour unchanged.

```
 loop: matching reply (sender==dest) queued? ── yes ──▶ pop, success
      │
      ▼ no
 clamped with a matching-but-oversized reply? ── yes ──▶ false (stays queued)
      │
      ▼ no
 peer terminated? ── no ──▶ block (reply_wait, hlt), wake re-checks
      │
      ▼ yes
 unclamped match present? ── yes ──▶ consume next iteration
      │
      ▼ no ──▶ false (queue intact)
```

### 2.1 IPC wake sweep: busy-defer + persistence backstop (issue #642,
IMPLEMENTED)

- **Transient mechanism:** a sender's push becomes visible before its
  wake-gate check runs (`IPC::send` has no early return between push and
  gate), so a tick landing in between samples `BLOCKED + blocked_in_recv +
  non-empty inbox` on a healthy handoff. Fixed-tick persistence is not
  sufficient either: a preempted waker queued behind higher-priority work
  stays parked-with-mail for 2+ ticks with its gate merely pending
  (convicted live — soak client live and queued at every confirming tick).
- **Rule:** first observation arms the stamp (no count, no wake).
  Consecutive observation + no dispatchable work outstanding (system idle
  modulo the waiter) => CONFIRM. Consecutive observation + busy =>
  DEFER (re-arm, bump elapsed, no count, no wake); elapsed+1>=
  `kIpcWakeBackstopTicks`(8) => CONFIRM (backstop). Any gap resets.
- **Busy definition:** exists scanned task with magic OK, non-idle,
  !=current, own-CPU, state==READY (same filter position as the own-CPU
  gate). A preempted waker is re-queued as READY
  (scheduler_switch.cpp:825-828), so a gate-pending waker is visible as
  busy. RUNNING-non-current is ignored (switch window only; the task is
  still physically current) — backstop-bounded residual.
- **Why no sender oracle:** a head-sender field (+8B) trips the pool8
  static_assert (8256>8192 — the TCB sits exactly on a 64B boundary via
  alignas(64) fpu_state). Busy-defer subsumes it: a dispatchable sender
  IS dispatchable work, with no id tracking, no per-queue publication,
  no ISR-side lookups.
- **Bounds:** idle confirm at T+2 (<=2 ticks); busy backstop at T+9
  (<=N+1 general, N=8: healthy 6-tick busy streaks observed on rv64 TCG
  (vs <=3 on x86) demand the cap; the v4b plan's N-tuning rule is
  corrected here — elapsed saturates at N-1 so the trigger is backstop
  confirms, not an el value). Refusal re-arms (no starvation). Single
  candidate per tick (busy is system-global); fairness bound k*(N+1) for
  k stuck waiters (pathological; the gate requires 0 anyway).
- **Stamp:** `ipc_wake_obs_tick16` packs `[elapsed:8|tick8]`; first
  observation arms; consecutive busy ticks bump elapsed; gaps re-arm. 8-bit
  aliasing needs 256 unscanned ticks (genuinely persistent) — fail-safe.
  Single writer (tick), INV-4b clean, no new locks; debug/release parity.
  Rewinds with the snapshot (`TaskFields`).
- **Counter contract:** `ipc_wake_rescue_count_` counts confirmed losses
  only and MUST read 0 in a healthy run (gate
  `ipc_wake_rescue_must_be_zero`).
- **Residuals:** (a) invisible-RUNNING transient confirm (switch-window
  only, backstop-bounded); (b) permanent-busyness spurious count after
  N+1 ticks (accepted, tunable N — strictly better than per-tick nets);
  (c) cross-CPU AP-waker blind spot (bounded, fail-loud; gated by
  smp_sched + TEMP).

## 3. Mutex / PCP Contract

- `Mutex::lock()` (void overload): on PCP retry exhaustion
  (`MAX_WAITERS + 1` attempts), it MUST `panic()` rather than silently return
  unlocked (VULN-SYNC-01).  The `_err` overload returns `SYNC_ERR_INTERRUPTED`.
- Waiter arrays should carry a TCB `generation` cookie (proven in `BufferPool`)
  to defeat stale-handle reuse (VULN-SYNC-03).

## 4. Deferred-Switch Machinery (carrier for IPC blocking)

**Semantics:** the scheduler never switches inside the blocking syscall; it
publishes a deferred-switch pair that the next timer-ISR epilogue applies.

```
switch_to_task (publisher, task ctx)            isr_stubs.asm (applier, ISR)
─────────────────────────────────────           ──────────────────────────────
  resolve RSP owner (INV-1)                        capture generation
  validate next iret frame (rsp ∈ kstack)          re-verify generation
  publish: load_rsp / load_cr3 / kstack_base/top   save old RSP → save_target
  bump generation  (RELEASE)                       load new RSP
  arm save_rsp_to                                  verify new RSP ∈ kstack   ← H2 L6
  (scratch-save if current on orphaned stack)      iretq
```

**H1 (send_sync reply loss) — FIXED** as described in §2.
**H2 (deferred-switch race) — RESOLVED 2026-08-13/15** (final fix commits
`71b3a088`, `4bf751b4`, `b85ba27d`; the earlier 2026-08-05 claim was
premature — the three layers below contain but did not eliminate it):
1. **Dispatch-guard frame.rsp validation** (C++): a ring0 task's iret-frame
   `rsp` field must lie in its own `[kernel_stack, kernel_stack_top]` (or the
   boot stack for the harness) before it may be dispatched.
2. **Scratch-save healing:** when the current task runs on an orphaned/foreign
   stack, the save writes the foreign RSP to a scratch (`s_foreign_rsp_scratch`)
   instead of corrupting `context.rsp`, so the next dispatch re-plants it.
3. **Apply-side RSP-owner check (asm):** `isr_stubs.asm` verifies the loaded RSP
   is inside `[scheduler_load_kstack_base, scheduler_load_kstack_top)` before
   `iretq`, aborting any stale/foreign load.

**RESIDUAL — RESOLVED 2026-08-13/15** (commits `71b3a088` — stale-resume
orphan re-enqueue; `4bf751b4` — owner-resolution self-switch no-op;
`b85ba27d` — elf_loader `lock_` held across a timer-ISR preemption).  Debug
`all` gates pass with the trace OFF (873/873 ×2, 932/932, 942/942).

**APPLY GATE — ADDED issue #582 (INV-APPLY-1/2/3).** The deferred-switch
apply path is gated on the interrupted context holding no
`scheduler_lock_` take (per-CPU depth AND lock word — both conjuncts,
mark-after-take / clear-before-release). A gated deny defers (return 2):
the arm and the terminate-driven `force_apply` bit are retained for the
next epilogue (deny-and-rearm; force never overrides). Deferral is
tick-deadline bounded (>=1 warn once, >=8 + held fail-closed with dump +
panic, >=8 + free re-arm with SCHED+19). The deferral streak is an episode
property of the never-rewound per-CPU arm epoch and resets on
apply/abort/rearm/no-arm/new epoch and on every scheduler arm clear/snapshot
restore; fail-closed (>=8 held ticks) applies only to continuous same-epoch
deferral. Per-arch epilogues widen only
the return-value branch (x86 `cmp eax,2 / je .restore`, aa64
`cmp w0,#2 / b.eq .restore`, rv64 `li t1,2 / beq a0,t1,8f`); no new
calls, no new preserved registers; riscv64 force is peek-only (the C-side
clears own the bit on apply/abort/RMS-CLR/AP-reset).

**CLEAR/PUBLISH NORMALIZATION + APPLY REVALIDATION — issue #718
(INV-CLR-1/2, INV-APPLY-4).** Every runtime arm clear now routes through one
helper, `sched_switch::clear_pending_switch_atoms(cpu)`: it masks the calling
CPU (`IrqGuard`, nested-safe, not a lock rank), stores `save_rsp_to=nullptr`
FIRST (release), then a release fence, then `load_rsp/cr3/tls=0`,
`next_task_id=UINT64_MAX`, `force_apply=0`, and bumps
`scheduler_switch_generation` LAST as a release RMW. An epilogue that still
sees a non-null `save_rsp_to` therefore never observes the later field clears
(x86 TSO FIFO; weak arches pair with acquire fences), and one that sees
`save_rsp_to==0` skips at its first check. Publishers bump the generation with
the same release RMW and store the arm TLS FIRST inside the IRQ-masked publish
block, using a value captured under `scheduler_lock_` (never a post-unlock TCB
read). The armed target is detached from the bitmap ready queue and the EDF
list at publication (RUNNING + unqueued) and re-enqueued behind a both-flag
guard on every abandon path. The apply validator takes the epilogue-captured
generation and returns 0 (no arm / abort with state-symmetry drop), 1 (apply),
2 (defer) or 3 (non-destructive skip); every arch epilogue rechecks
generation, `save_rsp_to` and the candidate RSP before loading (aarch64 now
has generation parity too). riscv64 consumes the TLS slot on a no-arm exit
only at depth 1 and only when `save_rsp_to==0 && next_task_id==UINT64_MAX`
(`set_tls_base_err`'s legitimate non-arm publication) - a pending arm's TLS is
never consumed by a skip/defer/abort path.

**SCHEDULER-LOCK WORK BOUND AND ARM OWNERSHIP - issue #722.**
`scheduler.md` `INV-SCHED-LOCK-BOUND` forbids unbounded traversal, blocking
lock takes, cross-CPU calls, I/O and context switches while a CPU owns a
`scheduler_lock_` take; `INV-H2-OWNERSHIP` requires each arm's
clear/abandon/restore/apply path to consume that exact arm, and
`INV-H2-DISCARD-1` requires the termination save-target selection to be
invocation-owned (no hart-global pending flag). The remediation plan is
`docs/specs/scheduler-invariant-remediation-722-718.md`. The save-side
ownership rule (`INV-SAVE-OWNER-1`) and its design are in
`docs/specs/scheduler-invariant-remediation-722-718.md` and
`audits/plan-718-save-owner.md`.

**CONSOLE DEFERRAL UNDER THE SCHEDULER LOCK - issue #718.** INV-APPLY-1/2/3/4
are unchanged, including the fail-closed escalation. What changed is the
critical section: `Logger` wire output now goes through
`kernel::log::defer_required()` (`src/kernel/log/console_tx.hpp`) and is
deferred into a bounded lock-free ring whenever `scheduler_lock_` (own depth
or lock word), any spinlock, an `IrqGuard`, IRQs-off or ISR context is
active; it drains only at safe points (scheduler-lock release at depth 0,
dmesg task loop, a safe Logger call). The station capture that motivated it
showed the harness holding `scheduler_lock_` inside a host-chardev `outb`
for 3+ ticks until the gate failed closed. `panic()` latches emergency direct
output per CPU only - APs are not halted and keep deferring. See
`docs/specs/irq-preemption-contract.md` §8.1.

**DIRECT-SWITCH CONTEXT ADMISSION — issue #645 (INV-DS-10/11).**
`try_direct_switch` admits only contexts the shared #583 IsrContext
predicate `arch::isr_context_park_denied(entry_if)` does not deny (single
IF sample taken once before any guard, never re-read inside). An own
syscall-trap level is admitted: on x86_64 `int 0x80` the pending SYSCALL
holds own nesting depth 1 (rv64 ECALL likewise); on aarch64 the nesting
counter is identically 0 (INV-NEST-2). The predicate is true at a
hardware ISR, at a nested ISR inside a syscall trap, and under stale
nesting/trap-slot state with IF==0 - those keep the tick path
(fail-closed). `entry_if == 1` is the INV-MK-4 proof of not-a-hardware-ISR.
Apply stays epilogue-only (INV-MK-5): depth 1 at the syscall tail, or
depth 2 for the nested tick/self-trigger epilogue (allowlist single source:
`src/kernel/arch/apply_gate_vectors.def`; arch-specific vectors/causes and
anchors in `docs/specs/irq-preemption-contract.md` §4; aarch64 via
`irq_context_switch_common`).
The `refused_isr` oracle counts these shared-predicate denials.

## 5. Sync Audit Findings (status ledger)

| ID | Finding | Status |
|---|---|---|
| VULN-IPC-01 | send() IRQs-disabled rollback omission | fix spec, rolled back in code |
| VULN-IPC-02 | unguarded blocked_senders list | fix spec (needs queue lock) |
| VULN-IPC-03 | send_sync missing dequeue_ready | **IMPLEMENTED** (ipc.cpp:301) |
| VULN-SYNC-01 | Mutex::lock silent PCP-retry failure | fix spec (panic) |
| VULN-SYNC-02 | (waiter-array reuse) | see VULN-SYNC-03 |
| VULN-SYNC-03 | TCB generation cookie for waiter arrays | fix spec (BufferPool-proven) |

## 6. Gaps

- **Priority-ordered blocked-sender wakeup** — **IMPLEMENTED** (issue #106 Part
  A, 2026-09-03): `IPC::block_sender` inserts blocked senders in descending
  priority order (ipc.cpp:506-512) and `IPC::wake_sender` pops the head =
  highest priority (ipc.cpp:543-559).  Verified by
  `IpcPriorityOrderedWake` (ipc_robustness class).
- **`sys_receive` bounded/timeout variant** (VULN-W3 in `specs/boundary.md`) —
  uses the discarded `arg3` slot as `timeout_ticks`; verification status
  unconfirmed.  **Reclaim contract (issue #298):** a bounded receive arms the
  shared BSP `TimerWheel` and MUST cancel its own arm on every exit
  (`IPC::recv_wait_cancel`).  Because the wheel is shared with production
  daemons — `watchdogd` runs a bounded receive (`timeout=10`) in a service
  loop and legitimately arms it (issue #277) — tests that run concurrently
  with such a daemon assert the **per-owner** invariant
  (`task.recv_timeout_armed` clear AND `TimerWheel::is_live(handle)` false);
  a global `live_count(0)` is asserted only in daemon-free tests
  (`test_timer_wheel`, the stale-fire/full-wheel cases).
