#!/bin/bash
# timer-srv shipped-ON acceptance gate (issue #194 M6).
# Requires the shipped default CONFIG_TIMER_SRV=1 (0 is retired #error;
# there is no OFF build leg any more). Runs the two timer-srv-visible
# classes on x86_64 debug and fails unless both pass (srv_timer 3/3,
# posix_time 13/13). Artifacts: build/timer-srv-parity/<UTC>/
set -u
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT" || exit 2
UTC=$(date -u +%Y%m%dT%H%M%SZ)
OUT="build/timer-srv-parity/$UTC"
mkdir -p "$OUT"
: > "$OUT/verdict.txt"
echo "timer-srv parity gate $UTC (shipped CONFIG_TIMER_SRV=1)"
if ! grep -qE '^#define CONFIG_TIMER_SRV 1$' src/kernel/nexios_config.h; then
    echo "FAIL: CONFIG_TIMER_SRV is not the shipped default 1" | tee -a "$OUT/verdict.txt"
    exit 1
fi
fail=0
for cls in srv_timer posix_time; do
    log="$OUT/$cls.log"
    python3 tools/meson/qemu_test.py --arch x86_64 --build debug --class "$cls" > "$log" 2>&1
    rc=$?
    light=$(sed 's/\x1b\[[0-9;]*m//g' "$log")
    if [ $rc -ne 0 ] || ! echo "$light" | grep -qE '^RESULT: PASS'; then
        echo "FAIL: $cls (rc=$rc)" | tee -a "$OUT/verdict.txt"
        fail=1
        continue
    fi
    if ! echo "$light" | grep -qE 'FAILED:[[:space:]]+0([^0-9]|$)'; then
        echo "FAIL: $cls FAILED != 0" | tee -a "$OUT/verdict.txt"
        fail=1
    fi
done
if [ $fail -ne 0 ]; then
    echo "VERDICT: FAIL (artifacts: $OUT)" | tee -a "$OUT/verdict.txt"
    exit 1
fi
echo "VERDICT: PASS (srv_timer 3/3 + posix_time 13/13; artifacts: $OUT)" | tee -a "$OUT/verdict.txt"
exit 0
