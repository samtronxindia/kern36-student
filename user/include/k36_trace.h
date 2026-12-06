/* k36_trace.h - kern36 kernel event tracing: system calls 1300 and 1301.
 *
 * ONE header for both sides: the kernel (kernel/trace/) includes this file too, so the
 * numbers, the event record and the structures below cannot drift apart. It needs only
 * <stdint.h>. Design, examples and limits: docs/tracing.md. Manual pages: k36_trace_ctl(2),
 * k36_trace_read(2), strace(1), ktrace(1).
 *
 * What is traced: every time the CPU enters ring 0 (CPL 0) - a system call, a hardware
 * interrupt, an exception such as a page fault - and leaves it again, plus context
 * switches and process exits. The kernel writes one fixed-size record (struct
 * k36_trace_event, 128 bytes) per event into a ring buffer of K36TR_BUFFER_EVENTS records;
 * the tracer drains it with k36_trace_read. When the buffer is full, new events are
 * DROPPED and counted (nothing ever waits for the tracer).
 *
 * One tracing session at a time, owned by the process that started it. The owner's own
 * system calls, exceptions and exit are never recorded (otherwise its read calls would
 * fill the buffer); in system-wide mode, hardware interrupts are recorded whatever was
 * running, the owner included.
 *
 * Permissions: root (euid 0) may trace anything, including system-wide. Any other user
 * may trace only processes whose real, effective and saved user IDs all equal the
 * caller's effective user ID (its own processes, not set-user-ID ones); a traced process
 * that executes a set-user-ID or set-group-ID program stops being traced unless the
 * session belongs to root. */
#ifndef K36_TRACE_H
#define K36_TRACE_H
#include <stdint.h>

#define SYS_k36_trace_ctl  1300
#define SYS_k36_trace_read 1301

/* ---- long k36_trace_ctl(int op, void *arg, long val) --------------------------------- */
#define K36TR_START   1  /* arg = const struct k36_trace_config *: start a session (clears
                          * the buffer). -EBUSY if another live process owns one. */
#define K36TR_STOP    2  /* end the session; events not yet read stay readable */
#define K36TR_ATTACH  3  /* val = pid: trace that process too (PROC mode) */
#define K36TR_TRACEME 4  /* trace the caller from now on (strace's child calls this, then
                          * execve; the TRACEME call itself is not recorded) */
#define K36TR_STATUS  5  /* arg = struct k36_trace_status *: fill it in */
#define K36TR_MASK    6  /* val = new event mask (K36TR_M_*) */

/* Modes (struct k36_trace_config.mode) */
#define K36TR_MODE_PROC   1  /* only processes marked as traced (ATTACH, TRACEME, cfg.pid) */
#define K36TR_MODE_SYSTEM 2  /* every process except the owner; root only */

/* Config flags */
#define K36TR_FOLLOW 1u      /* PROC mode: a child forked by a traced process is traced too */

/* Event kinds (struct k36_trace_event.kind) */
#define K36TR_EV_SYSCALL_ENTER 1  /* ring 3 -> ring 0 through the `syscall` instruction */
#define K36TR_EV_SYSCALL_EXIT  2  /* the system call finished; ring 0 -> ring 3 follows */
#define K36TR_EV_IRQ           3  /* hardware interrupt (vector >= 32) */
#define K36TR_EV_EXCEPTION     4  /* CPU exception (vector < 32): #PF, #GP, #UD, ... */
#define K36TR_EV_IRET          5  /* the interrupt/exception handler finished */
#define K36TR_EV_CTXSW         6  /* the scheduler switched from pid to u.sw.to_pid */
#define K36TR_EV_EXIT          7  /* process pid exited (u.exit.status = wait status) */
/* Kinds 8-10: user-level synchronization of THREADS (pthread mutexes, condition variables,
 * semaphores, join), seen through the futex system call (kernel/proc/thread.c). They belong
 * to the mask bit K36TR_M_SYNC (below), like the kernel's own locks; the old "bit
 * (kind - 1)" rule is only for kinds 1-7. The thread on the CPU is pid; u.futex. */
#define K36TR_EV_FUTEX_WAIT    8  /* a thread goes to sleep on a futex word (its lock is held
                                   * by another thread, it waits for a signal, ...) */
#define K36TR_EV_FUTEX_WOKE    9  /* the sleeper runs again (woken, timed out, or a signal) */
#define K36TR_EV_FUTEX_WAKE   10  /* a thread wakes sleepers of a word (unlock, signal,
                                   * broadcast, post, thread exit) */

/* Event mask bits: bit (kind - 1), plus TIMER for the 1000-per-second timer tick, which
 * IRQ and IRET events of the LAPIC timer vector need IN ADDITION to their own bit. */
#define K36TR_M_SYSCALL   ((1u << 0) | (1u << 1))   /* enter + exit */
#define K36TR_M_IRQ       (1u << 2)
#define K36TR_M_EXCEPTION (1u << 3)
#define K36TR_M_IRET      (1u << 4)
#define K36TR_M_CTXSW     (1u << 5)
#define K36TR_M_EXIT      (1u << 6)
#define K36TR_M_TIMER     (1u << 7)
#define K36TR_M_ALL       0xFFu

/* ---- Round 2 block `iosync` (kinds 48-63, mask bits 0x1000 0x2000 0x4000) ---------------
 * Concurrency and persistence. Each kind belongs to exactly one mask bit: a kind is
 * recorded only if its bit is set (the old "bit (kind - 1)" rule applies to kinds 1-7).
 * Other agents' blocks: kinds 16-31 / 0x0100 0x0200, kinds 32-47 / 0x0400 0x0800. */
#define K36TR_M_SYNC      0x1000u   /* kinds 48-59: locks, condition variables, pipes;
                                     * and kinds 8-10: futexes (thread synchronization) */
#define K36TR_M_BLKIO     0x2000u   /* kinds 60-61: disk requests */
#define K36TR_M_FS        0x4000u   /* kinds 62-63: journal and mount/sync events of K36FS */

#define K36TR_EV_LOCK_ACQUIRE  48 /* u.sync: a mutex taken without waiting */
#define K36TR_EV_LOCK_WAIT     49 /* u.sync: the mutex is held; the process starts to wait
                                   * (other_pid = holder, nwait = waiters now incl. this one) */
#define K36TR_EV_LOCK_HANDOFF  50 /* u.sync: the mutex taken after waiting (wait_ns) */
#define K36TR_EV_LOCK_RELEASE  51 /* u.sync: unlocked (other_pid = waiter woken, 0 = none;
                                   * nwait = waiters before the wake-up) */
#define K36TR_EV_CV_WAIT       52 /* u.sync: cv_wait: mutex obj2 released, the process sleeps */
#define K36TR_EV_CV_WAKE       53 /* u.sync: the sleeper resumed (wait_ns; result 0, or
                                   * -EINTR for cv_wait_intr), before it takes obj2 again */
