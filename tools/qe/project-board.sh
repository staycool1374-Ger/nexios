#!/bin/bash
# NexIOS project-board helper for the QE (and dev) lane.
#
# Why this exists instead of `gh project ...`: the `gh project`
# subcommands demand read:org + read:discussion scopes the automation
# token does not (and should not) have. All operations below use direct
# GraphQL with the same classic PAT the lane already uses for issues
# (`repo` + `project` scopes only). Verified against live board traffic;
# see PROMPT-testdev.md "Project Board" for the status contract.
#
# DESTRUCTIVE-OP RULE (2026-12-05 incident: adding the On Hold option via
# updateProjectV2Field re-minted EVERY option ID and orphaned all ~465
# stored statuses, which had to be reconstructed from comments + state).
#  1. Before ANY field-structure change (options, renames, deletes):
#     take a snapshot first (`snapshot` below) and keep the file.
#  2. `updateProjectV2Field(singleSelectOptions:)` REPLACES the whole
#     list — there is no append. Re-sending the same names still mints
#     new IDs and detaches every item value. Prefer additive paths;
#     if replace is unavoidable, re-apply all item values after.
#  3. Option surgery is deliberately NOT a helper command. It stays a
#     manual, snapshot-first, operator-confirmed GraphQL operation.
#
# Usage:
#   tools/qe/project-board.sh list [STATUS]      # issues on the board (+status filter)
#   tools/qe/project-board.sh get <num>           # single issue's board status
#   tools/qe/project-board.sh add <num> [STATUS]  # add issue to board (default: Todo)
#   tools/qe/project-board.sh set <num> STATUS    # move an issue (must already be on the board)
#   tools/qe/project-board.sh resolve             # re-discover project/field/option IDs by name
#   tools/qe/project-board.sh snapshot [FILE]     # dump number<TAB>status<TAB>item-id (backup before surgery)
#
# Status names: Todo | In Progress | Done | Waiting-QE | Waiting-DEV | On Hold
# (shorthands accepted: todo, in-progress, done, waiting-qe, waiting-dev,
#  on-hold)
#
# Auth: GH_TOKEN or GITHUB_PERSONAL_ACCESS_TOKEN in the environment.
# macOS bash 3.2 compatible (no associative arrays, no mapfile).
set -u

BOARD_OWNER="staycool1374-Ger"
BOARD_NUMBER="1"
PROJECT_ID="${NEXIOS_BOARD_PROJECT_ID:-PVT_kwHOEGl8Gc4BhMPV}"
STATUS_FIELD_ID="${NEXIOS_BOARD_STATUS_FIELD_ID:-PVTSSF_lAHOEGl8Gc4BhMPVzhgI6lo}"

API="https://api.github.com/graphql"

die() { echo "project-board: ERROR: $*" >&2; exit 1; }

token() {
    if [ -n "${GH_TOKEN:-}" ]; then printf '%s' "$GH_TOKEN";
    elif [ -n "${GITHUB_PERSONAL_ACCESS_TOKEN:-}" ]; then printf '%s' "$GITHUB_PERSONAL_ACCESS_TOKEN";
    else die "set GH_TOKEN (classic PAT, repo+project scopes)"; fi
}

# gql <query-json-file> — POST it, print raw JSON.
gql() {
    curl -s -X POST -H "Authorization: Bearer $(token)" \
        -H "Content-Type: application/json" --data @"$1" "$API" || \
        die "GraphQL request failed"
}

# canonical_status <name> — print the exact option name; empty + return 1 if unknown.
canonical_status() {
    local lc
    lc="$(printf '%s' "$1" | tr 'A-Z' 'a-z')"
    case "$lc" in
        todo) echo "Todo" ;;
        in\ progress|in-progress|in_progress) echo "In Progress" ;;
        done) echo "Done" ;;
        waiting-qe|waiting_qe) echo "Waiting-QE" ;;
        waiting-dev|waiting_dev) echo "Waiting-DEV" ;;
        on\ hold|on-hold|on_hold) echo "On Hold" ;;
        *) return 1 ;;
    esac
}

need_status() {
    local out
    out="$(canonical_status "$1")" || die "unknown status '$1' (want: Todo | In Progress | Done | Waiting-QE | Waiting-DEV | On Hold)"
    printf '%s' "$out"
}

