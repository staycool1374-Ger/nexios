#!/usr/bin/env python3
"""Kernel/server log-srv wire parity (issue #569).

Usage:
    python3 tools/meson/tests/test_log_srv_wire_parity.py [<builddir> <arch>]

The 64 B structured-record wire is written twice: `LogRpc` + the
op/flags enums in src/kernel/log/log_srv.hpp and the mirror in
userspace/log-srv.c. They must agree on the wire version, the text chunk
geometry, op and flag numbering, field order and the pinned layout
(64 B; arg0@20 err_code@24 op@30 text@36) or kernel and PD silently
misinterpret each other.

<builddir>/<arch> are accepted for the `meson test` invocation shape and
ignored (pure source-text check).
"""

import re
import sys
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent.parent.parent
KERNEL_HPP = REPO / "src" / "kernel" / "log" / "log_srv.hpp"
SERVER_C = REPO / "userspace" / "log-srv.c"

PINNED_SIZE = 64
PINNED_OFFSETS = {"arg0": 20, "err_code": 24, "op": 30, "text": 36}
EXPECTED_FIELDS = [
    "epoch", "owner_id", "owner_gen", "seq", "tick", "arg0", "err_code",
    "status", "op", "flags", "subsys", "severity", "chunk_index",
    "text_len", "text",
]


def kernel_value(text, name):
    """Read one `inline constexpr uint32_t <name> = N;` from the header."""
    match = re.search(
        r"inline\s+constexpr\s+uint32_t\s+%s\s*=\s*(\d+)\s*;" % name, text)
    return int(match.group(1)) if match else None


def pd_define(text, name):
    """Read one `#define <name> <number>` (decimal or hex)."""
    match = re.search(r"^#define\s+%s\s+(0x[0-9a-fA-F]+|\d+)\s*$" % name,
                      text, re.M)
    return int(match.group(1), 0) if match else None


def kernel_enum(text, name):
    """Parse `enum class <name> : uint8_t { A = 0, ... };` (decimal only)."""
    body = re.search(r"enum class %s\s*:\s*uint8_t\s*\{(.*?)\};" % name,
                     text, re.S)
    if not body:
        return {}
    return {key: int(value) for key, value in
            re.findall(r"(\w+)\s*=\s*(\d+)", body.group(1))}


def pd_enum(text, enum_name, prefix):
    """Parse a C enum body into {NAME: value} with the prefix stripped."""
    body = re.search(r"typedef enum\s*\{(.*?)\}\s*%s\s*;" % enum_name,
                     text, re.S)
    if not body:
        return {}
    out = {}
    for name, value in re.findall(r"(\w+)\s*=\s*(\d+)", body.group(1)):
        out[name[len(prefix):] if name.startswith(prefix) else name] = int(value)
    return out


def kernel_flags(text):
    """Parse `NAME = 1 << N` entries of the LogFlags enum."""
    body = re.search(r"enum class LogFlags\s*:\s*uint8_t\s*\{(.*?)\};",
                     text, re.S)
    if not body:
        return {}
    return {name: int(base) << int(shift) for name, base, shift in
            re.findall(r"(\w+)\s*=\s*(\d+)\s*<<\s*(\d+)", body.group(1))}


def struct_fields(text, name):
    """Field names of `struct <name> { ... };` in declaration order."""
    body = re.search(r"struct\s+%s\s*\{(.*?)\}\s*;" % name, text, re.S)
    if not body:
        return None
    return [field for _, field in re.findall(
        r"\b(uint\d+_t|int\d+_t|char)\s+(\w+)", body.group(1))]


def main():
    """Compare the kernel and PD log-srv wire contracts."""
    failures = []
    hpp = KERNEL_HPP.read_text()
    csrc = SERVER_C.read_text()

    k_version = kernel_value(hpp, "kLogSrvWireVersion")
    s_version = pd_define(csrc, "LOG_WIRE_VERSION")
    if k_version != s_version or k_version is None:
        failures.append("wire version mismatch: kernel=%r server=%r"
                        % (k_version, s_version))

    for kernel_name, pd_name in (("kLogTextChunkBytes",
                                  "LOG_TEXT_CHUNK_BYTES"),
                                 ("kLogRecordChunks", "LOG_RECORD_CHUNKS")):
        k_value = kernel_value(hpp, kernel_name)
        s_value = pd_define(csrc, pd_name)
        if k_value != s_value or k_value is None:
            failures.append("%s mismatch: kernel=%r server=%r"
                            % (kernel_name, k_value, s_value))

    for label, kernel, server in (
            ("ops", kernel_enum(hpp, "LogSrvOp"),
             pd_enum(csrc, "log_srv_op_t", "LOG_OP_")),
            ("flags", kernel_flags(hpp),
             {name: value for name, value in
              ((n.replace("LOG_FLAG_", ""), pd_define(csrc, n))
               for n in re.findall(r"^#define\s+(LOG_FLAG_\w+)", csrc, re.M))})):
        if not kernel:
            failures.append("kernel %s enum not parsed" % label)
        for name, value in kernel.items():
            if server.get(name) != value:
                failures.append("%s %s mismatch: kernel=%d server=%r"
                                % (label, name, value, server.get(name)))

    size_pin = re.search(r"sizeof\(LogRpc\)\s*==\s*(\d+)", hpp)
    if not size_pin or int(size_pin.group(1)) != PINNED_SIZE:
        failures.append("kernel sizeof(LogRpc) pin != %d" % PINNED_SIZE)
    for field, offset in PINNED_OFFSETS.items():
        pin = re.search(r"__builtin_offsetof\(LogRpc,\s*%s\)\s*==\s*(\d+)"
                        % field, hpp)
        if not pin or int(pin.group(1)) != offset:
            failures.append("kernel %s offset pin != %d" % (field, offset))

    kernel_fields = struct_fields(hpp, "LogRpc")
    server_fields = struct_fields(csrc, "LogRpc")
    if kernel_fields != EXPECTED_FIELDS:
        failures.append("kernel struct field order %r != %r"
                        % (kernel_fields, EXPECTED_FIELDS))
    if server_fields != EXPECTED_FIELDS:
        failures.append("PD struct field order %r != %r"
                        % (server_fields, EXPECTED_FIELDS))

    if failures:
        for line in failures:
            print("log-srv wire parity: %s" % line)
        return 1
    print("log-srv wire parity PASSED: version=%d size=%d offsets=%s"
          % (k_version, PINNED_SIZE,
             ",".join("%s@%d" % (f, o) for f, o in PINNED_OFFSETS.items())))
    return 0


if __name__ == "__main__":
    sys.exit(main())
