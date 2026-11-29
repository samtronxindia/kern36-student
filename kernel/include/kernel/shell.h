/* Built-in kernel shell (kernel/shell.c). Runs in ring 0; there is no userspace yet. */
#ifndef KERNEL_SHELL_H
#define KERNEL_SHELL_H
#include <bootinfo.h>
__attribute__((noreturn)) void shell_run(const struct boot_info *bi);
#endif
