# sched-policy-srv — Scheduler Placement-Policy PD (issue #568, F15)

Kernel proxy: `src/kernel/task/sched_policy_srv.{hpp,cpp}` (whole TU
`#if CONFIG_SCHED_POLICY_SRV`). PD: `userspace/sched-policy.c`. Knob
`CONFIG_SCHED_POLICY_SRV` (default 0; OFF leg is the current in-kernel
SET_AFFINITY path verbatim). Flip at M15 (needs `sched_policy_srv` /
`sched_policy_live` green + the Q6 closed list).

## Scope and non-goals

- In scope: the placement *policy* behind syscall 77 `SET_AFFINITY`
  (T-1 row 77).
- Non-goals (explicitly not externalized): 78 `GET_AFFINITY`,
  79 `TIMES`, 99 `TCB_CONFIGURE`, the balancer, and every mechanism step
  of `Scheduler::set_affinity_err` (the up-mask clamp, the user→CPU0 rule,
  the running-on-another-CPU refusal, the Liu-Leyland admission probe,
  quiesce/lock and the dequeue/enqueue). T-1 rows 77/78/79 stay KEEP:
  F15 moves the *verdict*, not the dispatcher.

## The split (D1/D2)

The PD owns:

- **cross-family placement authority** (may a non-family owner move a
  target at all),
