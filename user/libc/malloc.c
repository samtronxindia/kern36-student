/* malloc.c - the kern36 user-space memory allocator: an explicit free list with boundary
 * tags, block splitting and immediate coalescing (see OSTEP chapter 17, "Free-Space
 * Management").
 *
 * WHERE THE MEMORY COMES FROM
 *   The heap is one or more ARENAS: contiguous regions obtained from the kernel. Normally
 *   there is one arena that grows with brk()/sbrk() (the "program break", just after the
 *   program's data). If the break cannot grow (brk unsupported or out of address space), a
 *   new arena is made with mmap(). Requests of MMAP_THRESHOLD bytes or more skip the heap
 *   entirely and get their own mmap() mapping, which free() returns with munmap().
 *
 * BLOCK LAYOUT (every size is a multiple of 16; payloads are 16-byte aligned)
 *
 *        allocated block                         free block
 *   +--------------------------+         +--------------------------+
 *   | header: size | flags     |  8 B    | header: size | flags     |
 *   +--------------------------+ <- ptr  +--------------------------+
 *   | payload (what malloc     |         | next free block          |  8 B
 *   |   returned)              |         | prev free block          |  8 B
 *   |                          |         | (unused)                 |
 *   +--------------------------+         +--------------------------+
 *   | footer: copy of header   |  8 B    | footer: copy of header   |  8 B
 *   +--------------------------+         +--------------------------+
 *
 *   The header and footer ("boundary tags", Knuth) both hold the block size and the IN_USE
 *   bit. The footer of the block just before us lets free() find that block's start, so
 *   both neighbours of a freed block can be checked and merged in O(1).
 *
 * ARENA LAYOUT
 *   [prologue: a 16-byte allocated block][block][block]...[epilogue: header of size 0, in use]
 *   The prologue and epilogue are permanently "allocated" sentinels, so coalescing never
 *   has to check whether it is at either end of the arena.
 *
 * POLICIES (each one a small function, easy to change in a lab)
 *   find_fit():    which free block serves a request. FIT_POLICY selects first fit (the
 *                  first block in the list that is large enough) or best fit (the smallest
 *                  block that is large enough).
 *   free list:     LIFO: freed blocks are pushed at the head of a doubly linked list.
 *   split():       a block larger than needed is split if the rest can hold a minimal free
 *                  block (32 bytes); the remainder goes back on the free list.
 *   coalesce():    on free, merge with a free neighbour on either side immediately.
 *
 * DEBUGGING
 *   malloc_check() walks every arena and verifies all invariants. Setting the environment
 *   variable MALLOC_CHECK=1 makes every malloc/free run it, fills new memory with 0xAA and
 *   freed memory with 0xDD (so use-after-free shows up as 0xdddddddd...). malloc_stats()
 *   prints the heap's arenas and free list.
 *
 * THREADS
 *   With threads (libc/pthread.c), one lock (__malloc_lock) around each public entry point
 *   serializes the threads: simple and enough for a teaching allocator. A program that
 *   never creates a thread takes no lock (one test of __libc_threaded), so its heap, its
 *   timing and what mallocwatch shows are exactly as before.
 *
 * TRACING (mallocwatch(1), docs/observe-vm.md)
 *   MALLOC_TRACE=FD in the environment (read once, with MALLOC_CHECK) makes malloc, free
 *   and realloc write a text record of what they did to file descriptor FD: the splits,
 *   coalescing and heap growth, then the operation, then every block of the heap and the
 *   free list in order (format: mtrace_* below). Without it, each place that could record
 *   costs one test of a variable. */
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdio.h>
#include <errno.h>
#include "internal.h"
#include <unistd.h>
#include <sys/mman.h>
#include <stdarg.h>

#ifdef K36_VALGRIND
/* Optional: tell valgrind's memcheck about our blocks so it can find leaks and invalid
 * accesses in programs using this allocator (tests only; see user/Makefile). */
#include <valgrind/valgrind.h>
#include <valgrind/memcheck.h>
#define VG_MALLOC(p, n) VALGRIND_MALLOCLIKE_BLOCK(p, n, 0, 0)
#define VG_FREE(p) VALGRIND_FREELIKE_BLOCK(p, 0)
#define VG_RESIZE(p, o, n) VALGRIND_RESIZEINPLACE_BLOCK(p, o, n, 0)
#define VG_NOACCESS(p, n) VALGRIND_MAKE_MEM_NOACCESS(p, n)
#define VG_DEFINED(p, n) VALGRIND_MAKE_MEM_DEFINED(p, n)
/* the allocator reads and writes its own boundary tags and free-list links inside blocks
 * valgrind considers free: do not report those */
