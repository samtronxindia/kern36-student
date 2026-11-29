/* System call table and dispatcher, generated from <kernel/syscall_list.h>. */
#include <kernel/syscall.h>
#include <kernel/printk.h>
#include <stddef.h>
#include <stdint.h>

#define ENOSYS 38
typedef long (*syscall_fn)(long, long, long, long, long, long);
struct syscall_entry { long nr; syscall_fn fn; const char *name; };

static long sys_ni(long a, long b, long c, long d, long e, long f) {
    (void)a; (void)b; (void)c; (void)d; (void)e; (void)f;
    return -ENOSYS;
}

/* Weak defaults: every handler is an alias of sys_ni until someone defines the real one. */
#define SYSCALL(nr, name, owner) \
    long sys_##name(long, long, long, long, long, long) __attribute__((weak, alias("sys_ni")));
#include <kernel/syscall_list.h>
#undef SYSCALL

static const struct syscall_entry table[] = {
#define SYSCALL(nr, name, owner) { nr, sys_##name, #name },
#include <kernel/syscall_list.h>
#undef SYSCALL
};
#define NSYS (sizeof table / sizeof table[0])

static const struct syscall_entry *find(long nr) {
    /* The list is sorted by number: binary search. */
    size_t lo = 0, hi = NSYS;
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        if (table[mid].nr == nr) return &table[mid];
        if (table[mid].nr < nr) lo = mid + 1; else hi = mid;
    }
    return NULL;
}

const char *syscall_name(long nr) {
    const struct syscall_entry *e = find(nr);
    return e ? e->name : "?";
}

void lab3_count_syscall(long nr);   /* kernel/syscall/sys_lab3.c (lab 3 stretch) */

long syscall_dispatch(long nr, long a0, long a1, long a2, long a3, long a4, long a5) {
    lab3_count_syscall(nr);
    const struct syscall_entry *e = find(nr);
    if (!e) {
        static uint8_t warned[64]; /* one warning per unknown number below 512 */
        if (nr >= 0 && nr < 512 && !(warned[nr / 8] & (1u << (nr % 8)))) {
            warned[nr / 8] |= (uint8_t)(1u << (nr % 8));
            kprintf("syscall: unimplemented system call %ld\n", nr);
        }
        return -ENOSYS;
    }
    return e->fn(a0, a1, a2, a3, a4, a5);
}