#define K36TR_EV_CV_SIGNAL     54 /* u.sync: cv_signal (nwoken 0 or 1, other_pid = who) */
#define K36TR_EV_CV_BROADCAST  55 /* u.sync: cv_broadcast (nwoken = how many) */
#define K36TR_EV_PIPE_BLOCK    56 /* u.pipe: a read finds the pipe empty / a write finds too
                                   * little room: the process sleeps (side) */
#define K36TR_EV_PIPE_WAKE     57 /* u.pipe: the read/write that blocked is done (wait_ns,
                                   * result = bytes or -errno) */
#define K36TR_EV_PIPE_EOF      58 /* u.pipe: the last write end closed (nwaiting readers woken) */
#define K36TR_EV_PIPE_EPIPE    59 /* u.pipe: write to a pipe with no reader: EPIPE + SIGPIPE */
#define K36TR_EV_BLK_SUBMIT    60 /* u.blk: a request is handed to the device driver */
#define K36TR_EV_BLK_DONE      61 /* u.blk: the driver returned (dur_ns, result) */
#define K36TR_EV_FS_JOURNAL    62 /* u.fsj: K36FS journal activity (op K36TR_J_*) */
#define K36TR_EV_FS_EVENT      63 /* u.fsm: mount (with recovery result), unmount, sync */

#define K36TR_BLK_READ  1         /* u.blk.op */
#define K36TR_BLK_WRITE 2
#define K36TR_BLK_FLUSH 3

#define K36TR_PIPE_READER 1       /* u.pipe.side */
#define K36TR_PIPE_WRITER 2

/* u.fsj.op: one transaction runs BEGIN, BLOCK*, [REVOKE*], COMMIT_START, LOG_BODY,
 * COMMIT_RECORD, COMMIT_DONE; later (checkpoint) CKPT_BEGIN, CKPT_HOME, CKPT_END. */
#define K36TR_J_BEGIN         1   /* first change of a new running transaction: seq */
#define K36TR_J_BLOCK         2   /* block a (fs block number) joins the transaction */
#define K36TR_J_REVOKE        3   /* block a freed: its older log images must not be replayed */
#define K36TR_J_COMMIT_START  4   /* commit begins: nblocks images, nrevokes, log position a */
#define K36TR_J_LOG_BODY      5   /* descriptor, image and revoke blocks are in the log and a
                                   * flush has made them durable (the commit record is next) */
#define K36TR_J_COMMIT_RECORD 6   /* the commit record is written at log position a */
#define K36TR_J_COMMIT_DONE   7   /* durable: the transaction is committed (b = log blocks) */
#define K36TR_J_CKPT_BEGIN    8   /* checkpoint: nblocks committed blocks go to their home */
#define K36TR_J_CKPT_HOME     9   /* all nblocks are at their home location and flushed */
#define K36TR_J_CKPT_END     10   /* log tail moved (seq = new tail sequence); log is empty */
#define K36TR_J_REPLAY       11   /* at mount, recovery: the image of block a from transaction
                                   * seq is written to its home (b = 0) or skipped because the
                                   * later transaction b freed the block (revoke) */

#define K36TR_FS_MOUNT   1        /* u.fsm: a = journal transactions replayed, b = 1 if read-only */
#define K36TR_FS_UNMOUNT 2
#define K36TR_FS_SYNC    3        /* fsync/sync reached the filesystem */

/* Event flags (struct k36_trace_event.flags) */
#define K36TR_F_DATA  1u  /* data[] holds data_len captured bytes of argument data_arg */
#define K36TR_F_TRUNC 2u  /* the string/buffer was longer than what was captured */
#define K36TR_F_FAULT 4u  /* the argument could not be read (bad pointer) */

#define K36TR_DATA_MAX     32     /* bytes captured per event (Linux strace's default -s 32) */
#define K36TR_COMM_LEN     16     /* process name, NUL-terminated, truncated */
#define K36TR_BUFFER_EVENTS 4096  /* ring buffer size in events (512 KiB) */
#define K36TR_TIMER_VECTOR 0xF0   /* the LAPIC timer (kernel/include/kernel/core.h) */

/* ---- Round 2, agent vm: virtual memory made visible (kinds 32-47, masks 0x0400 0x0800) ----
 * Recorded by kernel/mm/vm_trace.c from hooks in kernel/mm/vm.c, kernel/syscall/sys_mm.c,
 * kernel/proc/{proc,exec}.c (never inside lab code). Viewers: pagewatch(1), memwatch(1);
 * decoder user/lib/tracefmt_vm.c; lecture guide docs/observe-vm.md.
 * The CPU's view of a page fault is the EXCEPTION event (vector 14, error code, CR2); the
 * VM_FAULT event is the KERNEL's decision about it. With both masks set, a viewer sees
 * EXCEPTION, VM_FAULT, VM_WALK, IRET in that order for a fault from user mode. */
#define K36TR_EV_VM_FAULT   32  /* the kernel resolved (or refused) a page fault */
#define K36TR_EV_VM_WALK    33  /* follows each VM_FAULT: the translation of the address
                                 * after the fault, level by level (reference walk) */
#define K36TR_EV_VM_MAP     34  /* mmap, munmap, mprotect, brk, madvise(DONTNEED) */
#define K36TR_EV_VM_REGION  35  /* one region (VMA) of an address space: a snapshot */
#define K36TR_EV_VM_FORK    36  /* fork copied the address space (copy-on-write) */
#define K36TR_EV_VM_EXEC    37  /* exec built a new address space (regions follow) */
#define K36TR_EV_VM_RELEASE 38  /* an address space was freed (exit, or the old image at exec) */
#define K36TR_EV_VM_PTALLOC 39  /* page-table pages were allocated for an address */
#define K36TR_EV_VM_TLB     40  /* TLB entries were invalidated (invlpg batch, CR3 reload) */
#define K36TR_EV_VM_FRAMES  41  /* physical frames: allocated / freed by one operation */
/* 42-47: reserved for agent vm */
#define K36TR_M_VM    0x0400u   /* kinds 32-40 */
#define K36TR_M_ALLOC 0x0800u   /* kind 41 */

