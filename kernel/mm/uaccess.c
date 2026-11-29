/* Copying to and from user memory (<kernel/uaccess.h>).
 *
 * Strategy: VALIDATE BEFORE TOUCH. For every page of the range we first check the VMA list
 * and make the page present with the needed permission (vm_fault: demand-zero, stack growth,
 * copy-on-write); only then does the kernel access it, through the user's own mapping (the
 * process's page tables are loaded in CR3 while it is in a system call). Because kernel code
 * is never preempted and nothing else can unmap the page in between (one CPU), the access
 * cannot fault, so no exception-fixup table is needed. A kernel-mode page fault on a user
 * address is therefore always a kernel bug and panics.
 *
 * CR0.WP is set (vm_init), so a kernel write to a read-only (e.g. copy-on-write) page would
 * fault: that is why copy_to_user resolves write access per page first. */
#include <kernel/kerrno.h>
#include <kernel/mm.h>
#include <kernel/proc_internal.h>
#include <kernel/string.h>
#include <kernel/uaccess.h>

/* Make the page containing va accessible for `access`; 0 or -EFAULT. */
static int user_page(struct addr_space *as, uint64_t va, int access) {
    uint64_t *pte = pt_walk(as->pml4, va, 0);
    if (pte && (*pte & PTE_P) && (*pte & PTE_U) && (!(access & VM_WRITE) || (*pte & PTE_W)))
        return 0;                                    /* fast path: already there */
    return vm_fault(as, va, access) == 0 ? 0 : -EFAULT;
}

static struct addr_space *user_as(uint64_t a, size_t n) {
    struct proc *p = cur_proc;
    if (!p || !p->as) return NULL;
    if (a >= USER_TOP || n > USER_TOP - a) return NULL;
    return p->as;
}

int copy_from_user(void *dst, const void *user_src, size_t n) {
    uint64_t a = (uint64_t)user_src;
    if (!n) return 0;
    struct addr_space *as = user_as(a, n);
    if (!as) return -EFAULT;
    uint8_t *d = dst;
    while (n) {
        size_t chunk = PAGE_SIZE - (a & (PAGE_SIZE - 1));
        if (chunk > n) chunk = n;
        if (user_page(as, a, VM_READ) < 0) return -EFAULT;
        memcpy(d, (const void *)a, chunk);
        d += chunk; a += chunk; n -= chunk;
    }
    return 0;
}

int copy_to_user(void *user_dst, const void *src, size_t n) {
    uint64_t a = (uint64_t)user_dst;
    if (!n) return 0;
    struct addr_space *as = user_as(a, n);
    if (!as) return -EFAULT;
    const uint8_t *s = src;
    while (n) {
        size_t chunk = PAGE_SIZE - (a & (PAGE_SIZE - 1));
        if (chunk > n) chunk = n;
        if (user_page(as, a, VM_WRITE) < 0) return -EFAULT;
        memcpy((void *)a, s, chunk);
        s += chunk; a += chunk; n -= chunk;
    }
    return 0;
}

int clear_user(void *user_dst, size_t n) {
    uint64_t a = (uint64_t)user_dst;
    if (!n) return 0;
    struct addr_space *as = user_as(a, n);
    if (!as) return -EFAULT;
    while (n) {
        size_t chunk = PAGE_SIZE - (a & (PAGE_SIZE - 1));
        if (chunk > n) chunk = n;
        if (user_page(as, a, VM_WRITE) < 0) return -EFAULT;
        memset((void *)a, 0, chunk);
        a += chunk; n -= chunk;
    }
    return 0;
}

long strncpy_from_user(char *dst, const char *user_src, size_t cap) {
    uint64_t a = (uint64_t)user_src;
    struct addr_space *as = user_as(a, 1);
    if (!as) return -EFAULT;
    size_t i = 0;
    while (i < cap) {
        if (a >= USER_TOP) return -EFAULT;
        if (user_page(as, a, VM_READ) < 0) return -EFAULT;
        size_t chunk = PAGE_SIZE - (a & (PAGE_SIZE - 1));
        const char *s = (const char *)a;
        for (size_t k = 0; k < chunk && i < cap; k++, i++) {
            dst[i] = s[k];
            if (!s[k]) return (long)i;
        }
        a += chunk;
    }
    return -ENAMETOOLONG;
}
