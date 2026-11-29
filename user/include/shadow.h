#ifndef _SHADOW_H
#define _SHADOW_H
#include <stdio.h>
/* /etc/shadow (mode 0600, root only): "name:hash:lastchg:min:max:warn:inactive:expire:flag".
 * kern36 uses only the first two fields (hash format: <crypt.h>); the others are kept as
 * text when the account tools rewrite the file. */
struct spwd {
    char *sp_namp, *sp_pwdp;
    long sp_lstchg, sp_min, sp_max, sp_warn, sp_inact, sp_expire;
    unsigned long sp_flag;
};
struct spwd *getspnam(const char *name);   /* NULL if missing or unreadable (errno) */
struct spwd *fgetspent(FILE *f);
#endif
