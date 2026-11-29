/* k36_uptime_ms: the WORKED EXAMPLE of lab 3 (labs/lab3/handout.md). A complete system call
 * lives in five places; this is place 2, the kernel handler:
 *
 *   1. its NUMBER        kernel/include/kernel/syscall_list.h  SYSCALL(1200, k36_uptime_ms, L)
 *   2. its HANDLER       this file: long sys_k36_uptime_ms(...)
 *   3. a C library WRAPPER   user/libc/k36_labs.c   (puts 1200 in RAX, executes `syscall`)
 *   4. a DECLARATION     user/include/k36_labs.h    (so programs can call k36_uptime_ms())
 *   5. a user PROGRAM    user/labs/uptime_ms.c      (calls it and prints the result)
 *
 * How the call gets here (OSTEP ch. 6, "limited direct execution"): the wrapper executes
 * the `syscall` instruction, a TRAP into the kernel. The CPU switches to kernel mode and
 * jumps to the address the kernel registered at boot (MSR LSTAR = syscall_entry in
 * kernel/arch/x86_64/uentry.S: kern36's "trap table" for system calls). syscall_entry
 * switches to this process's KERNEL STACK and saves the user registers there; then
 * syscall_dispatch() (kernel/syscall/table.c) looks the number in RAX up in the table that
 * syscall_list.h generates, and calls the handler with the argument registers. The
 * handler's return value goes back into RAX, and `iretq` (the RETURN-FROM-TRAP) restores
 * the user registers and user mode. Details: docs/process.md, "The life of a system call".
 *
 * Every handler has the same signature: six longs (RDI, RSI, RDX, R10, R8, R9). It uses the
 * ones it needs and returns a value >= 0, or a NEGATIVE errno (-EINVAL, ...), which the
 * wrapper turns into -1 with errno set. */
#include <kernel/timer.h>

long sys_k36_uptime_ms(long a0, long a1, long a2, long a3, long a4, long a5) {
    /* No arguments: say so to the compiler (otherwise -Wextra warns "unused parameter"). */
    (void)a0; (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;
    /* The timer interrupt counts ticks since boot; one tick is 1 ms (TIMER_HZ = 1000).
     * Nothing to copy to user memory: the result travels back in RAX. */
    return (long)timer_ticks();
}
