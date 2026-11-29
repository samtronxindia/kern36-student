/* paging.c - build the kernel's initial 4-level page tables (Intel SDM Vol. 3A ch. 4.5).
 *
 * Layout (see include/bootinfo.h):
 *   - identity map [0, top) and HHDM [HHDM_OFFSET, HHDM_OFFSET + top), RW, executable,
 *     with 1 GiB pages if CPUID.80000001h:EDX.Page1GB[26] = 1, else 2 MiB pages.
 *     The two ranges use SEPARATE lower-level tables so the kernel can tear down the
 *     identity map at any level without disturbing the HHDM.
 *   - kernel PT_LOAD segments at their vaddrs with 4 KiB pages and per-segment W/NX.
 * All tables come from one pre-allocated pool (allocated before ExitBootServices).
 */
#include "loader.h"

#define PTE_P   (1ULL << 0)
#define PTE_W   (1ULL << 1)
#define PTE_PS  (1ULL << 7)
#define PTE_NX  (1ULL << 63)
#define PTE_ADDR 0x000ffffffffff000ULL

#define PF_X 1
#define PF_W 2

#define SZ_2M (1ULL << 21)
#define SZ_1G (1ULL << 30)
#define SZ_512G (1ULL << 39)

static inline void cpuid(uint32_t leaf, uint32_t *a, uint32_t *b, uint32_t *c, uint32_t *d) {
    __asm__ volatile("cpuid" : "=a"(*a), "=b"(*b), "=c"(*c), "=d"(*d) : "a"(leaf), "c"(0));
}

void cpu_detect(struct cpu_features *f) {
    uint32_t a, b, c, d;
    memset(f, 0, sizeof *f);
    f->maxphyaddr = 36; /* SDM: default when leaf 80000008h is absent */
    cpuid(0x80000000, &a, &b, &c, &d);
    uint32_t max_ext = a;
    if (max_ext >= 0x80000001) {
        cpuid(0x80000001, &a, &b, &c, &d);
        f->nx = (d >> 20) & 1;
        f->page1gb = (d >> 26) & 1;
    }
    if (max_ext >= 0x80000008) {
        cpuid(0x80000008, &a, &b, &c, &d);
        if ((a & 0xff) >= 32) f->maxphyaddr = a & 0xff;
    }
}

/* Size of the identity/HHDM window: top rounded up to the mapping granularity, clamped
 * to what the CPU can address (bits above MAXPHYADDR in a PTE are reserved -> #PF). */
static uint64_t window_size(const struct cpu_features *f, uint64_t top) {
    uint64_t gran = f->page1gb ? SZ_1G : SZ_2M;
    uint64_t w = ALIGN_UP(top, gran);
    uint64_t lim = f->maxphyaddr >= 52 ? (1ULL << 52) : (1ULL << f->maxphyaddr);
    if (w > lim) w = ALIGN_DOWN(lim, gran);
    return w;
}

uint64_t paging_pages_needed(const struct cpu_features *f, uint64_t top,
                             const struct kernel_image *k) {
    uint64_t w = window_size(f, top);
    uint64_t gib = ALIGN_UP(w, SZ_1G) / SZ_1G;
    uint64_t pdpts = ALIGN_UP(w, SZ_512G) / SZ_512G;
    uint64_t per_window = pdpts + (f->page1gb ? 0 : gib);
    uint64_t kernel = 1 /* PDPT */ + k->size / SZ_1G + 2 /* PDs */ + k->size / SZ_2M + 2 /* PTs */;
    return 1 /* PML4 */ + 2 * per_window + kernel;
}

static uint64_t pool_next, pool_end;

static uint64_t *pt_new(void) {
    if (pool_next >= pool_end) fatal(EFI_OUT_OF_RESOURCES, "paging: page-table pool exhausted");
    uint64_t *t = (uint64_t *)(uintptr_t)pool_next;
    pool_next += PAGE_SIZE;
    memset(t, 0, PAGE_SIZE);
    return t;
}

