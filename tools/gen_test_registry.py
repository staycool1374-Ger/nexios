#!/usr/bin/env python3
"""Generate a static test registry header from C++ test files.

Scans a directory tree for .cpp files, extracts JARVIS_TEST() macro
invocations, and produces test_registry.gen.hpp with a static inline
array of TestMeta entries.

Pattern A (with metadata):
    JARVIS_TEST(name, "PRE: conds | POST: conds") { ... }

Pattern B (legacy, no metadata):
    JARVIS_TEST(name) { ... }
"""

import argparse
import ast
import os
import re
import sys
from pathlib import Path

RE_TEST = re.compile(
    r'JARVIS_TEST\s*\(\s*'
    r'(\w+)\s*'
    r'(?:,\s*"([^"]*)"\s*)?'
    r'\)',
    re.DOTALL,
)

RE_META = re.compile(
    r'PRE:\s*(.*?)\s*\|\s*POST:\s*(.*)',
    re.DOTALL,
)

DEFAULT_PRE = "none"
DEFAULT_POST = "none"


def parse_metadata(raw: str | None):
    if raw is None:
        return DEFAULT_PRE, DEFAULT_POST
    m = RE_META.search(raw)
    if m:
        return m.group(1).strip(), m.group(2).strip()
    return raw.strip(), DEFAULT_POST


def split_daemons(raw: str):
    if not raw or raw.strip().lower() == "none":
        return []
    return [d.strip() for d in raw.split(",") if d.strip()]


def strip_comments(text: str) -> str:
    """Remove C++ single-line comments (// ...) from the text.
    Multi-line comments (/* ... */) are preserved; JARVIS_TEST is
    never inside them in practice."""
    result: list[str] = []
    in_string = False
    in_char = False
    for line in text.splitlines(keepends=True):
        i = 0
        n = len(line)
        out = []
        while i < n:
            c = line[i]
            if c == '"' and not in_char:
                in_string = not in_string
            elif c == "'" and not in_string:
                in_char = not in_char
            if not in_string and not in_char and i + 1 < n:
                if c == '/' and line[i + 1] == '/':
                    # Skip the rest of the line but preserve newline
                    if line.endswith("\r\n"):
                        out.append("\r\n")
                    elif line.endswith("\n"):
                        out.append("\n")
                    break
            out.append(c)
            i += 1
        result.append("".join(out))
    return "".join(result)


# Known compile-time config macros and their default (non-zero) values.
# When the scanner encounters #if MACRO and MACRO is not in this map, it
# assumes the branch is taken (conservative: includes everything).
# Add entries here when a CONFIG_* macro gates test registration.
_CONFIG_TRUE = frozenset({
    # Add config macros that are 1 by default and gate test registration:
})

def _is_config_disabled(cond: str) -> bool:
    """Return True if `cond` is a known-disabled config conditional."""
    # Literal #if 0
    if cond == "0":
        return True
    # #if CONFIG_XXX where the config is 0 by default
    if cond.startswith("CONFIG_") or cond.startswith("!CONFIG_"):
        negated = cond.startswith("!")
        name = cond.lstrip("!")
        # If it's in _CONFIG_TRUE, it's enabled -> not disabled
        if name in _CONFIG_TRUE:
            return negated  # #if !ENABLED -> disabled, #if ENABLED -> not disabled
        # Not in the known-true set -> assume 0 by default
        return not negated  # #if UNKNOWN -> disabled, #if !UNKNOWN -> not disabled
    # Unknown condition — assume enabled (conservative)
    return False


