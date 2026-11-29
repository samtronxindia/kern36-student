/* Kernel command-line switches of labs 5 and 6:
 *   pagefault=lab   the student's lab5_page_fault() handles not-present page faults
 *   pipebuf=lab     every pipe uses the student's lab6_bb_read()/lab6_bb_write()
 * Anything else (or nothing) keeps the reference code. */
#include <kernel/printk.h>
#include <kernel/proc.h>
#include <kernel/string.h>
#include "labs_internal.h"

int lab5_pf_mode;
int lab6_pipe_mode;
static char line[256];

int labs_option(const char *key, char *out, size_t cap) {
    size_t kl = strlen(key);
    const char *s = line;
    while (*s) {
        while (*s == ' ' || *s == '\t' || *s == '\n' || *s == '\r') s++;
        const char *tok = s;
        while (*s && *s != ' ' && *s != '\t' && *s != '\n' && *s != '\r') s++;
        if ((size_t)(s - tok) > kl && !strncmp(tok, key, kl) && tok[kl] == '=') {
            size_t n = (size_t)(s - tok) - kl - 1;
            if (n >= cap) n = cap - 1;
            memcpy(out, tok + kl + 1, n);
            out[n] = 0;
            return 1;
        }
    }
    return 0;
}

int lab6_pipe_wanted(void) {
    return lab6_pipe_mode || proc_has_labflags(PROC_LAB_PIPEBUF);
}

/* kernel/ipc/bounded_buffer.c: lab6_bb_read/lab6_bb_write returned -ENOSYS (the starter
 * code). Pipes then keep the reference buffer instead of failing every read and write. */
void lab6_stub_seen(void) {
    if (lab6_pipe_mode)
        kprintf("lab6: pipebuf=lab: lab6_bb_read/lab6_bb_write are still the starter code (-ENOSYS); "
                "pipes use the kernel's own buffer\n");
    lab6_pipe_mode = 0;
}

void labs_cmdline_init(const char *cmdline) {
    strlcpy(line, cmdline ? cmdline : "", sizeof line);
    char v[16];
    if (labs_option("pagefault", v, sizeof v) && !strcmp(v, "lab")) {
        lab5_pf_mode = 1;
        vm_stats.lab_mode = 1;
        kprintf("lab5: pagefault=lab: page faults on missing pages go to YOUR lab5_page_fault()\n");
    }
    if (labs_option("pipebuf", v, sizeof v) && !strcmp(v, "lab")) {
        lab6_pipe_mode = 1;
        vm_stats.pipe_lab = 1;
        kprintf("lab6: pipebuf=lab: every pipe uses YOUR lab6_bb_read()/lab6_bb_write()\n");
    }
}
