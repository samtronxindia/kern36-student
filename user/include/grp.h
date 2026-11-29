#ifndef _GRP_H
#define _GRP_H
#include <sys/types.h>
#include <stdio.h>
#include <stddef.h>
struct group { char *gr_name, *gr_passwd; gid_t gr_gid; char **gr_mem; };
/* Read /etc/group ("name:passwd:gid:member,member,..."). Static result buffer; at most
 * GR_MEM_MAX members are returned per group. */
#define GR_MEM_MAX 64
struct group *getgrgid(gid_t gid);
struct group *getgrnam(const char *name);
void setgrent(void);
struct group *getgrent(void);
void endgrent(void);
struct group *fgetgrent(FILE *f);
/* All groups of user `user`: `group` (the primary group from /etc/passwd) first, then every
 * group that lists the user as a member. Stores up to *ngroups ids; sets *ngroups to the
 * total number and returns it, or -1 if the array was too small. */
int getgrouplist(const char *user, gid_t group, gid_t *groups, int *ngroups);
/* setgroups(getgrouplist(user, group)): root only. At most NGROUPS_MAX (16) are used. */
int initgroups(const char *user, gid_t group);
int setgroups(size_t size, const gid_t *list);
#define NGROUPS_MAX 16
#endif
