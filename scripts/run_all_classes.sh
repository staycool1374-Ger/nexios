#!/usr/bin/env bash
# Full test-base runner (issue #173, replaces the removed `all` class).
# Runs the 22 structural/semantic aggregates plus the 4 standalone
# specials, one reboot per class, and records PASS/FAIL/abnormal
# termination per class into src/kernel/test/<prefix>-testhistory.txt
# (prefix = class name up to the first '_' or '-', e.g. scheduler_core
# -> src/kernel/test/scheduler-testhistory.txt) using the mandatory
# AGENTS.md row format:
#   <YYYY-MM-DD HH:MM:SS> <test-class> PASSED: <n> FAILED: <n> TIME: <consumed-time>
#   (abnormal termination appends STATUS: <TIMEOUT|PANIC|NO_SUMMARY>)
# Usage: bash scripts/run_all_classes.sh [arch] [build]
#        (the full-suite entry point; per-class runs go through qemu_test.py)
# Release-version gate (build type vs version): --build selects COMPILE
# SETTINGS only (debug = symbols + full registry; release = optimized +
# TF_RELEASE subset). A release-version (vX.Y.Z) ships both: gate it with
# the 2x3 matrix — debug+release x x86_64/aarch64/riscv64, 6 runs, no
# arch exempt. Per-class arch/build scoping stays table-driven
# (tools/test-policy.tsv; ahci_live/iommu_live are debug-only UEFI classes).
# Per-class run policy (timeouts, retries, scopes, markers) comes from
# tools/test-policy.tsv via tools/test-policy.awk — no literals here.
# No debugging — only observe what works and what does not.
set -u
cd "$(dirname "$0")/.."

ARCH="${1:-x86_64}"
BUILD="${2:-debug}"

# Run policy (issue #407 item 3): per-class timeouts, retries, scopes and
# verdict markers live in tools/test-policy.tsv, resolved here ONLY through
# tools/test-policy.awk. No policy literals below.
POLICY_FILE=tools/test-policy.tsv
POLICY_AWK=tools/test-policy.awk
policy() { # <class> <key> — print resolved value, fail loud on empty
    local out
    out=$(awk -f "$POLICY_AWK" -v arch="$ARCH" -v class="$1" -v key="$2" "$POLICY_FILE") || { echo "ERROR: test-policy: no $2 for class=$1 ARCH=$ARCH" >&2; exit 1; }
    if [ -z "$out" ]; then echo "ERROR: test-policy: no $2 for class=$1 ARCH=$ARCH" >&2; exit 1; fi
    printf '%s' "$out"
}

# Log-probe wrapper (issue #663): the per-class log carries the guest
# serial stream verbatim (riscv64 OpenSBI/QEMU emit non-text bytes);
# without -a grep prints `binary file matches` instead of the matched
# line, silently losing the harness summary. Exit-code-only -q probes
# are unaffected either way.
lgraep() { grep -a "$@"; }

# 22 aggregates + 4 standalone specials.  testrunner runs last: its
# expected-panic test halts the kernel, so it gets its own boot at the
# end and deterministic log ordering.
CLASSES="core_basic core_sync core_sched core_task core_memory core_syscall core_tracing ipc capability proc_elf storage servers drivers hal smp smp_multicpu deadline ui logging_debug random bench task_tcb_log task_fpu ahci_live iommu_live kernel_minimality mm_usermgr testrunner"

# Issue #357: the per-arch gate lists live in tools/meson/list_tests.py
# (measured rows only) and pass through NEXIOS_TEST_CLASSES; the script
# default below is the x86_64 control list. Arch/build scoping is
# table-driven (tools/test-policy.tsv) as defense.
if [ -n "${NEXIOS_TEST_CLASSES:-}" ]; then
    CLASSES="$NEXIOS_TEST_CLASSES"
fi

