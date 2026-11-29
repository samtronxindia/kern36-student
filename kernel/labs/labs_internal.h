/* Labs 5-7: interfaces between the lab harnesses (lab5_test.c, lab6_test.c), the support
 * code (lab5_support.c) and the reference implementations that ship PREBUILT in the
 * student tree (lab5_ref.c, kernel/mm/pagewalk.c, kernel/ipc/bounded_buffer.c).
 * Students do not need to read this file. */
#ifndef KERNEL_LABS_INTERNAL_H
#define KERNEL_LABS_INTERNAL_H
#include <stddef.h>
#include <stdint.h>
#include <kernel/lab5.h>
#include <kernel/uapi_labs.h>

/* ---- kernel command line (labs_cmdline.c) ---- */
void labs_cmdline_init(const char *cmdline);          /* called once from userspace_start */
int labs_option(const char *key, char *out, size_t cap); /* 1 if key=value present */
extern int lab5_pf_mode;     /* 1: pagefault=lab (student's lab5_page_fault in vm_fault) */
extern int lab6_pipe_mode;   /* 1: pipebuf=lab (student's buffer behind every pipe) */
/* 1 if a pipe created now by the current process should use the student's lab 6 buffer:
 * pipebuf=lab, or the process runs under `lab6test --pipebuf` (PROC_LAB_PIPEBUF). */
int lab6_pipe_wanted(void);
void lab6_stub_seen(void);   /* the student's functions returned -ENOSYS (starter code) */

/* ---- lab 5 reference (lab5_ref.c, prebuilt) ---- */
unsigned lab5_ref_index(uint64_t va, int level);
int lab5_ref_canonical(uint64_t va);
/* The reference translation; fills r (if not NULL) and the per-level trace (if not NULL). */
int lab5_ref_translate(uint64_t pml4, uint64_t va, struct lab5_result *r, struct k36_vtop *trace);
/* Mapped ranges of one half of the tree into out[0..max), returns the total count. */
long lab5_ref_ptdump(uint64_t pml4, int kernel_half, struct k36_ptrange *out, long max);
/* The kernel's demand-zero path (called by vm_fault). */
int lab5_ref_demand_zero(struct addr_space *as, uint64_t page, uint64_t pte_flags);

/* ---- lab 5 sandbox (lab5_support.c) ----
 * While a sandbox is active, lab5_entry() checks its arguments and records the first
 * mistake instead of letting the student's code read or write a wrong page:
 *   LAB5_SB_READ: any page-aligned physical address of RAM may be read (walk tests);
 *   LAB5_SB_MAP:  only the scratch root and the pages handed out by lab5_alloc_table()
 *                 (taken from a poisoned pool) are accepted (map tests). */
#define LAB5_SB_READ 1
#define LAB5_SB_MAP  2
#define LAB5_POOL_MAX 96
#define LAB5_POISON  0x000DEAD0BEEF0001ULL   /* P=1, address far beyond RAM */
void lab5_sandbox_begin(int mode, uint64_t root);
void lab5_sandbox_end(void);
int lab5_sandbox_errors(void);                 /* mistakes recorded since begin */
const char *lab5_sandbox_message(void);        /* the first one, "" if none */
int lab5_sandbox_pool_used(void);
uint64_t lab5_sandbox_pool_page(int i);
void lab5_sandbox_set_pool_limit(int n);       /* simulate running out of memory */
void lab5_sandbox_free_pool(void);             /* release every pool page */

/* ---- lab 6 (kernel/ipc/bounded_buffer.c, lab6_test.c) ---- */
struct lab6_misuse { int count; const char *what; size_t asked, avail; }; /* what: format with 2 %lu */
extern struct lab6_misuse lab6_misuse;     /* bb_put/bb_get called with too large an n */
extern int lab6_inject;                    /* 0 off; N > 0: yield at about 1 in N points */
void lab6_inject_point(void);              /* maybe yield (only when lab6_inject != 0) */

/* ---- vm.c counters (struct k36_vmstat) ---- */
extern struct k36_vmstat vm_stats;

/* ---- harness entry points ---- */
long lab5_run_test(int test, long arg);
long lab6_run_test(int test, long arg);
#endif
