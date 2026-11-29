/* Lab 5: Paging - the x86_64 four-level page-table walk.
 *
 * Name: ____________________          (write your name here)
 *
 * You write five small functions in this file (the last one is the stretch part):
 *     lab5_index         which 9 bits of a virtual address select the entry at each level
 *     lab5_is_canonical  is this a legal 64-bit address at all?
 *     lab5_walk          translate a virtual address, like the MMU does
 *     lab5_map           create a 4 KiB mapping, adding missing page tables on the way
 *     lab5_page_fault    (stretch) allocate a zeroed page on the first touch
 *
 * The kernel itself does NOT use your code: it uses the reference walk compiled into
 * prebuilt/. The lab 5 tests (run `lab5test` inside kern36, or `make grade LAB=5`) call
 * your functions and compare every answer with the reference, so a mistake here gives a
 * failed test with an explanation, never a crashed kernel.
 *
 * A 48-bit virtual address is cut into four 9-bit indices and a 12-bit offset
 * (Intel SDM Vol. 3A, section 4.5, Figure 4-8):
 *
 *   63    48 47      39 38      30 29      21 20      12 11         0
 *  +--------+----------+----------+----------+----------+------------+
 *  | sign   | PML4 idx | PDPT idx |  PD idx  |  PT idx  |   offset   |
 *  | ext.   | level 4  | level 3  | level 2  | level 1  |            |
 *  +--------+----------+----------+----------+----------+------------+
 *
 * Every entry (at every level) has the same layout:
 *
 *   63  62     52 51                              12 11  9 8 7 6 5 4 3 2 1 0
 *  +--+---------+----------------------------------+-----+-+-+-+-+-+-+-+-+-+
 *  |NX| ignored |  physical address of the next    | ign |G|S|D|A|C|T|U|W|P|
 *  |  |         |  table or of the page (PTE_ADDR) |     | |  PS = bit 7     |
 *  +--+---------+----------------------------------+-----+-+-+-+-+-+-+-+-+-+
 */
#include <kernel/io.h>
#include <kernel/kerrno.h>
#include <kernel/lab5.h>
#include <kernel/mm.h>
#include <kernel/string.h>

/* ---- 1. index extraction ------------------------------------------------------------
 * Lecture pseudo-code (two-level table, OSTEP 20.3):
 *     PDIndex = (VPN & PD_MASK) >> PD_SHIFT
 *     PTIndex = (VPN & PT_MASK) >> PT_SHIFT
 * With four levels and 4 KiB pages:
 *     level 1 (PT)   index = bits 20..12 of va
 *     level 2 (PD)   index = bits 29..21
 *     level 3 (PDPT) index = bits 38..30
 *     level 4 (PML4) index = bits 47..39
 *     index = (va >> shift) & 0x1FF      where shift = 12 + 9 * (level - 1)
 */
unsigned lab5_index(uint64_t va, int level) {
   /* TODO(lab 5, step 1): return the 9-bit index of va in the table at `level`. */
   (void)va; (void)level;
   return 0;
}

/* ---- 2. canonical addresses ----------------------------------------------------------
 * The CPU only translates 48 bits. Bits 63..48 must be copies of bit 47 ("sign
 * extension"), otherwise the address is non-canonical and using it is a #GP fault, not a
 * page fault. Pseudo-code:
 *     top = va >> 47                       (the 17 bits 63..47)
 *     canonical = (top == 0) or (top == 0x1FFFF)
 * Lower half 0x0000000000000000 - 0x00007fffffffffff: user space.
 * Upper half 0xffff800000000000 - 0xffffffffffffffff: the kernel.
 */
int lab5_is_canonical(uint64_t va) {
   /* TODO(lab 5, step 2): return 1 if va is canonical, else 0. */
   (void)va;
   return -1;
}