/* Access types (vm_fault.access, low 3 bits) */
#define K36TR_VM_READ  1
#define K36TR_VM_WRITE 2
#define K36TR_VM_EXEC  4
/* Who touched the page (vm_fault.source) */
#define K36TR_VMSRC_USER   0    /* the program's own instruction: #PF from ring 3 */
#define K36TR_VMSRC_KERNEL 1    /* the kernel, inside a system call (copy_from_user ...) */
#define K36TR_VMSRC_EXEC   2    /* exec, writing the new program's initial stack */
/* Region kinds (vm_fault.region, vm_region.region) */
#define K36TR_RGN_NONE   0      /* not inside any region */
#define K36TR_RGN_CODE   1      /* program image, executable (.text) */
#define K36TR_RGN_DATA   2      /* program image, not executable (.rodata .data .bss) */
#define K36TR_RGN_HEAP   3      /* brk heap */
#define K36TR_RGN_STACK  4      /* the main stack */
#define K36TR_RGN_MMAP   5      /* anonymous private mmap */
#define K36TR_RGN_SHARED 6      /* anonymous MAP_SHARED mmap */
/* What the kernel did (vm_fault.outcome) */
#define K36TR_PF_DEMAND_ZERO 1  /* first touch: a zeroed frame was allocated and mapped */
#define K36TR_PF_COW_COPY    2  /* write to a page shared copy-on-write: frame copied */
#define K36TR_PF_COW_REUSE   3  /* ... but nobody else shared it any more: made writable */
#define K36TR_PF_SPURIOUS    4  /* already mapped as needed (a stale TLB entry): invlpg */
#define K36TR_PF_SEGV_UNMAPPED 5 /* no region contains the address -> SIGSEGV / EFAULT */
#define K36TR_PF_SEGV_PROT   6  /* the region forbids this access -> SIGSEGV / EFAULT */
#define K36TR_PF_OOM         7  /* no free frame: the process is killed */
#define K36TR_PF_LAB         8  /* pagefault=lab: the student's lab5_page_fault mapped it */
#define K36TR_PF_LAB_REFUSED 9  /* pagefault=lab: the student's handler refused it */
/* vm_fault.flags */
#define K36TR_PFF_STACK_GREW 1  /* the stack region was extended down to this page first */
#define K36TR_PFF_INVLPG     2  /* the kernel executed invlpg for the page */
#define K36TR_PFF_LAB_MODE   4  /* booted with pagefault=lab */
#define K36TR_PFF_BELOW_MIN  8  /* address below 64 KiB: the NULL guard, never mapped */

struct k36tr_vm_fault {         /* 88 bytes */
    uint64_t addr;              /*  0 the faulting address (CR2 for user faults) */
    uint64_t rip;               /*  8 user faults: the instruction; else 0 */
    uint64_t frame;             /* 16 physical frame now mapped at the page (0: none) */
    uint64_t old_frame;         /* 24 COW: the frame that was shared before */
    uint64_t vma_start;         /* 32 the region containing addr; for SEGV_UNMAPPED the */
    uint64_t vma_end;           /* 40   free gap around it (end of the region below, start
                                 *      of the region above; 0 / 0x800000000000 if none) */
    uint32_t rss;               /* 48 resident pages of the address space afterwards */
    uint32_t free_frames;       /* 52 free physical frames afterwards */
    uint16_t old_refs;          /* 56 COW: address spaces that shared old_frame before */
    uint8_t access;             /* 58 K36TR_VM_* bits */
    uint8_t source;             /* 59 K36TR_VMSRC_* */
    uint8_t region;             /* 60 K36TR_RGN_* */
    uint8_t outcome;            /* 61 K36TR_PF_* */
    uint8_t flags;              /* 62 K36TR_PFF_* */
    uint8_t pt_new;             /* 63 page-table pages allocated by this fault (0-3) */
    uint32_t vma_prot;          /* 64 PROT_* bits of the region (1 R, 2 W, 4 X) */
    int32_t result;             /* 68 0, or -14 (EFAULT) / -12 (ENOMEM) */
    uint64_t pte;               /* 72 the page-table entry for the page afterwards */
    uint64_t seqno;             /* 80 faults recorded for this process so far (from 1) */
};

/* The translation of vm_fault.addr after the fault, computed by the kernel's reference
 * page-table walk (the same one the vtop command uses), so the viewer never walks tables. */
struct k36tr_vm_walk {          /* 88 bytes */
    uint64_t addr;              /*  0 */
    uint64_t phys;              /*  8 mapped: the physical address of addr */
    int32_t status;             /* 16 0 mapped, 1 not present, 2 not canonical */
    int8_t level;               /* 20 mapped: leaf level (1 = 4 KiB page); else the level
                                 *    whose entry has P = 0 */
    uint8_t nlevels;            /* 21 entries filled in below (index 0 = level 4 = PML4) */
    uint8_t perm;               /* 22 effective: 1 writable, 2 user, 4 executable */
    uint8_t pad;
    uint32_t table_pfn[4];      /* 24 physical address >> 12 of the table at each level */
    uint16_t index[4];          /* 40 the 9-bit index used at each level */
    uint64_t entry[4];          /* 48 the 64-bit entry found at each level */
    uint64_t page_size;         /* 80 mapped: 4096, 2 MiB or 1 GiB */
};

#define K36TR_MAP_MMAP     1
#define K36TR_MAP_MUNMAP   2
#define K36TR_MAP_MPROTECT 3
#define K36TR_MAP_BRK      4
#define K36TR_MAP_DONTNEED 5    /* madvise(MADV_DONTNEED) */
struct k36tr_vm_map {           /* 88 bytes */
    uint64_t addr;              /*  0 MMAP: the address chosen (or the hint, if it failed);
                                 *    BRK: the break asked for */
    uint64_t len;               /*  8 */
    int64_t ret;                /* 16 what the system call returns (-errno on failure) */
    uint64_t old_brk, new_brk;  /* 24 BRK: the break before and after */
    uint64_t vma_start, vma_end;/* 40 BRK: the heap region afterwards; MMAP: the region */
    uint32_t prot, flags;       /* 56 PROT_*, MAP_* as passed */
    uint32_t rss_before;        /* 64 resident pages before */
    uint32_t rss_after;         /* 68 ... and after */
    uint32_t free_frames;       /* 72 free physical frames afterwards */
    uint8_t op;                 /* 76 K36TR_MAP_* */
    uint8_t pad[3];
    uint32_t frames_freed;      /* 80 frames returned to the free pool by this call */
    uint32_t invlpg;            /* 84 TLB entries invalidated (invlpg) by this call */
};

#define K36TR_RGNWHY_EXEC     1 /* the regions of a new program */
#define K36TR_RGNWHY_ATTACH   2 /* a process became traced: its current regions */
struct k36tr_vm_region {        /* 88 bytes */
    uint64_t start, end;        /*  0 [start, end) */
    uint32_t prot;              /* 16 PROT_* */
    uint32_t vflags;            /* 20 kernel VMA flags: 1 anon 2 stack 4 heap 8 shared 16 image */
    uint32_t present;           /* 24 pages of the region present in the page tables */
    uint8_t region;             /* 28 K36TR_RGN_* */
    uint8_t why;                /* 29 K36TR_RGNWHY_* */
    uint16_t index;             /* 30 0, 1, ... within this snapshot */
    uint16_t count;             /* 32 regions in this snapshot */
    uint16_t pad[3];
    uint64_t brk_start, brk;    /* 40 the heap's start and the current break */
    uint64_t cr3;               /* 56 physical address of the PML4 */
    uint32_t rss;               /* 64 resident pages of the whole address space */
    uint32_t pad2;
    uint64_t stack_max;         /* 72 how far the stack may grow (RLIMIT_STACK) */
    uint64_t pad3;
};

