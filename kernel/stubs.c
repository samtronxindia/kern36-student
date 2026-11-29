/* Weak fallbacks let the kernel link and boot while a subsystem is still being written.
 * A strong definition elsewhere overrides the one here. (System call handlers have their
 * own weak -ENOSYS defaults in kernel/syscall/table.c.) */
#include <kernel/fdtable.h>
#include <kernel/printk.h>
#include <kernel/proc.h>
#define WEAK __attribute__((weak))

WEAK void userspace_start(const struct boot_info *bi) {
    (void)bi;
    kprintf("proc: userspace not implemented yet; starting the kernel shell\n");
}
WEAK struct proc *proc_current(void) { return 0; }
WEAK int signal_pending(void) { return 0; }
WEAK void *io_proc_create_init(void) { return 0; }
WEAK void *io_proc_create_kthread(void) { return 0; }
WEAK void *io_proc_fork(void *parent_state) { return parent_state; }
WEAK void io_proc_exec(void *state) { (void)state; }
WEAK void io_proc_exit(void *state) { (void)state; }
