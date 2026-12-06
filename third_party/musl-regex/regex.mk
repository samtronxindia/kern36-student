# musl-regex for kern36 extras: include this from a package's build.mk, e.g.
#     include ../third_party/musl-regex/regex.mk
#     NAME_CFLAGS := $(MUSL_REGEX_CFLAGS)
#     NAME_LIBS := $(MUSL_REGEX_LIB)
# The package then has <regex.h> (regcomp, regexec, regerror, regfree) and links
# $(E)/musl-regex/libregex.a. Paths are relative to extras/, where extras/Makefile runs.
ifndef MUSL_REGEX_LIB
MUSL_REGEX_DIR := ../third_party/musl-regex
MUSL_REGEX_LIB := $(E)/musl-regex/libregex.a
# For programs using the library: the public header only.
MUSL_REGEX_CFLAGS := -I$(MUSL_REGEX_DIR)/include

# For the library itself: kern36/ (private wchar.h, wctype.h, locale_impl.h) comes before
# include/; upstream code is built as it is, so upstream-only warnings are not errors.
MUSL_REGEX_BUILD_CFLAGS := -I$(MUSL_REGEX_DIR)/kern36 -I$(MUSL_REGEX_DIR)/include \
    -include $(MUSL_REGEX_DIR)/kern36/config.h \
    -Wno-error -Wno-sign-compare -Wno-unused-parameter -Wno-unused-but-set-variable \
    -Wno-missing-field-initializers -Wno-implicit-fallthrough -Wno-unused-variable
MUSL_REGEX_OBJS := $(addprefix $(E)/musl-regex/,regcomp.o regexec.o regerror.o tre-mem.o \
    regexec_startend.o)

$(E)/musl-regex/%.o: $(MUSL_REGEX_DIR)/src/%.c $(MUSL_REGEX_DIR)/src/tre.h \
                     $(wildcard $(MUSL_REGEX_DIR)/kern36/*.h) $(MUSL_REGEX_DIR)/include/regex.h
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $(MUSL_REGEX_BUILD_CFLAGS) $(if $(filter regexec,$*),-Dregexec=__k36_musl_regexec) -c -o $@ $<

# kern36's own glue: full warnings, as errors.
$(E)/musl-regex/regexec_startend.o: $(MUSL_REGEX_DIR)/kern36/regexec_startend.c \
                                    $(MUSL_REGEX_DIR)/include/regex.h
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -I$(MUSL_REGEX_DIR)/include -c -o $@ $<

$(MUSL_REGEX_LIB): $(MUSL_REGEX_OBJS)
	rm -f $@
	$(CROSS)ar rcs $@ $^
endif