struct k36tr_vm_fork {          /* 88 bytes (header: the parent) */
    int32_t child_pid;          /*  0 */
    uint32_t cow_pages;         /*  4 private pages now shared copy-on-write */
    uint32_t write_protected;   /*  8 ... of which were writable and became read-only */
    uint32_t shared_pages;      /* 12 MAP_SHARED pages (shared writable, not COW) */
    uint32_t pt_pages;          /* 16 page-table pages allocated for the child */
    uint32_t rss;               /* 20 resident pages (the same in both) */
    uint32_t free_frames;       /* 24 free physical frames afterwards */
    uint32_t nvmas;             /* 28 regions copied */
    uint64_t parent_cr3;        /* 32 */
    uint64_t child_cr3;         /* 40 */
    uint32_t tlb_flush;         /* 48 1: the parent's TLB was flushed (CR3 reloaded) */
    uint32_t pad;
    uint64_t pad2[4];
};

struct k36tr_vm_exec {          /* 88 bytes (header: the process, already renamed) */
    uint64_t entry;             /*  0 the program's first instruction */
    uint64_t brk_start;         /*  8 where the heap starts */
    uint64_t stack_start;       /* 16 the stack region [stack_start, stack_end) */
    uint64_t stack_end;         /* 24 */
    uint64_t cr3;               /* 32 the new PML4 */
    uint32_t nvmas;             /* 40 regions (VM_REGION events follow, one per region) */
    uint32_t rss;               /* 44 pages present: file pages read now + the stack top */
    uint32_t pt_pages;          /* 48 page-table pages of the new address space */
    uint32_t free_frames;       /* 52 */
    char path[32];              /* 56 the program (truncated) */
};

#define K36TR_REL_EXIT 1
#define K36TR_REL_EXEC 2        /* the old image, replaced by exec */
struct k36tr_vm_release {       /* 88 bytes */
    uint32_t freed;             /*  0 frames returned to the free pool */
    uint32_t unshared;          /*  4 frames still used by another address space (their
                                 *    reference count went down by one) */
    uint32_t pt_freed;          /*  8 page-table pages freed (the PML4 included) */
    uint32_t rss;               /* 12 pages that were mapped */
    uint32_t free_frames;       /* 16 free frames afterwards */
    uint32_t why;               /* 20 K36TR_REL_* */
    uint32_t nvmas;             /* 24 */
    uint32_t pad;
    uint64_t cr3;               /* 32 */
    uint64_t pad2[6];
};

struct k36tr_vm_ptalloc {       /* 88 bytes */
    uint64_t addr;              /*  0 the address that needed the tables */
    uint64_t span_start;        /*  8 the range the new lowest-level table covers */
    uint64_t span_len;          /* 16 (2 MiB for a new page table) */
    uint32_t count;             /* 24 tables allocated (1-3) */
    uint32_t levels;            /* 28 bit L set: a level-L table was allocated (1 PT,
                                 *    2 PD, 3 PDPT) */
    uint32_t pt_pages;          /* 32 page-table pages of this address space now */
    uint32_t free_frames;       /* 36 */
    uint64_t cr3;               /* 40 */
    uint64_t pad[5];
};

#define K36TR_TLB_INVLPG 1      /* invlpg of `pages` pages in [addr, addr+len) */
#define K36TR_TLB_FULL   2      /* CR3 reloaded: every non-global entry is gone */
struct k36tr_vm_tlb {           /* 88 bytes */
    uint64_t addr, len;         /*  0 */
    uint32_t pages;             /* 16 invlpg executed */
    uint8_t kind;               /* 20 K36TR_TLB_* */
    uint8_t why;                /* 21 the K36TR_MAP_* op, or 6 = fork */
    uint16_t pad;
    uint64_t cr3;               /* 24 */
    uint64_t pad2[7];
};

#define K36TR_FR_FAULT   1      /* why (vm_frames.why) */
#define K36TR_FR_MAP     2      /* mmap / munmap / brk / madvise */
#define K36TR_FR_FORK    3
#define K36TR_FR_EXEC    4
#define K36TR_FR_EXIT    5
struct k36tr_vm_frames {        /* 88 bytes: physical memory accounting of one operation */
    uint32_t allocated;         /*  0 frames taken from the free pool (data pages) */
    uint32_t freed;             /*  4 frames returned to the free pool */
    uint32_t pt_allocated;      /*  8 ... of the allocated, page-table pages */
    uint32_t unshared;          /* 12 shared frames whose reference count went down */
    uint32_t free_frames;       /* 16 free frames afterwards */
    uint32_t total_frames;      /* 20 frames the allocator manages */
    uint32_t user_frames;       /* 24 frames mapped by any user address space */
    uint8_t why;                /* 28 K36TR_FR_* */
    uint8_t pad[3];
    uint64_t frame;             /* 32 a single-frame operation: that frame */
    uint64_t pad2[6];
};
/* ==== Scheduling and process events, pacing (round 2, agent `sched`) ====================
 * Kinds 16-31, mask bits K36TR_M_SCHED and K36TR_M_PROC, k36_trace_ctl ops 7-15.
 * Design and examples: docs/tracing.md section 12, docs/observe-sched.md.
 *
 * For kinds 16-31 the header (pid, uid, comm) names the process the event is ABOUT (the
 * one that became ready, was picked, exited, ...), which is not always the process on the
 * CPU: a timer interrupt that wakes pid 30 is recorded while pid 23 runs. */
#define K36TR_EV_SCHED_READY   16  /* u.ready: pid became runnable (new, or woken up) */
#define K36TR_EV_SCHED_RUN     17  /* u.run: the policy picked pid to run (pid 0: idle) */
#define K36TR_EV_SCHED_STOP    18  /* u.stop: pid stopped running (preempted, yielded,
                                    * blocked, exited) */
#define K36TR_EV_SCHED_PRIO    19  /* u.prio: pid's priority level changed (MLFQ) */
                                   /* 20, 21: reserved for scheduling */
#define K36TR_EV_PACE_HOLD     22  /* u.hold: the system is held (pacing, below) */
#define K36TR_EV_PACE_RELEASE  23  /* u.release: the hold ended */
#define K36TR_EV_PROC_FORK     24  /* u.fork: pid (the parent) created u.fork.child_pid */
#define K36TR_EV_PROC_EXEC     25  /* u.exec: pid replaced its program (comm = new name) */
#define K36TR_EV_PROC_EXIT     26  /* u.pexit: pid exited and is now a zombie */
#define K36TR_EV_PROC_REAP     27  /* u.reap: pid (a parent) collected a zombie child (wait) */
#define K36TR_EV_PROC_ORPHAN   28  /* u.orphan: pid lost its parent and was adopted by init */
#define K36TR_EV_PROC_SIGNAL   29  /* u.sig: a signal was sent to pid */
#define K36TR_EV_PROC_SIGACT   30  /* u.sigact: pid acted on a signal (handler, ignore, die) */
#define K36TR_EV_PROC_THREAD   31  /* u.thread: a thread of process u.thread.tgid was created
                                    * or ended (header: the thread concerned) */

