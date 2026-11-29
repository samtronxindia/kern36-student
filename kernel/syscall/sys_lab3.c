/* Lab 3 (labs/lab3/handout.md): YOUR system calls.
 *
 *   k36_getprocname(pid, buf, len)   copy the name of process `pid` (0 = the caller) into
 *                                    the user buffer buf of len bytes, with its NUL
 *   k36_syscount()                   (stretch) how many system calls the caller has made
 *
 * Read kernel/syscall/sys_uptime.c (the worked example) first. */
#include <stddef.h>
#include <stdint.h>
#include <kernel/kerrno.h>
#include <kernel/proc_internal.h>
#include <kernel/string.h>
#include <kernel/uaccess.h>

#ifndef ERANGE
#define ERANGE 34       /* "result too large": the user's buffer is too small */
#endif

/* long k36_getprocname(int pid, char *buf, size_t len)
 *   pid 0 means the calling process. On success the name (at most 31 characters) and its
 *   terminating NUL are in buf, and the result is the length of the name (without NUL).
 *   Errors, checked in this order:
 *     -ESRCH   pid < 0, or no process has this pid
 *     -ERANGE  len is smaller than the name plus its NUL (buf is not touched)
 *     -EFAULT  buf is not writable user memory (NULL, unmapped, read-only, a kernel address)
 *   buf is a USER address: the kernel must never write to it directly (that would crash
 *   the kernel for a bad pointer); copy_to_user() checks it first and returns -EFAULT. */
long sys_k36_getprocname(long pid_arg, long buf_arg, long len_arg, long a3, long a4, long a5) {
    (void)a3; (void)a4; (void)a5;
   /* TODO(lab 3), pseudo-code from the lecture:
    *   pid = (int)pid_arg; ubuf = (char *)buf_arg    (ubuf is a USER address)
    *   if pid < 0: return -ESRCH
    *   p = (pid == 0) ? proc_current() : proc_by_pid(pid);  if p == NULL: return -ESRCH
    *   name = proc_name(p); need = strlen(name) + 1
    *   if len_arg < 0 or len_arg < need: return -ERANGE
    *   if copy_to_user(ubuf, name, need) < 0: return -EFAULT
    *   return need - 1 */
   (void)pid_arg; (void)buf_arg; (void)len_arg;
   return -ENOSYS;
}

/* ---- stretch: counting system calls ----------------------------------------------------
 * syscall_dispatch() (kernel/syscall/table.c) calls lab3_count_syscall() at the start of
 * EVERY system call, for the process that makes it. struct proc belongs to the process
 * core, so we keep our own table with one counter per process-table slot (p->slot), and
 * remember which pid the counter belongs to: when a slot is reused by a new process, its
 * counter starts again from 0. */
struct syscall_counter {
    int pid;            /* the process this counter belongs to */
    uint64_t count;     /* system calls it has made so far */
};
static struct syscall_counter counters[NPROC];

void lab3_count_syscall(long nr);           /* called by syscall_dispatch() */
void lab3_count_syscall(long nr) {
    (void)nr;
   /* TODO(lab 3 stretch): p = proc_current(); c = &counters[p->slot];
    * if c->pid != p->pid: c->pid = p->pid, c->count = 0;   then c->count++ */
   (void)counters;
}

/* long k36_syscount(void): the number of system calls the caller has made, this one
 * included. */
long sys_k36_syscount(long a0, long a1, long a2, long a3, long a4, long a5) {
    (void)a0; (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;
   /* TODO(lab 3 stretch): return the caller's counter (0 if c->pid is not its pid) */
   return -ENOSYS;
}
