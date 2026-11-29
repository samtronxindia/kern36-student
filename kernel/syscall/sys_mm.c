/* Memory system calls: brk, mmap, munmap, mprotect, madvise, arch_prctl. Process core.
 * The real work is in kernel/mm/vm.c; these only check arguments (Linux semantics). */
#define K36_TRACE_KERNEL
#include "../../user/include/k36_trace.h"   /* K36TR_MAP_* (pagewatch, kernel/mm/vm_trace.c) */
#include <kernel/kerrno.h>
#include <kernel/mm.h>
#include <kernel/proc_internal.h>
#include <kernel/trace.h>
#include <kernel/uaccess.h>

#define MAP_SHARED          0x01
#define MAP_PRIVATE         0x02
#define MAP_SHARED_VALIDATE 0x03
#define MAP_TYPE            0x0f
#define MAP_FIXED           0x10
#define MAP_ANONYMOUS       0x20
#define MAP_FIXED_NOREPLACE 0x100000

/* Tracing (pagewatch): each call below is recorded by kernel/mm/vm_trace.c with the state
 * before and after. Off, that costs the one test of trace_on in traced(). */
static long traced(int op, long addr, long len, long prot, long flags, long arg5,
                   long (*fn)(long, long, long, long, long));

static long do_brk(long addr, long b, long c, long d, long e) {
    (void)b; (void)c; (void)d; (void)e;
    return vm_brk(cur_proc->as, (uint64_t)addr);
}

long sys_brk(long addr, long b, long c, long d, long e, long f) {
    (void)b; (void)c; (void)d; (void)e; (void)f;
    return traced(K36TR_MAP_BRK, addr, 0, 0, 0, 0, do_brk);
}

static long do_mmap(long addr_, long len_, long prot, long flags, long off) {
    struct addr_space *as = cur_proc->as;
    uint64_t addr = (uint64_t)addr_, len = (uint64_t)len_;
    if (!len || len > USER_TOP) return -EINVAL;
    len = PAGE_ALIGN_UP(len);
    if (prot & ~(PROT_READ | PROT_WRITE | PROT_EXEC)) return -EINVAL;
    if ((uint64_t)off & (PAGE_SIZE - 1)) return -EINVAL;
    int type = (int)(flags & MAP_TYPE);
    if (type != MAP_SHARED && type != MAP_PRIVATE && type != MAP_SHARED_VALIDATE) return -EINVAL;
    if (!(flags & MAP_ANONYMOUS)) return -ENODEV;    /* no file mappings (no page cache) */
    /* No overcommit beyond the RAM that is free right now (a heuristic, see process.md). */
    if (len > pmm_free_bytes()) return -ENOMEM;
    uint32_t vflags = VMA_ANON | (type != MAP_PRIVATE ? VMA_SHARED : 0);

    if (flags & (MAP_FIXED | MAP_FIXED_NOREPLACE)) {
        if ((addr & (PAGE_SIZE - 1)) || addr < USER_MIN_ADDR || addr + len > USER_TOP || addr + len < addr)
            return (flags & MAP_FIXED) ? -EINVAL : -ENOMEM;
        if (!vm_range_free(as, addr, len)) {
            if (!(flags & MAP_FIXED)) return -EEXIST;
            int r = vm_unmap(as, addr, len);
            if (r < 0) return r;
        }
    } else {
        /* A hint is honoured if that range is free, as on Linux. */
        if (!addr || (addr & (PAGE_SIZE - 1)) || addr < USER_MIN_ADDR || addr + len > USER_MMAP_TOP ||
            addr + len < addr || !vm_range_free(as, addr, len))
            addr = vm_find_free(as, len);
        if (!addr) return -ENOMEM;
    }
    int r = vm_map(as, addr, len, (uint32_t)prot, vflags);
    return r < 0 ? r : (long)addr;
}

long sys_mmap(long addr, long len, long prot, long flags, long fd, long off) {
    (void)fd;
    return traced(K36TR_MAP_MMAP, addr, len, prot, flags, off, do_mmap);
}