#define K36TR_M_SCHED 0x0100u      /* kinds 16-23 */
#define K36TR_M_PROC  0x0200u      /* kinds 24-31 */
#define K36TR_THR_CREATE 1         /* u.thread.op */
#define K36TR_THR_EXIT   2
/* PACE_HOLD and PACE_RELEASE are recorded while pacing is on, whatever the mask, and are
 * never paced themselves. */

/* u.ready.why */
#define K36TR_READY_NEW     1      /* a new process (fork) or kernel thread */
#define K36TR_READY_WOKEN   2      /* woken up by another process or an interrupt handler */
#define K36TR_READY_TIMEOUT 3      /* its sleep (or a timeout) expired */
#define K36TR_READY_SIGNAL  4      /* a signal interrupted its wait */

/* u.stop.why */
#define K36TR_STOP_PREEMPT 1       /* the policy took the CPU away (time slice over, or a
                                    * higher-priority process is ready: K36TR_STOPF_HIGHER) */
#define K36TR_STOP_YIELD   2       /* it gave the CPU away (sched_yield) */
#define K36TR_STOP_BLOCK   3       /* it has to wait: u.stop.waited says for what */
#define K36TR_STOP_EXIT    4       /* it exited (u.stop.status) */
#define K36TR_STOPF_HIGHER 1u      /* PREEMPT: a process with a higher priority was ready */

/* What a blocked process waits for (u.stop.waited, u.ready.waited) */
#define K36TR_WAIT_OTHER      0    /* some kernel wait queue (u.stop.syscall_nr says where) */
#define K36TR_WAIT_SLEEP      1    /* sleeping until a time (nanosleep); wait_arg = ms */
#define K36TR_WAIT_CHILD      2    /* a child to exit (wait4); wait_arg = pid asked for */
#define K36TR_WAIT_PIPE_READ  3    /* data in a pipe; wait_arg = fd */
#define K36TR_WAIT_PIPE_WRITE 4    /* room in a pipe; wait_arg = fd */
#define K36TR_WAIT_TTY        5    /* input from the terminal (keyboard); wait_arg = fd */
#define K36TR_WAIT_DISK       6    /* disk I/O (set by the block layer, if it ever sleeps) */
#define K36TR_WAIT_LOCK       7    /* a kernel mutex held by another process */
#define K36TR_WAIT_CONDVAR    8    /* a kernel condition variable */
#define K36TR_WAIT_SOCKET     9    /* network data; wait_arg = fd */
#define K36TR_WAIT_POLL      10    /* poll/select on several descriptors */
#define K36TR_WAIT_SIGNAL    11    /* pause/sigsuspend: any signal */
#define K36TR_WAIT_TRACE     12    /* a tracer waiting for events */
#define K36TR_WAIT_FUTEX     13    /* a futex: a pthread lock, condition variable, semaphore
                                    * or join; wait_arg = the word's user address */
#define K36TR_WAIT_MAX       13

/* u.prio.why */
#define K36TR_PRIO_DEMOTE 1        /* it used up its time allotment at its level (MLFQ rule 4) */
#define K36TR_PRIO_BOOST  2        /* priority boost: everybody back to the top (MLFQ rule 5) */
#define K36TR_PRIO_OTHER  3

/* u.release.why */
#define K36TR_REL_CONTINUE 1       /* the owner said continue (K36TR_CONTINUE) */
#define K36TR_REL_TIMEOUT  2       /* slow motion: the delay is over */
#define K36TR_REL_WATCHDOG 3       /* the owner showed no sign of life (or the hold limit) */
#define K36TR_REL_MODE     4       /* the owner changed the pacing mode */
#define K36TR_REL_STOP     5       /* the session ended (STOP, or the owner exited) */

/* u.sigact.action */
#define K36TR_SIGA_HANDLER 1       /* its handler runs */
#define K36TR_SIGA_IGNORE  2       /* ignored (SIG_IGN, or ignored by default) */
#define K36TR_SIGA_KILL    3       /* default action: the process is terminated */

/* u.sig.result */
#define K36TR_SIGR_PENDING 0       /* now pending: acted on when pid next returns to user mode */
#define K36TR_SIGR_IGNORED 1       /* discarded at once: pid ignores it */
#define K36TR_SIGR_BLOCKED 2       /* pending, but pid blocks it for now */

#define K36TR_READY_LIST 12        /* waiting processes listed in a SCHED_RUN event */
#define K36TR_PATH_MAX   68        /* bytes of the program path in PROC_EXEC */

