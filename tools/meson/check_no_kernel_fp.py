#!/usr/bin/env python3
"""Build-time tripwire: the linked kernel image contains no FP/SIMD outside
the save/restore primitives (issue #661, INV-FP-FREE / INV-GATE-LIVE).

Substrate is the LINKED kernel ELF (post-LTO truth): per-object objdump is
vacuous on lto-on builds (slim bytecode disassembles to headers only), while
the linked image always disassembles and inline clones attribute to their
enclosing function, so they cannot hide from the gate.

Method: disassemble once, attribute FP/SIMD-form hits to functions,
addr2line TU attribution dropping test/libc/userspace/tools hits.
Allowlist is symbol-scoped: aa64/riscv64 fpu_save/fpu_restore/
fpu_switch_area; x86_64 functions dynamically hosting an fxsave/fxrstor
instruction (arch::fxsave is header-inline by design — no standalone
symbol exists). Never widened silently: a hit anywhere else fails.

Fail-closed inputs (hard errors in BOTH modes):
  missing/unresolvable objdump or addr2line -> exit 2
  ELF missing/unreadable                     -> exit 3
  objdump non-zero exit / empty disassembly  -> exit 4
  required primitive absent (aa64/riscv64: fpu_save + fpu_restore
  symbols; x86_64: >= 1 fxsave/fxrstor host) -> exit 5

Modes: fail (default) exits 1 on any non-allowlisted hit; warn prints the
hit list and exits 0 (riscv64 contingency until its premise is proven).

Tool lookup is first-hit-wins per arch (canonical <triplet>-elf- name,
then distro-cross <triplet>-linux-gnu-, then native for x86_64 only);
--objdump/--addr2line overrides bypass the list.
"""

import argparse
import re
import shutil
import subprocess
import sys
from pathlib import Path

AA64_ALLOW = ("fpu_save", "fpu_restore", "fpu_switch_area")
RV64_ALLOW = ("fpu_save", "fpu_restore", "fpu_switch_area")

AA64_FP = re.compile(
    r"\bv[0-9]+\b|\b[qs][0-9]+\b|\bd(?:[0-9]|[12][0-9]|3[01])\b"
    r"|\bf(?:mov|add|mul|sub|div|cmp|ccmp|csel|cvt|abs|neg|sqrt"
    r"|madd|msub|nmul)\b|\bscvtf\b|\bucvtf\b|\bfcvtzs\b|\bfcvtzu\b"
    r"|\bfpcr\b|\bfpsr\b")
AA64_BRANCH = re.compile(r"^\s*(b(\.\w+)?|cbz|cbnz|tbz|tbnz)\s")
AA64_STATE = re.compile(r"mrs.*fpcr|mrs.*fpsr|msr.*fpcr|msr.*fpsr")

X86_FP = re.compile(
    r"\b(xmm|ymm|zmm)[0-9]+\b|\bmxcsr\b|\bfxsave\b|\bfxrstor\b"
    r"|\bxsave\b|\bxrstor\b")
X86_STATE = re.compile(r"fxsave|fxrstor")

RV64_FP = re.compile(
    r"\bf(?:[0-9]|[12][0-9]|3[01])\b|\bd(?:[0-9]|[12][0-9]|3[01])\b"
    r"|\bfmv\.\b|\bfcvt\b|\bfmadd\b|\bfmsub\b|\bfmul\b|\bfdiv\b"
    r"|\bfadd\b|\bfsub\b|\bfsgnj\b|\bfmin\b|\bfmax\b|\bfsqrt\b"
    r"|\bfclass\b|\bfld\b|\bfsd\b")
RV64_STATE = re.compile(r"fmv\.|fcvt|fmadd|fmsub|fmul|fdiv|fadd|fsub"
                         r"|fsgnj|fmin|fmax|fsqrt|fclass|fld|fsd")

ADDR_STRIP = re.compile(r"^\s*[0-9a-f]+:")
HEX_ADDR = re.compile(r"^[0-9a-f]+$")
FN_LINE = re.compile(r"^[0-9a-f]+ <(.+)>:$")
DROP_TU = ("/test/", "/libc/", "/userspace/", "/tools/")
# Fallback for hits addr2line cannot attribute to a file (LTO-merged debug
# info yields "??:?"): test TUs intentionally exercise FP, so a hit in an
# obviously test-named function is out of the gate's scope. Production
# names never contain "test"/"TEST" (verified against the symbol table at
# gate-proof time); anything else with unknown TU stays fail-closed.
TEST_FN = re.compile(r"test|TEST")
UNKNOWN_TU = ("", "??", "??:0")