# ---------------------------------------------------------------------------
# Architecture-aware preprocessing for the test registry scanner.
#
# The scanner must not emit tests whose registration lives inside a
# `#if defined(CONFIG_ARCH_*)` block for a *foreign* architecture: those test
# functions are not compiled on the target arch, so referencing them from the
# generated registry would produce undefined symbols at link time.
#
# Three per-level modes are tracked in a stack:
#   SCAN  — legacy passthrough; every nested branch is scanned (unknown
#           conditions are kept conservatively, matching the original tool).
#   DROP  — entered for legacy-disabled conditions (#if 0, unknown CONFIG_*).
#           The whole level is skipped and nested branches are NOT re-evaluated.
#   ARCH  — the condition is a pure architecture expression
#           (defined(CONFIG_ARCH_X), !defined(...), bare CONFIG_ARCH_X,
#           combined with && / ||).  It is evaluated against the target
#           architecture.  An `&&` chain whose *leftmost* arch term is false
#           for the target is treated as disabled (covers
#           `defined(CONFIG_ARCH_X86_64) && CONFIG_SMAP` without affecting
#           x86_64, where the term is true and falls through to legacy keep).
# ---------------------------------------------------------------------------
_ARCH_TERM_RE = re.compile(
    r'^(!)?\s*'
    r'(?:defined\s*\(\s*(CONFIG_ARCH_[A-Z0-9_]+)\s*\)'
    r'|(CONFIG_ARCH_[A-Z0-9_]+))'
    r'\s*$'
)

_ARCH_OP_RE = re.compile(r'\s*(&&|\|\|)\s*')


def _eval_arch_condition(cond: str, target_arch: str) -> tuple[bool, bool]:
    """Evaluate a preprocessor condition as a pure arch expression.

    Returns (is_arch_expr, result).  is_arch_expr is True only when every
    term in the expression is an arch macro reference (possibly negated),
    combined with && / ||.  For the compound `leftmost-arch-false && rest`
    case (rest is not a pure arch term) it returns (True, False) so the
    foreign-arch block is dropped without changing x86_64, where the leftmost
    term is true and the expression falls through to legacy handling.
    """
    own = "CONFIG_ARCH_" + target_arch.upper()
    parts = _ARCH_OP_RE.split(cond)
    ops = [p for p in parts if p in ("&&", "||")]
    terms = [p.strip() for p in parts if p not in ("&&", "||") and p.strip()]
    if not terms:
        return (False, False)

    # Try to parse every term as a pure arch macro reference.
    parsed: list[tuple[str, bool] | None] = []  # (name, negated) or None
    all_arch = True
    for t in terms:
        m = _ARCH_TERM_RE.match(t)
        if m is None:
            all_arch = False
            parsed.append(None)
        else:
            parsed.append((m.group(2) or m.group(3), bool(m.group(1))))
    if all_arch:
        # Pure arch boolean expression — evaluate it.  All entries are
        # guaranteed non-None here.
        arch_terms: list[tuple[str, bool]] = []
        for entry in parsed:
            assert entry is not None
            arch_terms.append(entry)
        result = (arch_terms[0][0] == own)
        if arch_terms[0][1]:
            result = not result
        for i, op in enumerate(ops):
            tv = (arch_terms[i + 1][0] == own)
            if arch_terms[i + 1][1]:
                tv = not tv
            result = (result and tv) if op == "&&" else (result or tv)
        return (True, result)

    # Not a pure arch expression.  Apply the leftmost-arch-false && rule:
    # an `&&` chain whose leftmost term is a (non-negated) arch macro of a
    # foreign architecture is disabled for the target.  This covers
    # `defined(CONFIG_ARCH_X86_64) && CONFIG_SMAP` (CONFIG_SMAP is 0 on
    # non-x86_64) without changing x86_64, where the leftmost term is true.
    if "||" not in cond:
        m = _ARCH_TERM_RE.match(terms[0])
        if m is not None and not bool(m.group(1)):
            name = m.group(2) or m.group(3)
            if name != own:
                return (True, False)
    return (False, False)


_DEBUG_DEFINED_RE = re.compile(
    r'defined\s*\(\s*CONFIG_DEBUG\s*\)|defined\s+CONFIG_DEBUG')


