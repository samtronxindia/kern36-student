/* Kernel heap: boundary-tag allocator over a contiguous virtual arena at VMM_HEAP_BASE.
 *
 * Every block = 16-byte header + payload + 16-byte footer; block sizes are multiples of 16
 * so payloads are 16-byte aligned. Header and footer both hold size|FREE, which makes
 * coalescing with either neighbour O(1). Free blocks are also on a doubly linked explicit
 * free list (first fit). The arena grows on demand by mapping fresh pmm pages at its end;
 * memory is not returned to the pmm in this milestone. */
#include <kernel/core.h>
#include <kernel/io.h>
#include <kernel/mm.h>
#include <kernel/printk.h>
#include <kernel/string.h>

#define HDR_MAGIC 0x4E49545248454150ULL /* "PAEHRTIN" */
#define FREE_BIT  1ULL
#define HDR_SIZE  16
#define FTR_SIZE  16
#define MIN_BLOCK (HDR_SIZE + 16 + FTR_SIZE) /* payload must hold the free-list links */
#define GROW_MIN  (64 * 1024)

struct hdr { uint64_t magic; uint64_t size_free; };
struct free_links { struct hdr *next, *prev; };

static uint64_t heap_start, heap_end; /* [start, end) is mapped */
static struct hdr *free_head;
static uint64_t heap_free_bytes;      /* sum of free block sizes (incl. overhead) */

static inline uint64_t bsize(const struct hdr *h) { return h->size_free & ~15ULL; }
static inline int bfree(const struct hdr *h) { return h->size_free & FREE_BIT; }
static inline struct hdr *footer(struct hdr *h) { return (struct hdr *)((uint8_t *)h + bsize(h) - FTR_SIZE); }
static inline struct free_links *links(struct hdr *h) { return (struct free_links *)(h + 1); }

static void set_block(struct hdr *h, uint64_t size, int is_free) {
    h->magic = HDR_MAGIC;
    h->size_free = size | (is_free ? FREE_BIT : 0);
    struct hdr *f = footer(h);
    f->magic = HDR_MAGIC;
    f->size_free = h->size_free;
}

static void list_remove(struct hdr *h) {
    struct free_links *l = links(h);
    if (l->prev) links(l->prev)->next = l->next; else free_head = l->next;
    if (l->next) links(l->next)->prev = l->prev;
}

static void list_push(struct hdr *h) {
    links(h)->prev = NULL;
    links(h)->next = free_head;
    if (free_head) links(free_head)->prev = h;
    free_head = h;
}

/* Insert a free block, merging with free neighbours. */
static void release(struct hdr *h) {
    uint64_t size = bsize(h);
    heap_free_bytes += size;
    uint64_t next_addr = (uint64_t)h + size;
    if (next_addr < heap_end) {
        struct hdr *n = (struct hdr *)next_addr;
        if (n->magic != HDR_MAGIC) panic("heap: corrupt block header at %p", (void *)n);
        if (bfree(n)) { list_remove(n); size += bsize(n); }
    }
    if ((uint64_t)h > heap_start) {
        struct hdr *pf = (struct hdr *)((uint8_t *)h - FTR_SIZE);
        if (pf->magic != HDR_MAGIC) panic("heap: corrupt block footer at %p", (void *)pf);
        if (bfree(pf)) {
            struct hdr *p = (struct hdr *)((uint8_t *)h - bsize(pf));
            list_remove(p);
            size += bsize(p);
            h = p;
        }
    }
    set_block(h, size, 1);
    list_push(h);
}

static int grow(uint64_t need) {
    uint64_t bytes = PAGE_ALIGN_UP(need > GROW_MIN ? need : GROW_MIN);
    if (heap_end + bytes > VMM_HEAP_BASE + VMM_HEAP_SIZE) return -1;
    uint64_t start = heap_end;
    for (uint64_t off = 0; off < bytes; off += PAGE_SIZE) {
        uint64_t p = pmm_alloc_page();
        if (!p || vmm_map_page(start + off, p, VMM_WRITE | VMM_NX | VMM_GLOBAL) < 0) {
            if (p) pmm_free_page(p);
            bytes = off; /* keep what we got */
            break;
        }
    }
    if (bytes < MIN_BLOCK) {
        for (uint64_t off = 0; off < bytes; off += PAGE_SIZE) {
            pmm_free_page(vmm_virt_to_phys(start + off));
            vmm_unmap_page(start + off);
        }
        return -1;
    }
    heap_end = start + bytes;
    struct hdr *h = (struct hdr *)start;
    set_block(h, bytes, 0);
    release(h); /* merges with a free last block */
    return 0;
}

