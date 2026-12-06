# make = pdpmake (third_party/pdpmake, public domain) + compat.c (glob, confstr) and the two
# small headers in compat/ (glob.h, ar.h) that kern36's C library lacks.
make_SRCS := $(addprefix ../third_party/pdpmake/,check.c input.c macro.c main.c make.c modtime.c rules.c target.c utils.c)
make_CFLAGS := -Imake/compat -include make/compat/compat.h -I../third_party/pdpmake -Wno-sign-compare -Wno-implicit-fallthrough
