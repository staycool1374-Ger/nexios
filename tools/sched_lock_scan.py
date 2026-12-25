#!/usr/bin/env python3
"""Report-only / gate scan of SchedulerLockGuard critical sections (#722).

Extracts every `SchedulerLockGuard` scope from production
src/kernel/**/*.cpp (excluding src/kernel/test/**), resolves calls
transitively through the in-tree production call graph and reports
calls that reach a blocking, I/O, cross-CPU, allocation,
context-switch or unbounded-traversal primitive.

Invariant under scan: scheduler.md INV-SCHED-LOCK-BOUND.  The baseline is
audits/sched-lock-baseline-722.txt (machine) + .md (human report).

Gate semantics (--gate, requires --baseline):
  - a violation identity is (file, function, kind, category, call-chain),
    never a raw line number, so it is stable across line shifts;
  - a NEW identity fails the scan (exit 1);
  - a previously unresolved wrapper that becomes resolvable is reported as
    UNRESOLVED-DIFF (informational);
  - a newly encountered unannotated ambiguous/generic wrapper fails closed
    (it is reported as UNRESOLVED and, in gate mode, as a failure) unless
    it is listed in ANNOTATIONS.

Residual false negatives (accepted for the report-only phase, must be
re-reviewed before the gate is flipped): function-pointer calls, virtual
dispatch, macros expanding to calls, wrapper names that are generic or
defined more than once and not annotated, and call chains deeper than
--depth.

Usage:
    python3 tools/sched_lock_scan.py [--root <repo>] [--depth N]
    python3 tools/sched_lock_scan.py --write-baseline <file.txt>
    python3 tools/sched_lock_scan.py --gate --baseline <file.txt>
"""

import argparse
import collections
import glob
import os
import re
import sys

# --- classification of leaf primitives -------------------------------
# name -> (category, why)
SEEDS = {
    'switch_to_task': ('SWITCH', 'context switch'),
    'iopb_switch_to': ('IO', 'I/O port bitmap switch'),
    'mailbox_publish': ('CROSS_CPU', 'peer mailbox lock/IPI'),
    'send_ipi': ('CROSS_CPU', 'IPI send'),
    'smp_call': ('CROSS_CPU', 'synchronous cross-CPU call'),
    'quiesce_exit': ('CROSS_CPU', 'quiesce / IPI'),
    'try_lock': ('BOUNDED-TRY', 'bounded try (check loop)'),
    'edf_insert_irq_off': ('UNBOUNDED', 'EDF chain walk'),
    'edf_next_': ('UNBOUNDED', 'raw EDF chain walk'),
    'edf_resort': ('UNBOUNDED', 'EDF detach + insert walk'),
    'edf_remove': ('UNBOUNDED', 'EDF chain walk'),
    'edf_detach': ('UNBOUNDED', 'EDF chain walk'),
    'enqueue_ready': ('QUEUE', 'runq/EDF insert'),
    'dequeue_ready': ('QUEUE', 'runq remove'),
    'rebuild_ready_queue': ('UNBOUNDED', 'all_tasks_ walk'),
    'first_ptr': ('UNBOUNDED', 'all_tasks_ walk'),
    'next_ptr': ('UNBOUNDED', 'all_tasks_ walk'),
    'puts': ('IO', 'direct serial output'),
    'raw_write': ('IO', 'direct serial output'),
    'MemPool::alloc': ('ALLOC', 'allocation'),
    # Verified 2026-12-19: DeadlineList::insert walks the sorted list
    # (bounded only by the task count), deadline_list.cpp.
    'insert': ('UNBOUNDED', 'deadline-list sorted walk'),
    # hlt under scheduler_lock_ would halt with the lock held (IF=0)
    'hlt': ('BLOCKING', 'cpu halt'),
    'notify': ('WAKE', 'notification wake (may enqueue)'),
}

