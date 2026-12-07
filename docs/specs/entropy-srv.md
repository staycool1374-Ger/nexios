# entropy-srv — Entropy Externalization PD (issue #566, F13)

Kernel proxy: `src/kernel/entropy/entropy_srv.{hpp,cpp}` (whole TU
`#if CONFIG_ENTROPY_SRV`). PD: `userspace/entropy-srv.c`. Knob
`CONFIG_ENTROPY_SRV` (default 0; OFF leg is the current in-kernel
GETRANDOM path verbatim). Flip at M15 (needs `entropy_srv`/`entropy_live`
green + the Q6 closed list).

## Scope and non-goals

- In scope: syscall 47 `GETRANDOM` (T-1 row 47, spec §8.10).
- Non-goals (explicitly not externalized): `/dev/random` (`vfs/devfs.cpp`),
  `random_u64`/`random_u32` and the kernel CSPRNG itself. They stay
  kernel-side; F13 is not "all entropy is externalized".

## Split (what stays in the kernel)

The kernel keeps exactly the two things it already owns and hardens:
`random_fill()` (the ChaCha20 CSPRNG) and the SMAP-guarded copy into the
caller's buffer. The PD owns the grant decision, the per-owner budget and
the per-request seed material. Same "broker-allows / kernel-enforces"
split as the SHM manager (F14) and the cap broker.

Why: `GETRANDOM` fills an arbitrary-length buffer, the largest IPC payload
is 64 B, and a chunked RPC loop would destroy the WCET of the call. The PD
therefore contributes a 32 B seed per request, not the bytes themselves.

Key mix (D3): per call the kernel draws a fresh key `K` (32 B) and nonce
(12 B) from its CSPRNG, XORs the PD seed `S` into the key (`key = K ^ S`)
and expands a ChaCha20 stream with counter 0 into the caller buffer. `K`
is uniformly random and unknown to the PD, so any `S` (zeroed, stale,
hostile) leaves at least a plain fresh kernel stream - never weaker than
the kernel path.

## Wire

`struct EntropyRpc` (56 B, `CONFIG_IPC_MAX_MSG_SIZE` = 64; queue path
only, no SEND_FAST/RECV_FAST):

| Offset | Field       | Width | Meaning                                        |
|--------|-------------|-------|------------------------------------------------|
| 0      | `op`        | u8    | op code (also the IPC message type)             |
| 1      | `flags`     | u8    | reserved (zero)                                |
| 2      | `rsvd`      | u16   | reserved (zero)                                |
| 4      | `epoch`     | u32   | proxy epoch (server purges on increase)         |
| 8      | `owner_id`  | u32   | calling task id (kernel-stamped; reply target)  |
| 12     | `owner_gen` | u32   | calling task generation (kernel-stamped)        |
| 16     | `arg0`      | u32   | per-op value (contract below)                   |
| 20     | `status`    | i16   | reply: negated errno (0 = ok)                   |
| 22     | `rsvd2`     | u16   | reserved (zero)                                |
| 24     | `seed`      | u8[32]| reply: fresh seed material                     |

`arg0` contract per op (pinned):

- `BIND`: request the wire version; reply echoes the server version.
- `DRAW`: request the saturating 32-bit byte count of the caller request;
  reply carries the granted byte count (`0` = deny).
- `LOOPBACK`: request an opaque echo value; reply echoes it unchanged.
- `OWNER_DEAD`: no reply (one-way).

## Ops

- `BIND` (0): version handshake. Mismatch answers `-EPROTO`.
- `DRAW` (1): charge the `(owner_id, owner_gen)` budget row, return the
  next seed slot. Pool exhausted -> one self-call refill of the whole pool.
- `OWNER_DEAD` (2): one-way; purge the owner's budget row.
- `LOOPBACK` (3): echo probe for the wire/liveness self test.

## Bounds

- One bounded RPC per `GETRANDOM` (`CONFIG_ENTROPY_SRV_RPC_TIMEOUT_TICKS`,
  5000 ticks, Q5 interim guard), single attempt, fail-closed past it.
- Seed 32 B; owner table 64 (`CONFIG_MAX_TASKS`); seed pool 32;
  tombstone ring 64; budget 1 MiB per owner per epoch.
- Reply identity is fully validated: `sender_id == pid`,
  `data_size == sizeof(EntropyRpc)`, `epoch`, `owner_id`, `owner_gen`,
  `op` echo. A mismatch is dropped, never consumed as a grant.

