/* acct.h - shared code of the account tools (login, su, passwd, useradd, userdel, groupadd,
 * usermod, sudo, chown, chgrp, id, groups). In libk36util.a. Milestone 4.
 *
 * Changing /etc/passwd, /etc/group or /etc/shadow safely:
 *   1. acct_lock()   - create /etc/.pwd.lock exclusively (O_EXCL): one writer at a time;
 *   2. read the file, build the complete new contents in memory;
 *   3. acct_replace() - write them to FILE.new (O_EXCL, final owner and mode, fsync), then
 *      rename(FILE.new, FILE): readers see either the old or the new file, never half;
 *   4. acct_unlock().
 * Signals that would kill the tool (Ctrl+C) are blocked between lock and unlock. */
#ifndef K36_ACCT_H
#define K36_ACCT_H
#include <stddef.h>
#include <sys/types.h>

#define ACCT_PASSWD "/etc/passwd"
#define ACCT_GROUP  "/etc/group"
#define ACCT_SHADOW "/etc/shadow"
#define ACCT_LOCK   "/etc/.pwd.lock"

/* Take the lock (waits up to 10 s; a lock left by a process that no longer exists is
 * removed). 0, or -1 with a message printed. */
int acct_lock(const char *prog);
void acct_unlock(void);

/* Whole file into a NUL-terminated malloc'ed buffer (at most 1 MiB). NULL on error. */
char *acct_read(const char *path, size_t *len);
/* Atomically replace path with data (see above). 0 or -1 (errno set). */
int acct_replace(const char *path, const char *data, size_t len, mode_t mode, uid_t uid, gid_t gid);

/* A growing text buffer. */
struct sbuf { char *s; size_t n, cap; int oom; };
void sb_add(struct sbuf *b, const char *s, size_t n);
void sb_str(struct sbuf *b, const char *s);
void sb_fmt(struct sbuf *b, const char *fmt, ...) __attribute__((format(printf, 2, 3)));

/* User and group names: [a-z_][a-z0-9_-]*, at most 32 characters. */
int acct_valid_name(const char *name);
/* A field value that may go into a ':' file: no ':', no newline, no control characters. */
int acct_valid_field(const char *s);
/* "name" or a number -> id. 0 or -1. */
int acct_user_id(const char *s, uid_t *out);
int acct_group_id(const char *s, gid_t *out);
/* First field of line equals name (line = "name:..."). */
int acct_line_is(const char *line, size_t len, const char *name);

/* Rewrite the member lists of /etc/group for user (caller holds the lock):
 * ACCT_MEM_ADD: also a member of every group named in list (comma-separated);
 * ACCT_MEM_SET: a member of exactly the groups in list; ACCT_MEM_DEL: of no group.
 * 0, or -1 (errno set). */
enum { ACCT_MEM_ADD, ACCT_MEM_SET, ACCT_MEM_DEL };
int acct_group_members(const char *user, const char *list, int how);
/* Remove the line of `name` from a ':' file (caller holds the lock). 1 removed, 0 none, -1 error. */
int acct_remove_line(const char *path, const char *name, mode_t mode);

/* Log a line to the kernel log (/dev/kmsg; root only) and nowhere else. */
void acct_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
/* Block / restore the signals a user could use to interrupt a critical update. */
void acct_block_signals(int on);
/* Verify that the ids really are what we set (after setgroups/setgid/setuid). 0 or -1. */
int acct_check_ids(uid_t uid, gid_t gid);
/* Drop to user pw (initgroups, setgid, setuid, in that order) and verify. 0 or -1. */
struct passwd;
int acct_become(const struct passwd *pw);
#endif
