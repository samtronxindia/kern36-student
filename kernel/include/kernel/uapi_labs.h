/* System calls and structures used by the labs 5-7 tools (vtop, ptdump, lab5test, lab6test).
 * Owned by the labs 5-7 author. Self-contained (stdint only) so user programs include it too:
 *     #include "../../kernel/include/kernel/uapi_labs.h"
 * Numbers 1100-1199 of the kern36 extension range are reserved for these labs. */
#ifndef KERNEL_UAPI_LABS_H
#define KERNEL_UAPI_LABS_H
#include <stdint.h>

/* long k36_vtop(int pid, uint64_t vaddr, struct k36_vtop *out)
 * Translate vaddr in the address space of process pid (0 = the caller) with the REFERENCE
 * page-table walk and report every level. Other processes: root only. 0 or -errno. */
#define K36_SYS_VTOP     1100
/* long k36_ptdump(int pid, struct k36_ptrange *out, long max)
 * The mapped ranges of process pid (0 = caller): runs of consecutive pages with consecutive
 * physical addresses and equal flags, user half first, then (if pid's flag bit 0x10000 is
 * set) the kernel half. Returns the number of ranges (may exceed max: call again). */
#define K36_SYS_PTDUMP   1101
/* long k36_labtest(int lab, int test, long arg)
 * Run one kernel-side lab test (lab 5 or 6) in the kernel; it prints its report with
 * kprintf (screen and serial log). Returns the number of failed checks (0 = pass) or -errno. */
#define K36_SYS_LABTEST  1102
/* long k36_vmstat(struct k36_vmstat *out): page-fault counters since boot. */
#define K36_SYS_VMSTAT   1103

#define K36_VTOP_MAPPED       0
#define K36_VTOP_NOT_PRESENT  1
#define K36_VTOP_NONCANONICAL 2

struct k36_vtop_level {
    uint64_t table;      /* physical address of the table at this level */
    uint64_t entry;      /* the 64-bit entry that was used */
    uint32_t index;      /* 0..511 */
    uint32_t level;      /* 4 = PML4, 3 = PDPT, 2 = PD, 1 = PT */
};

struct k36_vtop {
    uint64_t vaddr;
    uint64_t cr3;        /* physical address of the PML4 */
    int32_t status;      /* K36_VTOP_* */
    int32_t level;       /* mapped: leaf level (1 = 4 KiB, 2 = 2 MiB, 3 = 1 GiB page);
                            not present: level whose entry has P = 0; noncanonical: 0 */
    uint64_t phys;       /* mapped: physical address of vaddr */
    uint64_t page_size;
    int32_t writable, user, executable;  /* effective permissions (all levels combined) */
    int32_t nlevels;     /* entries filled in lv[] (lv[0] is level 4) */
    struct k36_vtop_level lv[4];
};

struct k36_ptrange {
    uint64_t start, end;   /* virtual [start, end) */
    uint64_t phys;         /* physical address of start */
    uint64_t flags;        /* leaf entry flag bits (PTE_W, PTE_U, PTE_NX ...), address bits 0 */
    int32_t level;         /* 1 = 4 KiB pages, 2 = 2 MiB pages, 3 = 1 GiB pages */
    int32_t pad;
};
#define K36_PTDUMP_KERNEL 0x10000

struct k36_vmstat {
    uint64_t faults;        /* calls of vm_fault (user page faults + copy_*_user resolution) */
    uint64_t demand_zero;   /* pages allocated by the reference demand-zero path */
    uint64_t cow;           /* copy-on-write copies */
    uint64_t stack_growth;  /* stack VMA extensions */
    uint64_t lab_calls;     /* calls of the student's lab5_page_fault (pagefault=lab) */
    uint64_t lab_ok;        /* ... that returned 0 */
    int32_t lab_mode;       /* 1 if booted with pagefault=lab */
    int32_t pipe_lab;       /* 1 if booted with pipebuf=lab (lab 6 stretch) */
};

