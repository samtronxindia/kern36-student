# kern36 userland: the C library (libk36c), start-up code, init, the shell and the utilities.
#
#   make -C user O=<abs dir>          build everything, install into <O>/user-root/
#   make -C user O=<abs dir> test     run the host test suites (libc, shell, utilities,
#                                     interactive less/man/top on a pseudo-terminal)
#   make -C user O=<abs dir> man-check  check the manual pages (tests/man/check.sh)
#   make -C user O=<abs dir> tests-root   stage the test suites into <O>/user-tests-root/
#                                     (use as ROOTFS_EXTRA to run them inside kern36)
#   make -C user O=<abs dir> perm-tests-root  stage the milestone-4 permission tests into
#                                     <O>/perm-tests-root/tests/perm/ (user/tests/perm/run.sh)
#
# Objects go to <O>/user/, the root filesystem tree to <O>/user-root/. Everything is built
# with gcc, but against OUR headers and library only (-nostdinc -nostdlib): the host glibc
# is never linked into anything installed.
# kern36's makefiles need GNU make 4 or newer. macOS ships 3.81, which chooses between
# pattern rules differently and builds some files with the wrong flags.
ifeq ($(filter 4.% 5.% 6.%,$(MAKE_VERSION)),)
$(error kern36 needs GNU make 4 or newer, this is $(MAKE_VERSION). On macOS: brew install make, \
then put it first on PATH: export PATH="$$(brew --prefix make)/libexec/gnubin:$$PATH")
endif
O ?= $(CURDIR)/../build
override O := $(abspath $(O))
B := $(O)/user
ROOT := $(O)/user-root

# Cross-compilation (see the top-level Makefile for the full explanation): CROSS is a
# target-triple prefix, empty on an x86_64 host and autodetected as x86_64-linux-gnu-
# otherwise. Inherited from the top-level Makefile's `export CROSS` when this is a
# sub-make, detected again here so `make -C user` also works on its own.
HOSTARCH := $(shell uname -m)
HOSTOS := $(shell uname -s)
ifeq ($(HOSTOS),Darwin)
# macOS (Apple Silicon or Intel): Apple's own compiler cannot produce ELF, use Homebrew's.
CROSS ?= x86_64-elf-
else ifeq ($(HOSTARCH),x86_64)
CROSS ?=
else
CROSS ?= x86_64-linux-gnu-
endif
CC := $(CROSS)gcc
AR := $(CROSS)ar
STRIP := $(CROSS)strip
OBJCOPY := $(CROSS)objcopy

# Floating point in user programs. The kernel must save FPU/SSE state on every context
# switch for this to be safe; docs/process.md says so in a section titled "Floating point
# and SSE". USER_FPU=1 builds normally (printf %f/%e/%g, strtod, math.h); USER_FPU=0 builds
# everything with -mgeneral-regs-only (no SSE/x87 instructions at all, printf prints "%f"
# literally). Default: 1 if docs/process.md has that section, else 0.
USER_FPU ?= $(shell grep -qs 'Floating point and SSE' $(CURDIR)/../docs/process.md && echo 1 || echo 0)
ifeq ($(USER_FPU),1)
FPU_FLAGS :=
else
FPU_FLAGS := -mgeneral-regs-only -D__K36_NO_FLOAT
endif

# Extra flags for experiments, e.g. EXTRA_CFLAGS=-DK36_VALGRIND (see libc/malloc.c).
EXTRA_CFLAGS ?=
CFLAGS := -std=gnu11 -O2 -g -Wall -Wextra -ffreestanding -nostdinc -isystem $(CURDIR)/include \
          -fno-stack-protector -fno-pie -fno-pic -ffunction-sections -fdata-sections \
          -fno-omit-frame-pointer -DK36_LIBC $(FPU_FLAGS) $(EXTRA_CFLAGS) -MMD -MP
LIBC_CFLAGS := $(CFLAGS) -fno-builtin -fno-tree-loop-distribute-patterns
LDFLAGS := -nostdlib -static -no-pie -Wl,-Ttext-segment=0x400000 -Wl,--gc-sections \
           -Wl,-z,noexecstack -Wl,--build-id=none