# ---------------------------------------------------------------------------
# Effective config macro evaluation (default header + Meson config_defs).
#
# Test registration guards use CONFIG_* expressions (`#if CONFIG_VFS_SRV`,
# `#if !(CONFIG_DRIVER_PD_SERIAL || CONFIG_DRIVER_PD_KBD)`, `==`/`!=`
# comparisons).  The registry must include exactly the tests the compiler
# sees: a guard that compiles a test out but stays in the registry becomes
# an undefined symbol at link (non-LTO release).  Values come from the
# default header (`src/kernel/nexios_config.h`, relative to the test dir)
# and are overridden by Meson `config_defs` (`-DCONFIG_X=V`).
# ---------------------------------------------------------------------------

_IDENT_RE = re.compile(r'\b[A-Za-z_][A-Za-z0-9_]*\b')
_SUFFIX_RE = re.compile(r'\b(0[xX][0-9a-fA-F]+|\d+)(?:[uUlL]+)\b')


def _clean_c_comment(text: str) -> str:
    text = re.sub(r'/\*.*?\*/', ' ', text, flags=re.S)
    text = re.sub(r'//[^\n]*', ' ', text)
    return text


def _parse_c_int(raw: str) -> int | None:
    v = raw.strip()
    if not v:
        return 0
    while v.startswith('(') and v.endswith(')'):
        inner = v[1:-1].strip()
        # only strip when the parens match as a pair
        depth = 0
        matched = True
        for i, ch in enumerate(v):
            if ch == '(':
                depth += 1
            elif ch == ')':
                depth -= 1
                if depth == 0 and i != len(v) - 1:
                    matched = False
                    break
        if not matched:
            break
        v = inner
    v = _SUFFIX_RE.sub(r'\1', v).strip()
    try:
        return int(v, 0)
    except ValueError:
        return None


def _eval_condition_exact(cond: str, values: dict[str, int],
                          defined: set[str]) -> tuple[bool, bool]:
    """Evaluate a C preprocessor condition exactly when it only references
    known config/arch macros and integer/boolean operators."""
    if not cond.strip():
        return (False, False)
    e = _clean_c_comment(cond).strip()

    def repl_defined(m: re.Match) -> str:
        if m.group(1) is not None:
            name = m.group(1)
        else:
            name = m.group(2)
        if not name.startswith('CONFIG_'):
            # Non-config/predefined macros (compiler builtins, has_include)
            # are unknown to this scanner: fail exact and use legacy fallback.
            raise ValueError(name)
        return '1' if name in defined else '0'

    try:
        e = re.sub(
            r'\bdefined\s*\(\s*([A-Za-z_][A-Za-z0-9_]*)\s*\)'
            r'|\bdefined\s+([A-Za-z_][A-Za-z0-9_]*)',
            repl_defined, e)
    except ValueError:
        return (False, False)

    # If the expression references unknown identifiers (not CONFIG_*), do
    # not guess — fall back to the legacy handling.
    def repl_ident(m: re.Match) -> str:
        name = m.group(0)
        if name in ('and', 'or', 'not'):
            return name
        if name.startswith('CONFIG_'):
            if name in defined and name in values:
                return str(values[name])
            if name in defined:
                return '1'
            return '0'
        raise ValueError(name)

    # Replace C logical operators first (avoid touching !=).
    e = e.replace('&&', ' and ').replace('||', ' or ')
    e = re.sub(r'!(?!=)', ' not ', e)
    e = _SUFFIX_RE.sub(r'\1', e)
    try:
        e = _IDENT_RE.sub(lambda m: repl_ident(m), e).strip()
    except ValueError:
        return (False, False)
    try:
        tree = ast.parse(e, mode='eval')
    except SyntaxError:
        return (False, False)
    allowed = (
        ast.Expression, ast.BoolOp, ast.And, ast.Or, ast.UnaryOp, ast.Not,
        ast.USub, ast.UAdd, ast.Invert, ast.BinOp, ast.Add, ast.Sub,
        ast.Mult, ast.FloorDiv, ast.Mod, ast.Pow, ast.BitAnd, ast.BitOr,
        ast.BitXor, ast.LShift, ast.RShift, ast.Compare, ast.Eq, ast.NotEq,
        ast.Lt, ast.LtE, ast.Gt, ast.GtE, ast.Constant, ast.Load,
    )
    for node in ast.walk(tree):
        if not isinstance(node, allowed):
            return (False, False)
        if isinstance(node, ast.Constant) and not isinstance(
                node.value, (int, bool)):
            return (False, False)
    try:
        result = eval(compile(tree, '<cond>', 'eval'), {'__builtins__': {}}, {})
    except Exception:
        return (False, False)
    if not isinstance(result, (bool, int)):
        return (False, False)
    return (True, bool(result))


