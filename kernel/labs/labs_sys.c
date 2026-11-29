/* System calls of labs 5-6 (numbers in <kernel/uapi_labs.h>):
 *   1100 k36_vtop     reference page-table walk of one address, every level reported
 *   1101 k36_ptdump   mapped ranges of an address space
 *   1102 k36_labtest  run a kernel-side lab test (output on the console and serial log)
 *   1103 k36_vmstat   page-fault counters */
#include <kernel/kerrno.h>
#include <kernel/mm.h>
#include <kernel/printk.h>
#include <kernel/proc_internal.h>
#include <kernel/string.h>
#include <kernel/uaccess.h>
#include "labs_internal.h"

/* The page tables of process pid (0 = the caller). Looking at another process's physical
 * memory layout is for root only. */
static int target_pml4(int pid, uint64_t *pml4) {
    struct proc *me = proc_current();
    if (!me) return -ESRCH;
    struct proc *p = pid == 0 ? me : proc_by_pid(pid);
    if (!p) return -ESRCH;
    if (p != me && proc_cred(me)->euid != 0) return -EPERM;
    *pml4 = p->as ? p->as->pml4 : vm_kernel_pml4();
    return 0;
}

long sys_k36_vtop(long pid, long va, long uout, long a3, long a4, long a5) {
    (void)a3; (void)a4; (void)a5;
    uint64_t pml4;
    int r = target_pml4((int)pid, &pml4);
    if (r < 0) return r;
    struct k36_vtop t;
    lab5_ref_translate(pml4, (uint64_t)va, NULL, &t);
    return copy_to_user((void *)uout, &t, sizeof t) < 0 ? -EFAULT : 0;
}

long sys_k36_ptdump(long pidflags, long uout, long max, long a3, long a4, long a5) {
    (void)a3; (void)a4; (void)a5;
    uint64_t pml4;
    int r = target_pml4((int)(pidflags & 0xFFFF), &pml4);
    if (r < 0) return r;
    if (max < 0) return -EINVAL;
    if (max > 4096) max = 4096;
    struct k36_ptrange *buf = NULL;
    if (max) {
        buf = kmalloc((size_t)max * sizeof *buf);
        if (!buf) return -ENOMEM;
    }
    long n = lab5_ref_ptdump(pml4, (pidflags & K36_PTDUMP_KERNEL) != 0, buf, max);
    long copy = n < max ? n : max;
    if (copy && copy_to_user((void *)uout, buf, (size_t)copy * sizeof *buf) < 0) n = -EFAULT;
    kfree(buf);
    return n;
}

long sys_k36_labtest(long lab, long test, long arg, long a3, long a4, long a5) {
    (void)a3; (void)a4; (void)a5;
    if (lab == 5) return lab5_run_test((int)test, arg);
    if (lab == 6) return lab6_run_test((int)test, arg);
    return -EINVAL;
}

long sys_k36_vmstat(long uout, long a1, long a2, long a3, long a4, long a5) {
    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;
    return copy_to_user((void *)uout, &vm_stats, sizeof vm_stats) < 0 ? -EFAULT : 0;
}