# Everything depends on a file holding the compiler flags, so changing USER_FPU (or any
# flag) rebuilds everything instead of mixing objects built with different flags.
FLAGS_FILE := $(B)/.cflags
$(shell mkdir -p $(B) && echo '$(CFLAGS) $(LDFLAGS)' | cmp -s - $(FLAGS_FILE) || echo '$(CFLAGS) $(LDFLAGS)' > $(FLAGS_FILE))

LIBC := $(B)/libk36c.a
CRT0 := $(B)/crt/crt0.o
UTIL := $(B)/libk36util.a

LIBC_SRC := $(sort $(wildcard libc/*.c libc/*.S))
LIBC_OBJ := $(patsubst %,$(B)/%.o,$(basename $(LIBC_SRC)))
UTIL_SRC := $(sort $(wildcard lib/*.c))
UTIL_OBJ := $(patsubst %.c,$(B)/%.o,$(UTIL_SRC))
SH_SRC := $(sort $(wildcard sh/*.c))
SH_OBJ := $(patsubst %.c,$(B)/%.o,$(SH_SRC))

# One program per file in bin/ and sbin/.
BIN_PROGS := $(notdir $(basename $(wildcard bin/*.c)))
SBIN_PROGS := $(notdir $(basename $(wildcard sbin/*.c)))
# Extra names installed as copies of a program (the program looks at argv[0]).
SBIN_ALIASES := halt:reboot poweroff:reboot

# Demonstration programs for the lectures (docs/observing.md): user/demo/<area>-<name>.c is
# installed as /usr/demo/<area>-<name>, with its source as /usr/demo/src/<area>-<name>.c
# (the comment at the top says what it shows); `demo` lists and runs them.
DEMO_PROGS := $(notdir $(basename $(wildcard demo/*.c)))
DEMO_HEADERS := $(notdir $(wildcard demo/*.h))
DEMO_INSTALLED := $(addprefix $(ROOT)/usr/demo/,$(DEMO_PROGS)) \
                  $(patsubst %,$(ROOT)/usr/demo/src/%.c,$(DEMO_PROGS)) \
                  $(addprefix $(ROOT)/usr/demo/src/,$(DEMO_HEADERS))

INSTALLED := $(if $(SH_SRC),$(ROOT)/bin/sh) $(addprefix $(ROOT)/bin/,$(BIN_PROGS)) \
             $(addprefix $(ROOT)/sbin/,$(SBIN_PROGS)) \
             $(foreach a,$(SBIN_ALIASES),$(ROOT)/sbin/$(word 1,$(subst :, ,$(a)))) \
             $(DEMO_INSTALLED)

TESTS := $(B)/tests/libc_test $(B)/tests/libc_test_nofpu

# The manual (man(7)): every page user/man/man<S>/<name>.<S> is installed as
# $(ROOT)/usr/share/man/man<S>/<name>.<S>. The wildcard is expanded each time make runs, so
# pages added later are picked up; a page removed from the source is removed from $(ROOT).
MAN_SRC := $(sort $(wildcard man/man*/*.*))
MAN_INSTALLED := $(patsubst man/%,$(ROOT)/usr/share/man/%,$(MAN_SRC))

.PHONY: all libc install install-man man-check clean test test-libc test-sh test-utils test-interactive tests-root perm-tests-root
# keep the unstripped programs in $(B)/prog (make would delete them as intermediates)
.SECONDARY:
all: install
# Milestone 5: the C compiler toolchain and the development files (/usr/include, /usr/lib)
include cc/cc.mk

libc: $(LIBC) $(CRT0)

$(B)/libc/%.o: libc/%.c $(FLAGS_FILE)
	@mkdir -p $(dir $@)
	$(CC) $(LIBC_CFLAGS) -c $< -o $@
$(B)/libc/%.o: libc/%.S $(FLAGS_FILE)
	@mkdir -p $(dir $@)
	$(CC) $(LIBC_CFLAGS) -c $< -o $@
$(B)/crt/%.o: crt/%.S $(FLAGS_FILE)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@
$(B)/%.o: %.c $(FLAGS_FILE)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -Ilib -c $< -o $@

$(LIBC): $(LIBC_OBJ)
	@rm -f $@
	$(AR) rcs $@ $^
$(UTIL): $(UTIL_OBJ)
	@rm -f $@
	$(AR) rcs $@ $^

# Link a program: start-up code, the program's objects, the utility library, libc.
LINK = $(CC) $(CFLAGS) $(LDFLAGS) -o $@ $(CRT0) $(1) $(UTIL) $(LIBC)

