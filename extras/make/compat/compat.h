/* kern36 compat: confstr() and popen()/pclose() as pdpmake uses them (read mode only). */
#ifndef _K36_MAKE_COMPAT_H
#define _K36_MAKE_COMPAT_H
#include <stddef.h>
#include <stdio.h>
#define _CS_PATH 0
size_t confstr(int name, char *buf, size_t len);
FILE *popen(const char *cmd, const char *mode);
int pclose(FILE *f);
#endif