/* One event: 128 bytes, the same layout in the kernel and in user space. */
struct k36_trace_event {
    uint64_t ts_ns;          /*   0 nanoseconds since boot */
    uint32_t seq;            /*   8 numbered from 0 at START; a gap means dropped events */
    uint16_t kind;           /*  12 K36TR_EV_* */
    uint8_t cpl;             /*  14 privilege level the CPU was at BEFORE this event:
                              *     3 = user mode, 0 = kernel mode (from the saved CS) */
    uint8_t flags;           /*  15 K36TR_F_* */
    int32_t pid;             /*  16 the process on the CPU (0 = the idle thread) */
    uint32_t uid;            /*  20 its real user ID */
    char comm[K36TR_COMM_LEN]; /* 24 its name */
    union {                  /*  40: 88 bytes */
        struct {             /* SYSCALL_ENTER, SYSCALL_EXIT */
            int32_t nr;      /*     system call number (RAX at entry) */
            uint8_t data_arg;/*     which argument data[] was copied from (0-5) */
            uint8_t data_len;/*     bytes in data[] */
            uint16_t pad;
            uint64_t args[6];/*     ENTER: RDI RSI RDX R10 R8 R9 */
            char data[K36TR_DATA_MAX]; /* ENTER: path or write buffer; EXIT: read buffer */
        } sys;
        struct {             /* SYSCALL_EXIT (overlays sys: nr, data_* and data[] agree) */
            int32_t nr;
            uint8_t data_arg, data_len;
            uint16_t pad;
            int64_t ret;     /*     return value: >= 0, or -errno */
            uint64_t dur_ns; /*     time from entry to exit (includes any sleeping) */
            uint64_t unused[4];
            char data[K36TR_DATA_MAX];
        } ret;
        struct {             /* IRQ, EXCEPTION, IRET */
            uint32_t vector; /*     0-31 exception, 32-255 interrupt */
            uint32_t pad;
            uint64_t error;  /*     EXCEPTION: error code pushed by the CPU (or 0);
                              *     IRET: the CPL the CPU returns to (3 or 0) */
            uint64_t rip;    /*     where the CPU was interrupted */
            uint64_t cr2;    /*     #PF: the faulting address */
        } intr;
        struct {             /* CTXSW */
            int32_t to_pid;
            char from_state; /*     why pid gave up the CPU: 'R' preempted or yielded,
                              *     'S' went to sleep, 'Z' exited */
            char pad[3];
            char to_comm[K36TR_COMM_LEN];
        } sw;
        struct {             /* EXIT */
            int32_t status;  /*     wait(2) status word: exit code << 8, or signal number */
        } exit;
        /* ---- round 2, agent vm: kinds 32-41 (K36TR_EV_VM_*), below ---- */
        struct k36tr_vm_fault vm_fault;     /* VM_FAULT */
        struct k36tr_vm_walk vm_walk;       /* VM_WALK */
        struct k36tr_vm_map vm_map;         /* VM_MAP */
        struct k36tr_vm_region vm_region;   /* VM_REGION */
        struct k36tr_vm_fork vm_fork;       /* VM_FORK */
        struct k36tr_vm_exec vm_exec;       /* VM_EXEC */
        struct k36tr_vm_release vm_release; /* VM_RELEASE */
        struct k36tr_vm_ptalloc vm_ptalloc; /* VM_PTALLOC */
        struct k36tr_vm_tlb vm_tlb;         /* VM_TLB */
        struct k36tr_vm_frames vm_frames;   /* VM_FRAMES */
        struct {             /* LOCK_*, CV_* (kinds 48-55); the process on the CPU is pid */
            uint64_t obj;    /*  0 kernel address of the mutex / condition variable */
            uint64_t obj2;   /*  8 CV_WAIT, CV_WAKE: the mutex passed to cv_wait; else 0 */
            uint64_t wait_ns;/* 16 LOCK_HANDOFF, CV_WAKE: time spent waiting */
            int32_t other_pid;/* 24 LOCK_WAIT: holder; LOCK_RELEASE: waiter woken; CV_SIGNAL:
                              *    the process woken (0 = nobody was waiting) */
            uint32_t nwait;  /* 28 processes waiting on obj (see the kind) */
            uint32_t nwoken; /* 32 CV_SIGNAL (0/1), CV_BROADCAST: processes woken */
            int32_t result;  /* 36 CV_WAKE: 0 or -EINTR */
            char name[32];   /* 40 what the kernel calls obj ("pipe 7 not_full"), or "" */
        } sync;              /* 72 bytes */
        struct {             /* PIPE_* (kinds 56-59) */
            uint64_t pipe_id;/*  0 the pipe's number (st_ino of both ends) */
            uint64_t wait_ns;/*  8 PIPE_WAKE: time blocked */
            int64_t result;  /* 16 PIPE_BLOCK: bytes asked for; PIPE_WAKE: bytes or -errno */
            uint32_t count;  /* 24 bytes in the pipe when the event happened */
            uint32_t size;   /* 28 capacity of the pipe */
            uint32_t readers;/* 32 open read ends (descriptions) */
            uint32_t writers;/* 36 open write ends */
            uint32_t nwaiting;/*40 PIPE_EOF: readers woken */
            uint8_t side;    /* 44 K36TR_PIPE_READER / _WRITER (what the caller was doing) */
            uint8_t pad[3];
        } pipe;              /* 48 bytes */
        struct {             /* BLK_SUBMIT, BLK_DONE (kinds 60-61) */
            uint64_t lba;    /*  0 first sector, numbered on dev (a partition counts from its start) */
            uint64_t dur_ns; /*  8 BLK_DONE: time from submit to return */
            uint64_t req;    /* 16 request number: SUBMIT and its DONE carry the same one */
            uint32_t count;  /* 24 sectors */
            uint32_t sector_bytes; /* 28 bytes per sector of dev */
            int32_t result;  /* 32 BLK_DONE: 0, or a negative error from <kernel/block.h> */
            uint8_t op;      /* 36 K36TR_BLK_READ / _WRITE / _FLUSH */
            uint8_t part;    /* 37 1 if dev is a partition, 0 a whole disk */
            uint16_t pad;
            char dev[16];    /* 40 "sda", "sda2", "nvme0n1p2" */
        } blk;               /* 56 bytes */
        struct {             /* FS_JOURNAL (kind 62): blocks are 4096-byte K36FS blocks */
            uint64_t seq;    /*  0 transaction sequence number (CKPT_END: the new tail's) */
            uint64_t a;      /*  8 BLOCK, REVOKE: the block; COMMIT_*: log position */
            uint64_t b;      /* 16 BLOCK: blocks so far; COMMIT_DONE: log blocks used;
                              *    COMMIT_RECORD: CRC of the transaction */
            uint64_t jfirst; /* 24 first block of the log (journal area = jfirst .. +jlen) */
            uint32_t jlen;   /* 32 blocks in the log */
            uint32_t nblocks;/* 36 blocks in the transaction / written home */
            uint32_t nrevokes;/*40 revoke records in the transaction */
            uint8_t op;      /* 44 K36TR_J_* */
            uint8_t pad[3];
            char dev[16];    /* 48 the device the filesystem is on */
        } fsj;               /* 64 bytes */
        struct {             /* FS_EVENT (kind 63) */
            uint64_t a;      /*  0 MOUNT: journal transactions replayed */
            uint64_t b;      /*  8 MOUNT: 1 = mounted read-only */
            uint8_t op;      /* 16 K36TR_FS_* */
            uint8_t pad[7];
            char dev[16];    /* 24 */
        } fsm;               /* 40 bytes */
        /* ---- kinds 16-31 (agent `sched`); header pid/comm = the process concerned ---- */
        struct {             /* SCHED_READY */
            int32_t why;     /*     K36TR_READY_* */
            int32_t waker_pid; /*   the process that woke it (0: an interrupt handler or
                              *     the kernel itself) */
            uint32_t waker_irq; /*  the interrupt vector that woke it (0: none) */
            uint8_t waited;  /*     what it was waiting for: K36TR_WAIT_* */
            uint8_t level;   /*     its priority level (0 unless the policy has levels) */
            uint16_t pad;
            int64_t wait_arg;/*     detail of `waited`, as in u.stop */
            uint64_t slept_ns; /*   how long it was blocked (0 for a new process) */
            int32_t nready;  /*     processes waiting for the CPU now, this one included */
            int32_t cpu_pid; /*     the process on the CPU when it happened */
            char waker_comm[K36TR_COMM_LEN];
        } ready;
        struct {             /* SCHED_RUN (88 bytes) */
            uint64_t wait_ns;/*     how long it waited in the ready queue (0: unknown) */
            int32_t prev_pid;/*     the process the policy ran before (0: idle) */
            int32_t nready;  /*     processes still waiting for the CPU */
            char policy[8];  /*     "default", "rr", "fifo", "mlfq" (NUL-padded) */
            uint8_t level;   /*     its priority level */
            uint8_t nlisted; /*     entries used in ready[] */
            uint16_t flags;  /*     K36TR_RUNF_FIRST: the first time it ever runs */
            int32_t ready[K36TR_READY_LIST];       /* the waiting processes, highest priority
                                                    * first, then in the order they joined */
            uint8_t ready_level[K36TR_READY_LIST]; /* their levels */
        } run;
        struct {             /* SCHED_STOP */
            uint64_t ran_ns; /*     time since it was picked (wall clock) */
            uint64_t cpu_ms; /*     its CPU time so far, in ms (1 timer tick = 1 ms) */
            int64_t wait_arg;/*     BLOCK: detail (see K36TR_WAIT_*) */
            uint64_t wake_at_ns; /* BLOCK with a timeout: when it is due (0: none) */
            int32_t why;     /*     K36TR_STOP_* */
            int32_t syscall_nr; /*  the system call it was in (-1: none) */
            int32_t status;  /*     EXIT: the wait(2) status word */
            int32_t nready;  /*     processes waiting for the CPU */
            uint8_t waited;  /*     BLOCK: K36TR_WAIT_* */
            uint8_t level;   /*     its priority level */
            uint8_t flags;   /*     K36TR_STOPF_* */
            uint8_t pad;
            char object[12]; /*     BLOCK on a descriptor: its kind ("pipe-r", "tty", ...) */
        } stop;
        struct {             /* SCHED_PRIO */
            int32_t old_level, new_level;
            int32_t why;     /*     K36TR_PRIO_* */
            int32_t running; /*     1 if it is the process on the CPU */
            uint64_t cpu_ms;
            char policy[8];
        } prio;
        struct {             /* PACE_HOLD */
            uint32_t hold_id;/*     numbered from 1 at START */
            uint32_t mode;   /*     K36TR_PACE_* */
            uint32_t paced_seq; /*  seq of the event that caused the hold (0: K36TR_PAUSE) */
            uint16_t paced_kind;
            uint16_t pad;
            uint64_t until_ns;  /*  SLOW: when it ends; otherwise 0 */
        } hold;
        struct {             /* PACE_RELEASE */
            uint32_t hold_id;
            uint32_t why;    /*     K36TR_REL_* */
            uint32_t deferred; /*   processes that woke up during the hold */
            uint32_t pad;
            uint64_t held_ns;      /* how long this hold lasted */
            uint64_t held_total_ns;/* all holds since START: subtract it from ts_ns to get
                                    * the "scheduler's time" */
        } release;
        struct {             /* PROC_FORK (header: the parent) */
            int32_t child_pid;
            int32_t nchildren;  /*  the parent's live children now, the new one included */
            int32_t ppid;       /*  the parent's own parent */
        } fork;
        struct {             /* PROC_EXEC (header comm: the NEW name) */
            char old_comm[K36TR_COMM_LEN];
            char path[K36TR_PATH_MAX]; /* NUL-terminated unless truncated */
            uint32_t flags;  /*     K36TR_F_TRUNC: the path was longer */
        } exec;
        struct {             /* PROC_EXIT */
            int32_t status;  /*     wait(2) status word */
            int32_t ppid;    /*     the parent that will collect it */
            int32_t norphans;/*     its children that lost their parent (re-parented to init) */
            uint8_t autoreap;/*     1: the parent ignores SIGCHLD, no zombie is kept */
            uint8_t pad[3];
            uint64_t cpu_ms;
            uint64_t lifetime_ns;  /* since fork (0: unknown) */
            char parent_comm[K36TR_COMM_LEN];
        } pexit;
        struct {             /* PROC_REAP (header: the parent) */
            int32_t child_pid;
            int32_t status;
            uint64_t zombie_ns; /*  how long the child was a zombie (0: unknown) */
            char child_comm[K36TR_COMM_LEN];
        } reap;
        struct {             /* PROC_ORPHAN (header: the child) */
            int32_t old_ppid, new_ppid;
            int32_t zombie;  /*     1: it had already exited (init will collect it) */
            int32_t pad;
            char old_parent_comm[K36TR_COMM_LEN];
        } orphan;
        struct {             /* PROC_SIGNAL (header: the target) */
            int32_t sig;
            int32_t sender_pid; /*  0: the kernel (terminal Ctrl+C, a fault, ...) */
            int32_t result;  /*     K36TR_SIGR_* */
            int32_t fault;   /*     1: a CPU fault caused it (SIGSEGV, SIGFPE, ...) */
            char sender_comm[K36TR_COMM_LEN];
        } sig;
        struct {             /* PROC_SIGACT */
            int32_t sig;
            int32_t action;  /*     K36TR_SIGA_* */
            uint64_t handler;/*     HANDLER: its address */
            int32_t sender_pid;
        } sigact;
        struct {             /* PROC_THREAD (header: the thread created / ending) */
            int32_t op;      /*  0 K36TR_THR_CREATE / _EXIT */
            int32_t tgid;    /*  4 its process */
            int32_t creator; /*  8 CREATE: the thread that called clone */
            int32_t nthreads;/* 12 threads in the process now (after the event) */
            int32_t status;  /* 16 EXIT: the wait status it passed to exit */
            int32_t pad;
            uint64_t start;  /* 24 CREATE: the new thread's stack pointer */
        } thread;            /* 32 bytes */
        struct {             /* FUTEX_WAIT, FUTEX_WOKE, FUTEX_WAKE (kinds 8-10); pid = the
                              * thread on the CPU */
            uint64_t uaddr;  /*  0 user address of the futex word */
            uint64_t wait_ns;/*  8 WOKE: time asleep */
            uint64_t timeout_ns; /* 16 WAIT: its time-out (0 = none) */
            int32_t tgid;    /* 24 the thread's process */
            int32_t other;   /* 28 WAKE: the first thread woken (0 = nobody was asleep) */
            uint32_t val;    /* 32 WAIT: the value the word held (the thread expected it) */
            uint32_t nwait;  /* 36 WAIT: sleepers on the word incl. this one; WAKE: before */
            uint32_t nwoken; /* 40 WAKE: threads woken */
            int32_t result;  /* 44 WOKE: 0 woken, -ETIMEDOUT (-110), -EINTR (-4) */
            uint32_t nmoved; /* 48 WAKE by FUTEX_REQUEUE: sleepers moved to another word */
            uint8_t hint;    /* 52 K36_FUTEX_HINT_*: what the C library uses the word for */
            uint8_t pad[3];
        } futex;             /* 56 bytes */
        uint8_t raw[88];
    } u;
};

