#!/bin/bash
# Host fixture oracle for derive_row() (issue #663): feeds fixture logs
# through the NEXIOS_VERDICT_PARSE mode of scripts/run_all_classes.sh and
# compares the full "<row>|<verdict>" string. No QEMU, no history write,
# tempdir fixtures only (no repo files). Cases:
#   (a) text log, clean TEST SUMMARY -> real counts + OK
#   (b) same log with binary bytes prepended + interleaved -> IDENTICAL
#       output (the #663 regression proof: text-mode grep would print
#       "binary file matches" and lose the summary)
#   (c) "No tests registered" for a marked class (task_fpu,
#       expected_empty=1) -> NO_TESTS_REGISTERED + OK
#   (d) same log for an unmarked class (ui) -> NO_SUMMARY + FAIL
#   (e) panic log, no summary -> PANIC + FAIL (precedence intact)
#   (f) STALL-UNRECOVERED, summary-free -> STALL + FAIL
set -u
cd "$(dirname "$0")/.." || exit 1

failures=0
tmpdir=$(mktemp -d "${TMPDIR:-/tmp}/jarvis-log-verdict-XXXXXX")
trap 'rm -rf "$tmpdir"' EXIT

# check <name> <class> <rc> <fixture> <want-row-suffix> <want-verdict>
check() {
    local name="$1" cls="$2" rc="$3" fixture="$4" want_row="$5" want_verdict="$6"
    local parsed row verdict
    parsed=$(NEXIOS_TEST_CLASSES="$cls" \
        NEXIOS_VERDICT_PARSE="$fixture" NEXIOS_VERDICT_RC="$rc" \
        NEXIOS_VERDICT_WALL_MS=0 \
        bash scripts/run_all_classes.sh x86_64 debug) || {
        echo "FAIL $name: fixture mode exited nonzero"
        failures=$((failures + 1))
        return
    }
    row=${parsed%|*}
    verdict=${parsed##*|}
    case "$row" in
        *"$want_row") ;;
        *) echo "FAIL $name: row <$row> lacks suffix <$want_row>"
           failures=$((failures + 1)); return ;;
    esac
    if [ "$verdict" != "$want_verdict" ]; then
        echo "FAIL $name: verdict <$verdict> want <$want_verdict>"
        failures=$((failures + 1))
        return
    fi
    echo "ok $name"
}

summary_log="$tmpdir/summary.log"
cat > "$summary_log" <<'EOF'
  ==============================
   TEST SUMMARY
    PLANNED:         71
    EXECUTED:        71
    TIME_ELAPSED_MS: 3665
    PASSED:          71
    FAILED:          0
==============================
EOF

binary_log="$tmpdir/binary.log"
printf '\x00\x89\xff\x80\x1b[0m\n' > "$binary_log"
cat "$summary_log" >> "$binary_log"
printf '\x00BINARY\xff interleaved line\n' >> "$binary_log"
printf '  PASSED:          71\n' >> "$binary_log"

empty_log="$tmpdir/empty.log"
printf 'No tests registered\n' > "$empty_log"

panic_log="$tmpdir/panic.log"
printf 'KERNEL PANIC: test\n' > "$panic_log"

stall_log="$tmpdir/stall.log"
printf 'RESULT: TIMEOUT (stall unrecovered after 2 attempts: 120s, zero-S-line TIMEOUT/QEMU_EXIT)\nSTALL-UNRECOVERED\n' > "$stall_log"

check "a-text-summary" "core_basic" 0 "$summary_log" \
    "core_basic PASSED: 71 FAILED: 0 TIME: 3665ms" "OK"
check "b-binary-identical" "core_basic" 0 "$binary_log" \
    "core_basic PASSED: 71 FAILED: 0 TIME: 3665ms" "OK"
check "c-marked-empty" "task_fpu" 1 "$empty_log" \
    "task_fpu PASSED: 0 FAILED: 0 TIME: 0ms STATUS: NO_TESTS_REGISTERED" "OK"
check "d-unmarked-empty" "ui" 1 "$empty_log" \
    "ui PASSED: 0 FAILED: 0 TIME: 0ms STATUS: NO_SUMMARY" "FAIL"
check "e-panic-precedence" "ui" 1 "$panic_log" \
    "ui PASSED: 0 FAILED: 0 TIME: 0ms STATUS: PANIC" "FAIL"
check "f-stall-precedence" "ui" 1 "$stall_log" \
    "ui PASSED: 0 FAILED: 0 TIME: 0ms STATUS: STALL" "FAIL"

if [ "$failures" -ne 0 ]; then
    echo "log-verdict FAILED: $failures"
    exit 1
fi
echo "log-verdict PASSED: 6/6"