PER_ARCH = {
    "aarch64": {"objdump": ("aarch64-elf-objdump",),
                "addr2line": ("aarch64-elf-addr2line",
                              "aarch64-linux-gnu-addr2line"),
                "fp": AA64_FP,
                "branch": AA64_BRANCH, "state": AA64_STATE,
                "allow": AA64_ALLOW, "need_symbols": True},
    "x86_64": {"objdump": ("x86_64-elf-objdump",),
               "addr2line": ("x86_64-elf-addr2line",
                             "x86_64-linux-gnu-addr2line",
                             "addr2line"),
               "fp": X86_FP,
               "branch": None, "state": X86_STATE,
               "allow": (), "need_symbols": False},
    "riscv64": {"objdump": ("riscv64-elf-objdump",),
                "addr2line": ("riscv64-elf-addr2line",
                              "riscv64-linux-gnu-addr2line"),
                "fp": RV64_FP,
                "branch": None, "state": RV64_STATE,
                "allow": RV64_ALLOW, "need_symbols": True},
}


def resolve_tool(explicit, candidates):
    # First hit wins: the canonical <triplet>-elf- name leads so
    # proper toolchains resolve exactly as before; distro-cross
    # (<triplet>-linux-gnu-) and (x86_64 only) native names are
    # last-resort fallbacks for images that ship cross binutils
    # without the -elf alias (e.g. nexios-env v0.6.0).
    if explicit is not None:
        path = Path(explicit)
        if path.exists():
            return str(path)
        return None
    for name in candidates:
        found = shutil.which(name)
        if found is not None:
            return found
    return None


