/* util.h - helpers shared by the utilities in user/bin (libk36util.a). */
#ifndef K36_UTIL_H
#define K36_UTIL_H
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <stdio.h>

/* "1.5K", "23M": human-readable size like GNU -h (powers of 1024, rounded up). */
void human_size(uint64_t bytes, char *buf, size_t cap);
/* "drwxr-xr-x" (10 characters + NUL). */
void mode_string(mode_t mode, char *buf);
/* Join dir and name with exactly one '/'. Returns a malloc'ed string (exits on ENOMEM). */
char *path_join(const char *dir, const char *name);
/* malloc/realloc/strdup that print an error and exit on failure. */
void *xmalloc(size_t n);
void *xrealloc(void *p, size_t n);
char *xstrdup(const char *s);
/* Parse a non-negative decimal number; -1 on error. */
long long parse_count(const char *s);
/* Write all of buf to fd (retrying short writes); -1 on error. */
int write_all(int fd, const void *buf, size_t n);
/* Terminal width of fd (TIOCGWINSZ, then $COLUMNS, then 80). */
int term_width(int fd);
/* Open a file for reading; "-" means standard input. Prints an error and returns -1. */
int open_input(const char *path);
/* Copy everything from fd in to fd out in 64 KiB chunks. 0, or -1 (errno set; *which says
 * 0 for a read error, 1 for a write error). */
int copy_fd(int in, int out, int *which);
/* Name of a user/group id from /etc/passwd /etc/group, or the number as text. */
const char *user_name(uid_t uid);
const char *group_name(gid_t gid);
/* Read a whole stream into a buffer split into lines (no '\n'); the last line may lack a
 * newline. Returns the number of lines, -1 on error. */
struct lines { char **v; size_t *len; size_t n, cap; };
int read_lines(FILE *f, struct lines *l);
void free_lines(struct lines *l);
#endif
/* The text of k36_kinfo(what) in a malloc'ed buffer, or NULL (errno set; ENOSYS when the
 * kernel is not kern36). */
char *kinfo_text(int what);
/* Split a line into space-separated columns (in place); the last column takes the rest. */
int split_cols(char *line, char **cols, int max);
