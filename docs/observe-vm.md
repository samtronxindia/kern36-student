# Observing virtual memory: a lecture guide

kern36 can show, on the running system, what OSTEP's virtual-memory chapters describe:
every page fault and the kernel's decision about it, the translation of an address level
by level, copy-on-write after fork, the stack growing, physical memory filling up, and the
C library's allocator splitting and coalescing blocks. Every output below was captured on
kern36 under QEMU (512 MiB, `make run`), as root, unless it says otherwise.

| Program | What it shows | OSTEP |
|---|---|---|
| `pagewatch CMD` | every page fault of CMD as the kernel resolves it; mmap/brk/fork/exec/exit; `-w` the translation level by level; `-m` the address-space map | 13, 18-21, 23 |
| `memwatch` | physical memory over time: free frames, user pages, page tables, kernel heap, faults per second, per-process resident pages | 18, 21 |
| `mallocwatch CMD` | the malloc heap drawn after every malloc/free: splitting, coalescing, the free list, heap growth, fragmentation | 17 |
| `vtop`, `ptdump` (lab 5 tools, already there) | translate one address; list a process's mappings | 18, 20 |

The demonstration programs are in `user/demo/` (`vm-*.c`, `alloc-*.c`); each starts with a
comment saying what it shows, the OSTEP chapter, what to run it under and what to point
at. Manual pages: pagewatch(1), memwatch(1), mallocwatch(1); the events: k36_trace_ctl(2)
and `user/include/k36_trace.h`.

Contents: 1 how it works - 2 address translation - 3 segmentation - 4 paging and multi-level
page tables - 5 TLBs - 6 demand paging - 7 copy-on-write - 8 segmentation faults - 9 what
kern36 does not do - 10 free-space management - 11 physical memory - 12 lab 5 - 13 the
cost - 14 reference - 15 tests and limits.

## 1. How it works

The kernel's tracing facility (docs/tracing.md) records events into a ring buffer that one
tracer at a time reads. pagewatch asks for ten event kinds of its own (32-41, mask bits
`K36TR_M_VM` 0x0400 and `K36TR_M_ALLOC` 0x0800). The CPU's view of a page fault was already
there: the EXCEPTION event (vector 14, the error code, CR2), which `ktrace -k fault` shows.
What pagewatch adds is the **kernel's decision**: which region the address is in, what the
kernel did, which frame it used. All of it is recorded in `kernel/mm/vm_trace.c`, which looks
at the state before and after; nothing there takes a decision about memory.

| Event | Recorded where | |
|---|---|---|
| VM_FAULT, VM_WALK, VM_PTALLOC | `vm_fault` (kernel/mm/vm.c) -> `trace_vm_fault` | after the fault is resolved |
| VM_MAP | `sys_brk/mmap/munmap/mprotect/madvise` (kernel/syscall/sys_mm.c) -> `trace_vm_map` | after the call |
| VM_FORK, VM_TLB (full) | `do_fork` (kernel/proc/proc.c), right after `as_clone` | |
| VM_EXEC, VM_REGION | `exec_commit` (kernel/proc/exec.c), after the new name is set | |
| VM_RELEASE | `do_exit` and `exec_commit`: `trace_vm_release` frees the address space and counts | |
| VM_REGION (attach) | `k36_trace_ctl` START with a pid, and ATTACH (kernel/trace/trace.c) | |
| VM_FRAMES (`-a`) | with each of the above | |

**The page tables are never walked by the viewer.** VM_WALK is filled by the kernel's
*reference* walk, `lab5_ref_translate` (kernel/labs/lab5_ref.c), the same function behind the
`vtop` command and the `k36_vtop` system call; in the student tree it is a prebuilt object.
pagewatch only prints what the event holds.

## 2. Address translation (OSTEP 15, 18)