void *kmalloc(size_t size) {
    if (!size || size > (1ULL << 36) || !heap_start) return NULL;
    uint64_t need = ((size + 15) & ~15ULL) + HDR_SIZE + FTR_SIZE;
    if (need < MIN_BLOCK) need = MIN_BLOCK;

    uint64_t f = irq_save();
    struct hdr *h;
    for (;;) {
        for (h = free_head; h; h = links(h)->next)
            if (bsize(h) >= need) break;
        if (h) break;
        if (grow(need) < 0) { irq_restore(f); return NULL; }
    }
    list_remove(h);
    uint64_t total = bsize(h);
    heap_free_bytes -= total;
    if (total - need >= MIN_BLOCK) {
        set_block(h, need, 0);
        struct hdr *rest = (struct hdr *)((uint8_t *)h + need);
        set_block(rest, total - need, 0);
        release(rest);
    } else {
        set_block(h, total, 0);
    }
    irq_restore(f);
    return h + 1;
}

void *kzalloc(size_t size) {
    void *p = kmalloc(size);
    if (p) memset(p, 0, size);
    return p;
}

void kfree(void *p) {
    if (!p) return;
    struct hdr *h = (struct hdr *)p - 1;
    if ((uint64_t)h < heap_start || (uint64_t)h >= heap_end || ((uint64_t)p & 15))
        panic("kfree: %p is not a heap pointer", p);
    if (h->magic != HDR_MAGIC || footer(h)->magic != HDR_MAGIC ||
        footer(h)->size_free != h->size_free)
        panic("kfree: corrupt block at %p (overflow or bad pointer)", p);
    if (bfree(h)) panic("kfree: double free of %p", p);
    uint64_t f = irq_save();
    release(h);
    irq_restore(f);
}

void heap_init(void) {
    heap_start = heap_end = VMM_HEAP_BASE;
    if (grow(GROW_MIN) < 0) panic("heap: cannot map initial arena");
    kprintf("heap: arena at %lx, %lu KiB initially\n", heap_start, (heap_end - heap_start) / 1024);

#if CORE_SELFTEST
    {
        static void *ptrs[200];
        uint64_t pmm_before = pmm_free_bytes();
        for (int i = 0; i < 200; i++) {
            size_t sz = 1 + (size_t)((i * 7919) % 3000);
            ptrs[i] = kmalloc(sz);
            KASSERT(ptrs[i] && !((uint64_t)ptrs[i] & 15));
            memset(ptrs[i], (uint8_t)i, sz);
        }
        void *big = kmalloc(1 << 20); /* forces growth */
        KASSERT(big);
        memset(big, 0xAB, 1 << 20);
        for (int i = 0; i < 200; i += 2) kfree(ptrs[i]);
        for (int i = 1; i < 200; i += 2) {
            size_t sz = 1 + (size_t)((i * 7919) % 3000);
            for (size_t k = 0; k < sz; k++) KASSERT(((uint8_t *)ptrs[i])[k] == (uint8_t)i);
            kfree(ptrs[i]);
        }
        kfree(big);
        uint8_t *z = kzalloc(5000);
        KASSERT(z);
        for (int k = 0; k < 5000; k++) KASSERT(z[k] == 0);
        kfree(z);
        /* Everything freed: the arena must have coalesced back into a single block. */
        KASSERT(free_head && !links(free_head)->next && bsize(free_head) == heap_end - heap_start);
        KASSERT(heap_free_bytes == heap_end - heap_start);
        kprintf("heap: selftest ok (201 allocs, coalesced to one %lu KiB block, %lu KiB from pmm)\n",
                (heap_end - heap_start) / 1024, (pmm_before - pmm_free_bytes()) / 1024);
    }
#endif
}

void heap_stats(uint64_t *arena_bytes, uint64_t *free_bytes) {
    uint64_t f = irq_save();
    *arena_bytes = heap_end - heap_start;
    *free_bytes = heap_free_bytes;
    irq_restore(f);
}