/* Return the next-level table for entry idx, creating it if absent. Intermediate entries
 * are P|W without NX: permissions are the AND of all levels (SDM 4.6), so the leaf
 * decides. */
static uint64_t *next_level(uint64_t *table, unsigned idx) {
    if (!(table[idx] & PTE_P)) {
        uint64_t *t = pt_new();
        table[idx] = (uint64_t)(uintptr_t)t | PTE_P | PTE_W;
        return t;
    }
    if (table[idx] & PTE_PS) fatal(EFI_LOAD_ERROR, "paging: mapping conflict with a large page");
    return (uint64_t *)(uintptr_t)(table[idx] & PTE_ADDR);
}

#define IDX4(v) (((v) >> 39) & 511)
#define IDX3(v) (((v) >> 30) & 511)
#define IDX2(v) (((v) >> 21) & 511)
#define IDX1(v) (((v) >> 12) & 511)

static void map_window(uint64_t *pml4, uint64_t virt, uint64_t size, int use1g) {
    for (uint64_t pa = 0; pa < size; pa += use1g ? SZ_1G : SZ_2M) {
        uint64_t va = virt + pa;
        uint64_t *pdpt = next_level(pml4, IDX4(va));
        if (use1g) {
            pdpt[IDX3(va)] = pa | PTE_P | PTE_W | PTE_PS;
        } else {
            uint64_t *pd = next_level(pdpt, IDX3(va));
            pd[IDX2(va)] = pa | PTE_P | PTE_W | PTE_PS;
        }
    }
}

static void map_4k(uint64_t *pml4, uint64_t va, uint64_t pa, int writable, int noexec) {
    uint64_t *pdpt = next_level(pml4, IDX4(va));
    uint64_t *pd = next_level(pdpt, IDX3(va));
    uint64_t *pt = next_level(pd, IDX2(va));
    uint64_t *e = &pt[IDX1(va)];
    if (*e & PTE_P) {
        /* Page shared by two segments: grant the union of their permissions. */
        if ((*e & PTE_ADDR) != pa) fatal(EFI_LOAD_ERROR, "paging: kernel page %lx remapped", va);
        if (writable) *e |= PTE_W;
        if (!noexec) *e &= ~PTE_NX;
        return;
    }
    *e = pa | PTE_P | (writable ? PTE_W : 0) | (noexec ? PTE_NX : 0);
}

uint64_t paging_build(const struct cpu_features *f, uint64_t top, const struct kernel_image *k,
                      uint64_t pool, uint64_t pool_pages) {
    pool_next = pool;
    pool_end = pool + pool_pages * PAGE_SIZE;
    uint64_t *pml4 = pt_new();

    uint64_t w = window_size(f, top);
    if (w < top)
        con_printf("  WARNING: memory above %lx exceeds MAXPHYADDR (%u bits), not mapped\n", w,
                   (uint32_t)f->maxphyaddr);
    map_window(pml4, 0, w, f->page1gb);            /* identity */
    map_window(pml4, HHDM_OFFSET, w, f->page1gb);  /* HHDM */

    for (uint32_t i = 0; i < k->nseg; i++) {
        uint64_t s = ALIGN_DOWN(k->seg[i].vaddr, PAGE_SIZE);
        uint64_t e = ALIGN_UP(k->seg[i].vaddr + k->seg[i].memsz, PAGE_SIZE);
        for (uint64_t va = s; va < e; va += PAGE_SIZE)
            map_4k(pml4, va, k->phys_base + (va - k->virt_base), (k->seg[i].flags & PF_W) != 0,
                   f->nx && !(k->seg[i].flags & PF_X));
    }
    con_printf("  page tables: %lu of %lu pool pages used, window %lu MiB with %s pages\n",
               (pool_next - pool) / PAGE_SIZE, pool_pages, w >> 20, f->page1gb ? "1 GiB" : "2 MiB");
    return (uint64_t)(uintptr_t)pml4;
}
