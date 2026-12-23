# term-srv + log-srv — Policy PD Contracts (issue #51, strangler step a)

Userspace terminal-emulation and log-sink PDs behind `CONFIG_TERM_SRV` /
`CONFIG_LOG_SRV` (default 0). Step-a delivers PD skeletons + SDF rows +
Kconfig OFF shim + loopback/parity + fault demo. No flip: emulation
policy and log sinking stay in-kernel.

## Wire

48 B `TermRpc` / `LogRpc` (mirrors `TimerRpc`; fits
`CONFIG_IPC_FAST_PAYLOAD_BYTES`). Ops: BIND (+ policy ops unimplemented
pre-flip), INJECT_POISON / INJECT_DROP (one-shot fault drills).
Control via `send_sync` (+FAST ≤48B). Bounded wait
(`send_sync_bounded`, `kRpcGuardTicks`); epoch + owner id/gen +
op-echo validated replies; tombstone drain for dead owners.

## SDF rows (empty by structural rule)

TERM_SRV and LOG_SRV rows carry zero caps (`sdf_policy_only` enforces
emptiness; `sdf_compose` rejects any non-empty policy row). Borrowed
mechanics only: serial TX/RX + framebuffer present for term-srv, Klog/
Dmesg *read* for log-srv probes. No MMIO, no IRQ, no DMA, no frames —
device ownership stays with #48 (fb) and the kernel (serial/console).
`sdf_rebind` re-derives nothing (empty row) but bumps the epoch so a
restarted PD can never consume pre-restart replies.

## Bounded ops

Scroll/clear/redraw/status-bar ops carry row budgets; UC MMIO writes
stay out of the PD (no device access at all). Drain paths are bounded
(16-entry tombstone ring, drop-oldest with counter). No spinlock across
`reschedule`; no allocation on any path; OOM-as-error everywhere.

## Pre-flip status

Emulation (Terminal/draw/scroll/prompt) and log sinking stay in-kernel.
The PDs answer BIND and typed `-ENOSYS` for everything else (verified
byte-identical OFF vs ON: the kernel never calls them). The flip
(policy migration, Klog/Dmesg consumer handoff) is a later step with
the §7 gate (audit + test-full debug AND release + delta-0).

## Gates

ON build boots both PDs (daemon PIDs live); parity
`tools/term-srv-parity.sh` OFF == ON S TM sets; fault demo
`tools/term-srv-fault-mon.sh` kill → restart → rebind → re-run with
no admission wedge (serial artifacts under the tool's outdir).

## #476 S0 retirement contract (planned; no default change)

Approved `audits/plan-476.md` (r8): S2 moves terminal/console policy to the single
`userspace/console.c` PD on `PdRole::FB`; `TERM_SRV` TaskDef/hooks
(`pd_restart_term_srv`/`pd_pid_term_srv`/`pd_set_term_srv`) retire, shell
`termprobe`/`termfault` migrate to console diagnostics, and legacy
`fb-pd.c`/`term-srv.c`/`term-srv-parity.c` plus term parity/fault scripts are
retired after gates. S0 changes no knob (`CONFIG_TERM_SRV=0` unchanged).

S2 landed: `TERM_SRV` TaskDef/hooks are removed; shell `termprobe`/
`termfault` probe/terminate the console PD (`drv-fb`); legacy term parity
and fault scripts plus `fb-pd.c`/`term-srv*.c` artifacts remain pending
S5 deletion.

## #476 S5-A retirement

`CONFIG_TERM_SRV`/`CONFIG_TERM_SRV_FAULT_INJECT`, `src/kernel/term/term_srv.*`,
`userspace/term-srv.c`, `userspace/term-srv-parity.c` and the term-srv parity/
fault-monitor tooling are removed in S5-A.  `PdRole::TERM_SRV` remains in the
enumerated row table for row-index stability (policy-only/no device); builds
requesting `CONFIG_TERM_SRV=1` fail closed in `nexios_config.h`.