def _eval_macro_value(raw: str, values: dict[str, int]) -> int:
    v = raw.strip()
    iv = _parse_c_int(v)
    if iv is not None:
        return iv
    # Macro alias or simple arithmetic expression over known macros.
    norm = _SUFFIX_RE.sub(r'\1', v)
    norm = _IDENT_RE.sub(
        lambda m: str(values.get(m.group(0), 0)), norm)
    try:
        tree = ast.parse(norm, mode='eval')
        for node in ast.walk(tree):
            if not isinstance(node, (
                    ast.Expression, ast.BinOp, ast.UnaryOp, ast.Constant,
                    ast.Add, ast.Sub, ast.Mult, ast.FloorDiv, ast.Mod,
                    ast.Pow, ast.BitAnd, ast.BitOr, ast.BitXor,
                    ast.LShift, ast.RShift, ast.USub, ast.UAdd, ast.Invert,
                    ast.Load)):
                return 0
        res = eval(compile(tree, '<macro>', 'eval'),
                   {'__builtins__': {}}, {})
        return int(res)
    except Exception:
        return 0


def load_config_macros(header_path: str, target_arch: str,
                       release: bool,
                       config_defs: list[str]) -> tuple[dict[str, int],
                                                         set[str]]:
    """Return (values, defined) for the effective config macro table."""
    values: dict[str, int] = {}
    defined: set[str] = set()
    arch_name = 'CONFIG_ARCH_' + target_arch.upper()
    values[arch_name] = 1
    defined.add(arch_name)
    if not release:
        values['CONFIG_DEBUG'] = 1
        defined.add('CONFIG_DEBUG')
    for raw in config_defs:
        d = raw.strip()
        if not d.startswith('-D'):
            continue
        body = d[2:]
        if '=' in body:
            name, val = body.split('=', 1)
            defined.add(name)
            values[name] = _eval_macro_value(val, values)
        else:
            defined.add(body)
            values[body] = 1
    hp = Path(header_path)
    if not hp.is_file():
        return values, defined
    try:
        text = _clean_c_comment(hp.read_text(encoding='utf-8',
                                             errors='replace'))
    except OSError:
        return values, defined
    stack: list[tuple[bool, bool, bool]] = []
    active = True
    raw_defs: dict[str, str] = {}
    for raw in _logical_directive_lines(text):
        line = raw.strip()
        if not line.startswith('#'):
            continue
        m = re.match(r'#\s*(\w+)(.*)$', line)
        if not m:
            continue
        directive = m.group(1)
        rest = m.group(2).strip()
        if directive == 'if':
            ok, val = _eval_condition_exact(rest, values, defined)
            cond = bool(val) if ok else True
            stack.append((active, cond, cond))
            active = active and cond
        elif directive == 'ifdef':
            name = rest.split()[0] if rest else ''
            cond = name in defined
            stack.append((active, cond, cond))
            active = active and cond
        elif directive == 'ifndef':
            name = rest.split()[0] if rest else ''
            cond = name not in defined
            stack.append((active, cond, cond))
            active = active and cond
        elif directive == 'elif':
            if not stack:
                continue
            parent, taken, _cur = stack.pop()
            if taken:
                stack.append((parent, True, False))
                active = False
            else:
                ok, val = _eval_condition_exact(rest, values, defined)
                cond = bool(val) if ok else True
                stack.append((parent, cond, cond))
                active = parent and cond
        elif directive == 'else':
            if not stack:
                continue
            parent, taken, _cur = stack.pop()
            cond = not taken
            stack.append((parent, True, cond))
            active = parent and cond
        elif directive == 'endif':
            if stack:
                parent, _taken, _cur = stack.pop()
                active = parent
        elif directive == 'undef' and active:
            name = rest.split()[0] if rest else ''
            if name:
                defined.discard(name)
                values.pop(name, None)
                raw_defs.pop(name, None)
        elif directive == 'define' and active:
            dm = re.match(r'([A-Za-z_][A-Za-z0-9_]*)(?:\s+(.*))?$', rest)
            if not dm:
                continue
            name = dm.group(1)
            if not name.startswith('CONFIG_') or name in defined:
                continue
            defined.add(name)
            raw_defs[name] = (dm.group(2) or '').strip()
    # Resolve alias/expression defaults after all raw definitions are known
    # (e.g. CONFIG_SHM_MGR_MAX_RINGS = CONFIG_CAP_MAX_FRAME_MAPS).
    for _ in range(8):
        changed = False
        for name, expr in raw_defs.items():
            val = _eval_macro_value(expr, values)
            if values.get(name) != val:
                values[name] = val
                changed = True
        if not changed:
            break
    return values, defined


