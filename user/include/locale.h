#ifndef _LOCALE_H
#define _LOCALE_H
#define LC_ALL 6
#define LC_CTYPE 0
#define LC_COLLATE 3
char *setlocale(int cat, const char *locale); /* only "C" exists */
#endif