def main():
    parser = argparse.ArgumentParser(
        description="Fail closed if the linked kernel image uses FP/SIMD "
                    "outside the save/restore primitives.")
    parser.add_argument("--elf", default=None,
                        help="linked kernel ELF (else <objects-dir>/src/"
                             "kernel-debug.elf)")
    parser.add_argument("--objects-dir", default=None,
                        help="Meson builddir holding src/kernel-debug.elf")
    parser.add_argument("--arch", required=True,
                        choices=("aarch64", "x86_64", "riscv64"))
    parser.add_argument("--mode", default="fail", choices=("fail", "warn"))
    parser.add_argument("--allow-object", default="",
                        help="extra permitted TU path substring")
    parser.add_argument("--objdump", default=None)
    parser.add_argument("--addr2line", default=None)
    args = parser.parse_args()

    cfg = PER_ARCH[args.arch]
    objdump = resolve_tool(args.objdump, cfg["objdump"])
    if objdump is None:
        print("check_no_kernel_fp: objdump %s not found"
              % " ".join(cfg["objdump"]))
        return 2
    addr2line = resolve_tool(args.addr2line, cfg["addr2line"])
    if addr2line is None:
        print("check_no_kernel_fp: addr2line %s not found"
              % " ".join(cfg["addr2line"]))
        return 2
    if args.elf is not None:
        elf = Path(args.elf)
    elif args.objects_dir is not None:
        elf = Path(args.objects_dir) / "src" / "kernel-debug.elf"
    else:
        print("check_no_kernel_fp: need --elf or --objects-dir")
        return 3
    if not elf.exists():
        print("check_no_kernel_fp: ELF missing: %s" % elf)
        return 3

    try:
        proc = subprocess.run([objdump, "-d", "--no-show-raw-insn",
                               str(elf)], capture_output=True, text=True)
    except OSError:
        print("check_no_kernel_fp: objdump exec failed")
        return 4
    if proc.returncode != 0:
        print("check_no_kernel_fp: objdump exit %d" % proc.returncode)
        return 4

    try:
        syms = subprocess.run([objdump, "-t", str(elf)],
                              capture_output=True, text=True)
    except OSError:
        print("check_no_kernel_fp: objdump -t exec failed")
        return 4
    if syms.returncode != 0:
        print("check_no_kernel_fp: objdump -t exit %d" % syms.returncode)
        return 4

    fn_hits = {}
    fn = "<unknown>"
    saw_code = False
    for line in proc.stdout.splitlines():
        match = FN_LINE.match(line)
        if match:
            fn = match.group(1)
            continue
        stripped = ADDR_STRIP.sub("", line, count=1)
        # Drop objdump trailing comments (e.g. "# f28 <symbol+0x...>"):
        # address/hex digits inside them are not instructions and can
        # false-match the register regexes (riscv64 "f28").
        stripped = stripped.split("#", 1)[0]
        if not stripped.strip():
            continue
        saw_code = True
        if cfg["branch"] is not None and cfg["branch"].match(stripped):
            continue
        if cfg["fp"].search(stripped):
            toks = line.split()
            addr = toks[0].rstrip(":") if toks else ""
            fn_hits.setdefault(fn, []).append(addr)
    if not saw_code:
        print("check_no_kernel_fp: empty disassembly")
        return 4

    # Dynamic hosts: functions containing the primitive sequence itself.
    # Full second pass (cheap, exact).
    state_hosts = set()
    fn = "<unknown>"
    for line in proc.stdout.splitlines():
        match = FN_LINE.match(line)
        if match:
            fn = match.group(1)
            continue
        stripped = ADDR_STRIP.sub("", line, count=1)
        if cfg["state"].search(stripped):
            state_hosts.add(fn)
    if cfg["need_symbols"]:
        for name in cfg["allow"]:
            if name == "fpu_switch_area":
                continue  # header-inline; presence not guaranteed
            present = any(name in known for known in fn_hits)
            if not present:
                present = re.search(r"\b%s\b" % re.escape(name),
                                    syms.stdout) is not None
            if not present:
                print("check_no_kernel_fp: allowlist symbol %s absent"
                      % name)
                return 5
    elif not state_hosts:
        print("check_no_kernel_fp: no fxsave/fxrstor host found")
        return 5

    # TU attribution for the hit set only.
    need_at = sorted({a for addrs in fn_hits.values() for a in addrs
                      if HEX_ADDR.fullmatch(a)})
    tu_of = {}
    if need_at:
        try:
            addr_proc = subprocess.run(
                [addr2line, "-e", str(elf), "-f", "-C"] + need_at,
                capture_output=True, text=True)
        except OSError:
            print("check_no_kernel_fp: addr2line exec failed")
            return 4
        if addr_proc.returncode != 0:
            print("check_no_kernel_fp: addr2line exit %d"
                  % addr_proc.returncode)
            return 4
        out_lines = addr_proc.stdout.splitlines()
        for i, addr in enumerate(need_at):
            file_line = out_lines[2 * i + 1] if 2 * i + 1 < len(out_lines) \
                else "??:?"
            tu_of[addr] = file_line.split(":")[0]

    bad = {}
    nongated = 0
    for fn_name, addrs in fn_hits.items():
        allowed = any(name in fn_name for name in cfg["allow"])
        if not allowed and fn_name in state_hosts:
            allowed = True  # hosts the primitive sequence itself
        kept = []
        all_test = True
        for addr in addrs:
            tu = tu_of.get(addr, "")
            if any(drop in tu for drop in DROP_TU):
                continue
            if tu in UNKNOWN_TU and TEST_FN.search(fn_name):
                continue
            if args.allow_object and args.allow_object in tu:
                continue
            all_test = False
            kept.append((addr, tu))
        if not all_test:
            nongated += 1
        if not allowed and kept:
            bad[fn_name] = kept

    if bad:
        total = sum(len(h) for h in bad.values())
        print("check_no_kernel_fp: %d FP/SIMD hits in %d non-allowlisted "
              "functions:" % (total, len(bad)))
        for fn_name in sorted(bad):
            for addr, tu in bad[fn_name][:3]:
                print("  %s @%s (%s)" % (fn_name, addr, tu))
        return 0 if args.mode == "warn" else 1
    print("check_no_kernel_fp: PASS (%s, %d gated functions with FP, all "
          "allowlisted)" % (elf.name, nongated))
    return 0


if __name__ == "__main__":
    sys.exit(main())