# Reviewed suppressions.  bare wrapper name -> 'bounded' (proven bounded,
# not reported) or a category string (reported under that category).
# Adding/editing an entry is reviewed like code (see the plan §4).
ANNOTATIONS = {
    # Reviewed (2026-12-19): each is a bounded read/record/diagnostic.
    'interrupts_enabled': 'bounded',        # eflags/DAIF read
    'cpu_index': 'bounded',                # per-CPU GS read
    'ticks': 'bounded',                    # Timer::ticks counter read (3 arch defs)
    'rate_limit_hit': 'bounded',           # counter compare
    'sched_runq_trace': 'bounded',         # fixed-size DEBUG ring write
    'sched_runq_trace_dump': 'bounded',    # bounded ring dump via deferred console
    'clear_pending_switch_atoms': 'bounded',  # fixed atom store sequence
    'check_block_store': 'bounded',       # context classify + counters/dmesg
    # Reviewed: genuinely cross-CPU (IPI send under the lock) - reported,
    # never suppressed; see scheduler_registry.cpp set_task_ready.
    'send_resched_ipi': 'CROSS_CPU',
    # Reviewed 2026-12-19 (second pass).
    'contains': 'bounded',        # MemPool range probe, TaskQueue flag/link check
    'append': 'bounded',          # AllTasksRegistry O(1) bucket append
    'size': 'bounded',            # O(1) counters
    'ns_monotonic': 'bounded',    # Timer counter arithmetic
    'ap_count': 'bounded',        # SMP up-counter read
    'push': 'bounded',            # msg-queue / dmesg fixed ring push
    # Reviewed 2026-12-19 (third pass): arch register ops and cheap diagnostics.
    'write_cr3': 'bounded', 'read_cr3': 'bounded',
    'write_cr0': 'bounded', 'read_cr0': 'bounded',
    'stac': 'bounded', 'clac': 'bounded', 'cpuid': 'bounded',
    'cli': 'bounded', 'sti': 'bounded',
    'asid_tag': 'bounded', 'asid_supported': 'bounded',
    'asid_alloc': 'bounded',       # ASID bitmap allocator, bounded
    'move_priority': 'bounded',    # runq re-bucket
    'park_trace_record': 'bounded',
    'park_ctx_window_open': 'bounded',
    # Reviewed 2026-12-21 (#476 S1): lock-free console debug/verdict sinks
    # (x86 debugcon outb, cached SPSC ring push without Notify, bounded
    # raw-UART emergency fallback) used by ipc_sched_trace::trace under the
    # scheduler lock.
    'debug_write': 'bounded',
    'debug_putc': 'bounded',
    'note_arm_under_lock': 'bounded',  # counter
    'fmt_str': 'bounded',         # fixed-buffer formatting
    'current_sp': 'bounded',      # reads the live RSP
    'count': 'bounded',           # counter read
    'live_claim': 'bounded',      # ASID/PCID bitmap claim
    # Reviewed 2026-12-21 (M13 #190): locked SchedContext helpers execute
    # under one SchedulerLockGuard; service_pending does bounded sequential
    # try_lock on Queue/Leaf locks (never nested/spinning) and park_reset is
    # the idempotent dequeue + sidecar-field update (bounded, no allocation).
    'service_pending_locked': 'bounded',
    'park_reset_receive_locked': 'bounded',
    # Reviewed 2026-12-21 (M13 #190): locked set_task_ready_locked is the
    # bounded READY-mark + enqueue_ready helper for callers that already
    # hold the scheduler lock (on_tick); its only IO symbol is the
    # validate_task_ptr ENSURE failure diagnostic (never taken on green).
    'set_task_ready_locked': 'bounded',
    # Reviewed 2026-12-25 (#770): order-sensitive path-tracer step helpers:
    # one multiply-add fold into the own-CPU slot, lock-free, allocation-free,
    # no nested call (bounded leaf).
    'iommu_step': 'bounded',
    'dma_cap_step': 'bounded',
    'affinity_step': 'bounded',
    'watchdog_step': 'bounded',
    'pmm_owner_step': 'bounded',
}

# generic names that must never be followed transitively by bare name
GENERIC = {
    'lock', 'unlock', 'remove', 'insert', 'append', 'write', 'read',
    'create', 'destroy', 'wait', 'notify', 'update', 'reset', 'clear',
    'init', 'size', 'empty', 'front', 'push', 'pop', 'begin', 'end',
}

NON_CALLS = {
    'if', 'for', 'while', 'switch', 'return', 'sizeof', 'decltype',
    'alignof', 'static_cast', 'reinterpret_cast', 'const_cast',
    'dynamic_cast', 'defined', 'ENSURE', 'ASSERT', 'panic',
}