def _eval_debug_condition(cond: str, target_arch: str,
                          release: bool) -> tuple[bool, bool]:
    """Evaluate a condition that references defined(CONFIG_DEBUG).

    Returns (is_evaluable, result).  Only simple &&/|| chains of arch terms
    and defined(CONFIG_DEBUG) are evaluated; anything else falls back to the
    legacy conservative keep.
    """
    if not _DEBUG_DEFINED_RE.search(cond):
        return (False, False)
    debug_defined = not release
    own = "CONFIG_ARCH_" + target_arch.upper()
    # Normalise defined(CONFIG_DEBUG) to a literal 0/1 term.
    norm = _DEBUG_DEFINED_RE.sub("1" if debug_defined else "0", cond)
    # Strip defined(...) wrappers for arch terms so the term parser below
    # sees plain macro names; reject any other parentheses conservatively.
    norm = re.sub(r'defined\s*\(\s*([A-Za-z0-9_]+)\s*\)', r'\1', norm)
    if "(" in norm or ")" in norm:
        return (False, False)
    parts = re.split(r'\s*(&&|\|\|)\s*', norm)
    ops = [p for p in parts if p in ("&&", "||")]
    terms = [p.strip() for p in parts if p not in ("&&", "||") and p.strip()]
    if not terms:
        return (False, False)
    vals: list[bool] = []
    for t in terms:
        neg = False
        if t.startswith("!"):
            neg = True
            t = t[1:].strip()
        if t in ("0", "1"):
            v = t == "1"
        else:
            m = _ARCH_TERM_RE.match(t)
            if m is not None:
                name = m.group(2) or m.group(3)
                v = (name == own)
                if m.group(1):
                    v = not v
            else:
                return (False, False)
        if neg:
            v = not v
        vals.append(v)
    result = vals[0]
    for i, op in enumerate(ops):
        result = (result and vals[i + 1]) if op == "&&" else (result or vals[i + 1])
    return (True, result)