# Per-arch extras (issue #525/#518 gate work): the generic 26 do not contain
# the arch-specific classes (arch_riscv64, scheduler_zombie,
# configuration_build, memory_vmm, ...). The full per-arch universe is
# generic + extras from the measured lists in tools/meson/list_tests.py
# (single source of truth); the table-driven arch/build scopes below then
# remove what the arch cannot do (reported as UNSUPPORTED, never SKIP).
# testrunner stays last: its expected-panic halts the kernel.
if [ -z "${NEXIOS_TEST_CLASSES:-}" ] && [ "$ARCH" != "x86_64" ]; then
    EXTRA=""
    for c in $(python3 tools/meson/list_tests.py "$ARCH" "$BUILD" | cut -d'|' -f1); do
        case " $CLASSES " in *" $c "*) ;; *) EXTRA="$EXTRA $c";; esac
    done
    if [ -n "$EXTRA" ]; then CLASSES="${CLASSES% testrunner}$EXTRA testrunner"; fi
fi

RUN=""
for c in $CLASSES; do
    skip=0
    ascope=$(policy "$c" arch_scope)
    if [ "$ascope" != "any" ]; then
        hit=0
        for x in $ascope; do
            if [ "$ARCH" = "$x" ]; then hit=1; break; fi
        done
        if [ "$hit" -eq 0 ]; then
            # Cause-aware exclusion: hole (should run — work item) vs
            # unsupported (arch lacks the function — permanent). Cause
            # vocabulary lives in tools/test-policy.tsv (scope_cause key).
            cause=$(policy "$c" scope_cause)
            kind=${cause%%:*}; text=${cause#*: }
            if [ "$kind" = "hole" ]; then
                printf 'HOLE %s on ARCH=%s — %s (arch_scope=%s)\n' "$c" "$ARCH" "$text" "$ascope"
            else
                printf 'UNSUPPORTED %s on ARCH=%s — %s\n' "$c" "$ARCH" "$text"
            fi
            skip=1
        fi
    fi
    if [ "$skip" -eq 0 ]; then
        bscope=$(policy "$c" build_scope)
        if [ "$bscope" != "any" ]; then
            hit=0
            for x in $bscope; do
                if [ "$BUILD" = "$x" ]; then hit=1; break; fi
            done
            if [ "$hit" -eq 0 ]; then
                printf 'SKIP %s (build_scope=%s, BUILD=%s)\n' "$c" "$bscope" "$BUILD"
                skip=1
            fi
        fi
    fi
    if [ "$skip" -eq 0 ]; then RUN="$RUN $c"; fi
done

# Inspection mode: dump resolved policy per class, no QEMU, no history write.
if [ -n "${NEXIOS_POLICY_DUMP:-}" ]; then
    for c in $RUN; do
        printf '%s|%s|%s|%s|%s|%s|%s\n' "$c" "$(policy "$c" outer_timeout)" "$(policy "$c" max_attempts)" "$(policy "$c" arch_scope)" "$(policy "$c" build_scope)" "$(policy "$c" expected_panic)" "$(policy "$c" expected_empty)"
    done
    exit 0
fi

# Fail fast when the q35 variants cannot boot: clear message instead of a
# QEMU boot error deep in the loop.  Mirrors qemu_test.py:find_ovmf(),
# which remains the authoritative per-class check (qemu_test.py raises
# SystemExit per class when the firmware is absent).
OVMF_BASES="/opt/homebrew/Cellar/qemu /usr/share/qemu /usr/local/share/qemu"
# Distro CODE-image fallbacks: Debian/Ubuntu ovmf installs no edk2-*.fd
# names (QE station: /usr/share/OVMF/OVMF_CODE_4M.fd).  Exact paths, same
# order as qemu_test.py:find_ovmf().  No _secboot variants: an
# enforced-secure-boot image would refuse the unsigned test ISO.
OVMF_ALT="/usr/share/OVMF/OVMF_CODE.fd /usr/share/OVMF/OVMF_CODE_4M.fd"
OVMF_ALT="$OVMF_ALT /usr/share/ovmf/OVMF.fd /usr/share/qemu/OVMF.fd"
OVMF_ALT="$OVMF_ALT /usr/share/OVMF/OVMF.fd"
find_ovmf() { # print firmware path; non-zero when none found
    local base fw
    for base in $OVMF_BASES; do
        [ -d "$base" ] || continue
        fw=$(find "$base" -name 'edk2-x86_64-code.fd' 2>/dev/null | head -1)
        if [ -n "$fw" ]; then printf '%s\n' "$fw"; return 0; fi
    done
    for fw in $OVMF_ALT; do
        if [ -f "$fw" ]; then printf '%s\n' "$fw"; return 0; fi
    done
    return 1
}
for c in $RUN; do
    if [ "$c" = "ahci_live" ] || [ "$c" = "iommu_live" ]; then
        if ! find_ovmf >/dev/null; then
            echo "ERROR: $c requires OVMF firmware, none found. Searched:"
            for base in $OVMF_BASES; do
                echo "  $base/edk2-x86_64-code.fd"
            done
            for fw in $OVMF_ALT; do echo "  $fw"; done
            exit 1
        fi
        break
    fi
done

LOGDIR=/tmp/jarvis_classruns-$(basename "$PWD" | sed 's/[^A-Za-z0-9_]/_/g')
mkdir -p "$LOGDIR"

# Verdict derivation as a pure function (issue #663 step 4): byte-move of
# the count-probe → validation → status-battery → row → verdict block
# below, so the derivation is host-testable without QEMU (step 5).
# Prints "<row>|<verdict>"; rows/verdicts never contain `|`. No `exit`
# inside — the caller fails loud on empty output. The OK/FAIL tallies
# stay in the loop (a $(...) subshell cannot increment them).
derive_row() { # <class> <log> <rc> <wall_ms> — print "<row>|<verdict>"
    local c="$1" log="$2" rc="$3" wall_ms="$4"
    local npass nfail nms ts status expected_panic_pass expected_empty_pass
    local row verdict npass_n
    # Harness summary (authoritative when present). Each probe carries
    # || true: under set -euo pipefail a bare grep-no-match aborts the
    # caller (LEARNINGS); empty output is a valid "absent" signal here.
    npass=$(lgraep -E '^\s*PASSED:' "$log" | tail -1 | awk '{print $2}' | tr -d '[:space:]' || true)
    nfail=$(lgraep -E '^\s*FAILED:' "$log" | tail -1 | awk '{print $2}' | tr -d '[:space:]' || true)
    nms=$(lgraep -E '^\s*TIME_ELAPSED_MS:' "$log" | tail -1 | awk '{print $2}' | tr -d '[:space:]' || true)

    ts="$(date '+%Y-%m-%d %H:%M:%S')"
    status=""
    # Expected-panic classes (testrunner) end with "RESULT: PASS (expected
    # panic: ...)" — that is a PASS, not a PANIC.  Detect it first, gated
    # on the table marker.
    expected_panic_pass=0
    if [ "$(policy "$c" expected_panic)" = "1" ] && lgraep -qE 'RESULT: PASS \(expected panic|PRESULT: PASS \(expected panic' "$log"; then
        expected_panic_pass=1
    fi
    # Policy-gated empty class (issue #663): a clean boot that registers
    # nothing is the correct outcome, not a failure. The gate is the
    # triple conjunction of the policy marker (expected_empty=1,
    # arch-qualified rows name per-arch empty classes), the registry-empty
    # string, and the absence of any panic signature; an unmarked empty
    # registry stays fail-closed (NO_SUMMARY/TIMEOUT below).
    expected_empty_pass=0
    if [ "$(policy "$c" expected_empty)" = "1" ] && lgraep -q "No tests registered" "$log" \
        && ! lgraep -qiE 'kernel panic|page fault|triple fault|#PF|PANIC:' "$log"; then
        expected_empty_pass=1
    fi
    # Field validation + harness-verdict fallback (#573 F21 close-out).
    # Runs AFTER the status probes above so the expected_panic →
    # expected_empty → STALL-UNRECOVERED → panic → stall precedence below
    # is literally unchanged. A polluted field can never write a bogus
    # history row or a false PASS: non-numeric fields clear to empty, and
    # the fallback only re-reads a RESULT: line the harness already
    # printed in the same log — and only when the log carries none of the
    # panic/stall/expected-panic/empty signatures. Precedence guard
    # (explicit): with any such signature present the fallback is
    # unreachable, so a panic+RESULT log can never take the OK arm.
    case "${npass:-}" in ''|*[!0-9]*) npass="" ;; esac
    case "${nfail:-}" in ''|*[!0-9]*) nfail="" ;; esac
    case "${nms:-}" in ''|*[!0-9]*) nms="" ;; esac
    if { [ -z "${npass:-}" ] || [ -z "${nfail:-}" ]; } \
        && [ "$expected_panic_pass" -eq 0 ] && [ "$expected_empty_pass" -eq 0 ] \
        && ! lgraep -q 'STALL-UNRECOVERED' "$log" \
        && ! lgraep -qiE 'kernel panic|page fault|triple fault|#PF|PANIC:' "$log" \
        && ! lgraep -qiE 'RESULT: TIMEOUT|Terminated: 15|\[STALL\]|watchdog' "$log"; then
        if lgraep -qE 'RESULT: PASS \(([0-9]+) tests' "$log"; then
            npass=$(lgraep -E 'RESULT: PASS \([0-9]+ tests' "$log" | tail -1 | sed -E 's/.*RESULT: PASS \(([0-9]+) tests.*/\1/' || true)
            nfail=0
            case "${npass:-}" in ''|*[!0-9]*) npass=""; nfail="" ;; esac
        elif lgraep -qE 'RESULT: FAIL \(planned=[0-9]+ executed=[0-9]+ failed=[0-9]+\)' "$log"; then
            nfail=$(lgraep -E 'RESULT: FAIL \(planned=[0-9]+ executed=[0-9]+ failed=[0-9]+\)' "$log" | tail -1 | sed -E 's/.*failed=([0-9]+)\).*/\1/' || true)
            npass_n=$(lgraep -E 'RESULT: FAIL \(planned=[0-9]+ executed=[0-9]+ failed=[0-9]+\)' "$log" | tail -1 | sed -E 's/.*executed=([0-9]+) failed=.*/\1/' || true)
            case "${nfail:-}" in ''|*[!0-9]*) nfail=""; npass="" ;;
            *) case "${npass_n:-}" in ''|*[!0-9]*) nfail=""; npass="" ;;
               *) npass=$((npass_n - nfail)) ;; esac ;;
            esac
        fi
    fi
    if [ -z "${npass:-}" ] || [ -z "${nfail:-}" ]; then
        # No PASS/FAIL summary → abnormal termination
        npass=0; nfail=0; nms="${wall_ms}ms"
        if [ "$expected_panic_pass" -eq 1 ]; then
            status="STATUS: EXPECTED_PANIC_PASS"
        elif [ "$expected_empty_pass" -eq 1 ]; then
            status="STATUS: NO_TESTS_REGISTERED"
        elif lgraep -q 'STALL-UNRECOVERED' "$log"; then
            # Issue #322: the harness retried the identical binary once and it
            # still produced no summary (zero-S-line TIMEOUT / QEMU_EXIT) — a
            # host/TCG stall, not a code verdict.
            status="STATUS: STALL"
        elif lgraep -qiE 'kernel panic|page fault|triple fault|#PF|PANIC:' "$log"; then
            status="STATUS: PANIC"
        elif lgraep -qiE 'RESULT: TIMEOUT|Terminated: 15|\[STALL\]|watchdog' "$log"; then
            status="STATUS: TIMEOUT"
        else
            status="STATUS: NO_SUMMARY"
        fi
    elif [ -n "${nms:-}" ]; then
        nms="${nms}ms"
    else
        nms="${wall_ms}ms"
    fi

    row="$ts $c PASSED: $npass FAILED: $nfail TIME: $nms"
    if [ -n "$status" ]; then row="$row $status"; fi
    # Issue #322: a run that stalled once and went green on the identical-binary
    # retry is a PASS, but the stall is recorded so the flake rate is visible.
    if [ -z "$status" ] && [ "${nfail:-0}" -eq 0 ] && lgraep -q 'STALL-RECOVERED' "$log"; then
        row="$row STATUS: STALL-RECOVERED"
    fi

    # Verdict: OK iff summary present or expected-panic/empty PASS, 0 fails, rc==0
    if [ -n "$status" ] && [ "$expected_panic_pass" -eq 0 ] && [ "$expected_empty_pass" -eq 0 ]; then
        verdict="FAIL"
    elif [ "$nfail" -eq 0 ] && [ "$rc" -eq 0 ]; then
        verdict="OK"
    elif [ "$expected_empty_pass" -eq 1 ]; then
        # Empty-class boot exits nonzero (no summary to report); the
        # STATUS above already records the benign outcome.
        verdict="OK"
    else
        verdict="FAIL"
    fi
    printf '%s|%s' "$row" "$verdict"
}

