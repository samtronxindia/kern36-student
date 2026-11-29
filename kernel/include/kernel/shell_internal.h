/* Internals shared by the shell's source files (kernel/shell.c core, kernel/shell_fs.c file
 * and disk commands, kernel/shell_edit.c line editor). Owned by VFS. Not a stable API. */
#ifndef KERNEL_SHELL_INTERNAL_H
#define KERNEL_SHELL_INTERNAL_H
#include <stddef.h>
#include <stdint.h>

#define SH_LINE_MAX 1024 /* parser and scripts; the interactive editor is limited to one screen row */
#define SH_ARG_MAX  32

struct command {
    const char *name, *args, *help;
    int (*fn)(int argc, char **argv);
    const char *details; /* optional extra text for 'help NAME' */
};
struct command_group { const char *title; const struct command *cmds; };

/* Command tables (NULL-name terminated). */
extern const struct command sh_file_cmds[], sh_text_cmds[], sh_disk_cmds[];

/* ---- output ----
 * Command output goes through sh_write/sh_printf so that `cmd > file` can send it to a file.
 * Errors go through sh_err, which always prints on the console (like stderr). */
void sh_write(const char *s, size_t len);
void sh_puts(const char *s);
int sh_printf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
int sh_err(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
int sh_out_is_console(void);  /* 1 unless output is redirected to a file */
/* Pager for console output: after a screenful, "--More--" waits for a key (space: page,
 * enter: line, q: quit). Disabled when redirected or running a script. */
void sh_pager_begin(void);
void sh_pager_end(void);

/* ---- input ---- */
/* Polls the keyboard and UART: 1 if Ctrl+C was pressed since the command started (other keys
 * are kept for the line editor). Long-running commands call it between chunks. */
int sh_interrupted(void);
/* sh_interrupted() that also prints "CMD: interrupted" (once per command line). */
int sh_interrupted_msg(const char *cmd);
/* Read a line with the shell's line editor and the given prompt (visible width computed,
 * ANSI escapes allowed). Returns the length, or -1 on Ctrl+C. */
int sh_read_line(const char *prompt, char *buf, int max);
int sh_getkey(void); /* one raw key (blocking) */

/* ---- execution ---- */
int sh_exec_line(const char *line);        /* parse and run one line (with ; and >) */
int sh_run_script(const char *path, int quiet_missing);

/* ---- helpers ---- */
int sh_parse_u64(const char *s, uint64_t *out);
int sh_fs_ready(const char *cmd);          /* prints the "no filesystem mounted" hint */
void sh_perror(const char *cmd, const char *path, int err);
void sh_fmt_human(uint64_t bytes, char *buf, size_t cap);
void sh_fmt_time(uint64_t ns, char *buf, size_t cap, int full);
/* Options: getopt-like with GNU permutation. spec: letters, "x:" takes a value.
 * Fills on[c] / val[c]; operands are returned in ops[]. Prints an error and returns -1 on
 * an unknown option or missing value. "-<digits>" is taken as "-n <digits>" if 'n' is in spec. */
struct sh_opts { char on[128]; const char *val[128]; char *ops[SH_ARG_MAX]; int nops; };
int sh_getopts(int argc, char **argv, const char *spec, struct sh_opts *o, const char *usage);

int cmd_edit(int argc, char **argv);
#endif
