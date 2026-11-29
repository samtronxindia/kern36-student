/* Shared PASS/FAIL helper for the musl conformance programs. */
#include <stdio.h>
#include <string.h>
#include <errno.h>
static int fails;
#define CHECK(c, name) do { if (c) printf("PASS %s\n", name); \
    else { fails++; printf("FAIL %s (line %d, errno %d %s)\n", name, __LINE__, errno, strerror(errno)); } } while (0)