def _logical_directive_lines(text: str):
    """Yield physical lines, joining backslash-continued preprocessor
    directives (#if/#elif chains) into one logical line."""
    rows = text.splitlines(keepends=True)
    i = 0
    while i < len(rows):
        line = rows[i]
        if line.lstrip().startswith('#'):
            while line.rstrip('\r\n').rstrip().endswith('\\') and \
                    i + 1 < len(rows):
                line = line.rstrip('\r\n').rstrip()[:-1] + ' ' + rows[i + 1]
                i += 1
        yield line
        i += 1


def strip_disabled_blocks(text: str, target_arch: str = "x86_64",
                          release: bool = False,
                          config_values: dict[str, int] | None = None,
                          config_defined: set[str] | None = None) -> str:
    """Remove disabled preprocessor blocks (#if 0, #if CONFIG_0, foreign-arch
    #if defined(CONFIG_ARCH_*) blocks, etc.) from C++ source.

    The per-level mode stack preserves the legacy conservative behavior for
    non-arch conditions (SCAN/DROP) while correctly evaluating pure arch
    expressions (ARCH) against `target_arch`.
    """
    result: list[str] = []
    # Stack of levels; each entry is (mode, active, taken):
    #   ("scan", True, True)   — legacy passthrough, content kept
    #   ("drop", False, True)  — disabled, content dropped, never re-scanned
    #   ("arch", active, taken) — evaluated expr; taken latches the first
    #                             true branch so later #elif/#else stay dead
    stack: list[tuple] = []
    for line in _logical_directive_lines(text):
        stripped = line.strip()
        if stripped.startswith("#if "):
            raw_cond = stripped[4:].strip()
            comment_pos = raw_cond.find("//")
            if comment_pos >= 0:
                raw_cond = raw_cond[:comment_pos].strip()
            if any(mode == "drop" for mode, _, _ in stack):
                stack.append(("drop", False, True))
                continue
            if config_values is not None:
                ok_exact, val_exact = _eval_condition_exact(
                    raw_cond, config_values, config_defined or set())
                if ok_exact:
                    stack.append(("arch", val_exact, val_exact))
                    continue
            # Build-type-aware CONFIG_DEBUG handling: release builds do not
            # define CONFIG_DEBUG, so `#if defined(CONFIG_DEBUG)` blocks must
            # not emit tests whose definitions are compiled out.
            is_dbg, dbg_val = _eval_debug_condition(raw_cond, target_arch,
                                                    release)
            if is_dbg:
                stack.append(("arch", dbg_val, dbg_val))
                continue
            # Legacy disabled check first (matches original tool).
            if _is_config_disabled(raw_cond):
                stack.append(("drop", False, True))
                continue
            is_arch, arch_val = _eval_arch_condition(raw_cond, target_arch)
            if is_arch:
                stack.append(("arch", arch_val, arch_val))
            else:
                stack.append(("scan", True, True))
            continue
        if stripped.startswith("#ifdef ") or stripped.startswith("#ifndef "):
            if any(mode == "drop" for mode, _, _ in stack):
                stack.append(("drop", False, True))
                continue
            # #ifdef CONFIG_ARCH_X is equivalent to the arch expression
            # defined(CONFIG_ARCH_X); #ifndef to !defined(...).  Treat them
            # as arch conditions when the macro is a CONFIG_ARCH_* macro.
            macro = stripped.split(None, 1)[1].strip()
            macro = _clean_c_comment(macro).strip()
            macro = macro.split()[0] if macro.split() else ''
            if config_values is not None and macro.startswith('CONFIG_'):
                is_defined = macro in (config_defined or set())
                cond = is_defined if stripped.startswith("#ifdef") \
                    else not is_defined
                stack.append(("arch", cond, cond))
                continue
            if macro == "CONFIG_DEBUG":
                is_defined = stripped.startswith("#ifdef")
                # Release has no CONFIG_DEBUG: #ifdef is dropped, #ifndef
                # is active.  Debug keeps the legacy SCAN behavior.
                if release:
                    stack.append(("arch", not is_defined, not is_defined))
                    continue
                stack.append(("scan", True, True))
                continue
            if macro.startswith("CONFIG_ARCH_"):
                is_defined = stripped.startswith("#ifdef")
                cond = ("defined(" + macro + ")" if is_defined
                        else "!defined(" + macro + ")")
                is_arch, arch_val = _eval_arch_condition(cond, target_arch)
                if is_arch:
                    stack.append(("arch", arch_val, arch_val))
                    continue
            stack.append(("scan", True, True))
            continue
        if stripped.startswith("#elif"):
            if not stack:
                continue
            if stack[-1][0] == "drop":
                continue
            if stack[-1][0] == "arch":
                if stack[-1][2]:
                    # A prior branch was taken — this #elif branch is dead.
                    stack[-1] = ("arch", False, True)
                else:
                    raw_elif = stripped.lstrip("#elif").strip()
                    comment_pos = raw_elif.find("//")
                    if comment_pos >= 0:
                        raw_elif = raw_elif[:comment_pos].strip()
                    ok_exact = False
                    if config_values is not None:
                        ok_exact, val_exact = _eval_condition_exact(
                            raw_elif, config_values, config_defined or set())
                    if ok_exact:
                        stack[-1] = ("arch", val_exact, val_exact)
                    else:
                        is_arch, arch_val = _eval_arch_condition(
                            raw_elif, target_arch)
                        if is_arch:
                            stack[-1] = ("arch", arch_val, arch_val)
                        else:
                            # Unknown arch expr in #elif — conservative keep.
                            stack[-1] = ("arch", True, True)
            # SCAN levels keep their pass-through behavior (#elif ignored).
            continue
        if stripped.startswith("#else"):
            if not stack:
                continue
            if stack[-1][0] == "arch":
                stack[-1] = ("arch", not stack[-1][2], True)
            elif stack[-1][0] == "drop":
                continue
            # SCAN levels keep pass-through.
            continue
        if stripped.startswith("#endif"):
            if stack:
                stack.pop()
            continue
        # Content line: emit unless an enclosing level suppresses it.
        if all((mode == "scan") or (mode == "arch" and active)
               for mode, active, _taken in stack):
            result.append(line)
    return "".join(result)


