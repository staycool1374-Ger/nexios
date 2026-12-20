#!/usr/bin/env bash
set -euo pipefail

# Goal gate: fail while the NexIOS Development board still has issues in
# Waiting-DEV, succeed once the dev lane is drained.
readonly PROJECT_NUMBER=1
readonly PROJECT_OWNER=staycool1374-Ger

# --limit is load-bearing: the board has >500 items and gh defaults to
# fetching only 30, which silently hides every Waiting-DEV issue.
WAITING_COUNT=$(gh project item-list "$PROJECT_NUMBER" --owner "$PROJECT_OWNER" \
  --format json --limit 1000 \
  | jq '[.items[] | select(.status == "Waiting-DEV")] | length')

if [ "$WAITING_COUNT" -gt 0 ]; then
  echo "BLOCKED: Noch $WAITING_COUNT Issues auf Waiting-DEV."
  exit 1
fi

echo "READY: Alle Waiting-DEV Issues abgearbeitet."
exit 0
