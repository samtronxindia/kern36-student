# unzip: bsdunzip from libarchive (third_party/libarchive), with zlib and musl's regex.
include libarchive/libarchive.mk

unzip_SRCS := $(filter-out %/bsdunzip.c,$(wildcard ../third_party/libarchive/unzip/*.c))
unzip_CFLAGS := -I../third_party/libarchive/unzip $(LIBARCHIVE_CFLAGS)
unzip_LIBS := $(LIBARCHIVE_LIBS)