First the familiar view, `vtop` (lab 5), which translates a few of its own addresses:

    virtual address 0x0000000000413020  (malloc'ed memory: heap)
      split: PML4 index 0, PDPT index 0, PD index 2, PT index 19, offset 0x020
      level 4 PML4 table at phys 0x2c97000   entry [  0] = 0x0000000002c98027  P W U A
      level 3 PDPT table at phys 0x2c98000   entry [  0] = 0x0000000002c99027  P W U A
      level 2 PD   table at phys 0x2c99000   entry [  2] = 0x0000000002c9a027  P W U A
      level 1 PT   table at phys 0x2c9a000   entry [ 19] = 0x8000000002c8a067  P W U A D NX
      => 4 KiB page at frame 0x2c8a000 + offset 0x20 = physical 0x2c8a020
         effective permissions: writable, user, no-execute

Then the same steps for a page **the moment it comes into existence**:
`pagewatch -w vm-demand-zero 1` (vm-demand-zero maps one page and writes to it):

    [   1.131] vm-demand-zero(21)  mmap(4 KiB, PROT_READ|PROT_WRITE, MAP_PRIVATE) = 0x7ffeffffe000: new mmap region 0x7ffeffffe000-0x7ffefffff000, 1 page, none present yet
    [   1.132] vm-demand-zero(21)  #1 page fault: write to 0x7ffeffffe000 (mmap rw-) -> demand-zero: new zeroed frame 0xa51000, +2 page-table pages
    translation of 0x00007ffeffffe000 after the fault
      split: PML4 index 255, PDPT index 507, PD index 511, PT index 510, offset 0x000
      level 4 PML4 table at phys 0xa36000    entry [255] = 0x0000000000a4b027  P W U A
      level 3 PDPT table at phys 0xa4b000    entry [507] = 0x0000000000a4f007  P W U
      level 2 PD   table at phys 0xa4f000    entry [511] = 0x0000000000a50007  P W U
      level 1 PT   table at phys 0xa50000    entry [510] = 0x8000000000a51007  P W U NX
      => 4 KiB page at frame 0xa51000 + offset 0x0 = physical 0xa51000; writable, user, no-execute
    [   1.132] vm-demand-zero(21)  new page-table pages: a page directory and a page table, covering 0x7ffec0000000-0x7fff00000000 (1 GiB); this process now has 9 page-table pages

What to point at:
- The worksheet steps with real numbers: VPN = address >> 12, split into four 9-bit
  indexes; each entry's address bits name the next table; the last one names the frame.
- The frame in the walk (0xa51000) is the frame the fault line says the kernel just took.
- Bits: the level-3 and level-2 entries have no A (accessed) bit yet: the CPU sets A when
  it *uses* an entry, and the walk was recorded before the faulting instruction was retried.
  Compare with vtop's entries, which were used long ago (A, and D = dirty, on written pages).
- The leaf has NX (bit 63): data is not executable. The upper levels are permissive (P W U);
  the leaf decides (lab 5 handout, "the most restrictive wins").

**Relation to the browser simulators.** The address-translation and paging simulators
ask students to split an address and follow a (small, linear or two-level) table by hand.
`vtop` and `pagewatch -w` are the same exercise on the real four-level tables of a running
process: give the address from a pagewatch line, ask for the indexes, then show the walk.

## 3. Segmentation (OSTEP 16): what little there is

x86-64 in long mode keeps segment registers but ignores their base and limit for CS, DS,
ES and SS: every segment starts at 0 and covers the whole address space ("flat"). kern36's
GDT (kernel/arch/x86_64/cpu.c) has the null descriptor, kernel code and data, user code and
data and the TSS; the segments' only job is the privilege level (CS & 3 is ring 0 or 3,
docs/tracing.md section 1). The two exceptions are FS and GS, whose bases are set through
MSRs: a program's thread-local storage pointer lives in the FS base (`arch_prctl`,
kernel/syscall/sys_mm.c), and the kernel switches it per process. There is **no**
base-and-bounds translation and no segmentation fault in the hardware sense: "Segmentation
fault" on kern36, as on Linux, is SIGSEGV from a *page* fault (section 8).

What plays the role of segments is the list of **regions** (VMAs) in each address space:
code, data, heap, stack, mmap areas, each with a start, an end and permissions, which is
exactly what the segmentation simulator draws (base, bound, protection, growth direction for
the stack). The difference: here a region only says what is *allowed*; the page tables say
what is *present*. pagewatch prints the regions at exec; `pagewatch -m` draws them.

## 4. Paging and multi-level page tables (OSTEP 18, 20)