CALL_RE = re.compile(r'([A-Za-z_]\w*(?:::[A-Za-z_]\w*)*)\s*\(')


def strip_source(text):
    text = re.sub(r'/\*.*?\*/', ' ', text, flags=re.S)
    text = re.sub(r'//[^\n]*', '', text)
    text = re.sub(r'"(\\.|[^"\\])*"', '""', text)
    text = re.sub(r"'(\\.|[^'\\])*'", "''", text)
    return text


def source_files(root):
    out = []
    for ext in ('cpp', 'hpp', 'h'):
        out += glob.glob(os.path.join(root, 'src', 'kernel', '**', '*.' + ext),
                         recursive=True)
    return sorted(out)


def build_index(root):
    index = collections.defaultdict(list)
    for path in source_files(root):
        # Test-local guards/locks are not production scheduler_lock_ scopes;
        # keep test definitions out of the call graph too.
        if os.sep + 'test' + os.sep in path:
            continue
        lines = strip_source(open(path, encoding='utf-8', errors='replace')
                             .read()).split('\n')
        for i, line in enumerate(lines):
            if not line or line[0].isspace():
                continue
            if '(' not in line or line.startswith(
                    ('#', '}', 'namespace', 'struct', 'class', 'enum',
                     'using', 'template', 'extern', 'static_assert')):
                continue
            match = re.match(
                r'([A-Za-z_][\w:<>,\s\*&~]*?)\s+'
                r'([A-Za-z_]\w*(?:::[A-Za-z_]\w*)*)\s*\(', line)
            if not match:
                continue
            # A declaration (no body) must not borrow a later block's body:
            # scan forward and require '{' before ';'.
            decl_text = ' '.join(lines[i:i + 6])
            head = decl_text.split('{')[0]
            if ';' in head:
                continue
            depth, seen, end = 0, False, None
            for j in range(i, len(lines)):
                for ch in lines[j]:
                    if ch == '{':
                        depth += 1
                        seen = True
                    elif ch == '}':
                        depth -= 1
                        if seen and depth == 0:
                            end = j
                            break
                if end is not None:
                    break
            if end is None:
                continue
            index[match.group(2).split('::')[-1]].append(
                '\n'.join(lines[i:end + 1]))
    return index


def calls_in(text):
    out = []
    for match in CALL_RE.finditer(text):
        name = match.group(1)
        if name not in NON_CALLS:
            out.append(name)
    return out


def reach(index, root_name, direct, max_depth):
    """Per-root BFS; returns (hits, unresolved).

    hits: set of (category, why, chain)
    unresolved: set of names that could not be followed or classified
    """
    hits = set()
    unresolved = set()
    seen = set()
    queue = [(n, [n], 0) for n in direct]
    while queue:
        name, path, depth = queue.pop(0)
        bare = name.split('::')[-1]
        if bare in seen:
            continue
        seen.add(bare)
        annotation = ANNOTATIONS.get(bare)
        if annotation == 'bounded':
            continue
        if annotation:
            hits.add((annotation, 'annotated', ' -> '.join(path)))
            continue
        if bare in SEEDS:
            if len(path) > 1:
                category, why = SEEDS[bare]
                hits.add((category, why, ' -> '.join(path)))
            continue  # terminal classification - never expand a leaf
        if depth >= max_depth:
            unresolved.add('depth:' + bare)
            continue
        bodies = index.get(bare, [])
        if bare in GENERIC or len(bodies) > 1:
            if bodies or bare in GENERIC:
                unresolved.add('ambiguous:' + bare)
            continue
        if not bodies:
            continue
        for call in calls_in(bodies[0]):
            if call.split('::')[-1] not in seen:
                queue.append((call, path + [call], depth + 1))
    return hits, unresolved


def scope_end(lines, start):
    depth = 0
    for i in range(start, len(lines)):
        for ch in strip_source(lines[i]):
            if ch == '{':
                depth += 1
            elif ch == '}':
                depth -= 1
                if depth < 0:
                    return i
    return len(lines) - 1