/* agent vm: every union member fits the 88-byte payload */
_Static_assert(sizeof(struct k36tr_vm_fault) == 88, "k36tr_vm_fault");
_Static_assert(sizeof(struct k36tr_vm_walk) == 88, "k36tr_vm_walk");
_Static_assert(sizeof(struct k36tr_vm_map) == 88, "k36tr_vm_map");
_Static_assert(sizeof(struct k36tr_vm_region) == 88, "k36tr_vm_region");
_Static_assert(sizeof(struct k36tr_vm_fork) == 88, "k36tr_vm_fork");
_Static_assert(sizeof(struct k36tr_vm_exec) == 88, "k36tr_vm_exec");
_Static_assert(sizeof(struct k36tr_vm_release) == 88, "k36tr_vm_release");
_Static_assert(sizeof(struct k36tr_vm_ptalloc) == 88, "k36tr_vm_ptalloc");
_Static_assert(sizeof(struct k36tr_vm_tlb) == 88, "k36tr_vm_tlb");
_Static_assert(sizeof(struct k36tr_vm_frames) == 88, "k36tr_vm_frames");

/* What a futex word is used for. kern36's C library passes K36_FUTEX_HINT_MAGIC | kind as
 * the last argument (val3) of FUTEX_WAIT and FUTEX_WAKE, which Linux ignores for those two
 * operations, so that lockwatch can say "mutex" or "condition variable"; other programs
 * (musl) show as "futex". */
