#ifndef _SYS_AUXV_H
#define _SYS_AUXV_H
/* The auxiliary vector (Linux <sys/auxv.h>). */
#define AT_UID 11
#define AT_EUID 12
#define AT_GID 13
#define AT_EGID 14
#define AT_SECURE 23
#define AT_RANDOM 25
#define AT_EXECFN 31
unsigned long getauxval(unsigned long type);
#endif
