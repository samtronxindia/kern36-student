/* tracefmt_vm - plain-language text for the virtual-memory trace events (kinds 32-41,
 * user/include/k36_trace.h): page faults and what the kernel did about them, the
 * translation of an address level by level, mmap/brk/fork/exec/exit, page-table pages,
 * TLB invalidations, physical frames. Used by pagewatch(1) and by the general viewer.
 * Plain C with only snprintf/string.h: the host unit test compiles it with the build
 * machine's compiler (kernel/tests/observe-vm/host/). */
#ifndef TRACEFMT_VM_H
#define TRACEFMT_VM_H
#include <stddef.h>
#include <stdint.h>
#include "../include/k36_trace.h"

/* The event as text, WITHOUT the "[time] name(pid)" prefix, and without a final newline.
 * verbose 0: one line. verbose 1: more numbers; for VM_WALK several lines (the split of
 * the address and one line per level), separated by '\n'. Returns the length written, or 0
 * if ev is not one of the kinds 32-47 (then out is untouched). out should hold >= 1024
 * bytes; longer text is cut. */
int tracefmt_vm(const struct k36_trace_event *ev, char *out, size_t cap, int verbose);

const char *tfvm_region_name(int region);     /* "code", "heap", ..., "none" */
const char *tfvm_outcome_name(int outcome);   /* "demand-zero", "copy-on-write", ... */
const char *tfvm_access_name(int access);     /* "read", "write", "execute" */
/* "rw-", "r-x", "---" */
void tfvm_prot(char out[4], uint32_t prot);
/* The flag bits of a page-table entry at a level: "P W U A D NX", "P W U PS", or
 * "- (not present)". */
size_t tfvm_entry_flags(char *buf, size_t cap, uint64_t entry, int level);
/* "4 KiB", "132 KiB", "2 MiB", "1 GiB", "16 TiB": a size in bytes, rounded down. */
size_t tfvm_size(char *buf, size_t cap, uint64_t bytes);
#endif