/* ---- 3. the walk ----------------------------------------------------------------------
 * Lecture pseudo-code (multi-level page table lookup, OSTEP Figure 20.6), with four
 * levels instead of two, and with large pages:
 *
 *     if va is not canonical: status = NOT_CANONICAL, level = 0, done
 *     writable = user = executable = 1
 *     table = pml4 & PTE_ADDR                      (physical address of the PML4)
 *     for level = 4 down to 1:
 *         entry = *lab5_entry(table, lab5_index(va, level))
 *         if entry does not have PTE_P:            (the "valid bit" of the lecture)
 *             status = NOT_PRESENT at this level, done
 *         if entry lacks PTE_W:  writable = 0      permissions are checked at EVERY
 *         if entry lacks PTE_U:  user = 0          level: the most restrictive wins
 *         if entry has PTE_NX:   executable = 0
 *         if level == 1, or (level is 3 or 2 and entry has PTE_PS):
 *             this entry maps the page itself:
 *             size = 4 KiB (level 1), 2 MiB (level 2) or 1 GiB (level 3)
 *             frame = entry & PTE_ADDR & ~(size - 1)   (keep only the frame bits)
 *             phys  = frame + (va & (size - 1))        (add the offset inside the page)
 *             status = MAPPED, level = this level, done
 *         table = entry & PTE_ADDR                  (next table, one level down)
 *
 * Fill in *r completely and return r->status. The entry flags are in <kernel/pagewalk.h>.
 */
int lab5_walk(uint64_t pml4, uint64_t va, struct lab5_result *r) {
   /* TODO(lab 5, step 3): walk the four levels as in the pseudo-code above. */
   (void)pml4; (void)va;
   memset(r, 0, sizeof *r);
   r->status = -1;     /* -1 means "not implemented yet" to the tests */
   return r->status;
}

/* ---- 4. creating a mapping ------------------------------------------------------------
 * The same walk, but a missing table is created instead of giving up:
 *
 *     table = pml4 & PTE_ADDR
 *     for level = 4 down to 2:
 *         e = lab5_entry(table, lab5_index(va, level))     (a POINTER: we may write it)
 *         if *e does not have PTE_P:
 *             new = lab5_alloc_table();  if new == 0: return -1
 *             clear the new table: memset(phys_to_virt(new), 0, PAGE_SIZE)
 *                 (512 zero entries = "nothing mapped here yet")
 *             *e = new | PTE_P | PTE_W | (PTE_U if va < USER_TOP, else nothing)
 *                 (intermediate entries are permissive; the leaf decides, see
 *                  kernel/include/kernel/pagewalk.h)
 *         else if *e has PTE_PS:  return -1       (a large page is already here)
 *         table = *e & PTE_ADDR
 *     e = lab5_entry(table, lab5_index(va, 1))
 *     *e = (pa & PTE_ADDR) | PTE_P | flags          (replaces any old mapping)
 *     return 0
 *
 * flags are PTE_* bits such as PTE_W | PTE_U | PTE_NX. Do not flush the TLB here: the
 * caller knows whether this page table is in use.
 */
int lab5_map(uint64_t pml4, uint64_t va, uint64_t pa, uint64_t flags) {
   /* TODO(lab 5, step 4): create the mapping va -> pa as in the pseudo-code above. */
   (void)pml4; (void)va; (void)pa; (void)flags;
   return -1;
}

/* ---- 5. STRETCH: demand-zero paging -----------------------------------------------------
 * Boot with  CMDLINE="pagefault=lab"  and the kernel calls this function for EVERY page
 * fault on a page that is not present (copy-on-write and stack growth are still handled by
 * the kernel before you are called). Lecture pseudo-code (OSTEP Figure 21.3, without swap):
 *
 *     v = vm_find(as, va)                         the region (VMA) containing va
 *     if v == NULL: return -EFAULT                not in any region: segmentation fault
 *     if access has VM_WRITE but v->prot lacks PROT_WRITE: return -EFAULT
 *     if access has VM_EXEC  but v->prot lacks PROT_EXEC:  return -EFAULT
 *     if v->prot has none of PROT_READ|PROT_WRITE|PROT_EXEC: return -EFAULT
 *     page = lab5_alloc_user_page();  if page == 0: return -ENOMEM
 *     clear it: memset(phys_to_virt(page), 0, PAGE_SIZE)
 *     map va's page (va rounded down: PAGE_ALIGN_DOWN(va)) to page with the flags
 *         vm_prot_to_pte(v->prot) & (~PTE_NX | pt_nx_bit())
 *         using pt_map(as->pml4, ...) (the kernel's) or your lab5_map
 *     as->rss_pages++                             (one more resident page)
 *     invlpg(PAGE_ALIGN_DOWN(va))                 (forget any stale TLB entry)
 *     return 0
 * -EFAULT makes the kernel send SIGSEGV to the process.
 */
int lab5_page_fault(struct addr_space *as, uint64_t va, int access) {
   /* TODO(lab 5, stretch): demand-zero paging as in the pseudo-code above. */
   (void)as; (void)va; (void)access;
   return -EFAULT;
}