static long do_munmap(long addr, long len, long c, long d, long e) {
    (void)c; (void)d; (void)e;
    if ((uint64_t)addr & (PAGE_SIZE - 1) || !len) return -EINVAL;
    return vm_unmap(cur_proc->as, (uint64_t)addr, (uint64_t)len);
}

long sys_munmap(long addr, long len, long c, long d, long e, long f) {
    (void)c; (void)d; (void)e; (void)f;
    return traced(K36TR_MAP_MUNMAP, addr, len, 0, 0, 0, do_munmap);
}

static long do_mprotect(long addr, long len, long prot, long d, long e) {
    (void)d; (void)e;
    if ((uint64_t)addr & (PAGE_SIZE - 1)) return -EINVAL;
    if (prot & ~(PROT_READ | PROT_WRITE | PROT_EXEC)) return -EINVAL;
    if ((uint64_t)len > USER_TOP) return -ENOMEM;
    return vm_protect(cur_proc->as, (uint64_t)addr, (uint64_t)len, (uint32_t)prot);
}

long sys_mprotect(long addr, long len, long prot, long d, long e, long f) {
    (void)d; (void)e; (void)f;
    return traced(K36TR_MAP_MPROTECT, addr, len, prot, 0, 0, do_mprotect);
}

static long do_madvise(long addr, long len, long advice, long d, long e) {
    (void)d; (void)e;
    if ((uint64_t)addr & (PAGE_SIZE - 1) || len < 0) return -EINVAL;
    if (advice == 4 /* MADV_DONTNEED */ && (uint64_t)addr < USER_TOP && (uint64_t)len <= USER_TOP - (uint64_t)addr)
        return vm_discard(cur_proc->as, (uint64_t)addr, (uint64_t)len);
    return 0;                                         /* every other advice is a hint */
}

long sys_madvise(long addr, long len, long advice, long d, long e, long f) {
    (void)d; (void)e; (void)f;
    /* Only MADV_DONTNEED changes anything worth recording. */
    if (advice != 4) return do_madvise(addr, len, advice, 0, 0);
    return traced(K36TR_MAP_DONTNEED, addr, len, 0, 0, advice, do_madvise);
}

static long traced(int op, long addr, long len, long prot, long flags, long arg5,
                   long (*fn)(long, long, long, long, long)) {
    /* fn's arguments in its own order: brk(addr), mmap(addr, len, prot, flags, off),
     * munmap(addr, len), mprotect(addr, len, prot), madvise(addr, len, advice). */
    long a2 = op == K36TR_MAP_DONTNEED ? arg5 : prot;
    if (__builtin_expect(!trace_on, 1)) return fn(addr, len, a2, flags, arg5);
    struct trace_vm_before b;
    trace_vm_before(cur_proc->as, &b);
    long r = fn(addr, len, a2, flags, arg5);
    trace_vm_map(op, (uint64_t)addr, (uint64_t)len, (uint32_t)prot, (uint32_t)flags, r, &b);
    return r;
}

#define ARCH_SET_GS 0x1001
#define ARCH_SET_FS 0x1002
#define ARCH_GET_FS 0x1003
#define ARCH_GET_GS 0x1004

/* FS base is the thread pointer of the x86-64 TLS ABI (musl sets it at start-up). It is
 * per process, written to MSR_FS_BASE now and on every switch to this process. */
long sys_arch_prctl(long code, long addr, long c, long d, long e, long f) {
    (void)c; (void)d; (void)e; (void)f;
    struct proc *p = cur_proc;
    switch (code) {
    case ARCH_SET_FS:
        if ((uint64_t)addr >= USER_TOP) return -EPERM;
        p->fs_base = (uint64_t)addr;
        arch_set_fs_base(p->fs_base);
        return 0;
    case ARCH_SET_GS:
        if ((uint64_t)addr >= USER_TOP) return -EPERM;
        p->gs_base = (uint64_t)addr;
        arch_set_gs_base(p->gs_base);
        return 0;
    case ARCH_GET_FS:
        return copy_to_user((void *)addr, &p->fs_base, 8) < 0 ? -EFAULT : 0;
    case ARCH_GET_GS:
        return copy_to_user((void *)addr, &p->gs_base, 8) < 0 ? -EFAULT : 0;
    default:
        return -EINVAL;
    }
}
