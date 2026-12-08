# log-srv — Log Sink & Mirror PD (issue #569, F16)

Kernel proxy: `src/kernel/log/log_srv.{hpp,cpp}` (whole TU
`#if CONFIG_LOG_SRV`). PD: `userspace/log-srv.c`. Knob `CONFIG_LOG_SRV`
(default 0; OFF leg is the current in-kernel ring read path verbatim).
Flip (commit 5 of the F16 lane) is gated on `log_srv`/`log_srv_live` green
plus the Q5/Q6 decisions.

## Scope and non-goals

- In scope: the *sink* (a bounded, never-blocking record forward from the
  kernel drain task into the PD mirror), the *read verdict* on syscall 48
  (a policy prefix; the kernel still performs the ring walk and the user
  copy), and the retirement of syscall numbers 4 and 48 into the
  fail-closed `sys_unimplemented` slot (T-1 rows 4/48, §8.6).
- Non-goals (explicitly not externalized): the `DmesgService` /
  `KlogService` rings (authoritative), the renderer
  (`format_dmesg_entry`), the SMAP-guarded user copy, the `flags == 1`
  clear arm, and the panic raw path (`panic()` -> `Serial::raw_write`).
  The `KlogService` text stream is **not** mirrored into the PD: it is the
  `Logger` fast path, and mirroring it would put an IPC send behind every
  `Logger::info`/`putchar`, including early-boot and debug paths. "Logging
  is externalized" is therefore **not** the claim.

## The split

The PD owns the record **mirror**, the read **verdict** and the
meter/drop policy. The kernel owns the rings, the renderer, the user copy,
the clear arm and the panic path. Why: a policy-only PD has the empty SDF
cap set (no foreign-vspace map), so it cannot write a caller buffer at
all; moving 96 B records through a 64 B payload per byte range is strictly
worse than the kernel walk. And putting the PD on the panic path would
make a crash unobservable.

## Wire v2

`struct LogRpc`, 64 B exactly (`CONFIG_IPC_MAX_MSG_SIZE` = 64; queue path
only, no SEND_FAST/RECV_FAST). Both sides declare the same field order
(`src/kernel/log/log_srv.hpp`, `userspace/log-srv.c`); the kernel
`static_assert`s the size and offsets, the PD asserts them at startup
(`log_assert_shape`), and the host parity test compares the two texts.

| Offset | Field         | Width | Meaning                                       |
|--------|---------------|-------|-----------------------------------------------|
| 0      | `epoch`       | u32   | proxy epoch (server purges on increase)        |
| 4      | `owner_id`    | u32   | calling task id (kernel-stamped; reply target) |
| 8      | `owner_gen`   | u32   | calling task generation (kernel-stamped)       |
| 12     | `seq`         | u32   | record seq (push) / drain cursor (drain)        |
| 16     | `tick`        | u32   | record tick (saturating u32)                    |
| 20     | `arg0`        | u32   | per-op value (contract below)                  |
| 24     | `err_code`    | u32   | catalog code (`kDmesgBase_* + n`, u32-safe)    |
| 28     | `status`      | i16   | reply: negated errno (0 = ok)                   |
| 30     | `op`          | u8    | `LogSrvOp` (also the IPC message type)          |
| 31     | `flags`       | u8    | bit0 LAST_CHUNK, bit1 TRUNCATED, bit2 DEGRADED  |
| 32     | `subsys`      | u8    | `ErrorSubsystem` id                            |
| 33     | `severity`    | u8    | `LogSeverity`                                  |
| 34     | `chunk_index` | u8    | 0..3 within one record                         |
| 35     | `text_len`    | u8    | bytes valid in `text[]` (<= 28)                 |
| 36     | `text`        | u8[28]| message chunk                                  |

Pinned: `sizeof == 64`, `offsetof(arg0) == 20`, `offsetof(err_code) == 24`,
`offsetof(op) == 30`, `offsetof(text) == 36`, `sizeof <=
CONFIG_IPC_MAX_MSG_SIZE`, `kLogSrvWireVersion == 2`.

## Ops

