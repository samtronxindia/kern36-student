/* Physical page allocator: one bit per 4 KiB page (1 = used/unavailable), covering
 * [0, end of the highest BOOT_MEM_USABLE region). Only BOOT_MEM_USABLE pages ever become
 * free; everything else (including BOOTLOADER memory, which holds boot_info and the
 * bootloader's page tables) stays reserved. Page 0 is never handed out so that 0 can mean
 * "out of memory". The bitmap itself lives in the first usable region large enough for it
 * and is accessed through the HHDM. */
#include <kernel/core.h>
#include <kernel/io.h>
#include <kernel/mm.h>
#include <kernel/printk.h>
#include <kernel/string.h>

static uint64_t *bitmap;
static uint64_t npages;      /* pages covered by the bitmap */
static uint64_t free_pages;
static uint64_t total_bytes;
static uint64_t search_hint; /* word index where the last single-page search succeeded */

/* Copy of the usable ranges so a stray pmm_free of firmware/reserved memory is caught. */
#define MAX_USABLE_RANGES 256
static struct { uint64_t base, end; } usable[MAX_USABLE_RANGES];
static int nusable;

static int is_usable_range(uint64_t base, uint64_t end) {
    for (int i = 0; i < nusable; i++)
        if (base >= usable[i].base && end <= usable[i].end) return 1;
    return nusable == MAX_USABLE_RANGES; /* table overflowed: cannot tell, allow */
}

static inline int test_bit(uint64_t p) { return (bitmap[p / 64] >> (p % 64)) & 1; }
static inline void set_bit(uint64_t p) { bitmap[p / 64] |= 1ULL << (p % 64); }
static inline void clr_bit(uint64_t p) { bitmap[p / 64] &= ~(1ULL << (p % 64)); }

static void mark_range(uint64_t first, uint64_t count, int used) {
    for (uint64_t p = first; p < first + count && p < npages; p++) {
        if (used && !test_bit(p)) { set_bit(p); free_pages--; }
        else if (!used && test_bit(p)) { clr_bit(p); free_pages++; }
    }
}

void pmm_init(const struct boot_info *bi) {
    uint64_t top = 0;
    for (uint64_t i = 0; i < bi->mmap_count; i++) {
        const struct boot_mmap_entry *e = &bi->mmap[i];
        uint32_t t = e->type;
        if (t == BOOT_MEM_USABLE && e->base + e->length > top) top = e->base + e->length;
        if (t == BOOT_MEM_USABLE || t == BOOT_MEM_BOOTLOADER || t == BOOT_MEM_KERNEL)
            total_bytes += e->length;
    }
    if (!top) panic("pmm: no usable memory in the boot memory map");

    npages = PAGE_ALIGN_DOWN(top) / PAGE_SIZE;
    uint64_t words = (npages + 63) / 64;
    uint64_t bm_bytes = PAGE_ALIGN_UP(words * 8);

    /* Place the bitmap in usable memory, skipping page 0; prefer memory above 1 MiB so
     * low pages stay available for things that need them (e.g. an SMP trampoline). */
    uint64_t bm_phys = 0;
    for (int pass = 0; pass < 2 && !bm_phys; pass++) {
        for (uint64_t i = 0; i < bi->mmap_count && !bm_phys; i++) {
            const struct boot_mmap_entry *e = &bi->mmap[i];
            if (e->type != BOOT_MEM_USABLE) continue;
            uint64_t base = PAGE_ALIGN_UP(e->base), end = PAGE_ALIGN_DOWN(e->base + e->length);
            if (base == 0) base = PAGE_SIZE;
            if (pass == 0 && base < 0x100000) base = 0x100000;
            if (end > base && end - base >= bm_bytes) bm_phys = base;
        }
    }
    if (!bm_phys) panic("pmm: no usable region can hold the %lu KiB bitmap", bm_bytes / 1024);

    bitmap = phys_to_virt(bm_phys);
    memset(bitmap, 0xFF, words * 8); /* everything used by default */
    free_pages = 0;

    for (uint64_t i = 0; i < bi->mmap_count; i++) {
        const struct boot_mmap_entry *e = &bi->mmap[i];
        if (e->type != BOOT_MEM_USABLE) continue;
        /* The contract says entries are page aligned; round inward anyway. */
        uint64_t base = PAGE_ALIGN_UP(e->base), end = PAGE_ALIGN_DOWN(e->base + e->length);
        if (end <= base) continue;
        mark_range(base / PAGE_SIZE, (end - base) / PAGE_SIZE, 0);
        if (nusable < MAX_USABLE_RANGES) {
            /* Merge with the previous range when adjacent (the map is sorted). */
            if (nusable && usable[nusable - 1].end == base) usable[nusable - 1].end = end;
            else { usable[nusable].base = base; usable[nusable].end = end; nusable++; }
        } else {
            nusable = MAX_USABLE_RANGES;
        }
    }
    mark_range(0, 1, 1);                                   /* page 0: never */
    mark_range(bm_phys / PAGE_SIZE, bm_bytes / PAGE_SIZE, 1); /* the bitmap itself */

    kprintf("pmm: %lu pages free (%lu MiB), bitmap %lu KiB at phys %lx, top %lx\n", free_pages,
            (uint64_t)((free_pages * PAGE_SIZE) >> 20), bm_bytes / 1024, bm_phys, top);

#if CORE_SELFTEST
    uint64_t before = pmm_free_bytes();
    uint64_t pages[64];
    for (int i = 0; i < 64; i++) {
        pages[i] = pmm_alloc_page();
        KASSERT(pages[i] && !(pages[i] & (PAGE_SIZE - 1)));
        *(volatile uint64_t *)phys_to_virt(pages[i]) = pages[i] ^ 0x5a5a5a5a5a5a5a5aULL;
    }
    for (int i = 0; i < 64; i++) {
        KASSERT(*(volatile uint64_t *)phys_to_virt(pages[i]) == (pages[i] ^ 0x5a5a5a5a5a5a5a5aULL));
        for (int j = 0; j < i; j++) KASSERT(pages[i] != pages[j]);
    }
    for (int i = 0; i < 64; i += 2) pmm_free_page(pages[i]);
    uint64_t run = pmm_alloc_pages(37);
    KASSERT(run);
    for (int i = 0; i < 37; i++) KASSERT(test_bit(run / PAGE_SIZE + i));
    pmm_free_pages(run, 37);
    for (int i = 1; i < 64; i += 2) pmm_free_page(pages[i]);
    KASSERT(pmm_free_bytes() == before);
    kprintf("pmm: selftest ok (64 single pages, 37-page run at %lx)\n", run);
#endif
}

