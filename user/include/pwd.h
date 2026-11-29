#ifndef _PWD_H
#define _PWD_H
#include <sys/types.h>
#include <stdio.h>
struct passwd { char *pw_name, *pw_passwd; uid_t pw_uid; gid_t pw_gid; char *pw_gecos, *pw_dir, *pw_shell; };
/* Read /etc/passwd ("name:passwd:uid:gid:gecos:home:shell"). Results live in a static
 * buffer overwritten by the next call. Malformed lines are skipped. */
struct passwd *getpwuid(uid_t uid);
struct passwd *getpwnam(const char *name);
/* Iterate over all entries. */
void setpwent(void);
struct passwd *getpwent(void);
void endpwent(void);
/* Parse one entry from a stream (used by the account tools). */
struct passwd *fgetpwent(FILE *f);
#endif
