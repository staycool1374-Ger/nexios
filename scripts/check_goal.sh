#!/usr/bin/env bash
set -euo pipefail

# Goal gate: per-role open-work evaluation on the NexIOS Development board.
#   Waiting-DEV = issues the dev role must work (triage/fix/answer/merge)
#   Waiting-QE  = issues the qe role must work (verify/write tests/adapt)
# Usage: check_goal.sh [dev|qe|all]
#   dev  (default) — READY iff no Waiting-DEV issues (dev lane drained)
#   qe             — READY iff no Waiting-QE issues (qe lane drained)
#   all            — READY iff both lanes are drained
# Both lanes' counts and open items are always printed so each role can
# evaluate the other lane's pending work.
readonly PROJECT_NUMBER=1
readonly PROJECT_OWNER=staycool1374-Ger

ROLE="${1:-dev}"
case "$ROLE" in
  dev|qe|all) ;;
  *) echo "usage: $0 [dev|qe|all]" >&2; exit 2 ;;
esac

# --limit is load-bearing: the board has >500 items and gh defaults to
# fetching only 30, which silently hides every Waiting-* issue.
BOARD_JSON=$(gh project item-list "$PROJECT_NUMBER" --owner "$PROJECT_OWNER" \
  --format json --limit 1000)

DEV_COUNT=$(echo "$BOARD_JSON" \
  | jq '[.items[] | select(.status == "Waiting-DEV")] | length')
QE_COUNT=$(echo "$BOARD_JSON" \
  | jq '[.items[] | select(.status == "Waiting-QE")] | length')

echo "Open work — role dev (Waiting-DEV): $DEV_COUNT"
if [ "$DEV_COUNT" -gt 0 ]; then
  echo "$BOARD_JSON" | jq -r '.items[]
    | select(.status == "Waiting-DEV")
    | "  #" + ((.content.number // 0) | tostring) + " " + (.content.title // .title // "")'
fi
echo "Open work — role qe (Waiting-QE): $QE_COUNT"
if [ "$QE_COUNT" -gt 0 ]; then
  echo "$BOARD_JSON" | jq -r '.items[]
    | select(.status == "Waiting-QE")
    | "  #" + ((.content.number // 0) | tostring) + " " + (.content.title // .title // "")'
fi

blocked() {
  echo "BLOCKED: $1"
  exit 1
}

case "$ROLE" in
  dev)
    [ "$DEV_COUNT" -eq 0 ] || blocked "Noch $DEV_COUNT Issues auf Waiting-DEV."
    echo "READY: Alle Waiting-DEV Issues abgearbeitet."
    ;;
  qe)
    [ "$QE_COUNT" -eq 0 ] || blocked "Noch $QE_COUNT Issues auf Waiting-QE."
    echo "READY: Alle Waiting-QE Issues abgearbeitet."
    ;;
  all)
    if [ "$DEV_COUNT" -gt 0 ] || [ "$QE_COUNT" -gt 0 ]; then
      blocked "Noch $DEV_COUNT Waiting-DEV und $QE_COUNT Waiting-QE Issues offen."
    fi
    echo "READY: Beide Lanes abgearbeitet (Waiting-DEV und Waiting-QE leer)."
    ;;
esac

exit 0