uint64_t pmm_alloc_pages(size_t count) {
    if (!count || !bitmap) return 0;
    uint64_t f = irq_save();
    uint64_t result = 0;
    if (count == 1) {
        uint64_t words = (npages + 63) / 64;
        for (uint64_t k = 0; k < words && !result; k++) {
            uint64_t w = (search_hint + k) % words;
            if (bitmap[w] == ~0ULL) continue;
            uint64_t p = w * 64 + (uint64_t)__builtin_ctzll(~bitmap[w]);
            if (p >= npages) continue;
            search_hint = w;
            result = p;
        }
    } else {
        /* First fit over the whole bitmap; skip full words quickly. */
        uint64_t run = 0, start = 0;
        for (uint64_t p = 1; p < npages; p++) {
            if ((p % 64) == 0 && bitmap[p / 64] == ~0ULL) { run = 0; p += 63; continue; }
            if (test_bit(p)) { run = 0; continue; }
            if (!run) start = p;
            if (++run == count) { result = start; break; }
        }
    }
    if (result) mark_range(result, count, 1);
    irq_restore(f);
    return result * PAGE_SIZE;
}

uint64_t pmm_alloc_page(void) { return pmm_alloc_pages(1); }

void pmm_free_pages(uint64_t phys, size_t count) {
    if (phys & (PAGE_SIZE - 1)) panic("pmm: free of unaligned address %lx", phys);
    uint64_t first = phys / PAGE_SIZE;
    if (first == 0 || first + count > npages)
        panic("pmm: free of %lx (+%lu pages) outside managed memory", phys, (uint64_t)count);
    if (!is_usable_range(phys, phys + count * PAGE_SIZE))
        panic("pmm: free of %lx (+%lu pages): not usable RAM", phys, (uint64_t)count);
    uint64_t f = irq_save();
    for (uint64_t p = first; p < first + count; p++)
        if (!test_bit(p)) panic("pmm: double free of page %lx", (uint64_t)(p * PAGE_SIZE));
    mark_range(first, count, 0);
    irq_restore(f);
}

void pmm_free_page(uint64_t phys) { pmm_free_pages(phys, 1); }
uint64_t pmm_total_bytes(void) { return total_bytes; }
uint64_t pmm_free_bytes(void) { return free_pages * PAGE_SIZE; }
uint64_t pmm_page_limit(void) { return npages; }