/* ---- grading support: k36_watch (kernel/proc/watch.c), used by labs/tools/guest/k36run ----
 * long k36_watch(int op, struct k36_watch_rec *buf, long max)          (number 1220)
 *   K36_WATCH_START  start a new watch session: the caller, and every process forked from
 *                    it from now on (directly or not, also after exec), are watched; the
 *                    record buffer is emptied. Returns 0.
 *   K36_WATCH_READ   copy the session's records (at most max) into buf. Returns how many
 *                    records the session produced (more than max, or than K36_WATCH_MAX,
 *                    means some were dropped).
 * A record is written when a watched process IMAGE ends: at a successful execve (end =
 * K36_WATCH_EXEC, next = the new program) or at exit. calls[] counts the system calls that
 * image made: pipe (pipe, pipe2), fork (fork, vfork) and dup (dup, dup2, dup3,
 * fcntl F_DUPFD). parent is the pid of the process that forked it (unchanged if it is later
 * adopted by init). The counters are per image: a forked child starts at 0, exec resets. */
#define K36_SYS_WATCH    1220
#define K36_WATCH_START  1
#define K36_WATCH_READ   2
#define K36_WATCH_MAX    128   /* records kept per session */
#define K36_WATCH_EXEC   1
#define K36_WATCH_EXIT   2
#define K36_WATCH_PIPE   0     /* indexes of calls[] */
#define K36_WATCH_FORK   1
#define K36_WATCH_DUP    2
#define K36_WATCH_NCALLS 4

struct k36_watch_rec {
    int32_t pid, parent;
    int32_t end;                         /* K36_WATCH_EXEC or K36_WATCH_EXIT */
    uint16_t calls[K36_WATCH_NCALLS];
    char name[32];                       /* the program of the image that ended */
    char next[32];                       /* K36_WATCH_EXEC: the program it exec'd */
};

/* k36_labtest test numbers */
#define LAB5_T_INDEX      1
#define LAB5_T_CANONICAL  2
#define LAB5_T_WALK_USER  3
#define LAB5_T_WALK_KERN  4
#define LAB5_T_WALK_SYNTH 5
#define LAB5_T_MAP        6
#define LAB5_T_FAULT_UNIT 7   /* stretch: lab5_page_fault on a scratch address space */
#define LAB5_T_WALK_HIDDEN 8  /* hidden: PAT bits in large and small leaf entries */
#define LAB5_T_MAP_HIDDEN  9  /* hidden: map edge cases */

#define LAB6_T_COUNTER        1   /* arg: 0 = injected preemption points, 1 = timer only */
#define LAB6_T_BB_BASIC       2   /* 1 producer x 1 consumer, then the other configurations */
#define LAB6_T_BB_MANY        3   /* many producers / many consumers, various sizes */
#define LAB6_T_BB_STEAL       4   /* deterministic "woken but the item is gone" scenarios */
#define LAB6_T_BB_CLOSE       5   /* end of file and broken pipe */
#define LAB6_T_BB_STRESS      6   /* hidden: long randomized runs with injected yields */
#define LAB6_T_COUNTER_TIME   7   /* timing table: no lock vs your lock */
#define LAB6_T_EINTR          8   /* stretch (b), arg 0 read, 1 write: interrupted by a signal (user context) */
#define LAB6_T_NONBLOCK       9   /* stretch (a): -EAGAIN instead of waiting */
#define LAB6_T_ATOMIC        10   /* stretch (c): writes of <= 4096 bytes are never interleaved */
#define LAB6_T_STRETCH_OK    11   /* -> LAB6_OK_* bits of the tests passed in this boot, and the
                                     same bits << 8 for the tests run (passed or not) */
#define LAB6_T_PIPEBUF       12   /* the caller's pipes (and its children's) use the student's
                                     buffer from now on; -EAGAIN unless LAB6_OK_ALL */
#define LAB6_T_PIPEBUF_MINE  13   /* -> 1 if pipes the caller creates use the student's buffer */
#define LAB6_OK_NONBLOCK      1
#define LAB6_OK_ATOMIC        2
#define LAB6_OK_EINTR_R       4
#define LAB6_OK_EINTR_W       8
#define LAB6_OK_CLOSE        16   /* the core test of end of file and broken pipe */
#define LAB6_OK_ALL          31
#endif
