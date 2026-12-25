# tar: bsdtar from libarchive (third_party/libarchive), with zlib and musl's regex.
include libarchive/libarchive.mk

tar_SRCS := $(filter-out %/bsdtar.c,$(wildcard ../third_party/libarchive/tar/*.c))
tar_CFLAGS := -I../third_party/libarchive/tar $(LIBARCHIVE_CFLAGS)
tar_LIBS := $(LIBARCHIVE_LIBS)