# option_id <Status-Name> — resolve via the field definition (always fresh).
option_id() {
    local want="$1" qf
    qf="$(mktemp)" || die "mktemp failed"
    PB_PROJECT_ID="$PROJECT_ID" python3 - <<'PYEOF' > "$qf"
import json, os
q = ('query { node(id: "%s") { ... on ProjectV2 { fields(first: 30) { '
     'nodes { __typename '
     '... on ProjectV2SingleSelectField { id name options { id name } } } } } } } ')
print(json.dumps({"query": q % os.environ["PB_PROJECT_ID"]}))
PYEOF
    gql "$qf" | python3 -c "
import json,sys
try:
    ns = json.load(sys.stdin)['data']['node']['fields']['nodes']
except Exception:
    sys.exit('bad response')
for n in ns:
    if n.get('name') == 'Status' or n.get('id') == '$STATUS_FIELD_ID':
        for o in n.get('options', []):
            if o.get('name') == '$want':
                print(o['id'])
                sys.exit(0)
sys.exit('option not found: $want')
" || { rm -f "$qf"; die "could not resolve option '$want' (run resolve)"; }
    rm -f "$qf"
}

# issue_node <number> — print the repo issue node ID.
issue_node() {
    command -v gh >/dev/null 2>&1 || die "gh CLI required for issue lookup"
    GH_TOKEN="$(token)" gh issue view "$1" -R staycool1374-Ger/nexios \
        --json id --jq .id 2>/dev/null || die "issue #$1 not found"
}

# board_gate <number> <status> — quality gate for moves into Waiting-DEV.
# An error issue there must carry a severity:S1|S2|S3 label; feature
# requests (label "feature") are exempt. NEXIOS_BOARD_FORCE=1 overrides
# with a warning (documented, never silent).
board_gate() {
    local num="$1" st="$2" labels
    [ "$st" = "Waiting-DEV" ] || return 0
    command -v gh >/dev/null 2>&1 || return 0
    labels="$(GH_TOKEN="$(token)" gh issue view "$num" -R staycool1374-Ger/nexios \
        --json labels --jq '.labels[].name' 2>/dev/null | tr '\n' ' ')" || return 0
    case " $labels " in
        *" feature "*) return 0 ;;
        *" severity:S1 "*|*" severity:S2 "*|*" severity:S3 "*) return 0 ;;
    esac
    if [ "${NEXIOS_BOARD_FORCE:-0}" = "1" ]; then
        echo "project-board: WARN: gate bypassed (NEXIOS_BOARD_FORCE=1): #$num has no severity label" >&2
        return 0
    fi
    die "refusing to move #$num to Waiting-DEV: no severity:S1|S2|S3 label (add one, or set NEXIOS_BOARD_FORCE=1)"
}

# add_item <content-id> — print the project item ID (idempotent).
add_item() {
    local qf out
    qf="$(mktemp)" || die "mktemp failed"
    python3 -c "import json; print(json.dumps({'query': 'mutation(\$pid: ID!, \$cid: ID!) { addProjectV2ItemById(input: {projectId: \$pid, contentId: \$cid}) { item { id } } }', 'variables': {'pid': '$PROJECT_ID', 'cid': '$1'}}))" > "$qf"
    out="$(gql "$qf")"; rm -f "$qf"
    printf '%s' "$out" | python3 -c "
import json,sys
try:
    print(json.load(sys.stdin)['data']['addProjectV2ItemById']['item']['id'])
except Exception:
    sys.exit('add failed')
" || die "addProjectV2ItemById failed for $1"
}

# set_status <item-id> <option-id>
set_status() {
    local qf out
    qf="$(mktemp)" || die "mktemp failed"
    python3 -c "import json; print(json.dumps({'query': 'mutation(\$pid: ID!, \$iid: ID!, \$fid: ID!, \$opt: String!) { updateProjectV2ItemFieldValue(input: {projectId: \$pid, itemId: \$iid, fieldId: \$fid, value: {singleSelectOptionId: \$opt}}) { projectV2Item { id } } }', 'variables': {'pid': '$PROJECT_ID', 'iid': '$1', 'fid': '$STATUS_FIELD_ID', 'opt': '$2'}}))" > "$qf"
    out="$(gql "$qf")"; rm -f "$qf"
    printf '%s' "$out" | python3 -c "
import json,sys
d = json.load(sys.stdin)
ok = ((d.get('data') or {}).get('updateProjectV2ItemFieldValue') or {}).get('projectV2Item', {}).get('id')
sys.exit(0 if ok else 1)
" || die "status update failed (item $1)"
}