def scan_tests(root_dir: str, file_list: list[str] | None = None,
               target_arch: str = "x86_64", release: bool = False,
               config_values: dict[str, int] | None = None,
               config_defined: set[str] | None = None):
    tests = []
    sources: list[str] = []
    if file_list:
        for f in file_list:
            f = f.strip()
            if f and f.endswith(".cpp"):
                sources.append(f)
    else:
        for dirpath, _, filenames in os.walk(root_dir):
            for fn in filenames:
                if fn.endswith(".cpp"):
                    sources.append(os.path.join(dirpath, fn))

    for path in sources:
        if not os.path.exists(path):
            print(f"warning: {path} not found, skipping", file=sys.stderr)
            continue
        try:
            with open(path, "r", encoding="utf-8", errors="replace") as f:
                content = f.read()
        except OSError as e:
            print(f"error: cannot read {path}: {e}", file=sys.stderr)
            continue
        content = strip_comments(content)
        content = strip_disabled_blocks(content, target_arch, release,
                                        config_values, config_defined)
        for m in RE_TEST.finditer(content):
            name = m.group(1)
            meta_raw = m.group(2)
            pre, post = parse_metadata(meta_raw)
            tests.append((name, pre, post))
    return tests


def gen_setup(name: str, daemons: list[str]):
    if not daemons:
        return f"inline void setup_{name}() {{}}"
    calls = "\n        ".join(
        f'kernel::daemon::ensure_running("{d}");' for d in daemons
    )
    return f"inline void setup_{name}() {{\n        {calls}\n    }}"


def gen_teardown(name: str, daemons: list[str]):
    if not daemons:
        return f"inline void teardown_{name}() {{}}"
    calls = "\n        ".join(
        f'kernel::daemon::terminate("{d}");' for d in daemons
    )
    return f"inline void teardown_{name}() {{\n        {calls}\n    }}"