`pagewatch /usr/demo/vm-sparse` maps half of the free memory (240 MiB here) and touches one page every
16 MiB:

    vm-sparse: after mmap: virtual size 245968 KiB, resident 72 KiB
    vm-sparse: after touching: virtual size 245968 KiB, resident 132 KiB
    [   3.118] vm-sparse(42)  mmap(240 MiB, PROT_READ|PROT_WRITE, MAP_PRIVATE) = 0x7ffef0fff000: new mmap region 0x7ffef0fff000-0x7ffefffff000, 61440 pages, none present yet
    [   3.118] vm-sparse(42)  #1 page fault: write to 0x7ffef0fff000 (mmap rw-) -> demand-zero: new zeroed frame 0x1fd1000, +2 page-table pages
    [   3.118] vm-sparse(42)  new page-table pages: a page directory and a page table, covering 0x7ffec0000000-0x7fff00000000 (1 GiB); this process now has 9 page-table pages
    [   3.118] vm-sparse(42)  #2 page fault: write to 0x7ffef1fff000 (mmap rw-) -> demand-zero: new zeroed frame 0x1fd3000, +1 page-table page
    [   3.118] vm-sparse(42)  new page-table page: a page table (level 1), covering 0x7ffef1e00000-0x7ffef2000000 (2 MiB); this process now has 10 page-table pages
    ...
    vm-sparse(42) exited: 15 faults (15 demand-zero, ...); resident 33 pages; 0 frames copied
    [   3.119] vm-sparse(42)  exit: address space freed: 33 frames back to the free pool, 23 page-table pages freed

What to point at:
- 240 MiB of virtual memory, 132 KiB resident: a linear page table for this process would
  need 61440 entries just for this region (480 KiB); the four-level tree needs 23 pages.
- One page table covers 2 MiB (512 entries x 4 KiB): touches 16 MiB apart each need their
  own (`+1 page-table page`), while the 64 pages of vm-demand-zero below share one.
- The first fault in a new 1 GiB area also needs a page directory (`+2`).
- `memwatch` shows the page-table frames of the whole system (column PT_KIB).

## 5. TLBs (OSTEP 19): what is observable, what is not

kern36 runs on the x86-64 TLB without PCIDs: loading CR3 throws away every TLB entry that
is not marked global (kernel pages are global, user pages are not). The kernel invalidates
entries at identifiable points, and pagewatch shows them:
- **invlpg** after changing one page-table entry of the running process (unmap, mprotect,
  madvise, copy-on-write); `pagewatch -v /usr/demo/vm-mmap`:

        [   2.373] vm-mmap(35)  munmap(0x7ffeffffb000, 16 KiB) = 0: 4 present pages unmapped, 4 frames back to the free pool, 4 TLB entries invalidated; resident 22 -> 18 pages; free frames 124925
        [   2.373] vm-mmap(35)  TLB: invlpg for 4 pages in 0x7ffeffffb000-0x7ffefffff000

