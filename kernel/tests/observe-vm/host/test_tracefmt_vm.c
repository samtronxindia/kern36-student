/* Unit test of user/lib/tracefmt_vm.c (the pagewatch decoder) on the build host. */
#include <stdio.h>
#include <string.h>
#include "../../../../user/lib/tracefmt_vm.h"

static int fails, checks;

static void check(const char *what, const char *got, const char *want) {
    checks++;
    if (strcmp(got, want)) {
        fails++;
        printf("FAIL %s\n  got:  %s\n  want: %s\n", what, got, want);
    }
}

static void has(const char *what, const char *got, const char *part) {
    checks++;
    if (!strstr(got, part)) {
        fails++;
        printf("FAIL %s\n  got:  %s\n  want (part): %s\n", what, got, part);
    }
}

static struct k36_trace_event ev(int kind) {
    struct k36_trace_event e;
    memset(&e, 0, sizeof e);
    e.kind = (uint16_t)kind;
    return e;
}

int main(void) {
    char b[2048], s[64];
    struct k36_trace_event e;

    /* not ours */
    e = ev(K36TR_EV_SYSCALL_ENTER);
    strcpy(b, "untouched");
    checks++;
    if (tracefmt_vm(&e, b, sizeof b, 0) != 0 || strcmp(b, "untouched")) { fails++; printf("FAIL other kinds\n"); }

    /* helpers */
    tfvm_prot(s, 5); check("prot r-x", s, "r-x");
    tfvm_prot(s, 0); check("prot ---", s, "---");
    tfvm_size(s, sizeof s, 4096); check("size 4 KiB", s, "4 KiB");
    tfvm_size(s, sizeof s, 2 << 20); check("size 2 MiB", s, "2 MiB");
    tfvm_size(s, sizeof s, 100); check("size bytes", s, "100 bytes");
    tfvm_size(s, sizeof s, 135168); check("size 132 KiB", s, "132 KiB");
    tfvm_entry_flags(s, sizeof s, 0x8000000000a50067ULL, 1); check("entry flags leaf", s, "P W U A D NX");
    tfvm_entry_flags(s, sizeof s, 0xa4a027, 4); check("entry flags table", s, "P W U A");
    tfvm_entry_flags(s, sizeof s, 0x2000e3, 2); check("entry flags 2 MiB", s, "P W - PS A D");
    tfvm_entry_flags(s, sizeof s, 0xa4a026, 4); check("entry not present", s, "- (not present)");
    check("region names", tfvm_region_name(K36TR_RGN_STACK), "stack");
    check("outcome name", tfvm_outcome_name(K36TR_PF_COW_COPY), "copy-on-write");

    /* faults */
    e = ev(K36TR_EV_VM_FAULT);
    e.u.vm_fault.addr = 0x7ffeffffb000ULL;
    e.u.vm_fault.access = K36TR_VM_WRITE;
    e.u.vm_fault.region = K36TR_RGN_MMAP;
    e.u.vm_fault.vma_prot = 3;
    e.u.vm_fault.outcome = K36TR_PF_DEMAND_ZERO;
    e.u.vm_fault.frame = 0xa0d000;
    e.u.vm_fault.pt_new = 2;
    tracefmt_vm(&e, b, sizeof b, 0);
    check("demand-zero", b, "page fault: write to 0x7ffeffffb000 (mmap rw-) -> demand-zero: new zeroed "
                            "frame 0xa0d000, +2 page-table pages");

    e.u.vm_fault.outcome = K36TR_PF_COW_COPY;
    e.u.vm_fault.old_frame = 0xa90000;
    e.u.vm_fault.old_refs = 2;
    e.u.vm_fault.frame = 0xaaa000;
    e.u.vm_fault.pt_new = 0;
    tracefmt_vm(&e, b, sizeof b, 0);
    has("cow copy", b, "-> copy-on-write: frame 0xa90000 (shared by 2) copied to new frame 0xaaa000");

    e.u.vm_fault.outcome = K36TR_PF_COW_REUSE;
    e.u.vm_fault.frame = 0xa90000;
    tracefmt_vm(&e, b, sizeof b, 0);
    has("cow reuse", b, "nobody else uses frame 0xa90000 any more: made writable, no copy");

    e = ev(K36TR_EV_VM_FAULT);
    e.u.vm_fault.addr = 0;
    e.u.vm_fault.access = K36TR_VM_READ;
    e.u.vm_fault.flags = K36TR_PFF_BELOW_MIN;
    e.u.vm_fault.outcome = K36TR_PF_SEGV_UNMAPPED;
    e.u.vm_fault.result = -14;
    tracefmt_vm(&e, b, sizeof b, 0);
    check("null", b, "page fault: read of 0x0 (no region: the first 64 KiB are never mapped, a NULL pointer) "
                     "-> SIGSEGV (address not mapped)");

    e = ev(K36TR_EV_VM_FAULT);
    e.u.vm_fault.addr = 0x4011b0;
    e.u.vm_fault.access = K36TR_VM_WRITE;
    e.u.vm_fault.region = K36TR_RGN_CODE;
    e.u.vm_fault.vma_prot = 5;
    e.u.vm_fault.outcome = K36TR_PF_SEGV_PROT;
    tracefmt_vm(&e, b, sizeof b, 0);
    has("write to code", b, "(code r-x) -> SIGSEGV (the region is not writable)");
    e.u.vm_fault.source = K36TR_VMSRC_KERNEL;
    tracefmt_vm(&e, b, sizeof b, 0);
    has("kernel source", b, "page fault (kernel, for a system call): write to 0x4011b0");
    has("kernel source efault", b, "-> EFAULT for the system call (the region is not writable)");

    e = ev(K36TR_EV_VM_FAULT);
    e.u.vm_fault.addr = 0x423000;
    e.u.vm_fault.access = K36TR_VM_WRITE;
    e.u.vm_fault.vma_start = 0x413000;
    e.u.vm_fault.vma_end = 0x7ffffffdf000ULL;
    e.u.vm_fault.outcome = K36TR_PF_SEGV_UNMAPPED;
    tracefmt_vm(&e, b, sizeof b, 0);
    has("gap", b, "(no region: nothing mapped from 0x413000 to 0x7ffffffdf000) -> SIGSEGV (address not mapped)");

    e = ev(K36TR_EV_VM_FAULT);
    e.u.vm_fault.addr = 0x7ffffffd7bc0ULL;
    e.u.vm_fault.access = K36TR_VM_WRITE;
    e.u.vm_fault.region = K36TR_RGN_STACK;
    e.u.vm_fault.vma_prot = 3;
    e.u.vm_fault.vma_start = 0x7ffffffd7000ULL;
    e.u.vm_fault.flags = K36TR_PFF_STACK_GREW;
    e.u.vm_fault.outcome = K36TR_PF_DEMAND_ZERO;
    e.u.vm_fault.frame = 0xa73000;
    e.u.vm_fault.rip = 0x401234;
    e.u.vm_fault.rss = 56;
    tracefmt_vm(&e, b, sizeof b, 1);
    has("stack grew", b, "(stack rw-, the stack grew down to 0x7ffffffd7000) -> demand-zero");
    has("verbose", b, "; rip 0x401234; pte 0x0000000000000000; resident 56 pages");

    e.u.vm_fault.outcome = K36TR_PF_LAB;
    tracefmt_vm(&e, b, sizeof b, 0);
    has("lab", b, "your lab5_page_fault() mapped frame 0xa73000");

    /* the walk */
    e = ev(K36TR_EV_VM_WALK);
    e.u.vm_walk.addr = 0x7ffeffffe010ULL;
    e.u.vm_walk.phys = 0xa50010;
    e.u.vm_walk.status = 0;
    e.u.vm_walk.level = 1;
    e.u.vm_walk.nlevels = 4;
    e.u.vm_walk.perm = 3;
    e.u.vm_walk.page_size = 4096;
    uint32_t tp[4] = { 0xa35, 0xa4a, 0xa4e, 0xa4f };
    uint16_t ix[4] = { 255, 507, 511, 510 };
    uint64_t en[4] = { 0xa4a027, 0xa4e007, 0xa4f007, 0x8000000000a50067ULL };
    memcpy(e.u.vm_walk.table_pfn, tp, sizeof tp);
    memcpy(e.u.vm_walk.index, ix, sizeof ix);
    memcpy(e.u.vm_walk.entry, en, sizeof en);
    tracefmt_vm(&e, b, sizeof b, 0);
    check("walk short", b, "translation of 0x7ffeffffe010: PML4[255] -> PDPT[507] -> PD[511] -> PT[510] -> "
                           "frame 0xa50000 + offset 0x010 = physical 0xa50010");
    tracefmt_vm(&e, b, sizeof b, 1);
    has("walk split", b, "  split: PML4 index 255, PDPT index 507, PD index 511, PT index 510, offset 0x010\n");
    has("walk level 4", b, "  level 4 PML4 table at phys 0xa35000    entry [255] = 0x0000000000a4a027  P W U A\n");
    has("walk level 1", b, "  level 1 PT   table at phys 0xa4f000    entry [510] = 0x8000000000a50067  P W U A D NX\n");
    has("walk result", b, "  => 4 KiB page at frame 0xa50000 + offset 0x10 = physical 0xa50010; writable, user, no-execute");
    e.u.vm_walk.status = 1;
    e.u.vm_walk.level = 2;
    e.u.vm_walk.nlevels = 3;
    e.u.vm_walk.entry[2] = 0;
    tracefmt_vm(&e, b, sizeof b, 0);
    has("walk not present", b, "PML4[255] -> PDPT[507] -> PD[511] -> not present at level 2");

    /* address-space operations */
    e = ev(K36TR_EV_VM_MAP);
    e.u.vm_map.op = K36TR_MAP_MMAP;
    e.u.vm_map.len = 16384;
    e.u.vm_map.prot = 3;
    e.u.vm_map.flags = 0x22;
    e.u.vm_map.ret = 0x7ffeffffb000LL;
    e.u.vm_map.vma_start = 0x7ffeffffb000ULL;
    e.u.vm_map.vma_end = 0x7ffefffff000ULL;
    tracefmt_vm(&e, b, sizeof b, 0);
    check("mmap", b, "mmap(16 KiB, PROT_READ|PROT_WRITE, MAP_PRIVATE) = 0x7ffeffffb000: new mmap region "
                     "0x7ffeffffb000-0x7ffefffff000, 4 pages, none present yet");
    e.u.vm_map.ret = -12;
    tracefmt_vm(&e, b, sizeof b, 0);
    check("mmap fails", b, "mmap(16 KiB, PROT_READ|PROT_WRITE, MAP_PRIVATE) = -1 ENOMEM");
    e = ev(K36TR_EV_VM_MAP);
    e.u.vm_map.op = K36TR_MAP_MUNMAP;
    e.u.vm_map.addr = 0x7ffeffffd000ULL;
    e.u.vm_map.len = 8192;
    e.u.vm_map.rss_before = 20;
    e.u.vm_map.rss_after = 18;
    e.u.vm_map.frames_freed = 2;
    e.u.vm_map.invlpg = 2;
    tracefmt_vm(&e, b, sizeof b, 0);
    check("munmap", b, "munmap(0x7ffeffffd000, 8 KiB) = 0: 2 present pages unmapped, 2 frames back to the "
                       "free pool, 2 TLB entries invalidated");
    e = ev(K36TR_EV_VM_MAP);
    e.u.vm_map.op = K36TR_MAP_BRK;
    e.u.vm_map.old_brk = 0x414000;
    e.u.vm_map.new_brk = 0x424000;
    e.u.vm_map.vma_start = 0x414000;
    e.u.vm_map.vma_end = 0x424000;
    tracefmt_vm(&e, b, sizeof b, 0);
    check("brk", b, "brk: heap end 0x414000 -> 0x424000 (+64 KiB): heap region now 0x414000-0x424000, "
                    "new pages not present yet");
    e = ev(K36TR_EV_VM_FORK);
    e.u.vm_fork.child_pid = 24;
    e.u.vm_fork.cow_pages = 26;
    e.u.vm_fork.write_protected = 10;
    e.u.vm_fork.pt_pages = 9;
    e.u.vm_fork.tlb_flush = 1;
    tracefmt_vm(&e, b, sizeof b, 0);
    check("fork", b, "fork -> child 24: 26 pages now shared copy-on-write (10 made read-only in both), 9 "
                     "page-table pages for the child; parent's TLB flushed (CR3 reloaded)");
    e = ev(K36TR_EV_VM_RELEASE);
    e.u.vm_release.why = K36TR_REL_EXIT;
    e.u.vm_release.freed = 4;
    e.u.vm_release.unshared = 22;
    e.u.vm_release.pt_freed = 9;
    tracefmt_vm(&e, b, sizeof b, 0);
    check("release", b, "exit: address space freed: 4 frames back to the free pool, 22 still used by another "
                        "process, 9 page-table pages freed");
    e = ev(K36TR_EV_VM_PTALLOC);
    e.u.vm_ptalloc.count = 1;
    e.u.vm_ptalloc.span_start = 0x7ffeffe00000ULL;
    e.u.vm_ptalloc.span_len = 2 << 20;
    e.u.vm_ptalloc.pt_pages = 8;
    tracefmt_vm(&e, b, sizeof b, 0);
    check("ptalloc", b, "new page-table page: a page table (level 1), covering 0x7ffeffe00000-0x7fff00000000 "
                        "(2 MiB); this process now has 8 page-table pages");
    e = ev(K36TR_EV_VM_REGION);
    e.u.vm_region.start = 0x401000;
    e.u.vm_region.end = 0x40b000;
    e.u.vm_region.prot = 5;
    e.u.vm_region.region = K36TR_RGN_CODE;
    e.u.vm_region.present = 10;
    e.u.vm_region.index = 1;
    e.u.vm_region.count = 5;
    tracefmt_vm(&e, b, sizeof b, 0);
    check("region", b, "region 2 of 5: 0x401000-0x40b000 code   r-x 40 KiB, 10 of 10 pages present");
    e = ev(K36TR_EV_VM_TLB);
    e.u.vm_tlb.kind = K36TR_TLB_INVLPG;
    e.u.vm_tlb.pages = 2;
    e.u.vm_tlb.addr = 0x7ffeffffd000ULL;
    e.u.vm_tlb.len = 8192;
    tracefmt_vm(&e, b, sizeof b, 0);
    check("tlb", b, "TLB: invlpg for 2 pages in 0x7ffeffffd000-0x7ffefffff000");
    e = ev(K36TR_EV_VM_FRAMES);
    e.u.vm_frames.why = K36TR_FR_FAULT;
    e.u.vm_frames.allocated = 3;
    e.u.vm_frames.pt_allocated = 2;
    e.u.vm_frames.frame = 0xa0d000;
    e.u.vm_frames.free_frames = 100;
    e.u.vm_frames.total_frames = 200;
    e.u.vm_frames.user_frames = 50;
    tracefmt_vm(&e, b, sizeof b, 0);
    check("frames", b, "frames (page fault): 3 allocated (2 for page tables) [0xa0d000]; free 100 of 200, 50 "
                       "mapped by user programs");

    /* a tiny buffer never overflows */
    char tiny[8];
    e = ev(K36TR_EV_VM_FORK);
    int n = tracefmt_vm(&e, tiny, sizeof tiny, 1);
    checks++;
    if (n != 7 || strlen(tiny) != 7) { fails++; printf("FAIL tiny buffer: %d '%s'\n", n, tiny); }

    printf("test_tracefmt_vm: %d checks, %d failed\n", checks, fails);
    return fails != 0;
}
