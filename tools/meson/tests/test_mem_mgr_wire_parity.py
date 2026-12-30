#!/usr/bin/env python3
"""Kernel/server mem-mgr wire parity (issue #49 WP2 Stage A).

Usage:
    python3 tools/meson/tests/test_mem_mgr_wire_parity.py [<builddir> <arch>]

Pins the kernel header (`boot_sdf.hpp`) against the userspace PD
(`userspace/mem-mgr-pd.c`) and `userspace/driver_pd.h`: MemRpc 48 B,
MemMapEntry 32 B, DriverCapDesc 56 B, op/error numbers, SDF row tags/kind.
"""

import re
import sys
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent.parent.parent
KERNEL_HPP = REPO / "src" / "kernel" / "task" / "boot_sdf.hpp"
DRIVER_HPP = REPO / "src" / "kernel" / "ipc" / "driver_client.hpp"
USER_PD_H = REPO / "userspace" / "driver_pd.h"
USER_PD_C = REPO / "userspace" / "mem-mgr-pd.c"

TYPE_SIZE = {
    "uint8_t": 1, "int8_t": 1, "uint16_t": 2, "int16_t": 2,
    "uint32_t": 4, "int32_t": 4, "uint64_t": 8, "int64_t": 8,
}


def kernel_enum(text, name):
    body = re.search(r"enum(?:\s+class)?\s+%s\s*(?::\s*\w+\s*)?\{(.*?)\};" % name,
                     text, re.S)
    if not body:
        return {}
    return {key: int(value) for key, value in
            re.findall(r"(\w+)\s*=\s*(\d+)", body.group(1))}


def pd_defines(text, prefix):
    return {name: int(value) for name, value in
            re.findall(r"^#define\s+%s(\w+)\s+(\d+)[uUlL]*\s*$" % prefix,
                       text, re.M)}


def kernel_value(text, name):
    match = re.search(
        r"inline\s+constexpr\s+\w+\s+%s\s*=\s*([^;]+);" % name, text)
    return match.group(1).strip() if match else None


def struct_fields(text, name):
    body = re.search(r"struct\s+%s\s*\{(.*?)\}\s*;" % name, text, re.S)
    if not body:
        return None
    return [(t, n) for t, n in re.findall(
        r"\b(uint8_t|int8_t|uint16_t|int16_t|uint32_t|int32_t|"
        r"uint64_t|int64_t)\s+(\w+)\b", body.group(1))]


def layout(fields):
    off = 0
    max_align = 1
    offsets = {}
    for typ, name in fields:
        size = TYPE_SIZE[typ]
        align = size
        max_align = max(max_align, align)
        off = (off + align - 1) // align * align
        offsets[name] = off
        off += size
    total = (off + max_align - 1) // max_align * max_align
    return total, offsets


