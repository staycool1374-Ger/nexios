# Plan — #515 DEV remainder: make CONFIG_CAP_BROKER=1 TU compile+link
# (planner v1, 2026-12-01)

## Defects (both convict-by-reading; ON-build only, OFF builds never compile the TU)
1. Ambiguous policy_invalidate_all: fwd decl `void policy_invalidate_all();`
   sits INSIDE `namespace {}` (cap_broker.cpp:28-43) while the definition
   at :177 is at `kernel::cap_broker` scope. Calls (:99 epoch bump;
   dead-owner hook) see both entities => hard ambiguity error under
   -Werror with CONFIG_CAP_BROKER=1.
2. Wrong guard qualification at :213: `sync::SpinLockGuard<...>` —
   SpinLockGuard lives at GLOBAL scope (spinlock_guard.hpp has no
   namespace); `kernel::sync` has no such member. Sole misuse tree-wide;
   every other TU uses unqualified `SpinLockGuard<sync::SpinLock>`.

## Fix (2 hunks, cap_broker.cpp only; DELETE chosen over move — the header
# already declares it at cap_broker.hpp:97 under the same #if, always
# included when the body compiles; a move would duplicate)
1. Delete lines 41-43 verbatim (comment + anon decl). Post-edit anchors:
   def :174, guard :210, anon2 :293-320, namespaces :407-408, EOF 410.
   (No brace/namespace lines touched — whole-line deletion only.)
2. `sync::SpinLockGuard<sync::SpinLock>` -> `SpinLockGuard<sync::SpinLock>`
   (content-anchored; :213 -> :210 after hunk 1).
Self-checks pre-build: policy_invalidate_all exactly 2 hits (call+def);
SpinLockGuard exactly 1 hit; `sync::SpinLockGuard` 0 hits repo-wide; no
bare-prototype lines; diff stat = 1 file, 4 deletions, 1 insertion.

## Invariants
INV-1 entity unity (header decl, same #if, no overload set => ambiguity
cannot recur); INV-2 no brace motion; INV-3 guard identity (global
template on kernel::sync::SpinLock; plain not IRQ — supervisor task ctx,
lock-only seam per audit S-2); INV-4 lock ordering unchanged (fill lock
across tombstone recheck+select+publish; RPC stays outside, INV-S8);
INV-5 OFF byte-identity (hunks inside the #1 TU guard; empty TU when 0);
INV-6 no behavior change (declaration + qualification only; config gate,
not debug gate).

## Validation
check-style 0 (no new warnings). ON-build gate (twin builddirs, never
default dirs, no meson.options change):
meson setup build/meson-<arch>-capbroker --cross-file cross/<arch>-elf.txt
-Darch=<arch> "-Dconfig_defs=-DCONFIG_CAP_BROKER=1" (x86_64/aarch64/riscv64,
default debugtype so SUPERVISOR ON-branch also links) + meson compile -C.
Knob-effect proof per arch (configure|grep config_defs; nm -g object shows
cap_broker::policy_invalidate_all; artifacts exist: x86 ISO, aa64 ELF,
rv64 BIN). OFF regression: x86_64 ipc cap_broker 6/6 + structural nm/objdump
empty-object proof on default dir; supervisor x86_64 as companion.

## Risks
S1: wrong-entity binding (mit: INV-1 + grep counts + nm symbol).
S2: stale line numbers (mit: content-anchored edits + post-edit anchors +
stat shape). S2: residual ON errors in OTHER TUs (first-ever ON compile:
taskdefs/boot_sdf/supervisor/test TUs) => STOP, capture, report on #515,
do NOT widen diff, do NOT touch tests. S2: guard-type pick (mit: INV-3/4,
in-tree convention, S-2 audit decision). S2: twin-dir config drift (mit:
separate dirs, per-arch grep proof, OFF gate on unmodified default).
S3: nexios_config.h:1827-1832 comment claims "Default: 1 on DEBUG" but code
defaults 0 both builds (no -D anywhere) — SEPARATE docs follow-up, not
this patch. S3: removed comment's false dead-owner-hook claim dies with
it (accurate contract stays in cap_broker.hpp:96).