#define VG_ENTER() VALGRIND_DISABLE_ERROR_REPORTING
#define VG_LEAVE() VALGRIND_ENABLE_ERROR_REPORTING
#else
#define VG_ENTER() ((void)0)
#define VG_LEAVE() ((void)0)
#define VG_MALLOC(p, n) ((void)0)
#define VG_FREE(p) ((void)0)
#define VG_RESIZE(p, o, n) ((void)0)
#define VG_NOACCESS(p, n) ((void)0)
#define VG_DEFINED(p, n) ((void)0)
#endif

#define FIT_FIRST 1
#define FIT_BEST 2
#ifndef FIT_POLICY
#define FIT_POLICY FIT_FIRST
#endif

#define ALIGN 16
#define WORD 8                        /* header or footer */
#define OVERHEAD (2 * WORD)           /* header + footer */
#define MIN_BLOCK 32                  /* header + next + prev + footer */
#define MMAP_THRESHOLD (128 * 1024)   /* requests this large get their own mapping */
#define ARENA_GROW (64 * 1024)        /* grow the heap at least this much at a time */
#define MAX_ARENAS 64

#define IN_USE 1ul
#define MMAPPED 2ul
#define FLAGS (IN_USE | MMAPPED)

typedef uint64_t word_t;

/* A free block, seen from its header. Allocated blocks only use `header`. */
struct block {
    word_t header;
    struct block *next, *prev;        /* valid only while the block is free */
};