- **a full flush** at fork (the parent's writable pages became read-only, so their cached
  writable translations must go):

        [   2.374] vm-mmap(35)  TLB: CR3 reloaded, every non-global TLB entry is gone (fork made the parent's pages read-only)

- **a CR3 load at every switch to another address space** (`as_switch`, called from
  `sched_switch`): every context switch between two processes empties the user TLB. This
  one is not a separate event: every CTXSW in `ktrace -k switch` between two processes is
  one.

**Not observable:** TLB hits and misses. The hardware has no counter kern36 reads (and
QEMU's software TLB is not the guest's). The only visible effect is time: `vm-locality`
sums a 2-D array of ROWS x 1024 ints (one page per row) row by row and column by column:

    vm-locality: row-major    512 pages: 512 page faults, 5 ms
    vm-locality: column-major 512 pages: 512 page faults, 22 ms
    vm-locality: row-major    2048 pages: 2048 page faults, 28 ms
    vm-locality: column-major 2048 pages: 2048 page faults, 49 ms

The fault counts are equal (each page faults once, whatever the order: section 9); the
column-major sum touches a different page at every access, so it needs a different TLB
entry (and cache line) every time. Under QEMU without KVM the times are emulation times;
the ratio, not the numbers, is the point.

## 6. Demand paging (OSTEP 21)

`pagewatch /usr/demo/vm-demand-zero 8`:

    [   0.880] vm-demand-zero(19)  exec /vtest/vm-demand-zero: new address space, 5 regions, 18 pages present, entry 0x407c48, heap starts at 0x414000, stack 0x7ffffffdf000-0x7ffffffff000
                 region 1 of 5: 0x400000-0x401000 data   r-- 4 KiB, 1 of 1 page present
                 region 2 of 5: 0x401000-0x40b000 code   r-x 40 KiB, 10 of 10 pages present
                 region 3 of 5: 0x40b000-0x410000 data   r-- 20 KiB, 5 of 5 pages present
                 region 4 of 5: 0x410000-0x414000 data   rw- 16 KiB, 1 of 4 pages present
                 region 5 of 5: 0x7ffffffdf000-0x7ffffffff000 stack  rw- 128 KiB, 1 of 32 pages present
    [   0.880] vm-demand-zero(19)  mmap(32 KiB, PROT_READ|PROT_WRITE, MAP_PRIVATE) = 0x7ffeffff7000: new mmap region 0x7ffeffff7000-0x7ffefffff000, 8 pages, none present yet
    [   0.883] vm-demand-zero(19)  #1 page fault: write to 0x7ffeffff7000 (mmap rw-) -> demand-zero: new zeroed frame 0xa10000, +2 page-table pages
    [   0.883] vm-demand-zero(19)  new page-table pages: a page directory and a page table, covering 0x7ffec0000000-0x7fff00000000 (1 GiB); this process now has 9 page-table pages
    [   0.883] vm-demand-zero(19)  #2 page fault: write to 0x7ffeffff8000 (mmap rw-) -> demand-zero: new zeroed frame 0xa11000
    ...
    [   0.883] vm-demand-zero(19)  #8 page fault: write to 0x7ffeffffe000 (mmap rw-) -> demand-zero: new zeroed frame 0xa17000
    vm-demand-zero(19) exited: 8 faults (8 demand-zero, 0 copy-on-write copies, 0 reused, 0 stack growth, 0 SIGSEGV/EFAULT, 0 other); resident 26 pages; 0 frames copied
    [   0.885] vm-demand-zero(19)  exit: address space freed: 26 frames back to the free pool, 9 page-table pages freed

What to point at:
- exec loads the program's file pages at once (code, read-only data: all present) but
  not the bss (region 4: 1 of 4) and only the top of the stack; mmap maps nothing.
- One fault per page; the demo then reads every page again and nothing faults.
- The data region is r-- / r-x / rw-: the protection bits of the region, from the ELF file.
- Slow it down for the class: `pagewatch -s 300 /usr/demo/vm-demand-zero 64` holds the whole system
  300 ms after each event (kernel pacing; `-S` steps one event per key), or the demo
  itself waits: `pagewatch -m /usr/demo/vm-demand-zero 64 200` on the console redraws the map as it
  fills in:

        address space of vm-demand-zero(23):
          000000400000-000000401000 data   r--     4 KiB [#] 1/1
          000000401000-00000040b000 code   r-x    40 KiB [##########] 10/10
          00000040b000-000000410000 data   r--    20 KiB [#####] 5/5
          000000410000-000000414000 data   rw-    16 KiB [#...] 1/4
          7ffefffbf000-7ffefffff000 mmap   rw-   256 KiB [########################################] 64/64
          7ffffffdf000-7ffffffff000 stack  rw-   128 KiB [...............................#] 1/32

  (the final frame; `#` = all pages of that part present, `.` = none).

**The stack** (`pagewatch /usr/demo/vm-stack-growth`, a recursion with 4 KiB of locals per call):
the faults go down one page at a time; inside the initial 128 KiB they are plain
demand-zero, below it the kernel first extends the stack region:

    [   2.143] vm-stack-growth(33)  #31 page fault: read of 0x7ffffffdf810 (stack rw-) -> demand-zero: new zeroed frame 0xbab000
    [   2.143] vm-stack-growth(33)  #32 page fault: read of 0x7ffffffde810 (stack rw-, the stack grew down to 0x7ffffffde000) -> demand-zero: new zeroed frame 0xbac000
    ...
      7ffffffcd000-7ffffffff000 stack  rw-   200 KiB [########################################] 50/50
    vm-stack-growth(33) exited: 49 faults (49 demand-zero, 0 copy-on-write copies, 0 reused, 18 stack growth, 0 SIGSEGV/EFAULT, 0 other); resident 66 pages; 0 frames copied

(the limit is RLIMIT_STACK, 8 MiB; a fault more than that below the top is a SIGSEGV).

**The heap** (`pagewatch /usr/demo/vm-brk 12`): malloc moves the program break in 64 KiB steps; the
new pages arrive only when written:

    [   2.599] vm-brk(38)  brk: heap end 0x414000 -> 0x424000 (+64 KiB): heap region now 0x414000-0x424000, new pages not present yet
    [   2.599] vm-brk(38)  #3 page fault: write to 0x414008 (heap rw-) -> demand-zero: new zeroed frame 0xc10000
    [   2.599] vm-brk(38)  #4 page fault: write to 0x423ff0 (heap rw-) -> demand-zero: new zeroed frame 0xc11000
    [   2.599] vm-brk(38)  #5 page fault: write to 0x416090 (heap rw-) -> demand-zero: new zeroed frame 0xc12000

(fault #4 is malloc writing the boundary tag at the far end of the new free block: the
allocator's own metadata costs page faults too, see section 10).

## 7. Copy-on-write (OSTEP 23, and 5 for fork)

`pagewatch /usr/demo/vm-cow` (an 8-page array, all touched; fork; the child writes pages 0, 2, 4;
after the child has exited, the parent writes page 0):

    [   1.610] vm-cow(25)  fork -> child 26: 26 pages now shared copy-on-write (10 made read-only in both), 9 page-table pages for the child; parent's TLB flushed (CR3 reloaded)
    [   1.611] vm-cow(25)  #9 page fault: write to 0x7fffffffed28 (stack rw-) -> copy-on-write: frame 0xb0d000 (shared by 2) copied to new frame 0xb29000
    [   1.611] vm-cow(26)  #1 page fault: write to 0x7fffffffed28 (stack rw-) -> copy-on-write, nobody else uses frame 0xb0d000 any more: made writable, no copy
    [   1.611] vm-cow(26)  #2 page fault: write to 0x7ffeffff7000 (mmap rw-) -> copy-on-write: frame 0xb10000 (shared by 2) copied to new frame 0xb2a000
    [   1.611] vm-cow(26)  #3 page fault: write to 0x7ffeffff9000 (mmap rw-) -> copy-on-write: frame 0xb12000 (shared by 2) copied to new frame 0xb2b000
    [   1.611] vm-cow(26)  #4 page fault: write to 0x7ffeffffb000 (mmap rw-) -> copy-on-write: frame 0xb14000 (shared by 2) copied to new frame 0xb2c000
    vm-cow(26) exited: 4 faults (0 demand-zero, 3 copy-on-write copies, 1 reused, 0 stack growth, 0 SIGSEGV/EFAULT, 0 other); resident 26 pages; 3 frames copied
    [   1.611] vm-cow(26)  exit: address space freed: 4 frames back to the free pool, 22 still used by another process, 9 page-table pages freed
    [   1.620] vm-cow(25)  #11 page fault: write to 0x7ffeffff7000 (mmap rw-) -> copy-on-write, nobody else uses frame 0xb10000 any more: made writable, no copy

What to point at:
- fork copied 9 page-table pages and **no** data page: 26 pages are shared, 10 of them were
  writable and became read-only in both processes (code and read-only data were read-only
  anyway). Each shared frame's reference count is 2.
- Only the pages that are written get copied: pages 0, 2, 4 of the array, plus the stack
  page both processes write first. The parent got there first for the stack, so when the
  child writes it, the old frame is the child's alone: no copy, just W set again.
- At the child's exit, 4 frames go back to the pool (its copies and its stack page) and 22
  are still used by the parent: the reference count went from 2 to 1.
- Same for the parent at the end: nobody else uses frame 0xb10000 any more.

## 8. Segmentation faults

`pagewatch /usr/demo/vm-segfault` (three children, each makes one bad access):

    [   1.850] vm-segfault(29)  #2 page fault: read of 0x0 (no region: the first 64 KiB are never mapped, a NULL pointer) -> SIGSEGV (address not mapped)
    [   1.859] vm-segfault(30)  #2 page fault: write to 0x4011b0 (code r-x) -> SIGSEGV (the region is not writable)
    [   1.862] vm-segfault(31)  #3 page fault: write to 0x423000 (no region: nothing mapped from 0x413000 to 0x7ffffffdf000) -> SIGSEGV (address not mapped)

What to point at: a fault is first looked up in the regions (OSTEP figure 21.3: "is the
access valid?"). No region: SIGSEGV "address not mapped" (Linux's SEGV_MAPERR); a region
that forbids the access: "protection" (SEGV_ACCERR). The second case is the page-table
entry's W bit at work: the code page is present but read-only. The third address is 64 KiB
past the heap: in the gap between the data and the stack, where nothing is mapped. The
kernel's own log line (`proc: pid 29 (vm-segfault) killed by SIGSEGV at rip 4011a4, addr 0`)
says the same from the other side.

## 9. What kern36 does not do (OSTEP 21-22)

- **No swapping, no page replacement.** A page, once present, stays until it is unmapped or
  the process exits; there is no swap space, no page-out, no clock or LRU algorithm, no
  "present bit = 0 but on disk" case. When no frame is free, the faulting process is killed
  (`out of memory`) instead. So the replacement-policy chapter (22), the "swap" half of 21,
  thrashing and the working-set discussion can be motivated (vm-locality's equal fault
  counts are exactly what changes once pages can be evicted) but not shown.
- **No file mappings, no page cache**: mmap of a file returns ENODEV; exec reads the program
  into fresh frames instead of mapping the file, so two runs of the same program do not
  share code pages (fork does share them).
- **No overcommit beyond RAM**: an mmap or brk larger than the free memory fails with
  ENOMEM, although memory is allocated lazily (docs/process.md).
- **No huge pages for user programs** (the kernel's direct map uses 2 MiB pages: vtop's
  last address in section 2 shows one), no PCID, no NUMA.

## 10. Free-space management (OSTEP 17)

kern36's malloc (user/libc/malloc.c) is the allocator of the chapter: an explicit free list
with boundary tags, first fit, splitting and immediate coalescing; memory comes from sbrk
in 64 KiB arenas. `mallocwatch /usr/demo/alloc-coalesce` (A, B, C allocated, then A, C, B freed):

    malloc(300) = 0x4130a0  [B]: block of 320 bytes (300 asked + 16 header/footer + 4 padding)
        split: a free block of 65376 bytes -> 320 used + 65056 still free
      heap |AB................................................................| 64 KiB at 0x413000
      blocks: A128 B320 .65056
      free list: 65056
      in use 448 bytes; free 65056 bytes in 1 block, largest 65056; fragmentation 0% (1 - largest free / all free)
    ...
    free(0x4131e0)  [C]: its block of 528 bytes is free again
        coalesce: merged with the free block AFTER it -> one free block of 65056 bytes
      heap |.B................................................................| 64 KiB at 0x413000
      blocks: .128 B320 .65056
      free list: 65056 -> 128
    free(0x4130a0)  [B]: its block of 320 bytes is free again
        coalesce: merged with the free blocks on BOTH sides -> one free block of 65504 bytes
      heap |................................................................| 64 KiB at 0x413000
      blocks: .65504

What to point at: the 16 bytes of header and footer in every block and the rounding to 16;
splitting the big free block; the free list in LIFO order (the freed block goes to the
head); the boundary tags letting `free` look at both neighbours.

`mallocwatch /usr/demo/alloc-fragmentation` fills the 64 KiB arena, frees every other small block,
then asks for 2500 bytes:

    free(0x4138e0)  [K]: its block of 224 bytes is free again
      heap |.B.D.F.H.J.LMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMM..| 64 KiB at 0x413000
      blocks: .224 B224 .224 D224 .224 F224 .224 H224 .224 J224 .224 L224 M60800 .2016
      free list: 224 -> 224 -> 224 -> 224 -> 224 -> 224 -> 2016
      in use 62144 bytes; free 3360 bytes in 7 blocks, largest 2016; fragmentation 40% (1 - largest free / all free)

    malloc(2500) = 0x422820  [N]: block of 2528 bytes (2500 asked + 16 header/footer + 12 padding)
        the heap was too small: sbrk grew it by 64 KiB (the program break moved from 0x423000)
        coalesce: merged with the free block BEFORE it -> one free block of 67552 bytes
        split: a free block of 67552 bytes -> 2528 used + 65024 still free

What to point at: 3360 bytes are free, but no piece holds 2500 (external fragmentation,
40 %); the heap grows instead; the new space coalesces with the last free piece. Freeing
everything at the end merges it all into one block again. `mallocwatch -S` steps one call
at a time (ENTER); `pagewatch /usr/demo/vm-brk` shows the same heap growth from the kernel's side
(brk, then page faults).

**Relation to the free-space simulator:** the simulator lets students choose a policy
(first, best, worst fit) and see the list evolve on made-up requests; mallocwatch shows the
policy of a real allocator on a real program, including what the simulator usually hides:
header overhead, alignment padding, and heap growth.

How it works: mallocwatch runs the command with `MALLOC_TRACE=<fd of a pipe>`; malloc reads
the variable once (with MALLOC_CHECK) and then writes a text record per call (format in the
comment above `mtrace_end` in malloc.c). Without the variable each recording point costs
one test of a variable.

## 11. Physical memory over time

`memwatch -b -d 500` while `vm-demand-zero 3000 1` touches a page per millisecond:

     TIME_S  FREE_KIB  USER_KIB   SHARED   PT_KIB KHEAP_KIB KERNEL_KIB FAULTS/S  ZERO/S  COW/S
        0.0    499684       452        0      120      1348      16316        0       0      0
        0.5    498592      1544        0      120      1348      16316      552     546      6
        1.0    497516      2616        0      124      1348      16316      536     536      0
        1.5    496456      3676        0      124      1348      16316      530     530      0

Free memory goes down by the user pages, 4 KiB per demand-zero fault (about 530 faults a
second: the demo sleeps 1 ms after each page); the page tables grow by one page per 2 MiB.
`memwatch` without `-b` draws the whole memory as a bar and lists the largest processes;
`memwatch -b -p` adds a line per process (resident pages, page-table pages, regions,
virtual size). KERNEL_KIB is everything else the kernel uses: its image, the frame
allocator's bitmap, the page reference counts, kernel stacks.

## 12. Lab 5

pagewatch shows WHAT happened, never how a walk is written: the viewer contains no
page-table walk, and the translation comes from the prebuilt reference. The hooks sit in
`vm_fault`, the system calls, fork, exec and exit, none inside a `//LAB5:` block, and they
compile the same way in the student tree.

Booted with `pagefault=lab` (the lab 5 stretch), every fault on a missing page goes to the
student's `lab5_page_fault()`, and pagewatch says so:

    [   0.845] vm-demand-zero(19)  #2 page fault: write to 0x7ffeffffd000 (mmap rw-) -> your lab5_page_fault() mapped frame 0xa0e000

With the starter code (which refuses every fault) the kernel switches back to its own
handler at the first fault (docs/process.md), and pagewatch shows the kernel's demand-zero
faults again. A student can therefore use `pagewatch -w` to check that their handler maps a
zeroed frame with the region's permissions; the walk shown is the reference walk's view of
the tables their handler built.

## 13. The cost when tracing is off

The hooks are behind one test of `trace_on` each, at places that already do far more work
(a page fault zeroes or copies 4 KiB; mmap, fork, exec, exit). Always-on is only a handful
of counter increments where the kernel already touches the same data (frames in use, frames
freed, invlpg executed: `kernel/mm/vm.c`), and `vm_fault`'s extra call level. The system
call path is unchanged: with QEMU `-icount shift=0`, `tr_bench` measured **313** guest
instructions per `getpid` round trip, the same as before the VM hooks (docs/tracing.md,
section 7; `kernel/tests/observe-vm/run.sh` checks it). Since threads added four system
calls (clone, futex, sched_getaffinity, set_robust_list) the number is **326**: the binary
search for `getpid` in `kernel/syscall/table.c` takes 8 steps instead of 7 (13 instructions;
with the observe-iosync benchmark a build without those four table entries measured 310
against 309 before threads: the rounding of the timer interrupt's share), so no hook got
more expensive. While pagewatch runs, each traced
fault is resolved with interrupts disabled (so the free-frame count before and after tells
exactly how many page-table pages it needed) and costs two or three 128-byte records and one
reference walk.

## 14. Reference

Event layouts: `user/include/k36_trace.h` (struct k36tr_vm_*; every member is 88 bytes,
checked by `_Static_assert`). Decoder: `user/lib/tracefmt_vm.c`
(`tracefmt_vm(ev, out, cap, verbose)`, returns 0 for kinds that are not 32-47).

| Kind | Name | Mask | Holds |
|---|---|---|---|
| 32 | VM_FAULT | VM | address, access (read/write/exec), source (user, kernel inside a system call), region and its bounds and permissions (or the free gap around the address), outcome, frame, old frame and its sharers (COW), page-table pages allocated, the PTE, resident pages, free frames |
| 33 | VM_WALK | VM | the translation after the fault: table, index and entry per level, physical address, page size, effective permissions |
| 34 | VM_MAP | VM | mmap/munmap/mprotect/brk/madvise: arguments, result, region, old and new break, resident before/after, frames freed, invlpg count |
| 35 | VM_REGION | VM | one region (start, end, permissions, kind, pages present) of a snapshot after exec or on attach |
| 36 | VM_FORK | VM | child, pages shared copy-on-write, pages made read-only, MAP_SHARED pages, page-table pages copied |
| 37 | VM_EXEC | VM | entry point, heap start, stack, regions, pages present, page-table pages, path |
| 38 | VM_RELEASE | VM | frames freed, frames still shared, page-table pages freed (exit, or the old image at exec) |
| 39 | VM_PTALLOC | VM | page-table pages allocated by a fault, which levels, the address range the new table covers |
| 40 | VM_TLB | VM | invlpg batch (pages, range) or full CR3 reload, and why |
| 41 | VM_FRAMES | ALLOC | per operation: frames allocated (for page tables), freed, unshared; free, total, user frames |

memwatch reads `k36_kinfo(K36_KINFO_VMSTAT = 24)` (k36_kinfo(2), format in
`kernel/include/kernel/kinfo.h`), produced by `kernel/mm/vmstat.c`.

## 15. Tests and limits

`kernel/tests/observe-vm/run.sh [BUILD_DIR]` (about 6 minutes): the host unit test of the
decoder; mallocwatch with the allocator demos run natively on the build host; then in
kern36 (`run_vm_tests.py`): each demo under pagewatch produces the expected kinds and counts
of events (16 demand-zero faults for 16 pages, page tables only for the first; the walk ends
at the frame the fault mapped; the map), copy-on-write copies exactly the pages the child
writes (8/3 and 16/6), each segmentation fault with its reason, stack growth, munmap with
its TLB invalidations, brk, the sparse mapping, equal fault counts for both traversal
orders, `-A`, `-p` (attach), system-wide, the permission rules as `student`, tracing off or
masked records no VM event (`vt_off`), memwatch, mallocwatch; finally a boot with `-icount`
checks the 326 instructions per getpid (313 before the thread system calls, see "Cost").

Limits:
- One tracing session at a time (shared with strace and ktrace).
- `-s MS` and `-S` are kernel pacing (user/lib/watch.h): the traced program really waits
  after each paged event (kinds 32-41). The options are those of every viewer: `-a` is
  the whole system (frame accounting, which used to be `-a`, is now `-A`), `-o FILE`,
  `-d SECONDS`, `-K`, and the keys SPACE, `s`, `+`, `-`, `q`.
- The output of the watched program is not synchronized with pagewatch's lines: the
  program's own messages usually appear first.
- exec's writes into the new program's stack are not shown as faults (the EXEC event
  counts the pages instead); faults by kernel threads are never shown.
- With `-p`, the positions of pages present before attaching are unknown; the map shows
  their number only.
- mallocwatch sees only programs linked with kern36's C library.

## pmap: the map of any running process

`pmap PID` prints the regions of a process in the format of Linux's pmap (address, size,
permissions, what the region is); `pmap -x PID` adds how much of each region is resident and
how much of that is shared. It reads the kernel's region list and page tables through
`k36_kinfo(K36_KINFO_VMAS)` (kernel/mm/vmstat.c), with no tracing, so it works at any time
on any process: `pmap $$`, `spin & pmap -x $!`. `pagewatch -m` shows the same map changing
live. Manual: `man pmap`.