# page_items <cursor|-> — print TSV: number<TAB>status<TAB>item-id (one page).
page_items() {
    local after="" qf
    if [ "$1" != "-" ]; then after=", after: \"$1\""; fi
    qf="$(mktemp)" || die "mktemp failed"
    python3 -c "import json; print(json.dumps({'query': 'query { node(id: \"$PROJECT_ID\") { ... on ProjectV2 { items(first: 100$after) { pageInfo { hasNextPage endCursor } nodes { id content { __typename ... on Issue { number } } fieldValues(first: 10) { nodes { __typename ... on ProjectV2ItemFieldSingleSelectValue { name } } } } } } } }'}))" > "$qf"
    gql "$qf" > "$qf.out" 2>/dev/null || { rm -f "$qf" "$qf.out"; die "list query failed"; }
    python3 -c "
import json
d = json.load(open('$qf.out'))
it = d['data']['node']['items']
print('CURSOR\t' + str(it['pageInfo']['endCursor'] if it['pageInfo']['hasNextPage'] else ''))
for n in it['nodes']:
    c = n.get('content') or {}
    if c.get('__typename') != 'Issue':
        continue
    # NOTE: Status is the board's only single-select field, so any
    # SingleSelect value found here is the Status value. If a second
    # single-select field is ever added, re-introduce a field-name
    # discriminator on this query (the nested field fragment
    # is rejected by the current API schema version).
    st = [x.get('name') for x in (n.get('fieldValues') or {}).get('nodes', [])
          if 'SingleSelect' in x.get('__typename', '')]
    print('%s\t%s\t%s' % (c.get('number'), st[0] if st else '(no status)', n['id']))
" ; rm -f "$qf" "$qf.out"
}

cmd_list() {
    local filter="" cursor="-" page rows
    if [ $# -ge 1 ]; then filter="$(need_status "$1")" || exit 1; fi
    while :; do
        page="$(page_items "$cursor")"
        cursor="$(printf '%s\n' "$page" | awk -F'\t' '$1=="CURSOR"{print $2}')"
        rows="$(printf '%s\n' "$page" | awk -F'\t' '$1!="CURSOR"')"
        if [ -n "$filter" ]; then
            printf '%s\n' "$rows" | awk -F'\t' -v want="$filter" '$2==want'
        else
            printf '%s\n' "$rows"
        fi
        [ -z "$cursor" ] && break
    done
}

cmd_get() {
    [ $# -ge 1 ] || die "usage: get <issue-number>"
    local row
    row="$(cmd_list | awk -F'\t' -v want="$1" '$1==want')"
    [ -n "$row" ] || die "issue #$1 is not on the board (use add)"
    printf '%s\n' "$row"
}

cmd_add() {
    [ $# -ge 1 ] || die "usage: add <issue-number> [STATUS]"
    local st="Todo" iid
    if [ $# -ge 2 ]; then st="$(need_status "$2")" || exit 1; fi
    board_gate "$1" "$st"
    iid="$(add_item "$(issue_node "$1")")"
    if [ "$st" != "Todo" ]; then
        set_status "$iid" "$(option_id "$st")"
    fi
    echo "#$1 -> $st ($iid)"
}

cmd_set() {
    [ $# -ge 2 ] || die "usage: set <issue-number> STATUS"
    local st iid
    st="$(need_status "$2")" || exit 1
    board_gate "$1" "$st"
    iid="$(cmd_get "$1" | cut -f3)"
    [ -n "$iid" ] || die "issue #$1 is not on the board (use add)"
    set_status "$iid" "$(option_id "$st")"
    echo "#$1 -> $st"
}

cmd_resolve() {
    echo "project: $PROJECT_ID"
    echo "status-field: $STATUS_FIELD_ID"
    local qf
    qf="$(mktemp)" || die "mktemp failed"
    python3 -c "import json; print(json.dumps({'query': 'query { user(login: \"$BOARD_OWNER\") { projectV2(number: $BOARD_NUMBER) { id title fields(first: 30) { nodes { __typename ... on ProjectV2SingleSelectField { id name options { id name } } ... on ProjectV2Field { id name } } } } } }'}))" > "$qf"
    gql "$qf" | python3 -c "
import json,sys
p = json.load(sys.stdin)['data']['user']['projectV2']
print('title: ' + p['title'])
for f in p['fields']['nodes']:
    if f.get('__typename') == 'ProjectV2SingleSelectField' and f.get('name') == 'Status':
        print('status-field: ' + f['id'])
        for o in f.get('options', []):
            print('  option: %-12s %s' % (o['name'], o['id']))
"; rm -f "$qf"
}

cmd_snapshot() {
    local dest="${1:-board-snapshot-$(date -u +%Y%m%dT%H%M%SZ).tsv}"
    cmd_list > "$dest" || die "snapshot failed"
    echo "snapshot: $dest ($(grep -c . "$dest") rows)"
}

cmd="${1:-help}"
case "$cmd" in
    list) shift; cmd_list "$@" ;;
    get) shift; cmd_get "$@" ;;
    add) shift; cmd_add "$@" ;;
    set) shift; cmd_set "$@" ;;
    snapshot) shift; cmd_snapshot "$@" ;;
    resolve) cmd_resolve ;;
    *) sed -n '2,17p' "$0" | sed 's/^# \?//'; exit 1 ;;
esac
