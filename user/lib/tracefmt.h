/* tracefmt - turn kern36 trace events (user/include/k36_trace.h) into readable text.
 * Shared by strace and ktrace; plain C with only snprintf/string.h, so the host unit test
 * (kernel/tests/trace/host/) compiles it with the build machine's own compiler and libc.
 * All numbers decoded here (errno values, open flags, signals, ...) are the Linux x86_64
 * values kern36 uses, written out literally, so the result is the same on any host. */
#ifndef TRACEFMT_H
#define TRACEFMT_H
#include <stddef.h>
#include <stdint.h>
#include "../include/k36_trace.h"

/* System call names, generated from the X-macro kernel/include/kernel/syscall_list.h at
 * build time: a call added to that list (lab 3!) is known here after a rebuild. */
const char *tf_syscall_name(int nr);            /* NULL if the number is not in the list */
int tf_syscall_number(const char *name);        /* -1 if unknown */
int tf_syscall_count(void);                     /* entries in the table */
int tf_syscall_at(int i, int *nr, const char **name); /* i-th entry, 0 or -1 past the end */

/* "write(1, "hi\n", 3)": the call as Linux strace prints it, from its ENTER event and,
 * for calls that fill a buffer (read), its EXIT event (may be NULL). Returns strlen. */
size_t tf_format_call(char *buf, size_t cap, const struct k36_trace_event *enter,
                      const struct k36_trace_event *exit);
/* "3", "0x7f0000001000" (mmap, brk), or "-1 ENOENT (No such file or directory)". */
size_t tf_format_ret(char *buf, size_t cap, int nr, int64_t ret);
/* The bytes of a captured string or buffer as a C string literal: "hi\n", with "..."
 * after the closing quote if trunc. */
size_t tf_format_bytes(char *buf, size_t cap, const char *data, int len, int trunc);

const char *tf_errno_name(int e);               /* "ENOENT", NULL if unknown */
const char *tf_errno_msg(int e);                /* "No such file or directory" */
const char *tf_signal_name(int sig);            /* "SIGSEGV", NULL if unknown */
/* Flag decoders: "O_WRONLY|O_CREAT|O_TRUNC", "PROT_READ|PROT_WRITE", ... */
size_t tf_open_flags(char *buf, size_t cap, uint64_t flags);
size_t tf_mmap_prot(char *buf, size_t cap, uint64_t prot);
size_t tf_mmap_flags(char *buf, size_t cap, uint64_t flags);

/* Interrupt vectors: "timer", "keyboard", "#PF page fault", "device", ... */
const char *tf_vector_name(unsigned vector);
const char *tf_exception_mnemonic(unsigned vector); /* "#PF", "#GP", ... or NULL */
/* A page-fault error code: "write, not present" / "read, protection" (+ ", user" if
 * with_mode and the U/S bit is set, ", kernel" if it is clear). */
size_t tf_pf_error(char *buf, size_t cap, uint64_t err, int with_mode);
/* A wait status word: "exited with 0", "killed by SIGSEGV". */
size_t tf_wait_status(char *buf, size_t cap, int status);
#endif