$(B)/prog/sh: $(SH_OBJ) $(UTIL) $(LIBC) $(CRT0)
	@mkdir -p $(dir $@)
	$(call LINK,$(SH_OBJ))
$(B)/prog/%: $(B)/bin/%.o $(UTIL) $(LIBC) $(CRT0)
	@mkdir -p $(dir $@)
	$(call LINK,$<)
$(B)/prog/%: $(B)/sbin/%.o $(UTIL) $(LIBC) $(CRT0)
	@mkdir -p $(dir $@)
	$(call LINK,$<)

$(B)/demoprog/%: $(B)/demo/%.o $(UTIL) $(LIBC) $(CRT0)
	@mkdir -p $(dir $@)
	$(call LINK,$<)

# Installed copies are stripped of debug information (the unstripped programs stay in
# $(B)/prog/ for gdb and addr2line).
$(ROOT)/bin/%: $(B)/prog/%
	@mkdir -p $(dir $@)
	install -m 755 $< $@
	$(STRIP) $@
$(ROOT)/sbin/%: $(B)/prog/%
	@mkdir -p $(dir $@)
	install -m 755 $< $@
	$(STRIP) $@
# static pattern rules: the two targets patterns would otherwise overlap
$(patsubst %,$(ROOT)/usr/demo/src/%.c,$(DEMO_PROGS)): $(ROOT)/usr/demo/src/%.c: demo/%.c
	@mkdir -p $(dir $@)
	install -m 644 $< $@
$(addprefix $(ROOT)/usr/demo/src/,$(DEMO_HEADERS)): $(ROOT)/usr/demo/src/%.h: demo/%.h
	@mkdir -p $(dir $@)
	install -m 644 $< $@
# The demos keep their symbol table (only debug information is stripped): lockwatch names
# a thread program's mutexes and condition variables after it ("mutex counter_lock").
$(addprefix $(ROOT)/usr/demo/,$(DEMO_PROGS)): $(ROOT)/usr/demo/%: $(B)/demoprog/%
	@mkdir -p $(dir $@)
	install -m 755 $< $@
	$(STRIP) --strip-debug $@
define alias_rule
$(ROOT)/sbin/$(word 1,$(subst :, ,$(1))): $(B)/prog/$(word 2,$(subst :, ,$(1)))
	@mkdir -p $$(dir $$@)
	install -m 755 $$< $$@
	$(STRIP) $$@
endef
$(foreach a,$(SBIN_ALIASES),$(eval $(call alias_rule,$(a))))

$(MAN_INSTALLED): $(ROOT)/usr/share/man/%: man/%
	@mkdir -p $(dir $@)
	install -m 644 $< $@

