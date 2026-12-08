#!/usr/bin/env python3
"""Kernel/server entropy wire parity (issue #566).

Usage:
    python3 tools/meson/tests/test_entropy_wire_parity.py [<builddir> <arch>]

The entropy-srv wire contract is written twice: `EntropyRpc` in
src/kernel/entropy/entropy_srv.hpp and the mirrored struct/op table in
userspace/entropy-srv.c. They must agree on the wire version, the seed
byte count, the op numbering, and the pinned layout (56 B, seed at
offset 24) or kernel and PD silently misinterpret each other.

<builddir>/<arch> are accepted for the `meson test` invocation shape and
ignored (pure source-text check).
"""

import re
import sys
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent.parent.parent
KERNEL_HPP = REPO / "src" / "kernel" / "entropy" / "entropy_srv.hpp"
SERVER_C = REPO / "userspace" / "entropy-srv.c"

PINNED_SIZE = 56
PINNED_SEED_OFFSET = 24


def kernel_value(text, name):
    """Read one `inline constexpr uint32_t <name> = N;` from the header."""
    match = re.search(
        r"inline\s+constexpr\s+uint32_t\s+%s\s*=\s*(\d+)\s*;" % name, text)
    return int(match.group(1)) if match else None


def server_value(text, name):
    """Read one `#define <name> N` from the PD source."""
    match = re.search(r"^#define\s+%s\s+(\d+)\s*$" % name, text, re.M)
    return int(match.group(1)) if match else None


def server_ops(text):
    """Parse the PD op enum into {NAME: value}."""
    body = re.search(r"typedef enum\s*\{(.*?)\}\s*\w+\s*;", text, re.S)
    ops = {}
    if body:
        for name, value in re.findall(
                r"(ENTROPY_OP_\w+)\s*=\s*(\d+)", body.group(1)):
            ops[name] = int(value)
    return ops


def main():
    """Compare the kernel and PD wire contracts."""
    failures = []

    hpp = KERNEL_HPP.read_text()
    csrc = SERVER_C.read_text()

    k_version = kernel_value(hpp, "kEntropyWireVersion")
    k_seed = kernel_value(hpp, "kEntropySeedBytes")
    s_version = server_value(csrc, "ENTROPY_WIRE_VERSION")
    s_seed = server_value(csrc, "ENTROPY_SEED_BYTES")

    if k_version is None or s_version is None:
        failures.append("wire version missing (kernel=%r server=%r)"
                        % (k_version, s_version))
    elif k_version != s_version:
        failures.append("wire version mismatch: kernel=%d server=%d"
                        % (k_version, s_version))

    if k_seed is None or s_seed is None:
        failures.append("seed byte count missing (kernel=%r server=%r)"
                        % (k_seed, s_seed))
    elif k_seed != s_seed:
        failures.append("seed byte count mismatch: kernel=%d server=%d"
                        % (k_seed, s_seed))

    # The kernel layout pins must still be present with the agreed values.
    size_pin = re.search(r"sizeof\(EntropyRpc\)\s*==\s*(\d+)", hpp)
    offset_pin = re.search(
        r"__builtin_offsetof\(EntropyRpc,\s*seed\)\s*==\s*(\d+)", hpp)
    if not size_pin or int(size_pin.group(1)) != PINNED_SIZE:
        failures.append("kernel sizeof(EntropyRpc) pin != %d" % PINNED_SIZE)
    if not offset_pin or int(offset_pin.group(1)) != PINNED_SEED_OFFSET:
        failures.append("kernel seed offset pin != %d" % PINNED_SEED_OFFSET)

    # Op numbering: BIND/DRAW/OWNER_DEAD/LOOPBACK must match on both sides.
    kernel_ops = {name: int(value) for name, value in re.findall(
        r"^\s+(BIND|DRAW|OWNER_DEAD|LOOPBACK)\s*=\s*(\d+)", hpp, re.M)}
    pd_ops = {name.replace("ENTROPY_OP_", ""): value
              for name, value in server_ops(csrc).items()}
    if not kernel_ops:
        failures.append("kernel op enum not parsed")
    for name, value in kernel_ops.items():
        if pd_ops.get(name) != value:
            failures.append("op %s mismatch: kernel=%d server=%r"
                            % (name, value, pd_ops.get(name)))

    # The PD struct must keep the kernel field order up to the seed array.
    order = re.search(r"struct\s+EntropyRpc\s*\{([^}]*)\}\s*;", csrc)
    if order:
        fields = re.findall(r"\b(uint\d+_t|int\d+_t)\s+(\w+)",
                            order.group(1))
        names = [name for _, name in fields]
        expected = ["op", "flags", "rsvd", "epoch", "owner_id", "owner_gen",
                    "arg0", "status", "rsvd2", "seed"]
        if names != expected:
            failures.append("PD struct field order %r != %r"
                            % (names, expected))
    else:
        failures.append("PD wire struct not parsed")

    if failures:
        for line in failures:
            print("entropy wire parity: %s" % line)
        return 1
    print("entropy wire parity PASSED: version=%d seed=%d size=%d offset=%d"
          % (k_version, k_seed, PINNED_SIZE, PINNED_SEED_OFFSET))
    return 0


if __name__ == "__main__":
    sys.exit(main())