def main():
    failures = []
    hpp = KERNEL_HPP.read_text()
    drv_hpp = DRIVER_HPP.read_text()
    pd_h = USER_PD_H.read_text()
    pd_c = USER_PD_C.read_text()

    # MemRpc layout (kernel vs PD).
    k_rpc = struct_fields(hpp, "MemRpc")
    p_rpc = struct_fields(pd_c, "MemRpc")
    expected_rpc = ["op", "flags", "pages", "epoch", "owner_id",
                    "owner_gen", "handle", "phys", "arg", "status",
                    "obj_kind", "rsvd"]
    if [n for _, n in (k_rpc or [])] != expected_rpc:
        failures.append("kernel MemRpc field order mismatch")
    if [n for _, n in (p_rpc or [])] != expected_rpc:
        failures.append("PD MemRpc field order mismatch")
    for label, fields in (("kernel", k_rpc), ("PD", p_rpc)):
        if fields:
            size, offs = layout(fields)
            if size != 48:
                failures.append("%s MemRpc size %d != 48" % (label, size))
            if offs.get("epoch") != 4 or offs.get("handle") != 16 or \
                    offs.get("arg") != 32 or offs.get("status") != 40:
                failures.append("%s MemRpc offset pin mismatch: %r"
                                % (label, offs))
    if "sizeof(MemRpc) == 48" not in hpp:
        failures.append("kernel sizeof(MemRpc) == 48 pin missing")
    if "sizeof(MemMapEntry) == 32" not in hpp:
        failures.append("kernel sizeof(MemMapEntry) == 32 pin missing")

    # MemMapEntry layout.
    for label, fields in (("kernel", struct_fields(hpp, "MemMapEntry")),
                          ("PD", struct_fields(pd_c, "MemMapEntry"))):
        if not fields:
            failures.append("%s MemMapEntry not parsed" % label)
            continue
        size, _ = layout(fields)
        if size != 32:
            failures.append("%s MemMapEntry size %d != 32" % (label, size))
    if [n for _, n in (struct_fields(pd_c, "MemMapEntry") or [])] != \
            ["phys", "pages", "handle", "slot", "gen"]:
        failures.append("PD MemMapEntry field order mismatch")

    # DriverCapDesc layout (kernel vs userspace driver_pd.h).
    k_desc = struct_fields(drv_hpp, "DriverCapDesc")
    u_desc = struct_fields(pd_h, "DriverCapDesc")
    if [n for _, n in (k_desc or [])] != [n for _, n in (u_desc or [])]:
        failures.append("DriverCapDesc field order mismatch")
    for label, fields in (("kernel", k_desc), ("PD", u_desc)):
        if fields:
            size, _ = layout(fields)
            if size != 56:
                failures.append("%s DriverCapDesc size %d != 56"
                                % (label, size))

    # Ops.
    k_ops = kernel_enum(hpp, "MemRpcOp")
    p_ops = pd_defines(pd_c, "MEM_OP_")
    if not k_ops or not p_ops:
        failures.append("MemRpcOp parse failure (kernel=%r pd=%r)"
                        % (k_ops, p_ops))
    for name, val in k_ops.items():
        if p_ops.get(name) != val:
            failures.append("op %s mismatch: kernel=%d pd=%r"
                            % (name, val, p_ops.get(name)))

    # Errors.
    k_err = kernel_enum(hpp, "MemMgrError")
    p_err = pd_defines(pd_c, "MEM_ERR_")
    if not k_err or not p_err:
        failures.append("MemMgrError parse failure (kernel=%r pd=%r)"
                        % (k_err, p_err))
    for name, val in k_err.items():
        short = name.replace("MEM_ERR_", "", 1)
        if p_err.get(short) != val:
            failures.append("error %s mismatch: kernel=%d pd=%r"
                            % (name, val, p_err.get(short)))

    # Cap tags/kind (kernel enum vs userspace driver_pd.h).
    k_tags = kernel_enum(hpp, "CapTag")
    u_tags = kernel_enum(pd_h, "drv_cap_tag")
    for name, val in k_tags.items():
        if u_tags.get("DRV_CAP_TAG_" + name) != val:
            failures.append("tag %s mismatch: kernel=%d pd=%r"
                            % (name, val,
                               u_tags.get("DRV_CAP_TAG_" + name)))
    k_kinds = kernel_enum(hpp, "CapKind")
    u_kinds = pd_defines(pd_h, "DRV_CAP_KIND_")
    for name, val in k_kinds.items():
        if u_kinds.get(name) != val:
            failures.append("kind %s mismatch: kernel=%d pd=%r"
                            % (name, val, u_kinds.get(name)))

    # Map magic/stride and badge pins.
    if kernel_value(hpp, "kMemMapMagic") != "0x4D454D51u":
        failures.append("kMemMapMagic pin mismatch")
    if "MEM_MAP_MAGIC 0x4D454D51UL" not in pd_c:
        failures.append("PD MEM_MAP_MAGIC pin mismatch")
    if kernel_value(hpp, "kMemMgrDoorbellBadge") != "0x4D01u" or \
            kernel_value(hpp, "kMemMgrPressureBadge") != "0x4D02u":
        failures.append("mem-mgr endpoint badge pin mismatch")

    if failures:
        for line in failures:
            print("mem-mgr wire parity: %s" % line)
        return 1
    print("mem-mgr wire parity PASSED: MemRpc=48 MemMapEntry=32 "
          "DriverCapDesc=56 tags=0..31")
    return 0


if __name__ == "__main__":
    sys.exit(main())
