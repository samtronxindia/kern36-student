# Shared by extras/tar and extras/unzip (included from their build.mk; this directory has no
# `control` file, so it is not a package). Builds zlib and libarchive once each, as
# $(E)/zlib/libz.a and $(E)/libarchive/libarchive.a; the linker keeps what a program uses.
ifndef LIBARCHIVE_MK
LIBARCHIVE_MK := 1
include ../third_party/musl-regex/regex.mk

ZLIB_DIR := ../third_party/zlib
ZLIB_SRCS := $(wildcard $(ZLIB_DIR)/*.c)
ZLIB_A := $(E)/zlib/libz.a

$(E)/zlib/%.o: $(ZLIB_DIR)/%.c $(wildcard $(ZLIB_DIR)/*.h)
	@mkdir -p $(dir $@)
	@$(CC) $(CFLAGS) -DHAVE_UNISTD_H -DHAVE_STDARG_H -Wno-error -c -o $@ $<

$(ZLIB_A): $(patsubst $(ZLIB_DIR)/%.c,$(E)/zlib/%.o,$(ZLIB_SRCS))
	rm -f $@
	$(CROSS)ar rcs $@ $^

LIBARCHIVE_DIR := ../third_party/libarchive
LIBARCHIVE_SRCS := $(wildcard $(LIBARCHIVE_DIR)/libarchive/*.c $(LIBARCHIVE_DIR)/libarchive_fe/*.c)
LIBARCHIVE_A := $(E)/libarchive/libarchive.a
LIBARCHIVE_HDRS := $(wildcard $(LIBARCHIVE_DIR)/libarchive/*.h $(LIBARCHIVE_DIR)/libarchive_fe/*.h \
    libarchive/*.h libarchive/compat/*.h)
# Imported code: its warnings are shown, not errors, and the noisy style ones are off.
LIBARCHIVE_CFLAGS := -include libarchive/compat/k36compat.h -Ilibarchive/compat \
    -DPLATFORM_CONFIG_H='"$(CURDIR)/libarchive/config.h"' \
    -I$(LIBARCHIVE_DIR)/libarchive -I$(LIBARCHIVE_DIR)/libarchive_fe -I$(ZLIB_DIR) \
    $(MUSL_REGEX_CFLAGS) \
    -Wno-error -Wno-sign-compare -Wno-unused-parameter -Wno-implicit-fallthrough

$(E)/libarchive/%.o: $(LIBARCHIVE_DIR)/%.c $(LIBARCHIVE_HDRS)
	@mkdir -p $(dir $@)
	@$(CC) $(CFLAGS) $(LIBARCHIVE_CFLAGS) -c -o $@ $<

# kern36's own code: full warnings, as errors.
$(E)/libarchive/compat.o: libarchive/compat.c $(LIBARCHIVE_HDRS)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -Ilibarchive/compat -c -o $@ $<

$(LIBARCHIVE_A): $(patsubst $(LIBARCHIVE_DIR)/%.c,$(E)/libarchive/%.o,$(LIBARCHIVE_SRCS)) \
                 $(E)/libarchive/compat.o
	rm -f $@
	$(CROSS)ar rcs $@ $^

LIBARCHIVE_LIBS := $(LIBARCHIVE_A) $(ZLIB_A) $(MUSL_REGEX_LIB)
endif