- the **per-class placement envelope** (the mask ceiling for a target
  class; the hook #167 pinning will reuse),
- the **per-owner churn budget** (affinity churn costs a dequeue +
  enqueue + migration + admission recompute per move).

The kernel keeps the clamp chain, the admission arithmetic and the
mutation. The verdict is a **prefix** to `Scheduler::set_affinity_err`,
never a replacement: the kernel computes `effective = requested &
granted_mask` and then runs the unchanged mechanism. This is
**restrictive-only**: a hostile or buggy PD can only remove a placement
change, never widen a mask, place a user task off CPU0 or skip the
admission probe.

Why the admission gate stays in the kernel: `admission_check_cpu_locked`
runs inside `scheduler_lock_` with IRQs off and is also called by
`add_task_err` (boot) and `balancer_tick`; a blocking IPC there is a
deadlock, and a PD that could raise the bound would break schedulability
by construction.

## Wire

`struct SchedPolicyRpc` (48 B, `CONFIG_IPC_MAX_MSG_SIZE` = 64; queue path
only):

| Offset | Field            | Width | Meaning                                   |
|--------|------------------|-------|-------------------------------------------|
| 0      | `op`             | u8    | op code (also the IPC message type)        |
| 1      | `flags`          | u8    | reserved (zero)                           |
| 2      | `rsvd`           | u16   | reserved (zero)                           |
| 4      | `epoch`          | u32   | proxy epoch (server purges on increase)    |
| 8      | `owner_id`       | u32   | calling task id (kernel-stamped)           |
| 12     | `owner_gen`      | u32   | calling task generation                   |
| 16     | `target_id`      | u32   | target task id                            |
| 20     | `target_gen`     | u32   | target task generation                    |
| 24     | `target_parent`  | u32   | target parent id (0 when unknown/wide)     |
| 28     | `target_class`   | u8    | `SchedPolicyClass` (kernel-derived)        |
| 29     | `deny_reason`    | u8    | reply: `SchedPolicyReason`                 |
| 30     | `status`         | i16   | reply: negated errno (0 = ok)               |
| 32     | `requested_mask` | u64   | caller-requested affinity mask             |
| 40     | `granted_mask`   | u64   | reply: envelope the PD grants              |

The kernel pins `sizeof == 48`, `requested_mask` at 32 and
`granted_mask` at 40 with `static_assert`s; the PD mirrors the struct
byte-for-byte and pins the size with a compile-time shape check. The PD
never sees a kernel pointer (ids, generations, class and masks only).

Field reuse per op (the struct has no separate argument word):

- `PLACE`: request owner/target id+gen, `target_parent`,
  `target_class`, `requested_mask`; reply `status`, `deny_reason`,
  `granted_mask`.
- `BIND`: `requested_mask` carries the wire version, `granted_mask`
  echoes the server version.
- `LOOPBACK`: `requested_mask` is echoed in `granted_mask`.
- `QUERY`: `target_class` selects the class, `granted_mask` returns its
  envelope.
- `OWNER_DEAD`: `owner_id`/`owner_gen` only, one-way (no reply).

## Ops

- `BIND` (0): version handshake. Mismatch answers `-EPROTO`.
- `LOOPBACK` (1): echo probe for the wire/liveness self test.
- `PLACE` (2): find/create the `(owner_id, owner_gen)` churn row; deny
  cross-family (`-EDQUOT`, `CROSS_FAMILY`); deny past the move budget
  (`-EDQUOT`, `BUDGET`); else `moves++` and grant the class envelope.
- `OWNER_DEAD` (3): one-way; purge the owner's churn row.
- `QUERY` (4): envelope probe per class.
- Unknown op or a class outside the table: typed error, never silence.

## Bounds

- One bounded RPC per `SET_AFFINITY`
  (`CONFIG_SCHED_POLICY_SRV_RPC_TIMEOUT_TICKS`, 5000 ticks, Q5 interim
  guard), single attempt, fail-closed past it.
- Owner table 64 (`CONFIG_MAX_TASKS`); 4 classes; churn budget 64 moves
  per owner per epoch; tombstone ring 64.
- Reply identity is fully validated: `sender_id == pid`,
  `data_size == sizeof(SchedPolicyRpc)`, `epoch` (against the request's
  epoch, so an in-flight restart reply is rejected too), `owner_id`,
  `owner_gen`, `target_id`, `target_gen`, `op` echo. A mismatch is
  dropped, never consumed as a verdict.
- No RPC is issued under the scheduler lock, inside a quiesce window or
  with IRQs disabled: the seam sits above `set_affinity_err`.

## Failure and the tri-state contract (FALLBACK)

1. `ENFORCE=0`: a deny, an empty intersection, an RPC bound expiry, an
   unreachable PD or a reply that fails identity validation all fall back
   to the kernel leg verbatim, counted (`DAEMON+32`).
2. `ENFORCE=1` with the PD live: a deny fails the call with the frozen
   `SYS_ERR_GENERIC_FAIL`, counted (`DAEMON+33`).
3. `ENFORCE=1` with the PD unreachable still falls back to the kernel
   leg - `SET_AFFINITY` may never brick.

An identity mismatch is fail-open to the certified mechanism even at
`ENFORCE=1` (`DAEMON+32`): a forged or stale reply is never a verdict.

## Owner death / restart / epoch

- `note_dead_owner(id, gen)` runs inside `TaskControlBlock::cleanup()`:
  atomic ring reservation + payload store, no lock, no IPC, no dmesg.
  The drain is piggybacked as one-way `NONBLOCK` `OWNER_DEAD` messages on
  the next `place()`.
- The drain advances the ring head only over the accepted prefix: a
  refused send leaves the remainder latched for the next drain
  (`owner_dead_refused`, `DAEMON+34`) - a notice is never lost.
- A dead owner's churn row returns to the pool; the next place for a
  recycled id starts from a clean budget.
- Restart (`on_restart(pid)`) records the new pid + generation and bumps
  the epoch; the server purges every row on an epoch increase (never
  rewinds).
- The PID cell is generation-tagged: a recycled id can never be
  addressed, and a stale cell fails closed to the kernel leg.
- The `uint32_t` id cast into the wire/tombstone is the wire field width
  (ids are monotonic u64 with no reuse, `scheduler_id_table.cpp:73-95`);
  a wide id fails closed at the guard in `place()` before it reaches the
  proxy, and with no reuse a truncated record can never name a recycled
  live owner.

## Class derivation

Kernel-side and pointer-free, before the RPC: `is_user_` → `USER`;
else `period_ticks != 0` → `KERNEL_RT`; else `KERNEL`. `PD` is reserved
for a future daemon/role refinement and is not produced today (the
envelope table still carries it).

## Policy today

Cross-family deny + per-owner churn budget + the per-class envelope hook
for #167. The shipped envelope grants `~0ULL` for in-family placements and
`0x1` for USER, and cross-family is denied; under `ENFORCE=0` the ON leg
is **syscall-result-identical** to the kernel leg (same return values,
same `cpu_affinity` transitions) while the proxy counters and the
rate-limited `DAEMON+32` advance by design.

Non-claim (S3-1): the pre-existing cross-task authority gap (any user
task may re-pin any task id) is *masked* by this policy under
`ENFORCE=1`, not closed in the kernel - closing it would change OFF-leg
behaviour. Tracked as a follow-up issue.

## Parity table (OFF leg = comparator)

| Case                            | OFF leg                        | ON leg (ENFORCE=0)              |
|---------------------------------|--------------------------------|---------------------------------|
| kernel-context caller           | mechanism, unchanged          | mechanism, no RPC               |
| PD itself                       | n/a                            | `KERNEL` (self leg), no RPC     |
| in-family placement admitted    | mechanism, returns mask result | PD admits, mechanism unchanged |
| cross-family placement          | mechanism (no authority check) | PD denies → kernel leg runs    |
| PD unreachable / RPC bound      | n/a                            | kernel leg, `DAEMON+31/32`     |
| reply identity mismatch         | n/a                            | kernel leg (even ENFORCE=1)    |
| churn budget crossed            | n/a                            | kernel leg (ENFORCE=0)         |
| target died across the RPC      | n/a                            | frozen failure, no mutation    |

## Knobs

- `CONFIG_SCHED_POLICY_SRV` (master, `#if`-only),
  `CONFIG_SCHED_POLICY_SRV_ENFORCE`,
  `CONFIG_SCHED_POLICY_SRV_RPC_TIMEOUT_TICKS`,
  `CONFIG_SCHED_POLICY_SRV_MAX_OWNERS`,
  `CONFIG_SCHED_POLICY_SRV_OWNER_MOVE_BUDGET`,
  `CONFIG_SCHED_POLICY_SRV_MAX_CLASSES`,
  `CONFIG_SCHED_POLICY_SRV_FAULT_INJECT`.
- ON leg (separate builddir; never reconfigure `build/meson-<arch>`):
  `meson setup build/meson-<arch>-schedpol --cross-file cross/<arch>-elf.txt -Darch=<arch> "-Dconfig_defs=-DCONFIG_SCHED_POLICY_SRV=1"`
  (ENFORCE leg adds `-DCONFIG_SCHED_POLICY_SRV_ENFORCE=1`; fault-drill
  leg adds `-DCONFIG_SCHED_POLICY_SRV_FAULT_INJECT=1`).

## Fault drill

`schedfault` shell command (double-guarded
`CONFIG_SCHED_POLICY_SRV_FAULT_INJECT && CONFIG_SCHED_POLICY_SRV`,
verbatim `syncfault` shape): terminates the sched-policy PD so the
supervisor path (death-notify → restart → cap re-derive → rebind → epoch
bump) can be demonstrated. Diagnostic only; absent from default
builddirs.

## Pre-flip status

Knob 0 in both builds: the kernel SET_AFFINITY path is live and
byte-identical, the PD is staged but not spawned, the SDF row is present
(policy-only, empty set) and the proxy is an empty TU.

## Step b (future)

Retiring the kernel placement path and #167 pinning consuming the
per-class envelope. Not built here.