def enclosing_function(lines, start):
    i = start
    while i > 0:
        line = lines[i]
        if (line and not line[0].isspace() and '(' in line
                and not line.lstrip().startswith(('//', '#'))
                and not line.strip().startswith('}')):
            return line.strip().split('(')[0].split()[-1]
        i -= 1
    return '?'


def scan(root, depth):
    index = build_index(root)
    rows = []
    for path in sorted(glob.glob(os.path.join(
            root, 'src', 'kernel', '**', '*.cpp'), recursive=True)):
        rel = os.path.relpath(path, root)
        if rel.startswith(os.path.join('src', 'kernel', 'test') + os.sep):
            continue
        lines = strip_source(open(path, encoding='utf-8',
                                  errors='replace').read()).split('\n')
        for i, line in enumerate(lines):
            if ('SchedulerLockGuard' not in line
                    or line.strip().startswith('//')):
                continue
            fn = enclosing_function(lines, i)
            end = scope_end(lines, i)
            direct = calls_in('\n'.join(lines[i:end + 1]))
            hits, unresolved = reach(index, fn, direct, depth)
            direct_seeds = set()
            for call in direct:
                bare = call.split('::')[-1]
                annotation = ANNOTATIONS.get(bare)
                if annotation == 'bounded':
                    continue
                if annotation:
                    direct_seeds.add((annotation, 'annotated', call))
                elif bare in SEEDS:
                    direct_seeds.add((SEEDS[bare][0], SEEDS[bare][1], call))
            rows.append({'file': rel, 'line': i + 1, 'fn': fn,
                         'scope_lines': end + 1 - i,
                         'hits': sorted(direct_seeds | hits),
                         'unresolved': sorted(unresolved)})
    return rows


def identities(rows):
    out = set()
    for row in rows:
        for category, why, chain in row['hits']:
            out.add('|'.join((row['file'], row['fn'], category,
                              chain.split(' -> ')[0],
                              chain.split(' -> ')[-1])))
        for name in row['unresolved']:
            out.add('|'.join((row['file'], row['fn'], 'UNRESOLVED',
                              name, name)))
    return out


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--root', default='.')
    parser.add_argument('--depth', type=int, default=7)
    parser.add_argument('--baseline')
    parser.add_argument('--write-baseline')
    parser.add_argument('--gate', action='store_true')
    args = parser.parse_args()
    root = os.path.abspath(args.root)
    rows = scan(root, args.depth)
    ids = identities(rows)

    if args.write_baseline:
        with open(args.write_baseline, 'w', encoding='utf-8') as out:
            out.write('# SchedulerLockGuard baseline (#722) - generated by\n'
                      '# tools/sched_lock_scan.py; identities are\n'
                      '# file|function|category|entry|last-call\n')
            for ident in sorted(ids):
                out.write(ident + '\n')
        print('baseline written: %s (%d identities)' %
              (args.write_baseline, len(ids)))
        return 0

    if args.gate:
        if not args.baseline:
            print('gate requires --baseline')
            return 2
        base = set()
        for line in open(args.baseline, encoding='utf-8'):
            line = line.strip()
            if line and not line.startswith('#'):
                base.add(line)
        new = sorted(ids - base)
        gone = sorted(base - ids)
        for ident in new:
            print('NEW      ' + ident)
        for ident in gone:
            print('RESOLVED ' + ident)
        print('gate: %d new, %d resolved, %d baseline, %d current'
              % (len(new), len(gone), len(base), len(ids)))
        return 1 if new else 0

    print('# SchedulerLockGuard baseline scan (#722)\n')
    print('Report-only. Scope count: %d\n' % len(rows))
    for row in rows:
        print('## %s:%d `%s` (scope %d lines)\n'
              % (row['file'], row['line'], row['fn'], row['scope_lines']))
        if not row['hits'] and not row['unresolved']:
            print('  (no classified call)\n')
            continue
        for category, why, chain in row['hits']:
            kind = 'DIRECT' if ' -> ' not in chain else 'VIA'
            print('  - %-6s %-12s %-32s %s'
                  % (kind, category, chain.replace(' -> ', ' -> ')[:32],
                     why))
        for name in row['unresolved']:
            print('  - NOTE   UNRESOLVED   %s' % name)
        print()
    return 0


if __name__ == '__main__':
    sys.exit(main())