def generate(tests, output_path: str):
    lines = ["#pragma once"]

    for name, _, _ in tests:
        lines.append(f"void test_{name}();")
    lines.append("")

    for name, pre_raw, post_raw in tests:
        pre_daemons = split_daemons(pre_raw)
        post_daemons = split_daemons(post_raw)
        lines.append(gen_setup(name, pre_daemons))
        lines.append(gen_teardown(name, post_daemons))
    lines.append("")

    lines.append(
        "struct TestMeta {"
        " const char* name;"
        " const char* pre_conditions;"
        " const char* post_conditions;"
        " void (*test_func)();"
        " void (*setup_func)();"
        " void (*teardown_func)();"
        " };"
    )
    lines.append("")

    lines.append("inline const TestMeta generated_tests[] = {")
    for name, pre, post in tests:
        lines.append(
            f'  {{"{name}", "{pre}", "{post}",'
            f' &test_{name}, &setup_{name}, &teardown_{name}}},'
        )
    lines.append("};")
    lines.append("")

    lines.append(
        "inline constexpr size_t generated_tests_count = "
        "sizeof(generated_tests) / sizeof(TestMeta);"
    )
    lines.append("")

    content = "\n".join(lines) + "\n"
    try:
        with open(output_path, "w", encoding="utf-8") as f:
            f.write(content)
    except OSError as e:
        print(f"error: cannot write {output_path}: {e}", file=sys.stderr)
        sys.exit(1)
    print(f"generated {output_path}: {len(tests)} tests")


def main():
    ap = argparse.ArgumentParser(
        description="Generate a static test registry header from C++ test files."
    )
    ap.add_argument(
        "input_dir",
        help="Root directory to scan for .cpp files",
    )
    ap.add_argument(
        "output_file",
        help="Path for the generated header (e.g. test_registry.gen.hpp)",
    )
    ap.add_argument(
        "--file-list",
        help="Path to a file listing source files to scan (one per line). "
             "When set, only these files are scanned instead of walking input_dir.",
    )
    ap.add_argument(
        "--arch",
        default="x86_64",
        help="Target architecture (x86_64, aarch64, riscv64). Tests inside "
             "foreign-arch #if defined(CONFIG_ARCH_*) blocks are not emitted "
             "into the registry, since they are not compiled on this arch.",
    )
    ap.add_argument(
        "--release",
        action="store_true",
        help="Release build: CONFIG_DEBUG is not defined, so tests inside "
             "#if defined(CONFIG_DEBUG) / #ifdef CONFIG_DEBUG blocks are "
             "not emitted into the registry.",
    )
    ap.add_argument(
        "--config-def",
        action="append",
        default=[],
        help="Extra Meson config_defs override (e.g. -DCONFIG_VFS_SRV=0); "
             "defaults come from src/kernel/nexios_config.h relative to "
             "the test source directory.",
    )
    args = ap.parse_args()

    if not os.path.isdir(args.input_dir):
        print(f"error: input directory '{args.input_dir}' not found", file=sys.stderr)
        sys.exit(1)

    file_list = None
    if args.file_list:
        try:
            with open(args.file_list, "r") as f:
                file_list = [line for line in f if line.strip()]
        except OSError as e:
            print(f"error: cannot read file list '{args.file_list}': {e}",
                  file=sys.stderr)
            sys.exit(1)

    header = Path(args.input_dir).resolve().parent / 'nexios_config.h'
    config_values, config_defined = load_config_macros(
        str(header), args.arch, args.release, args.config_def)
    tests = scan_tests(args.input_dir, file_list, args.arch, args.release,
                       config_values, config_defined)
    tests.sort(key=lambda t: t[0])
    generate(tests, args.output_file)


if __name__ == "__main__":
    main()