install-man: $(MAN_INSTALLED)
	@mkdir -p $(ROOT)/usr/share/man
	@cd $(ROOT)/usr/share/man && for f in man*/*; do [ -f "$$f" ] || continue; \
	    [ -f "$(CURDIR)/man/$$f" ] || { echo "removing stale page $$f"; rm -f "$$f"; }; done

install: $(INSTALLED) install-man
	@mkdir -p $(ROOT)/usr/bin $(ROOT)/usr/share/doc $(ROOT)/root $(ROOT)/tmp $(ROOT)/home $(ROOT)/dev
	@chmod 1777 $(ROOT)/tmp; chmod 700 $(ROOT)/root
	@echo "userland: $(words $(INSTALLED)) programs installed in $(ROOT) (USER_FPU=$(USER_FPU))"

# ---- tests (host) ---------------------------------------------------------------------
# The libc test is built twice: with floating point and with -mgeneral-regs-only.
$(B)/tests/libc_test: tests/libc_test.c $(LIBC) $(CRT0)
	@mkdir -p $(dir $@)
	$(MAKE) --no-print-directory -s libc USER_FPU=1 B=$(B)/fpu1
	$(CC) $(filter-out -mgeneral-regs-only -D__K36_NO_FLOAT,$(CFLAGS)) $(LDFLAGS) -o $@ \
	    $(B)/fpu1/crt/crt0.o $< $(B)/fpu1/libk36c.a
$(B)/tests/libc_test_nofpu: tests/libc_test.c $(LIBC) $(CRT0)
	@mkdir -p $(dir $@)
	$(MAKE) --no-print-directory -s libc USER_FPU=0 B=$(B)/fpu0
	$(CC) $(filter-out -mgeneral-regs-only -D__K36_NO_FLOAT,$(CFLAGS)) -mgeneral-regs-only \
	    -D__K36_NO_FLOAT $(LDFLAGS) -o $@ $(B)/fpu0/crt/crt0.o $< $(B)/fpu0/libk36c.a

test: test-libc test-sh test-utils test-interactive
# These run cross-built x86_64 binaries directly on the build machine: on a non-x86_64 host
# (CROSS set) they cannot execute natively, so skip with a clear message instead of failing.
ifeq ($(HOSTOS)-$(HOSTARCH),Linux-x86_64)
test-libc: $(TESTS)
	@rm -rf $(B)/tests/data && cp -a tests/data $(B)/tests/data
	$(B)/tests/libc_test
	MALLOC_CHECK=1 $(B)/tests/libc_test_nofpu
test-sh: install
	PATH=$(ROOT)/bin:$(ROOT)/sbin:$$PATH LC_ALL=C $(ROOT)/bin/sh tests/run_sh_tests.sh $(ROOT)/bin/sh tests/sh
test-utils: install
	LC_ALL=C $(ROOT)/bin/sh tests/run_util_tests.sh $(ROOT)
	@if command -v python3 >/dev/null 2>&1; then python3 -I tests/pty/vi_eof.py $(ROOT)/bin/vi; \
	else echo "SKIP: tests/pty/vi_eof.py needs python3"; fi
# less, man and top on a pseudo-terminal (needs python3; skipped without it).
test-interactive: install
	@if command -v python3 >/dev/null 2>&1; then python3 tests/sysutils/pty_test.py $(ROOT); \
	else echo "SKIP: test-interactive needs python3"; fi
else
test-libc test-sh test-utils test-interactive:
	@echo "SKIP: $@ runs x86_64 binaries natively; host is $(HOSTOS) $(HOSTARCH), not x86_64 Linux (see docs/BUILDING.md)"
endif

# The manual: every program has a page, every page follows man(7). The integrator's
# acceptance check (tests/man/check.sh --mine checks only the pages that exist).
man-check: install
	sh tests/man/check.sh $(O)

# Test suites for running inside kern36: copied to /tests on the image.
tests-root: install $(TESTS)
	rm -rf $(O)/user-tests-root && mkdir -p $(O)/user-tests-root/tests
	cp -a tests/sh $(O)/user-tests-root/tests/sh
	cp -a tests/util $(O)/user-tests-root/tests/util
	cp tests/run_sh_tests.sh tests/run_util_tests.sh tests/k36/*.sh $(O)/user-tests-root/tests/
	cp -a tests/data $(O)/user-tests-root/tests/data
	cp $(B)/tests/libc_test $(O)/user-tests-root/tests/libc_test
	cp $(B)/tests/libc_test_nofpu $(O)/user-tests-root/tests/libc_test_nofpu
	@for f in tests/kernel-repro/*.c; do [ -f "$$f" ] || continue; \
	    n=$$(basename $$f .c); \
	    $(CC) $(filter-out -MMD -MP,$(CFLAGS)) $(LDFLAGS) -o $(O)/user-tests-root/tests/$$n $(CRT0) $$f $(LIBC) || exit 1; done

# Milestone 4: the permission test programs (C, our libc) and their in-guest scripts.
PERM_SRC := $(wildcard tests/perm/*.c)
perm-tests-root: install
	rm -rf $(O)/perm-tests-root && mkdir -p $(O)/perm-tests-root/tests/perm
	@for f in $(PERM_SRC); do n=$$(basename $$f .c); \
	    $(CC) $(filter-out -MMD -MP,$(CFLAGS)) -Ilib $(LDFLAGS) -o $(O)/perm-tests-root/tests/perm/$$n $(CRT0) $$f $(UTIL) $(LIBC) || exit 1; done
	cp tests/perm/*.sh $(O)/perm-tests-root/tests/perm/ 2>/dev/null || true

clean:
	rm -rf $(B) $(ROOT) $(O)/user-tests-root $(O)/perm-tests-root

-include $(LIBC_OBJ:.o=.d) $(UTIL_OBJ:.o=.d) $(SH_OBJ:.o=.d) $(wildcard $(B)/bin/*.d $(B)/sbin/*.d $(B)/demo/*.d)