## Failure and the tri-state contract (FALLBACK)

1. `ENFORCE=0`: a deny/timeout/unreachable PD still serves from the kernel
   CSPRNG, counted (dmesg `DAEMON+29`).
2. `ENFORCE=1` with the PD live: a non-zero reply status denies with the
   frozen `SYS_ERR_GENERIC_FAIL`, counted (`DAEMON+30`).
3. `ENFORCE=1` with the PD unreachable still falls back to the kernel
   CSPRNG - `GETRANDOM` may never brick boot (`/dev/urandom` users, ASLR,
   TLS).

## Owner death / restart / epoch

- `note_dead_owner(id, gen)` runs inside `TaskControlBlock::cleanup()`:
  atomic slot reservation + payload store, no lock, no IPC, no dmesg. The
  drain is piggybacked as one-way `NONBLOCK` `OWNER_DEAD` messages on the
  next draw.
- A dead owner's budget row returns to the pool; the next draw for a
  recycled id starts from a clean budget.
- Restart (`on_restart(pid)`) records the new pid + generation and bumps
  the epoch; the server purges every row and seed on an epoch increase
  (never rewinds).
- The PID cell is generation-tagged: a recycled id can never be addressed,
  and a stale cell fails closed to the kernel leg.

## Seed hygiene

- Fresh `K` and nonce at every call; counter restarts at 0 per call; key
  material is stack-local (SMP-safe); `expand()` holds no statics.
- The PD wipes each seed slot after copying it into the reply.
- An epoch bump wipes the whole pool.

## Policy (budget)

Per owner and epoch: `CONFIG_ENTROPY_SRV_OWNER_BUDGET_BYTES` (1 MiB)
charged by requested length. Exhausted -> `-EDQUOT` (deny).

## Parity table (OFF leg = comparator)

| Case                          | OFF leg                         | ON leg                              |
|-------------------------------|---------------------------------|-------------------------------------|
| len 0                         | returns 0, no RPC               | returns 0, no RPC                   |
| flags != 0                    | `SYS_ERR_GENERIC_FAIL`, no RPC   | `SYS_ERR_GENERIC_FAIL`, no RPC       |
| null buffer                   | `SYS_ERR_GENERIC_FAIL`           | `SYS_ERR_GENERIC_FAIL`               |
| kernel task                   | `random_fill`, stats unchanged   | `random_fill`, stats unchanged       |
| user task                     | `random_fill`, returns `arg1`    | PD-seeded ChaCha fill, returns `arg1`|
| PD deny + ENFORCE=1           | n/a                             | `SYS_ERR_GENERIC_FAIL`               |
| PD deny/unreachable + ENFORCE=0| n/a                             | `random_fill`, counted (`+29`)       |

## Knobs

- `CONFIG_ENTROPY_SRV` (master, `#if`-only), `CONFIG_ENTROPY_SRV_ENFORCE`,
  `CONFIG_ENTROPY_SRV_RPC_TIMEOUT_TICKS`,
  `CONFIG_ENTROPY_SRV_MAX_OWNERS`, `CONFIG_ENTROPY_SRV_OWNER_BUDGET_BYTES`,
  `CONFIG_ENTROPY_SRV_FAULT_INJECT`.
- ON leg (separate builddir; never reconfigure `build/meson-<arch>`):
  `meson setup build/meson-<arch>-entropy --cross-file cross/<arch>-elf.txt -Darch=<arch> "-Dconfig_defs=-DCONFIG_ENTROPY_SRV=1"`
  (ENFORCE leg adds `-DCONFIG_ENTROPY_SRV_ENFORCE=1`).

## Fault drill

`entropyfault` shell command (double-guarded
`CONFIG_ENTROPY_SRV_FAULT_INJECT && CONFIG_ENTROPY_SRV`, verbatim
`syncfault` shape): terminates the entropy-srv PD so the supervisor path
(death-notify -> restart -> cap re-derive -> rebind) can be demonstrated.
Diagnostic only; absent from default builddirs.

## Pre-flip status

Knob 0 in both builds: the kernel GETRANDOM path is live and
byte-identical, the PD is staged but not spawned, the SDF row is present
(policy-only, empty set) and the proxy is an empty TU.

## Step b (future)

Feeding PD-generated bytes through a shared ring would need a FRAME cap on
the ENTROPY_SRV SDF row plus flow-control/backpressure invariants
("entropy starvation") that no existing invariant covers. Not built here.
