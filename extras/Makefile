# kern36 extras: optional utilities that are NOT part of the base system. Each one is its own
# package in a separate signed repository, installed inside kern36 with
#     sudo pkg add-repo URL /path/to/kern36-extras.pub ; sudo pkg update ; sudo pkg install NAME
#
#   make extras O=<dir>          (from the top of the tree, after `make` and `make fsimage`)
#   make -C extras O=<abs dir>   the same, directly
#
# One directory per package: extras/NAME/NAME.c, NAME.1 (manual page), control; optionally
# build.mk (see below) and LICENSE (installed as /usr/share/doc/NAME/LICENSE).
# Result: <O>/extras-repo/ with NAME_VERSION_x86_64.k36pkg, INDEX, INDEX.sig and the public
# key kern36-extras.pub. Upload that directory as it is to any plain-HTTP web server.
#
# The signing key is EXTRAS_KEY (default <O>/extras-keys/kern36-extras.sec, created on first
# use). Whoever holds it can publish to every kern36 that added the repository: keep it out
# of git and off the web server, and keep a backup - a new key means every user must add the
# repository again.
O ?= $(CURDIR)/../build
override O := $(abspath $(O))
E := $(O)/extras
REPO := $(O)/extras-repo
EXTRAS_KEY ?= $(O)/extras-keys/kern36-extras.sec
EXTRAS_PUB := $(EXTRAS_KEY:.sec=.pub)
TOOLS := $(O)/pkghost

HOSTARCH := $(shell uname -m)
ifeq ($(HOSTARCH),x86_64)
CROSS ?=
else
CROSS ?= x86_64-linux-gnu-
endif
CC := $(CROSS)gcc
STRIP := $(CROSS)strip

# The same flags as user/Makefile: our headers and C library only, static, no host libc.
CFLAGS := -std=gnu11 -O2 -Wall -Wextra -Werror -ffreestanding -nostdinc \
          -isystem $(CURDIR)/../user/include -fno-stack-protector -fno-pie -fno-pic \
          -ffunction-sections -fdata-sections -fno-omit-frame-pointer -DK36_LIBC
LDFLAGS := -nostdlib -static -no-pie -Wl,-Ttext-segment=0x400000 -Wl,--gc-sections \
           -Wl,-z,noexecstack -Wl,--build-id=none
LIBS := $(O)/user/crt/crt0.o
LIBA := $(O)/user/libk36util.a $(O)/user/libk36c.a

PKGS := $(sort $(patsubst %/control,%,$(wildcard */control)))

.PHONY: all clean
# Keep the built programs (they are intermediate files of pattern rules), but rebuild them
# when they are missing.
.PRECIOUS: $(E)/%/prog $(E)/%/.built
all: $(REPO)/INDEX

$(LIBS) $(LIBA) $(TOOLS)/k36pkg-build $(TOOLS)/k36pkg-repo:
	@echo "extras: $@ is missing. Run 'make extras' from the top of the tree (same O=)." >&2; exit 1

# A package that needs more than its own NAME/*.c (imported third-party sources, relaxed
# warnings, a prebuilt archive) says so in NAME/build.mk, which may set:
#   NAME_SRCS    extra source files (paths relative to extras/, e.g. ../third_party/x/y.c)
#   NAME_CFLAGS  extra compiler flags, placed after CFLAGS (e.g. -Wno-error -I...)
#   NAME_LIBS    extra archives to link, and the rules that build them under $(E)/
-include $(wildcard */build.mk)

.SECONDEXPANSION:
$(E)/%/prog: %/*.c $$(wildcard $$*/*.h $$*/*/*.h $$*/build.mk) $$($$*_SRCS) $$($$*_LIBS) $(LIBS) $(LIBA)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $($*_CFLAGS) $(LDFLAGS) -o $@ $(LIBS) $(wildcard $*/*.c) $($*_SRCS) $($*_LIBS) $(LIBA)

# Stage /usr/bin/NAME and /usr/share/man/man1/NAME.1, then build the package.
$(E)/%/.built: $(E)/%/prog %/control $$(wildcard $$*/$$*.1 $$*/LICENSE) $(TOOLS)/k36pkg-build
	rm -rf $(E)/$*/tree && mkdir -p $(E)/$*/tree/usr/bin $(REPO)
	install -m 755 $< $(E)/$*/tree/usr/bin/$*
	$(STRIP) $(E)/$*/tree/usr/bin/$*
	@if [ -f $*/$*.1 ]; then mkdir -p $(E)/$*/tree/usr/share/man/man1 && \
	    install -m 644 $*/$*.1 $(E)/$*/tree/usr/share/man/man1/; fi
	@if [ -f $*/LICENSE ]; then mkdir -p $(E)/$*/tree/usr/share/doc/$* && \
	    install -m 644 $*/LICENSE $(E)/$*/tree/usr/share/doc/$*/; fi
	rm -f $(REPO)/$*_*.k36pkg
	$(TOOLS)/k36pkg-build -c $*/control -d $(REPO) $(E)/$*/tree
	@touch $@

$(EXTRAS_KEY): | $(TOOLS)/k36pkg-repo
	@mkdir -p $(dir $@)
	$(TOOLS)/k36pkg-repo keygen $@ $(EXTRAS_PUB) "kern36 extras"
	@chmod 600 $@

$(REPO)/INDEX: $(foreach p,$(PKGS),$(E)/$(p)/.built) $(EXTRAS_KEY)
	$(TOOLS)/k36pkg-repo index -k $(EXTRAS_KEY) $(REPO)
	cp $(EXTRAS_PUB) $(REPO)/kern36-extras.pub
	@echo "extras: repository in $(REPO) ($(words $(PKGS)) package(s): $(PKGS))"

clean:
	rm -rf $(E) $(REPO)
