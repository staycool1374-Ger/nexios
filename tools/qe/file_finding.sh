#!/bin/bash
# Sanctioned way for the QE lane to open a finding.
#
# Why: a finding filed from an assertion string alone ("class X failed")
# without the measured line, the repro command and what was ruled out is
# unreadable and cannot be triaged (see the #719 rework).  This wrapper
# refuses to create the issue unless the body carries the evidence.
#
# Usage:
#   tools/qe/file_finding.sh --title "..." --body-file FILE \
#       --label bug --label severity:S2 [--label kernel:process] ... \
#       [--repo OWNER/REPO] [--dry-run]
#
# Gate (all required):
#   - at least one fenced verbatim artifact block (``` ... ```)
#   - a reproduction: a "## Reproduction" section or a "Command:" line
#   - a "Ruled out" section
#   - a root-cause verdict: a "## Root cause" section AND a line
#     "Verdict: <convicted|leading hypothesis|not reproducible|duplicate|
#              test premise>"
#   - at least one severity:S1|S2|S3 label
# Feature requests (label "feature") may omit the severity label.
#
# macOS bash 3.2 compatible.
set -u

REPO="staycool1374-Ger/nexios"
TITLE=""
BODY=""
DRY_RUN=0
LABELS=()

die() { echo "file-finding: ERROR: $*" >&2; exit 1; }

usage() { sed -n '2,25p' "$0" | sed 's/^# \?//'; }

while [ $# -gt 0 ]; do
    case "$1" in
        --title) [ $# -ge 2 ] || die "--title needs a value"; TITLE="$2"; shift 2 ;;
        --body-file) [ $# -ge 2 ] || die "--body-file needs a value"; BODY="$2"; shift 2 ;;
        --label) [ $# -ge 2 ] || die "--label needs a value"; LABELS[${#LABELS[@]}]="$2"; shift 2 ;;
        --repo) [ $# -ge 2 ] || die "--repo needs a value"; REPO="$2"; shift 2 ;;
        --dry-run) DRY_RUN=1; shift ;;
        -h|--help) usage; exit 0 ;;
        *) die "unknown argument '$1' (see --help)" ;;
    esac
done

[ -n "$TITLE" ] || die "--title is required"
[ -n "$BODY" ] || die "--body-file is required"
[ -f "$BODY" ] || die "body file not found: $BODY"

# ---- body gate ----------------------------------------------------------
missing=""
fences="$(grep -c '^```' "$BODY")"
[ "$fences" -ge 2 ] || missing="$missing
  - no fenced verbatim artifact block (need a \`\`\` block with the measured output)"
grep -Eqi '^#+ *reproduction|^command:' "$BODY" || missing="$missing
  - no reproduction (add a '## Reproduction' section or a 'Command:' line)"
grep -qi 'ruled out' "$BODY" || missing="$missing
  - no 'Ruled out' section (what the evidence excludes)"
grep -Eqi '^#+ *root cause' "$BODY" || missing="$missing
  - no '## Root cause' section"
grep -Eqi '^[*_ ]*verdict[*_ ]*:[*_ ]*(convicted|leading hypothesis|not reproducible|duplicate|test premise|test-premise)' "$BODY" || missing="$missing
  - no normative verdict line (Verdict: convicted | leading hypothesis | not reproducible | duplicate | test premise)"
if [ -n "$missing" ]; then
    printf 'file-finding: gate refused #%s\n%s\n' "$TITLE" "$missing" >&2
    exit 2
fi

# ---- label gate ---------------------------------------------------------
has_sev=0
has_feature=0
for l in ${LABELS[@]+"${LABELS[@]}"}; do
    case "$l" in
        severity:S1|severity:S2|severity:S3) has_sev=1 ;;
        feature) has_feature=1 ;;
    esac
done
if [ "$has_sev" -eq 0 ] && [ "$has_feature" -eq 0 ]; then
    echo "file-finding: gate refused - pass a severity:S1|S2|S3 label (or 'feature')" >&2
    exit 2
fi

ARGS=()
for l in ${LABELS[@]+"${LABELS[@]}"}; do ARGS[${#ARGS[@]}]="--label"; ARGS[${#ARGS[@]}]="$l"; done

if [ "$DRY_RUN" -eq 1 ]; then
    echo "file-finding: gate OK"
    echo "gh issue create -R $REPO --title \"$TITLE\" --body-file \"$BODY\" ${ARGS[*]:-}"
    exit 0
fi

command -v gh >/dev/null 2>&1 || die "gh CLI not found"
exec gh issue create -R "$REPO" --title "$TITLE" --body-file "$BODY" ${ARGS[@]+"${ARGS[@]}"}