| Op | Value | `arg0` request / reply contract |
|----|-------|---------------------------------|
| `BIND` | 0 | request = wire version; reply echoes it (`-EPROTO` on mismatch) |
| `SINK_PUSH` | 1 | one record chunk (one-way, no reply) |
| `SINK_DRAIN` | 2 | request `seq` = cursor; reply one chunk, `arg0` = next cursor |
| `METER` | 3 | reply `arg0` = records, `seq` = dropped, `tick` = partials, `err_code` = next cursor |
| `INJECT_DROP` | 4 | counted diagnostic drop |
| `KLOG_VERDICT` | 5 | request `arg0` = requested bytes; reply `arg0` = admitted (0 = deny) |
| `LOOPBACK` | 6 | `arg0` echoed |
| `OWNER_DEAD` | 7 | `owner_id`/`owner_gen` only (one-way, no reply) |

PD-side verdict policy (`userspace/log-srv.c`): `arg0 == 0` -> `-EINVAL`;
owner table full -> `-EAGAIN`; per-epoch read budget exhausted ->
`-EDQUOT` with `arg0 = 0`; otherwise `arg0 = min(arg0,
LOG_READ_WINDOW_BYTES)` and `status = 0`.

## Bounds

- One `IPC::send_sync_bounded_err` per routed KLOG read,
  `CONFIG_LOG_SRV_RPC_TIMEOUT_TICKS` (5000, the Q5 interim ceiling),
  single attempt, typed fail-closed past it (`DAEMON+37`).
- Push: at most 4 one-way `IPC::send(NONBLOCK)` per record (28 B text per
  chunk), no wait, no timeout, no reply, no retry.
- Mirror 8192 B (`CONFIG_LOG_SRV_MIRROR_BYTES`, 128 x 64 B slots), owner
  table 64 (`CONFIG_LOG_SRV_MAX_OWNERS`), read window 65536 B
  (`CONFIG_LOG_SRV_READ_WINDOW_BYTES`), 64 reads per owner per epoch.
- Reply identity is fully validated: `sender_id == pid`, `data_size ==
  sizeof(LogRpc)`, `op` echo, `epoch`, `owner_id`, `owner_gen`.

## Failure and the tri-state contract (FALLBACK)

1. `ENFORCE=0` (shipped default): a deny, a zero admitted window, a bound
   expiry, an unreachable PD **or a reply failing identity validation**
   all fall back to the **kernel leg verbatim** (walk + copy of the full
   requested size), counted + `DAEMON+35`.
2. `ENFORCE=1` with the PD live: a deny (or an admitted window of 0) fails
   the call with the frozen `SYS_ERR_GENERIC_FAIL` - never a silent 0-byte
   success, because a caller must be able to distinguish "denied" from
   "ring empty" - counted + `DAEMON+38`.
3. `ENFORCE=1` with the PD **unreachable** still falls back to the kernel
   leg: a read may never brick on a Restartable PD's death, counted +
   `DAEMON+35`.
4. The reply-identity-mismatch leg is fail-open **at `ENFORCE=1` too**: a
   forged, torn or newer-epoch reply is never a verdict.

## Owner death / restart / epoch

`log_srv_note_dead_owner()` runs inside `TaskControlBlock::cleanup()`: an
atomic tombstone-ring append + counter, no lock, no IPC, no dmesg. The
drain is piggybacked on the next push/read (task context) and advances over
the **accepted prefix** only; a refused remainder stays latched and is
retried (`DAEMON+36`). On restart `log_srv_on_restart()` re-captures the
pid **and its TCB generation** and bumps the epoch; the PD adopts a newer
epoch by wiping its tables and mirror (never rewinding). `log_srv_alive()`
requires a present task, not TERMINATED/REAPED, and a generation match, so
a recycled id can never receive kernel log text.

**No replay of the pre-restart mirror**: the mirrored records are lost
with the PD. That is the documented, counted `mirror_gap`, not a ring loss
- the kernel ring is untouched. Replay would need a second retained kernel
ring and is a future step-b decision.

## Truncation bound

