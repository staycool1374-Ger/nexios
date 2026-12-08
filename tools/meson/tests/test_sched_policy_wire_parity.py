#!/usr/bin/env python3
"""Kernel/server sched-policy wire parity (issue #568).

Usage:
    python3 tools/meson/tests/test_sched_policy_wire_parity.py [<builddir> <arch>]

The sched-policy wire contract is written twice: `SchedPolicyRpc` + the
op/class/reason enums in src/kernel/task/sched_policy_srv.hpp and the
mirror in userspace/sched-policy.c. They must agree on version, op
numbering, class/reason numbering, field order and the pinned layout
(48 B, requested_mask at 32, granted_mask at 40) or the kernel and the
PD silently misinterpret each other.

<builddir>/<arch> are accepted for the `meson test` invocation shape and
ignored (pure source-text check).
"""

import re
import sys
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent.parent.parent
KERNEL_HPP = REPO / "src" / "kernel" / "task" / "sched_policy_srv.hpp"
SERVER_C = REPO / "userspace" / "sched-policy.c"

PINNED_SIZE = 48
PINNED_OFFSETS = {"requested_mask": 32, "granted_mask": 40}
EXPECTED_FIELDS = [
    "op", "flags", "rsvd", "epoch", "owner_id", "owner_gen", "target_id",
    "target_gen", "target_parent", "target_class", "deny_reason", "status",
    "requested_mask", "granted_mask",
]


def kernel_enum(text, name):
    """Parse one kernel `enum class <name> : uint8_t { A = 0, ... };`."""
    body = re.search(r"enum class %s\s*:\s*uint8_t\s*\{(.*?)\};" % name,
                     text, re.S)
    if not body:
        return {}
    return {key: int(value) for key, value in
            re.findall(r"(\w+)\s*=\s*(\d+)", body.group(1))}


def pd_defines(text, prefix):
    """Parse `#define <prefix>NAME N` into {NAME: N}."""
    out = {}
    for name, value in re.findall(
            r"^#define\s+%s(\w+)\s+(\d+)\s*$" % prefix, text, re.M):
        out[name] = int(value)
    return out


def kernel_value(text, name):
    """Read one `inline constexpr uint32_t <name> = N;` from the header."""
    match = re.search(
        r"inline\s+constexpr\s+uint32_t\s+%s\s*=\s*(\d+)\s*;" % name, text)
    return int(match.group(1)) if match else None


def struct_fields(text, name):
    """Field names of `struct <name> { ... };` in declaration order."""
    body = re.search(r"struct\s+%s\s*\{(.*?)\}\s*;" % name, text, re.S)
    if not body:
        return None
    return [field for _, field in re.findall(
        r"\b(uint\d+_t|int\d+_t)\s+(\w+)", body.group(1))]


def main():
    """Compare the kernel and PD sched-policy wire contracts."""
    failures = []

    hpp = KERNEL_HPP.read_text()
    csrc = SERVER_C.read_text()

    k_version = kernel_value(hpp, "kSchedPolicyWireVersion")
    s_version = pd_defines(csrc, "SCHED_POLICY_").get("WIRE_VERSION")
    if k_version is None or s_version is None:
        failures.append("wire version missing (kernel=%r server=%r)"
                        % (k_version, s_version))
    elif k_version != s_version:
        failures.append("wire version mismatch: kernel=%d server=%d"
                        % (k_version, s_version))

    pairs = [
        ("ops", kernel_enum(hpp, "SchedPolicyOp"),
         pd_defines(csrc, "SCHED_POLICY_OP_")),
        ("classes", kernel_enum(hpp, "SchedPolicyClass"),
         pd_defines(csrc, "SCHED_POLICY_CLASS_")),
        ("reasons", kernel_enum(hpp, "SchedPolicyReason"),
         pd_defines(csrc, "SCHED_POLICY_REASON_")),
    ]
    for label, kernel, server in pairs:
        if not kernel:
            failures.append("kernel %s enum not parsed" % label)
        for name, value in kernel.items():
            if server.get(name) != value:
                failures.append("%s %s mismatch: kernel=%d server=%r"
                                % (label, name, value, server.get(name)))

    # Pinned layout must still be asserted in the kernel header.
    size_pin = re.search(r"sizeof\(SchedPolicyRpc\)\s*==\s*(\d+)", hpp)
    if not size_pin or int(size_pin.group(1)) != PINNED_SIZE:
        failures.append("kernel sizeof(SchedPolicyRpc) pin != %d"
                        % PINNED_SIZE)
    for field, offset in PINNED_OFFSETS.items():
        pin = re.search(r"__builtin_offsetof\(SchedPolicyRpc,\s*%s\)\s*==\s*(\d+)"
                        % field, hpp)
        if not pin or int(pin.group(1)) != offset:
            failures.append("kernel %s offset pin != %d" % (field, offset))

    # Field order: kernel and PD structs must match exactly.
    kernel_fields = struct_fields(hpp, "SchedPolicyRpc")
    server_fields = struct_fields(csrc, "sched_policy_rpc")
    if kernel_fields != EXPECTED_FIELDS:
        failures.append("kernel struct field order %r != %r"
                        % (kernel_fields, EXPECTED_FIELDS))
    if server_fields != EXPECTED_FIELDS:
        failures.append("PD struct field order %r != %r"
                        % (server_fields, EXPECTED_FIELDS))

    if failures:
        for line in failures:
            print("sched-policy wire parity: %s" % line)
        return 1
    print("sched-policy wire parity PASSED: version=%d size=%d offsets=%s"
          % (k_version, PINNED_SIZE,
             ",".join("%s@%d" % (f, o) for f, o in PINNED_OFFSETS.items())))
    return 0


if __name__ == "__main__":
    sys.exit(main())
