#!/usr/bin/env bash
set -euo pipefail

if [ $# -lt 1 ]; then
  echo "Usage: $0 <issue-number> [container-name]" >&2
  exit 2
fi

ISSUE="$1"
CONTAINER="${2:-dev${ISSUE}}"
LOG_FILE="${LOG_FILE:-/tmp/jarvis-meson-nexios/serial.log}"
POLL_INTERVAL="${POLL_INTERVAL:-15}"
# Bounded wait so a missing marker cannot hang the caller forever;
# MAX_WAIT=0 waits without a deadline.
MAX_WAIT="${MAX_WAIT:-1800}"
DEADLINE=$(( $(date +%s) + MAX_WAIT ))

echo "Waiting for run on nexios-qe (container: ${CONTAINER}, issue: #${ISSUE})..."

ssh -o BatchMode=yes nexios-qe "docker exec ${CONTAINER} bash -lc '
  deadline=${DEADLINE}
  while true; do
    # 1. Abschluss-Marker fuer dieses Issue im Log?
    if grep -a -qE \"\[P${ISSUE}\](DONE|FAIL|END|COMPLETE)\" \"${LOG_FILE}\" 2>/dev/null; then
      break
    fi

    # 2. Optional: laeuft der Test-/Probe-Prozess im Container noch?
    # Einkommentieren und Prozessnamen anpassen, falls kein DONE/FAIL-Marker
    # geloggt wird:
    # if ! pgrep -f \"jarvis|probe\" >/dev/null; then
    #   break
    # fi

    if [ \"${MAX_WAIT}\" -gt 0 ] && [ \"\$(date +%s)\" -ge \"\${deadline}\" ]; then
      echo \"TIMEOUT: no [P${ISSUE}] completion marker after ${MAX_WAIT}s\" >&2
      exit 3
    fi

    sleep ${POLL_INTERVAL}
  done

  grep -a -n -o \"\[P${ISSUE}\][A-Z]\+ a=[0-9]* b=[0-9]* c=[0-9]* d=[0-9]* t=[0-9]*\" \"${LOG_FILE}\" | tail -50 || true
'" 2>&1 | tail -50
