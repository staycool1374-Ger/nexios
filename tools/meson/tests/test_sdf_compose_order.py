#!/usr/bin/env python3
"""SDF compose clear-before-refuse ordering guard (issue #646 QE-A).

Discriminating control: the persisted slot-cell clear must run at
sdf_compose() head, ahead of every refusal (count guard,
sdf_check_bounds, policy-only, fail-safe, zero-cap). A bounds-refused
rebind must never leave the dead PD's (slot, gen) cells published
(INV-B, #191 S1 shape on the adjacent path).

Refusal is config-determined, so no single-build fixture can drive
sdf_compose into the bounds refusal — a source-order assertion is the
only deterministic pin (plan-646 TEST STRATEGY QE-A).

Usage: python3 tools/meson/tests/test_sdf_compose_order.py <builddir> <arch>
Exits 0 on ordering proof, 1 with the violating line numbers otherwise.
"""

import re
import sys
from pathlib import Path


def main():
    if len(sys.argv) != 3:
        print("usage: test_sdf_compose_order.py <builddir> <arch>")
        return 2
    repo = Path(__file__).resolve().parent.parent.parent.parent
    src = repo / "src/kernel/task/boot_sdf.cpp"
    lines = src.read_text().splitlines()
    head = None
    for i, line in enumerate(lines):
        if "bool sdf_compose(TaskControlBlock &task, PdRole role) {" in line:
            head = i
            break
    if head is None:
        print("sdf_compose head not found")
        return 1
    clear_slot = None
    clear_count = None
    bounds_call = None
    for i in range(head, len(lines)):
        line = lines[i]
        if (("g_role_slots[clear_idx][i] = -1" in line or
             "pd_registry::clear_role_caps(role)" in line) and
                clear_slot is None):
            clear_slot = i
        if (("g_role_slot_count[clear_idx] = 0" in line or
             "pd_registry::clear_role_caps(role)" in line) and
                clear_count is None):
            clear_count = i
        if "sdf_check_bounds(role, specs, count" in line and bounds_call is None:
            bounds_call = i
            break
    if clear_slot is None or clear_count is None:
        print("clear block not found below sdf_compose head")
        return 1
    if bounds_call is None:
        print("sdf_check_bounds call not found below sdf_compose head")
        return 1
    ok = True
    if not (clear_slot < bounds_call and clear_count < bounds_call):
        print("INV-B violation: clear lines %d/%d not above bounds %d"
              % (clear_slot + 1, clear_count + 1, bounds_call + 1))
        ok = False
    for i in range(head + 1, min(clear_slot, clear_count)):
        if re.search(r"\breturn false;", lines[i]):
            print("INV-B violation: return false at line %d before clear"
                  % (i + 1))
            ok = False
    if ok:
        print("sdf_compose order PASSED: clear %d/%d above bounds %d"
              % (clear_slot + 1, clear_count + 1, bounds_call + 1))
        return 0
    return 1


if __name__ == "__main__":
    sys.exit(main())