# Inspection mode: derive the row+verdict for a fixture log, no QEMU, no
# history write — exists so the verdict derivation is host-testable
# (issue #663). Class from NEXIOS_TEST_CLASSES (first word). Placed after
# derive_row is defined (bash defines functions at parse time in order).
if [ -n "${NEXIOS_VERDICT_PARSE:-}" ]; then
    cls=${NEXIOS_TEST_CLASSES%% *}
    derive_row "$cls" "$NEXIOS_VERDICT_PARSE" "${NEXIOS_VERDICT_RC:-0}" "${NEXIOS_VERDICT_WALL_MS:-0}"
    exit 0
fi

total=0; passed_classes=0; failed_classes=0
for c in $RUN; do
    total=$((total+1))
    # Scope cleanup to this checkout's QEMU (issue #372): the -name tag is
    # added by qemu_test.py, with a trailing-delimiter guard so tag `jarvis`
    # never matches `jarvis_test` artifacts. Never blanket-kill qemu-system:
    # a sibling checkout may be testing concurrently.
    pkill -9 -f "qemu-system.*-name jarvis-$(basename "$PWD" | sed 's/[^A-Za-z0-9_]/_/g')([^A-Za-z0-9_]|$)" 2>/dev/null || true
    log="$LOGDIR/$c.log"
    start=$(date +%s%N)
    outer=$(policy "$c" outer_timeout)
    # Meson runner (issue #170): qemu_test.py contract
    # (same verdict tokens, same history format);
    # --no-history because THIS script owns the history append below.
    timeout "$outer" python3 tools/meson/qemu_test.py --arch "$ARCH" --build "$BUILD" --class "$c" --no-history > "$log" 2>&1
    rc=$?
    end=$(date +%s%N)
    wall_ms=$(( (end - start) / 1000000 ))

    parsed=$(derive_row "$c" "$log" "$rc" "$wall_ms")
    if [ -z "$parsed" ]; then echo "ERROR: derive_row produced no output for $c" >&2; exit 1; fi
    row=${parsed%|*}
    verdict=${parsed##*|}
    if [ "$verdict" = "OK" ]; then passed_classes=$((passed_classes+1)); else failed_classes=$((failed_classes+1)); fi

    # Per-prefix history (2026-11-29): test_history.py resolves
    # auto:<class> to src/kernel/test/<prefix>-testhistory.txt and trims
    # that exact class to its last 5 rows. SUMMARY goes to stdout only.
    python3 tools/meson/test_history.py "auto:$c" "$row"
    printf '[%s] %s\n' "$verdict" "$row"
done

printf '\n=== SUMMARY total=%d ok=%d fail=%d ARCH=%s ===\n' "$total" "$passed_classes" "$failed_classes" "$ARCH"
