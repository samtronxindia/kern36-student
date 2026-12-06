# sed: FreeBSD's sed (third_party/freebsd-sed) with musl's regex (third_party/musl-regex).
# Our own code here (compat.c) builds with the default flags; the imported files are built
# as they are, with kern36's compat headers in compat/ in front of the C library's.
include ../third_party/musl-regex/regex.mk

sed_SRCS := $(addprefix ../third_party/freebsd-sed/,compile.c main.c misc.c process.c)
sed_CFLAGS := -Ised/compat -include sed/compat/k36compat.h $(MUSL_REGEX_CFLAGS) \
    -Wno-sign-compare -Wno-unused-parameter -Wno-implicit-fallthrough
sed_LIBS := $(MUSL_REGEX_LIB)
