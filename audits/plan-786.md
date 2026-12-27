# PLAN: #786 — riscv64 deep_copy_user_pages leaks the cloned L0[0] kernel subtree

Scope: DEV lane, production only (`src/kernel/memory/vmm_teardown.cpp`). Branch main.
Fix the riscv64-only PMM +2 leak per fork/deep-copy: `clone_kernel_pml4()` allocates a
private L1 page and one L2 table page (both `PMM::alloc_user_page()`) for the kernel
L0[0] device/identity subtree; `deep_copy_user_pages()` then walks l0_idx 0..255 and
overwrites `dst[l0_idx]` with a newly allocated L1 table without releasing the old
destination subtree. x86_64/aarch64 need no code change: their `clone_kernel_pml4()`
clears user entries 0..255, so destination slots are empty before deep-copy (documented
arch-equivalent; verified by x86/aarch64 proc_elf PASS).

Retrieval artifacts (audit check 7):
- graphify query "VMM deep_copy_user_pages clone_kernel_pml4 riscv64 L0 subtree
  free_user_pages teardown": used — confirmed callers (TaskControlBlock::clone
  task.cpp:2529, test_pml4_clone, test_elf_loader, test_cap_mmio_user, arch aarch64 test),
  dst initialized only by clone_kernel_pml4, and teardown via free_user_pages; ignored
  unrelated VMM cap/pager nodes.
- obsidian search_vault(vault=jarvis, query="deep_copy_user_pages clone_kernel_pml4
  riscv64"): 0 matches (vault has no memory note); source read authoritative.
- Local evidence: `/tmp/fix3-riscv64-debug-proc_elf.log`: 7 failures in fork/deep-copy
  tests, each +2 PMM; `rerun_fork_child_private_copy` before=15006 after=15008;
  `fork_deep_copy_oom_reclaimed` before=15006 after=15010 (+4 for probe+child
  deep_copy calls, each leaking the clone_kernel_pml4 L0[0] L1+L2 pair).
- Code structure: boot.S L0[0] -> L1 (`_boot_pt_l2`) with 2 MiB device leaves and
  L1[0] -> L2 (`_boot_pt_l3_rtc`) 4 KiB RTC leaf; clone_kernel_pml4() riscv64 branch
  (vmm_clone.cpp:74-146) deep-copies that subtree into alloc_user_page L1 + L2;
  deep_copy_user_pages() riscv64 branch (vmm_teardown.cpp:383-412) allocates a new
  destination L1 and overwrites dst[l0_idx] without freeing the old subtree.

## AFFECTED FILES
- src/kernel/memory/vmm_teardown.cpp — riscv64 branch of `VMM::deep_copy_user_pages()`
  (lines ~383-412): before overwriting `dst[l0_idx]` (including the absent-src `dst=0`
  arm), release any existing destination subtree at that L0 slot: if the old dst entry
  is a present table whose L1 page is user-owned (`PMM::is_user_page`), walk its 512 L1
  entries; for each present non-leaf table whose L2 page is user-owned, free user-owned
  4 KiB leaves (`PMM::is_user_page(leaf)`), free the L2 table page, clear the L1 entry;
  then free the L1 page. Clear `dst[l0_idx] = 0` immediately after releasing the old
  subtree and before allocating/setting the new one, so an OOM return leaves no stale
  pointer for caller `free_user_pages()` to double-free. Skip absent entries, 1 GiB
  leaves, non-user-owned table pages, and kernel-owned leaves.
- src/kernel/memory/vmm_teardown.cpp line ceiling (563) is exact: keep the file
  <=563 lines by compacting added lines and trimming blank lines/comments elsewhere.

## INVARIANTS & CONCURRENCY BOUNDARIES
- INV-786-1 (no leak): every user-owned L1/L2 table page and user-owned 4 KiB leaf
  currently reachable through `dst[l0_idx]` is freed exactly once before the slot is
  replaced, restoring `clone_kernel_pml4`'s private L0[0] allocation symmetry. Kernel
  leaves/large blocks (shared mappings, not user-owned) are never freed.
- INV-786-2 (no double free): `dst[l0_idx]` is cleared immediately after releasing the
  old subtree; failure paths (`!dst_l1_phys`, `!dst_l2_phys`) leave `dst` consistent so
  the caller's `free_user_pages(dst)` + `free_page(dst)` frees only newly allocated
  frames. L1 entries whose L2 page is freed are cleared before freeing the L1 page.
- INV-786-3 (no live-AS impact): destination PML4 is a fresh clone not yet installed as
  active CR3/satp; no TLB flush needed (same as existing deep-copy table installs).
  No lock/IRQ boundary changes; PMM::free_page is the same call used by
  `free_user_pages`.
- INV-786-4 (ownership): only `PMM::is_user_page()` frames are freed (table frames
  from alloc_user_page and copied user data pages); kernel-owned RTC/ECAM/PLIC leaves
  are skipped by the ownership predicate. Arch parity: x86_64/aarch64 clone clears user
  entries 0..255 so dst L0 slots are absent (no old subtree); no change there.

## STEP-BY-STEP CHANGES
1. src/kernel/memory/vmm_teardown.cpp riscv64 `deep_copy_user_pages()` loop at
   `for (int l0_idx = 0; l0_idx < 256; ++l0_idx)`: insert old-destination release at top
   of loop:
   - save old = dst[l0_idx]; set dst[l0_idx] = 0;
   - if old present and non-leaf (no R|W|X), l1p = sv39_pte_phys(old); if
     PMM::is_user_page(l1p): walk l1[0..511]; for present non-leaf l2 table with
     PMM::is_user_page(l2p): walk l2[0..511], for present
     VMM::sv39_is_leaf(l2[j]) with PMM::is_user_page(sv39_pte_phys(l2[j])) free leaf;
     free l2p; l1[i]=0; after loop free l1p.
   - Then the existing absent-src branch only `continue;` (dst already 0).
2. Keep existing src leaf/table copy logic unchanged.
3. Remove blank/comment lines elsewhere in the same file to satisfy the 563-line
   footprint ceiling without changing semantics.
4. Run graphify update . after the edit.

## TEST STRATEGY
- Primary: `python3 tools/meson/qemu_test.py --arch riscv64 --build debug --class proc_elf
  --no-history` -> 117/117 PASS (7 fork tests from PMM +2/+4).
- Parity controls: x86_64 debug proc_elf (147/147) and aarch64 debug proc_elf (117/117);
  x86_64/aarch64 builds compile clean (no helper outside riscv64 guard, no unused code).
- Broader riscv64 control: `--class memory_vmm` and `--class process_lifecycle` if
  available (no regression in VMM/teardown); 3-arch release builds compile clean.
- Verify `validate_style.py` Errors 0, footprint gate OK, all six build dirs compile.

## SIL 3 / SAFETY RISKS
- [S1] Double-free/UAF on failure path: clearing dst[l0_idx] before allocation and
  clearing/consuming old entries before PMM::free_page prevents caller cleanup from
  revisiting freed table pages.
- [S1] Freeing shared kernel frames: ownership checks (`PMM::is_user_page` on L1/L2/leaf)
  skip kernel-owned device leaves and any kernel-owned table; kernel L0[0] identity/MMIO
  leaf mappings remain shared by value in `clone_kernel_pml4` for other slots.
- [S2] Arch drift: x86/aarch64 untouched and structurally have no pre-existing dst user
  slots; riscv64 change is guard-arched, verified by all three arch builds plus
  proc_elf controls.
- [S2] Footprint ceiling: compact implementation and trim blank lines to keep <=563
  without weakening logic.