A 96 B `LogEntry::message` is split into 4 x 28 B chunks. A longer message
(impossible from the 96 B field, but not assumed) is flagged `TRUNCATED`.
The kernel ring keeps the full record; only the mirror copy is bounded.
The structured header fields (`subsys`, `severity`, `err_code`, `tick`)
are never truncated.

## Retirement ABI note

After the F16 retirement (commit 4 of the lane, landed with the QE test
migration), a caller of syscall 4 (`PRINT`) or 48 (`KLOG`) gets
`sys_unimplemented` -> `-ENOSYS` (`-38`). The numbers are **never
reused**. Slot 4 was already a no-op with zero in-tree callers; slot 48 was
a kernel ring read with zero in-tree userspace callers. The capability is
relocated to log-srv: kernel records enter through the drain-task forward,
and a future producer with a channel uses `SINK_PUSH`. Kernel diagnostics
remain available through the shell `dmesg` command and the `dmesg_task`
serial output. `KLOG == 48` and `PRINT == 4` keep their numeric values in
the enum (doc-commented RETIRED).

## Parity table

| Surface | OFF leg | ON leg (`ENFORCE=0`) |
|---|---|---|
| Syscall 48 return | kernel walk count | identical (full-window PD admits, fallback otherwise) |
| Syscall 48 bytes | ring render | identical |
| Clear arm (`flags == 1`) | kernel | kernel (never routed) |
| Kernel-context read / PD self read | kernel | kernel (`S4`) |
| Panic output | serial raw | serial raw (never routed) |
| Observable delta | none | `log_srv::stats()` counters + rate-limited `DAEMON+35/37/38` |

## Knobs

All default 0 / kernel defaults; `#if`-only, no runtime branch on any
knob:

- `CONFIG_LOG_SRV` (0) - master switch.
- `CONFIG_LOG_SRV_ENFORCE` (0) - advisory vs deny-closed verdict.
- `CONFIG_LOG_SRV_RPC_TIMEOUT_TICKS` (5000).
- `CONFIG_LOG_SRV_MAX_OWNERS` (`CONFIG_MAX_TASKS`).
- `CONFIG_LOG_SRV_MIRROR_BYTES` (8192).
- `CONFIG_LOG_SRV_READ_WINDOW_BYTES` (65536).
- `CONFIG_LOG_SRV_FAULT_INJECT` (0) - the `logfault` drill.

ON leg (separate builddir; never reconfigure the default one):

```
meson setup build/meson-x86_64-log --cross-file cross/x86_64-elf.txt \
  -Darch=x86_64 "-Dconfig_defs=-DCONFIG_LOG_SRV=1"
```

The ENFORCE leg adds `-DCONFIG_LOG_SRV_ENFORCE=1`; the fault-drill leg adds
`-DCONFIG_LOG_SRV_FAULT_INJECT=1`.

## Fault drill

- `logprobe` - BIND, then LOOPBACK, then METER; prints
  `S LOG op=bind rc=<n>`, `S LOG op=loopback rc=<n>`,
  `S LOG op=meter rec=<n> drop=<n> rc=<n>` for `tools/srv-pd-parity.py`.
- `logfault` - terminates the PD (supervisor restarts it, the epoch bumps).
  Compiled only with `CONFIG_LOG_SRV_FAULT_INJECT`.

## Pre-flip status

Knob 0 by default: the OFF leg is byte-identical to the pre-F16 tree (no
`kernel::log_srv::*` symbol in the OFF release ELF, no `pd_restart_log_srv`).
The ON leg runs the proxy and the PD with the kernel rings authoritative.
Commits 1-3 of the lane are the structure, proxy/routing/wire-v2 and the PD
policy/mirror; commit 4 is the PRINT/KLOG retirement (joint landing with
the QE test migration); commit 5 is the flip.

## Step b (future)

Mirror replay across a PD restart (retained ring + RESYNC op), mirroring
the `KlogService` text stream, and a user-facing drain client (pid
discovery + `SINK_DRAIN` loop in libc/userspace) - the last one must land
before the retirement is part of a release tag if a shipped reader is
wanted.