#define K36_FUTEX_HINT_MAGIC 0x4b333600u   /* "K36" */
#define K36_FUTEX_HINT_MASK  0xffffff00u
#define K36_FUTEX_HINT_MUTEX 1             /* pthread_mutex_t */
#define K36_FUTEX_HINT_COND  2             /* pthread_cond_t */
#define K36_FUTEX_HINT_SEM   3             /* sem_t */
#define K36_FUTEX_HINT_JOIN  4             /* pthread_join waiting for a thread to end */
#define K36_FUTEX_HINT_ONCE  5             /* pthread_once */
#define K36_FUTEX_HINT_EXIT  6             /* the kernel: a thread ended (CLONE_CHILD_CLEARTID) */
#define K36_FUTEX_HINT_LOCK  7             /* the C library's own lock (malloc, stdio) */
#define K36_FUTEX_HINT_MAX   7
#define K36_FUTEX_HINT(k) (K36_FUTEX_HINT_MAGIC | (k))

struct k36_trace_config {
    uint32_t mode;           /* K36TR_MODE_* */
    uint32_t mask;           /* K36TR_M_* */
    uint32_t flags;          /* K36TR_FOLLOW */
    int32_t pid;             /* PROC mode: trace this process from the start (0 = none) */
};

struct k36_trace_status {
    uint32_t active;         /* 1 while a session runs */
    uint32_t mode, mask, flags;
    int32_t owner_pid;       /* the session's owner (0 = none) */
    uint32_t owner_uid;      /* its effective user ID */
    uint32_t ntraced;        /* PROC mode: live processes currently traced */
    uint32_t capacity;       /* K36TR_BUFFER_EVENTS */
    uint32_t pending;        /* events waiting to be read */
    uint32_t pad;
    uint64_t recorded;       /* events written since START */
    uint64_t dropped;        /* events lost since START because the buffer was full */
};

/* ---- Pacing: slow motion and single steps (k36_trace_ctl ops 7-15) ----------------------
 * The owner of the session can make the system hold after events of chosen kinds: for
 * delay_ms (SLOW) or until it says continue (STEP). While the system is held, no traced
 * process runs: the process on the CPU stops at its next safe point (the return to user
 * mode), processes that wake up wait until the release, and the policy is not asked
 * anything ("scheduler time" stands still). Interrupts, the keyboard, the console and the
 * tracer itself keep running. A hold ends when the owner continues, changes the mode,
 * stops the session, exits or is killed, when the owner shows no sign of life (no
 * k36_trace_ctl / k36_trace_read call) for watchdog_ms, and, for a session that is not
 * root's, after 120 s at the latest. Wall-clock time goes on during a hold: sleeps expire
 * (the sleepers run after the release) and clock_gettime counts the held time; CPU time
 * does not (nobody runs). PACE_RELEASE events carry the total held time.
 * While pacing is on (any mode but OFF) the owner is scheduled outside the policy, ahead
 * of every other process (at most 10 ms at a time while not held), so it neither waits in
 * the ready queues nor disturbs them. */
#define K36TR_PACE        7   /* arg = const struct k36_trace_pace *: set pacing (owner);
                               * a mode change releases a hold */
#define K36TR_CONTINUE    8   /* release the hold; STEP: val = N >= 1 lets N-1 more paced
                               * events pass before the next hold (0 counts as 1) */
#define K36TR_PAUSE       9   /* hold now, until CONTINUE (pacing must be on: -EINVAL) */
#define K36TR_PACE_STATUS 10  /* arg = struct k36_trace_pace_status *: fill it in */
#define K36TR_PING        11  /* the owner is alive (any k36_trace_ctl/read call counts) */
#define K36TR_SETSCHED    12  /* arg = const char *: switch the scheduling policy now
                               * ("default", "rr", "fifo", "mlfq"); root only, no session
                               * needed; -EINVAL unknown or unable to run anything,
                               * -EBUSY while the system is held */
                              /* 13-15: reserved */

#define K36TR_PACE_OFF  0     /* no pacing (the default) */
#define K36TR_PACE_RUN  1     /* no automatic holds, but PAUSE and CONTINUE work */
#define K36TR_PACE_SLOW 2     /* hold delay_ms after each paced event */
#define K36TR_PACE_STEP 3     /* hold after each paced event until CONTINUE */

struct k36_trace_pace {       /* 24 bytes */
    uint32_t mode;            /* K36TR_PACE_* */
    uint32_t delay_ms;        /* SLOW: 1 .. 10000 */
    uint64_t kinds;           /* bit k: pace events of kind k; 0 = every kind except 22, 23 */
    uint32_t watchdog_ms;     /* 0: 10000; else 100 .. 600000 */
    uint32_t flags;           /* 0 */
};

struct k36_trace_pace_status { /* 64 bytes */
    uint32_t mode, delay_ms;
    uint64_t kinds;
    uint32_t watchdog_ms;
    uint32_t held;            /* 1 while the system is held */
    uint32_t hold_id;         /* holds since START */
    int32_t parked_pid;       /* the process stopped at its safe point (0: none) */
    uint32_t deferred;        /* processes that woke up during the hold */
    uint32_t step_left;       /* STEP: paced events still allowed through */
    uint64_t held_total_ns;   /* time held since START */
    uint32_t watchdog_releases;
    uint32_t pad;
    char policy[8];           /* the scheduling policy in use */
};

#define K36TR_RUNF_FIRST 1u   /* u.run.flags */

/* ---- long k36_trace_read(struct k36_trace_event *buf, long max, long timeout_ms) -------
 * Copy up to max events, oldest first, and return how many (0 = none). Only the session's
 * owner may read. If none are waiting: timeout_ms 0 returns 0 at once; timeout_ms > 0
 * sleeps until events arrive (the kernel wakes the reader at most every 20 ms, or at once
 * when the buffer is a quarter full or a traced process exits), the session stops, a
 * signal arrives (-EINTR) or the time is up (0); timeout_ms < 0 waits without a time
 * limit. -ENOENT: there was never a session, -EPERM: not the owner. */

#ifndef K36_TRACE_KERNEL
/* libc wrappers (user/libc/k36_trace.c): -1 and errno on failure, like every wrapper. On
 * Linux, or a kernel without tracing, errno is ENOSYS. */
long k36_trace_ctl(int op, void *arg, long val);
long k36_trace_read(struct k36_trace_event *buf, long max, long timeout_ms);
#endif
#endif