static struct block *free_list;       /* head of the doubly linked list of free blocks */
static struct { char *start, *end, *map_end; } arenas[MAX_ARENAS]; /* end: after epilogue */
static int narenas;
static int debug = -1;                /* -1: not checked yet; 1: MALLOC_CHECK is set */
static int trace_fd = -1;             /* MALLOC_TRACE: where records go (-1: off) */
#define TRACING __builtin_expect(trace_fd >= 0, 0)
static void mtrace_ev(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static size_t mmapped_bytes, mmapped_count;

/* ---- boundary tag helpers ------------------------------------------------------------ */
static inline size_t bsize(const struct block *b) { return b->header & ~FLAGS; }
static inline int used(const struct block *b) { return (b->header & IN_USE) != 0; }
static inline word_t *footer(struct block *b) { return (word_t *)((char *)b + bsize(b) - WORD); }
static inline void *payload(struct block *b) { return (char *)b + WORD; }
static inline struct block *from_payload(void *p) { return (struct block *)((char *)p - WORD); }
static inline struct block *next_block(struct block *b) { return (struct block *)((char *)b + bsize(b)); }
/* The block before b ends just before b; its footer tells how long it is. */
static inline struct block *prev_block(struct block *b) {
    word_t prev_footer = *(word_t *)((char *)b - WORD);
    return (struct block *)((char *)b - (prev_footer & ~FLAGS));
}
/* Write the same tag into header and footer. */
static inline void set_tags(struct block *b, size_t size, word_t flags) {
    VG_DEFINED(b, WORD);                                   /* (valgrind build only) */
    VG_DEFINED((char *)b + size - WORD, WORD);
    b->header = size | flags;
    *footer(b) = size | flags;
}

static struct block *first_block(int a) {
    return (struct block *)((((uintptr_t)arenas[a].start + 15) & ~(uintptr_t)15) + 8);
}

/* Block size needed to hold n bytes: payload + header + footer, rounded up to 16. */
static size_t block_size_for(size_t n) {
    if (n > SIZE_MAX / 2) return 0;
    size_t s = (n + OVERHEAD + ALIGN - 1) & ~(size_t)(ALIGN - 1);
    return s < MIN_BLOCK ? MIN_BLOCK : s;
}

/* ---- the free list ------------------------------------------------------------------- */
static void list_push(struct block *b) {
    VG_DEFINED(&b->next, 2 * sizeof(void *));
    b->prev = 0;
    b->next = free_list;
    if (free_list) free_list->prev = b;
    free_list = b;
}

static void list_remove(struct block *b) {
    if (b->prev) b->prev->next = b->next;
    else free_list = b->next;
    if (b->next) b->next->prev = b->prev;
}

/* POLICY: choose a free block of at least `size` bytes, or NULL. */
static struct block *find_fit(size_t size) {
#if FIT_POLICY == FIT_BEST
    struct block *best = 0;
    for (struct block *b = free_list; b; b = b->next)
        if (bsize(b) >= size && (!best || bsize(b) < bsize(best))) {
            best = b;
            if (bsize(b) == size) break; /* cannot do better than exact */
        }
    return best;
#else
    for (struct block *b = free_list; b; b = b->next)
        if (bsize(b) >= size) return b;
    return 0;
#endif
}

/* Merge the free block b with free neighbours. b must not be on the list; the result is
 * not on the list either. Returns the (possibly moved) start of the merged block. */
static struct block *coalesce(struct block *b) {
    size_t size = bsize(b);
    struct block *nb = next_block(b);
    int merged = 0;
    if (!used(nb)) {                   /* absorb the next block */
        list_remove(nb);
        size += bsize(nb);
        merged |= 1;
    }
    struct block *pb = prev_block(b);
    if (!used(pb)) {                   /* let the previous block absorb us */
        list_remove(pb);
        size += bsize(pb);
        b = pb;
        merged |= 2;
    }
    set_tags(b, size, 0);
    if (TRACING && merged)
        mtrace_ev("ev coalesce %s %#lx %zu\n", merged == 3 ? "both" : merged == 1 ? "next" : "prev",
                  (unsigned long)payload(b), size);
    return b;
}

/* Mark `size` bytes at the start of free block b (not on the list) as allocated; put any
 * usable remainder back on the free list. */
static void place(struct block *b, size_t size) {
    size_t total = bsize(b);
    if (total - size >= MIN_BLOCK) {
        set_tags(b, size, IN_USE);
        struct block *rest = next_block(b);
        set_tags(rest, total - size, 0);
        list_push(rest);
        if (TRACING) mtrace_ev("ev split %#lx %zu %zu %zu\n", (unsigned long)payload(b), total, size, total - size);
    } else {
        set_tags(b, total, IN_USE);    /* too small to split: hand out the whole block */
    }
}

/* ---- getting memory from the kernel -------------------------------------------------- */
/* Build an arena in [start, start+len): prologue, one free block, epilogue. */
static struct block *new_arena(char *start, size_t len) {
    if (narenas == MAX_ARENAS) return 0;
    /* First header must sit at 8 mod 16 so payloads are 16-aligned. */
    char *p = (char *)(((uintptr_t)start + 15) & ~(uintptr_t)15) + 8;
    char *end = start + len;
    struct block *prologue = (struct block *)p;
    set_tags(prologue, 16, IN_USE);
    struct block *b = next_block(prologue);
    size_t size = (size_t)((end - WORD - (char *)b)) & ~(size_t)(ALIGN - 1);
    set_tags(b, size, 0);
    struct block *epilogue = next_block(b);
    epilogue->header = 0 | IN_USE;
    arenas[narenas].start = start;
    arenas[narenas].end = (char *)epilogue + WORD;
    arenas[narenas].map_end = end;
    narenas++;
    return b;
}

/* Get at least `need` more bytes of heap. Returns a free block (not on the list). */
static struct block *grow(size_t need) {
    size_t len = need + 64 > ARENA_GROW ? (need + 64 + 4095) & ~(size_t)4095 : ARENA_GROW;
    char *old = sbrk(0);
    if (old != (char *)-1 && narenas > 0 && arenas[narenas - 1].map_end == old) {
        /* The break is right after our last arena: extend it in place. The old epilogue
         * header becomes the header of the new free block. */
        if (sbrk((long)len) == old) {
            if (TRACING) mtrace_ev("ev grow brk %zu %#lx\n", len, (unsigned long)old);
            char *epi = arenas[narenas - 1].end - WORD;
            struct block *b = (struct block *)epi;
            size_t size = (size_t)(old + len - WORD - epi) & ~(size_t)(ALIGN - 1);
            set_tags(b, size, 0);
            struct block *epilogue = next_block(b);
            epilogue->header = 0 | IN_USE;
            arenas[narenas - 1].end = (char *)epilogue + WORD;
            arenas[narenas - 1].map_end = old + len;
            return coalesce(b);
        }
    }
    char *mem = sbrk((long)len);
    if (mem == (char *)-1) {
        mem = mmap(0, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (mem == MAP_FAILED) return 0;
        if (TRACING) mtrace_ev("ev arena mmap %zu %#lx\n", len, (unsigned long)mem);
    } else if (TRACING) {
        mtrace_ev("ev arena brk %zu %#lx\n", len, (unsigned long)mem);
    }
    struct block *b = new_arena(mem, len);
    if (!b) errno = ENOMEM;
    return b;
}

/* Requests >= MMAP_THRESHOLD: a private mapping with a header 8 bytes in, so the payload is
 * 16-aligned. The header records the mapping length with the MMAPPED flag. */
static void *big_alloc(size_t n) {
    size_t len = (n + 16 + 4095) & ~(size_t)4095;
    if (len < n) { errno = ENOMEM; return 0; }
    char *m = mmap(0, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (m == MAP_FAILED) { errno = ENOMEM; return 0; }
    struct block *b = (struct block *)(m + 8);
    b->header = len | MMAPPED | IN_USE;
    if (TRACING) mtrace_ev("ev big mmap %zu %#lx\n", len, (unsigned long)m);
    mmapped_bytes += len;
    mmapped_count++;
    return payload(b);
}

static void big_free(struct block *b) {
    size_t len = bsize(b);
    mmapped_bytes -= len;
    mmapped_count--;
    if (TRACING) mtrace_ev("ev big munmap %zu %#lx\n", len, (unsigned long)((char *)b - 8));
    munmap((char *)b - 8, len);
}

static void check_debug(void) {
    if (debug >= 0) return;
    debug = 0;
    const char *e = getenv("MALLOC_CHECK");
    if (e && *e && *e != '0') debug = 1;
    e = getenv("MALLOC_TRACE");
    if (e && *e >= '0' && *e <= '9') trace_fd = atoi(e);
}

static void debug_check(const char *where) {
    if (malloc_check() < 0) {
        fprintf(stderr, "malloc: heap corrupted (detected in %s)\n", where);
        abort();
    }
}

/* ---- the public interface ------------------------------------------------------------ */
static void *malloc_impl(size_t n) {
    check_debug();
    if (debug) debug_check("malloc");
    if (n == 0) n = 1;
    if (n >= MMAP_THRESHOLD) {
        void *p = big_alloc(n);
        if (p) VG_MALLOC(p, n);
        return p;
    }
    size_t size = block_size_for(n);
    struct block *b = find_fit(size);
    if (b) list_remove(b);
    else if (!(b = grow(size))) { errno = ENOMEM; return 0; }
    else if (bsize(b) < size) { list_push(b); errno = ENOMEM; return 0; }
    place(b, size);
    void *p = payload(b);
    if (debug) memset(p, 0xaa, bsize(b) - OVERHEAD);
    VG_MALLOC(p, n);
    return p;
}

static void free_impl(void *p) {
    if (!p) return;
    check_debug();
    struct block *b = from_payload(p);
    VG_FREE(p);
    VG_DEFINED(b, WORD);
    if (b->header & MMAPPED) { big_free(b); return; }
    if (!used(b) || (b->header & ~FLAGS) < MIN_BLOCK || bsize(b) % ALIGN ||
        *footer(b) != b->header) {
        fprintf(stderr, "free(): invalid pointer %p (double free or corruption)\n", p);
        abort();
    }
    if (debug) memset(p, 0xdd, bsize(b) - OVERHEAD);
    set_tags(b, bsize(b), 0);
    b = coalesce(b);
    list_push(b);
    if (debug) debug_check("free");
}

void *calloc(size_t count, size_t size) {
    if (size && count > SIZE_MAX / size) { errno = ENOMEM; return 0; }
    size_t n = count * size;
    void *p = malloc(n);
    if (p) memset(p, 0, n); /* (fresh mmap memory is already zero, but heap blocks are not) */
    return p;
}

static void *realloc_impl(void *p, size_t n) {
    if (!p) return malloc_impl(n);
    if (n == 0) { free_impl(p); return 0; }
    struct block *b = from_payload(p);
    VG_DEFINED(b, WORD);
    size_t have = (b->header & MMAPPED) ? bsize(b) - 16 : bsize(b) - OVERHEAD;
#ifdef K36_VALGRIND
    /* valgrind needs the exact old size for an in-place resize; always move instead */
    if (0) {
#else
    if (!(b->header & MMAPPED) && n < MMAP_THRESHOLD) {
#endif
        size_t size = block_size_for(n);
        if (size <= bsize(b)) {                     /* shrinking: split off the tail */
            if (bsize(b) - size >= MIN_BLOCK) {
                size_t total = bsize(b);
                set_tags(b, size, IN_USE);
                struct block *rest = next_block(b);
                set_tags(rest, total - size, 0);
                rest = coalesce(rest);
                list_push(rest);
            }
            VG_RESIZE(p, have, n);
            return p;
        }
        struct block *nb = next_block(b);           /* growing into a free neighbour */
        if (!used(nb) && bsize(b) + bsize(nb) >= size) {
            list_remove(nb);
            size_t total = bsize(b) + bsize(nb);
            set_tags(b, total, IN_USE);
            if (total - size >= MIN_BLOCK) {
                set_tags(b, size, IN_USE);
                struct block *rest = next_block(b);
                set_tags(rest, total - size, 0);
                list_push(rest);
            }
            VG_RESIZE(p, have, n);
            return p;
        }
    }
#ifndef K36_VALGRIND
    else if ((b->header & MMAPPED) && n <= have && n >= MMAP_THRESHOLD / 2) {
        VG_RESIZE(p, have, n);
        return p;                                   /* a big block stays big enough */
    }
#endif
    void *q = malloc_impl(n);
    if (!q) return 0;
    memcpy(q, p, have < n ? have : n);
    free_impl(p);
    return q;
}

/* ---- tracing (MALLOC_TRACE=FD, read by mallocwatch) -------------------------------------
 * One RECORD per malloc/free/realloc, lines of text ending with "end":
 *   ev split PAYLOAD TOTAL USED REST     a free block of TOTAL bytes was split
 *   ev coalesce next|prev|both PAYLOAD SIZE   a freed block merged with free neighbours
 *   ev grow brk LEN OLD_BREAK            the last arena grew in place with sbrk
 *   ev arena brk|mmap LEN START          a new arena
 *   ev big mmap|munmap LEN START         a request >= 128 KiB has its own mapping
 *   op PID malloc N PAYLOAD BLOCKSIZE | op PID free PAYLOAD BLOCKSIZE |
 *   op PID realloc OLD N NEW BLOCKSIZE   (PAYLOAD 0x0: the call failed)
 *   heap ARENA START END u|f SIZE ...    every block of every arena, in address order
 *   list PAYLOAD:SIZE ...                the free list, in list order
 *   mmapped BYTES COUNT
 *   end
 * Numbers are decimal, addresses hex. Records are buffered and written with write(2) when
 * complete; a failing write (the reader went away) turns tracing off. */
static char tbuf[4096];
static size_t tlen;

static void tflush(void) {
    size_t off = 0;
    while (off < tlen && trace_fd >= 0) {
        long n = write(trace_fd, tbuf + off, tlen - off);
        if (n <= 0) { if (errno == EINTR) continue; trace_fd = -1; break; }
        off += (size_t)n;
    }
    tlen = 0;
}

static void tvput(const char *fmt, va_list ap) {
    char line[160];
    int n = vsnprintf(line, sizeof line, fmt, ap);
    if (n < 0) return;
    if ((size_t)n >= sizeof line) n = sizeof line - 1;
    if (tlen + (size_t)n > sizeof tbuf) tflush();
    memcpy(tbuf + tlen, line, (size_t)n);
    tlen += (size_t)n;
}

static void tput(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void tput(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    tvput(fmt, ap);
    va_end(ap);
}

static void mtrace_ev(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    tvput(fmt, ap);
    va_end(ap);
}

static void mtrace_end(void) {
    for (int a = 0; a < narenas; a++) {
        tput("heap %d %#lx %#lx", a, (unsigned long)arenas[a].start, (unsigned long)arenas[a].end);
        int shown = 0;
        struct block *b = first_block(a);
        for (b = next_block(b); bsize(b) != 0; b = next_block(b)) {
            if (++shown > 512) { tput(" ..."); break; }
            tput(" %c%zu", used(b) ? 'u' : 'f', bsize(b));
        }
        tput("\n");
    }
    tput("list");
    int shown = 0;
    for (struct block *b = free_list; b && shown < 512; b = b->next, shown++)
        tput(" %#lx:%zu", (unsigned long)payload(b), bsize(b));
    tput("\nmmapped %zu %zu\nend\n", mmapped_bytes, mmapped_count);
    tflush();
}

static size_t block_of(void *p) {
    if (!p) return 0;
    struct block *b = from_payload(p);
    return bsize(b);
}

/* The public entry points (the wrappers only matter for the valgrind build and tracing). */
void *malloc(size_t n) {
    VG_ENTER();
    __libc_lock(&__malloc_lock);
    void *p = malloc_impl(n);
    if (TRACING) {
        tput("op %d malloc %zu %#lx %zu\n", (int)getpid(), n, (unsigned long)p, block_of(p));
        mtrace_end();
    }
    __libc_unlock(&__malloc_lock);
    VG_LEAVE();
    return p;
}

void free(void *p) {
    VG_ENTER();
    __libc_lock(&__malloc_lock);
    size_t was = TRACING && p ? block_of(p) : 0;
    free_impl(p);
    if (TRACING && p) {
        tput("op %d free %#lx %zu\n", (int)getpid(), (unsigned long)p, was);
        mtrace_end();
    }
    __libc_unlock(&__malloc_lock);
    VG_LEAVE();
}

void *realloc(void *p, size_t n) {
    VG_ENTER();
    __libc_lock(&__malloc_lock);
    void *q = realloc_impl(p, n);     /* (calls malloc_impl/free_impl: one record in all) */
    if (TRACING) {
        tput("op %d realloc %#lx %zu %#lx %zu\n", (int)getpid(), (unsigned long)p, n, (unsigned long)q,
             block_of(q));
        mtrace_end();
    }
    __libc_unlock(&__malloc_lock);
    VG_LEAVE();
    return q;
}

void *reallocarray(void *p, size_t count, size_t size) {
    if (size && count > SIZE_MAX / size) { errno = ENOMEM; return 0; }
    return realloc(p, count * size);
}

/* ---- consistency checking ------------------------------------------------------------ */
static int malloc_check_locked(void);
int malloc_check(void) {
    __libc_lock(&__malloc_lock);
    int r = malloc_check_locked();
    __libc_unlock(&__malloc_lock);
    return r;
}

static int malloc_check_locked(void) {
    size_t free_blocks = 0, listed = 0;
    for (int a = 0; a < narenas; a++) {
        struct block *b = first_block(a);
        char *end = arenas[a].end;
        if (b->header != (16 | IN_USE)) {
            fprintf(stderr, "malloc_check: arena %d: bad prologue\n", a);
            return -1;
        }
        int prev_free = 0;
        for (b = next_block(b); bsize(b) != 0; b = next_block(b)) {
            if ((char *)b + bsize(b) > end - WORD || bsize(b) < MIN_BLOCK || bsize(b) % ALIGN ||
                ((uintptr_t)payload(b) & 15)) {
                fprintf(stderr, "malloc_check: block %p: bad size %zu\n", (void *)b, bsize(b));
                return -1;
            }
            if (*footer(b) != b->header) {
                fprintf(stderr, "malloc_check: block %p: header %#lx != footer %#lx\n",
                        (void *)b, (unsigned long)b->header, (unsigned long)*footer(b));
                return -1;
            }
            if (!used(b)) {
                if (prev_free) {
                    fprintf(stderr, "malloc_check: block %p: two free blocks in a row\n", (void *)b);
                    return -1;
                }
                free_blocks++;
            }
            prev_free = !used(b);
        }
        if ((char *)b != end - WORD || b->header != IN_USE) {
            fprintf(stderr, "malloc_check: arena %d: bad epilogue\n", a);
            return -1;
        }
    }
    for (struct block *b = free_list; b; b = b->next) {
        if (used(b) || (b->next && b->next->prev != b)) {
            fprintf(stderr, "malloc_check: free list broken at %p\n", (void *)b);
            return -1;
        }
        if (++listed > free_blocks) break;
    }
    if (listed != free_blocks) {
        fprintf(stderr, "malloc_check: %zu free blocks in the heap but %zu on the list\n",
                free_blocks, listed);
        return -1;
    }
    return 0;
}

void malloc_stats(void) {
    __libc_lock(&__malloc_lock);
    size_t total = 0, in_use = 0, nfree = 0, free_bytes = 0, largest = 0;
    for (int a = 0; a < narenas; a++) {
        total += (size_t)(arenas[a].end - arenas[a].start);
        struct block *b = first_block(a);
        for (b = next_block(b); bsize(b) != 0; b = next_block(b)) {
            if (used(b)) in_use += bsize(b);
            else { nfree++; free_bytes += bsize(b); if (bsize(b) > largest) largest = bsize(b); }
        }
    }
    fprintf(stderr, "heap: %d arena(s), %zu bytes; in use %zu; free %zu in %zu block(s), "
            "largest %zu; mmapped %zu bytes in %zu block(s)\n", narenas, total, in_use,
            free_bytes, nfree, largest, mmapped_bytes, mmapped_count);
    __libc_unlock(&__malloc_lock);
}
