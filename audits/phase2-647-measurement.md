# #647 Phase-2 measurement record - root cause: linear park attempts, punctual wake

Date: 2026-12-18.  Lane: dev (`main`).  Station: `nexios-dev647p2` (private
checkout `/home/arnold/dev647-p2`, 6 CPUs / 18 GB, `/dev/kvm` attested on
every run; the QE checkout was never touched).

Instrument: the landed PARK-DIAG/PARK-TRACE ring (`259eef3f9`, SIL 3 code
audit APPROVED `audits/report-20261205-113147-647-p2-code.md`).  Additional
extensions (ns-domain phases, complete 256-entry ring dump, per-attempt chain
pairing) were applied ONLY to the private station checkout as a scratch
experiment and are never part of this repository.

## Arms

| arm | build | runs | outcome |
|---|---|---|---|
| P2 control | `PARK_DIAG=0` | 3 | PASS 109/109, no exhaustion line |
| P1 organic | `PARK_DIAG=1` | 3 | PASS 109/109, no exhaustion line |
| B1 local TCG | `PARK_DIAG=1` | 3 | PASS 109/109, no exhaustion line |
| P3 k=1 | `+MAX_ATTEMPTS=1` | 3 | FAIL 2 (expected: `test_park_lock.cpp:183`, `:715`), ring truncated (no `SleepFire` before exhaustion) |
| P4 k=4 | `+MAX_ATTEMPTS=4` | 3 | FAIL 2 (same), old phase line truncated |
| P5 k=8 (exact #637 CTL replay) | `+MAX_ATTEMPTS=8` | 3 + 3 + 10 | FAIL 2 (same) in every run; ring replay below |

All runs: KVM active, host load 1.6-6.3 (never the Q6 quiet-host window).

## Ring replay (P5, 13 runs, ~40 windows including full 256-entry rings)

- Every `SleepFire` is followed by its `WakeScanHit` in the SAME tick:
  max fire->wake gap = **0** in every window, **zero unmatched fires**.
- Per-attempt chain (corrected pairing: last `SleepArm`, then the first
  subsequent endpoint of each kind):
  `SleepArm(2) -> fire 2-3 ticks -> wake same tick (B=0, 7-14 us) ->
   Dispatch C=1-2 ticks -> WinResume D=0 (120-180 us)`.
- The holder's 10-tick sleep fires at **9 ticks** and is woken in the same
  tick.
- Flags over the 36 original trace lines:
  `absorbed=0 gen_mismatch=0 resume_no_dispatch=0` - no C1/C2/C3 witness.
- `hlt max=2` while ticks advance - no C5 wedge.  A ~ sleep budget -
  no C4 clock-dilation witness (and a clock verdict would be inadmissible at
  load > 1.0).

## Why the old trace line read B = 10-11

`park_trace_snapshot()` took the latest event of each kind independently, so
it could subtract a `WakeScanHit` from a different attempt than the
`SleepFire`.  With per-attempt pairing the lines resolve
(`truncated=0`) and read `A=9 B=0 C=1-2 D=0`; the residual
`sum ~10` vs `elapsed ~20` is one attempt's chain against the whole
8-attempt window, not a lost endpoint.

## Root cause

The reported "10-tick sleep unreleased at 33+ ticks" is the **linear
accumulation of bounded park attempts**: each attempt costs the 2-tick park
sleep plus arm/block/wake/dispatch overhead (2-4 ticks), and up to 8
attempts produce the 33+ aggregate.  No stranded wake, no liveness defect in
the park/wake/dispatch path was observed in any captured window.

## Remaining work (QE-owned falsifiers, knob-free, default debug build)

`park_holder_wake_bounded`, `park_window_resume_requires_dispatch`
(C1 structural), `sleep_gen_gate_level_triggered` (C3 structural).  Q9
(close as measured vs keep open as background condition) is an owner
decision; the issue was not closed as measured because the original organic
strand was never reproduced.

## Evidence

`/home/arnold/647p2-evidence/` on `nexios-qe`: 25 tally rows plus per-run
logs with sha256 (including the full-ring dumps).
