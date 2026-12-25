/* <langinfo.h> for libarchive, tar and unzip on kern36: file names are UTF-8 (../compat.c). */
#ifndef K36_LA_LANGINFO_H
#define K36_LA_LANGINFO_H
typedef int nl_item;
#define CODESET 14
#define D_MD_ORDER 0x20009          /* unknown item: nl_langinfo gives "" */
char *nl_langinfo(nl_item item);
#endif
