/* Lab 5 helpers: lab5_entry, lab5_alloc_table, lab5_alloc_user_page (see <kernel/lab5.h>),
 * and the "sandbox" the tests switch on so that a wrong page-table walk is reported
 * instead of reading or writing memory it must not touch. You do not need to change
 * anything here. */
#include <kernel/lab5.h>
#include <kernel/mm.h>
#include <kernel/printk.h>
#include <kernel/string.h>
#include "labs_internal.h"

static struct {
    int mode;                        /* 0 = off, LAB5_SB_READ, LAB5_SB_MAP */
    uint64_t root;
    uint64_t pool[LAB5_POOL_MAX];
    int npool, pool_limit;
    int errors;
    char msg[320];
} sb;

static uint64_t sink;                /* handed out instead of a bad entry; always reads 0 */

static void sb_error(const char *fmt, uint64_t a, uint64_t b) {
    if (sb.errors++ == 0) ksnprintf(sb.msg, sizeof sb.msg, fmt, a, b);
}

static uint64_t ram_limit(void) { return pmm_page_limit() * PAGE_SIZE; }

static int pool_has(uint64_t p) {
    for (int i = 0; i < sb.npool; i++)
        if (sb.pool[i] == p) return 1;
    return 0;
}

uint64_t *lab5_entry(uint64_t table_phys, unsigned index) {
    sink = 0;
    if (index > 511) {
        if (sb.mode)
            sb_error("lab5_entry(table 0x%lx, index %lu): a table has only 512 entries (index "
                     "0..511). Did you forget the & 0x1FF in lab5_index?", table_phys, index);
        else
            kprintf("lab5: lab5_entry: index %u out of range (0..511)\n", index);
        return &sink;
    }
    if ((table_phys & 0xFFF) || table_phys >= ram_limit()) {
        if (!sb.mode) {
            kprintf("lab5: lab5_entry: 0x%lx is not the physical address of a table\n", table_phys);
        } else if ((table_phys & ~0xFFFULL) == (LAB5_POISON & PTE_ADDR)) {
            sb_error("lab5_entry(table 0x%lx, index %lu): this table address comes from the garbage "
                     "in a new page from lab5_alloc_table(). Did you forget to clear the new table "
                     "with memset(phys_to_virt(new), 0, PAGE_SIZE)?", table_phys, index);
        } else if (table_phys & 0xFFF) {
            sb_error("lab5_entry(table 0x%lx, index %lu): a table address must be a multiple of "
                     "4096 (low 12 bits zero). Did you forget '& PTE_ADDR' when taking the next "
                     "table's address out of an entry?", table_phys, index);
        } else {
            sb_error("lab5_entry(table 0x%lx, index %lu): that is beyond the end of physical memory. "
                     "Did you forget '& PTE_ADDR' (bit 63 is NX, not part of the address), or follow a "
                     "large page (PTE_PS set) as if it pointed to a table?",
                     table_phys, index);
        }
        return &sink;
    }
    if (sb.mode == LAB5_SB_MAP && table_phys != sb.root && !pool_has(table_phys)) {
        sb_error("lab5_entry(table 0x%lx, index %lu): this physical page is not a page table of "
                 "the address space being changed (only its PML4 and the tables you allocated "
                 "with lab5_alloc_table() are). Check the address you follow at each level.",
                 table_phys, index);
        return &sink;
    }
    return (uint64_t *)phys_to_virt(table_phys) + index;
}

uint64_t lab5_alloc_table(void) {
    if (sb.mode != LAB5_SB_MAP) return pmm_alloc_page();
    if (sb.npool >= sb.pool_limit) return 0;           /* "out of memory" for the test */
    uint64_t p = pmm_alloc_page();
    if (!p) return 0;
    uint64_t *w = phys_to_virt(p);
    for (int i = 0; i < 512; i++) w[i] = LAB5_POISON;   /* garbage, as from a real allocator */
    sb.pool[sb.npool++] = p;
    return p;
}

uint64_t lab5_alloc_user_page(void) {
    uint64_t p = pmm_alloc_page();
    if (!p) return 0;
    page_ref_inc(p);          /* reference count 0 -> 1, as for every page given to a user */
    return p;
}

/* ---- sandbox control (tests only) ---- */

void lab5_sandbox_begin(int mode, uint64_t root) {
    memset(&sb, 0, sizeof sb);
    sb.mode = mode;
    sb.root = root & PTE_ADDR;
    sb.pool_limit = LAB5_POOL_MAX;
}
void lab5_sandbox_end(void) { sb.mode = 0; }
int lab5_sandbox_errors(void) { return sb.errors; }
const char *lab5_sandbox_message(void) { return sb.msg; }
int lab5_sandbox_pool_used(void) { return sb.npool; }
uint64_t lab5_sandbox_pool_page(int i) { return i >= 0 && i < sb.npool ? sb.pool[i] : 0; }
void lab5_sandbox_set_pool_limit(int n) { sb.pool_limit = n < LAB5_POOL_MAX ? n : LAB5_POOL_MAX; }
void lab5_sandbox_free_pool(void) {
    for (int i = 0; i < sb.npool; i++) pmm_free_page(sb.pool[i]);
    sb.npool = 0;
}
