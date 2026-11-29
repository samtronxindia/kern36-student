# Project 5: Paging

ECE 3600 Operating Systems. Follows lectures L10-L12, *Paging, TLBs, Advanced Page
Tables* (OSTEP chapters 18, 19, 20).

This is a team project: work in pairs, on one solution. Each partner submits the same
`kernel/labs/lab5_paging.c` on Brightspace, with both names in a comment at the top of the file, and
both partners get the same grade. You may work alone if you prefer.

## Goals

- Translate a virtual address by hand through the real four-level page tables of a
  running kern36 process, and check your answer with `vtop`.
- Write that translation in C, as the MMU does it: `lab5_walk` (with 2 MiB and 1 GiB
  pages and the permission bits of every level).
- Create a mapping: `lab5_map` adds the missing page tables on the way.
- (Stretch) Write the demand-zero page-fault handler and run the whole system on it.

## Background: from the worksheets to four levels

On the address-translation worksheets the virtual address was split into a **VPN** and an
**offset**; the VPN indexed a **linear page table**, whose PTE held a valid bit, protection
bits and a **PFN**: `PA = (PFN << shift) | offset`. With a **two-level table** (OSTEP 20.3)
the VPN is split again: the top bits (`PDIndex`) select an entry of the page directory,
which gives the PFN of one page of the page table, and the next bits (`PTIndex`) select the
PTE inside it. A page of the page table is only allocated where something is mapped.

x86_64 does exactly this with **four** levels, because 48-bit addresses with 4 KiB pages
have a 36-bit VPN. Every table is one 4 KiB page of 512 eight-byte entries, so each level
uses 9 bits of the VPN:

```
 63    48 47      39 38      30 29      21 20      12 11         0
+--------+----------+----------+----------+----------+------------+
| copies | level 4  | level 3  | level 2  | level 1  |   offset   |
| of b47 | PML4 idx | PDPT idx |  PD idx  |  PT idx  |  (12 bits) |
+--------+----------+----------+----------+----------+------------+
```
CR3 holds the physical address of the level-4 table (the PML4). Each entry holds the
physical address of the next table (bits 51..12, `PTE_ADDR`) and flags: **P** (bit 0,
present = the worksheets' valid bit), **W** (1, writable), **U** (2, user may access), **PS**
(7, "page size": in a level-3 or level-2 entry it means *this entry maps a 1 GiB or 2 MiB
page directly*, there is no lower table) and **NX** (63, no-execute). The CPU checks the
permissions at every level; the most restrictive wins. Bits 63..48 of a virtual address
must equal bit 47 (a **canonical** address); kern36 uses the low half for user programs
and the high half (0xffff8...) for the kernel.

The kernel cannot use a physical address as a pointer. It sees all physical memory a
second time at `phys_to_virt(pa) = pa + 0xffff800000000000` (the **direct map**), and that
is how it reads a table. The helper `lab5_entry(table_pa, index)` does it for you.

## A worked example with real numbers

Boot kern36 (`make run`), log in and run `vtop` with no argument: it translates some of its
own addresses. Here is the heap buffer (your numbers will differ):

```
virtual address 0x0000000000412020  (malloc'ed memory: heap)
  split: PML4 index 0, PDPT index 0, PD index 2, PT index 18, offset 0x020
  level 4 PML4 table at phys 0xb97000    entry [  0] = 0x0000000000b98027  P W U A
  level 3 PDPT table at phys 0xb98000    entry [  0] = 0x0000000000b99027  P W U A
  level 2 PD   table at phys 0xb99000    entry [  2] = 0x0000000000b9a027  P W U A
  level 1 PT   table at phys 0xb9a000    entry [ 18] = 0x8000000000b89067  P W U A D NX
  => 4 KiB page at frame 0xb89000 + offset 0x20 = physical 0xb89020
     effective permissions: writable, user, no-execute
```
By hand: 0x412020 = binary `0100 0001 0010 0000 0010 0000`. Offset = low 12 bits = 0x020.
VPN = 0x412020 >> 12 = 0x412. PT index = 0x412 & 0x1FF = 0x12 = 18. PD index = (0x412 >> 9)
& 0x1FF = 2. PDPT and PML4 index = 0. Walk: CR3 = 0xb97000; entry 0 there is 0xb98027:
present (bit 0), next table at 0xb98027 & PTE_ADDR = 0xb98000. ... The PT entry
0x8000000000b89067: P=1, frame = 0xb89000 (NX is bit 63, not part of the address!),
so PA = 0xb89000 + 0x020. Now do the same for the stack variable and for the kernel address
`vtop` prints last: there the level-2 entry has PS set and maps a 2 MiB page, so the offset
is the low **21** bits of the address. `vtop ADDR` translates any address; `ptdump`
lists everything a process has mapped (`ptdump -k` adds the kernel half).

## What you write: `kernel/labs/lab5_paging.c` (the only file you edit)

The kernel never calls your code (it uses its own walk, compiled into `prebuilt/`); the
tests do. Every function has the lecture's pseudo-code above its `TODO`.

1. `lab5_index(va, level)`: the 9-bit index for level 4..1: `(va >> (12 + 9*(level-1))) & 0x1FF`.
2. `lab5_is_canonical(va)`: 1 if bits 63..47 are all 0 or all 1.
3. `lab5_walk(pml4, va, r)`: fill `struct lab5_result` (`kernel/include/kernel/lab5.h`):
   `LAB5_MAPPED` with the level of the leaf entry, the physical address and the effective
   `writable/user/executable`; or `LAB5_NOT_PRESENT` with the level whose entry has P = 0;
   or `LAB5_NOT_CANONICAL`. Read every entry with `*lab5_entry(table, index)`.
4. `lab5_map(pml4, va, pa, flags)`: the same walk, but a missing table is allocated with
   `lab5_alloc_table()`, cleared, and linked with `P|W|U` (no U for kernel addresses);
   a large page in the way returns -1; the leaf becomes `(pa & PTE_ADDR) | PTE_P | flags`.

## Running the tests

Inside kern36: `lab5test` runs all tests, `lab5test walk-user` one of them. The tests run
in the kernel and compare your answers with the reference on thousands of addresses: every
region of the test program (code, data, heap, stack, a far-away mapping, read-only and
`PROT_NONE` pages, copy-on-write pages after a fork), the kernel half (the direct map uses
2 MiB pages), hand-made tables with every special case, and non-canonical addresses. The
first mismatch is printed with the address split into indices, the four entries, the
expected and your result, and a hint. Your `lab5_map` only ever runs on scratch page tables,
then the test loads them into CR3 and reads and writes memory through your new mappings.
From the host: `make grade PROJECT=5` (about 10 s).

| Test | Points |
|---|---|
| `index`: lab5_index on 2000 addresses x 4 levels | 10 |
| `canonical` | 5 |
| `walk-user`: the test program's own address space | 25 |
| `walk-kernel`: kernel half, large pages | 15 |
| `walk-synthetic`: 1 GiB/2 MiB pages, permissions of all levels, P = 0 at each level, non-canonical | 20 |
| `map`: new tables, existing tables, replacing, large page in the way, out of memory, real accesses | 25 |
| Stretch: `fault` (unit test) and real programs with `pagefault=lab` | 10 + 10 bonus |

**Submit** `kernel/labs/lab5_paging.c`.

## Hints and common mistakes

- Mask the index with `0x1FF` and the table address with `PTE_ADDR` (bit 63 is NX).
- Check P before anything else in an entry. An entry with P = 0 may still contain an address.
- PS only means "large page" at levels 3 and 2. For a 2 MiB page the frame is
  `entry & PTE_ADDR & ~(2 MiB - 1)` and the offset is `va & (2 MiB - 1)`. The mask matters:
  bit 12 of a large-page entry is the PAT bit (a memory-type bit), and `walk-synthetic`
  has 2 MiB and 1 GiB entries with it set.
- Permissions: start with writable = user = executable = 1 and clear them at every level.
- `lab5_map`: clear a new table before linking it (a new page holds garbage, which would
  look like present entries); allocate only when the entry is not present.
- Use `lab5_entry()` for every table access: in the tests it catches a wrong table address
  and tells you, where a raw pointer would read or write random memory.

## Stretch (bonus 20): demand-zero paging

`lab5_page_fault(as, va, access)` is the page-fault handler for missing pages (OSTEP
Figure 21.3 without swapping): find the region with `vm_find`, refuse (return `-EFAULT`,
which becomes SIGSEGV) if there is none or its protection forbids the access, otherwise
allocate a page with `lab5_alloc_user_page()`, clear it, map it with
`vm_prot_to_pte(v->prot)`, count it (`as->rss_pages++`) and `invlpg`. Boot with
`make run CMDLINE="pagefault=lab"`: now every page of every program (stack, heap, bss)
arrives through your function. `lab5fault` checks it (one fault per new page, zero-filled,
SIGSEGV where it must, fork still works, 32 MiB `memhog`); `lab5test fault` is a unit test.
If your handler refuses a valid fault before it has handled a single one (the starter code
does: it returns -EFAULT), no program could start; the kernel then says so once and goes
back to its own handler, so the boot does not hang (the grader reports the `pagefault=lab`
test as "not run").
