# user/pkg/Makefile - builds the on-system package manager /bin/pkg and /sbin/mountboot
# against kern36's own C library (built first by user/Makefile into $(O)/user/).
#   make -C user/pkg O=<abs build dir>      -> $(O)/pkg/{pkg,mountboot} and $(O)/pkg-root/
# The same sources (except pkg.c's main and mountboot.c) are also compiled for the host by
# tools/pkg/Makefile.
O ?= $(CURDIR)/../../build
override O := $(abspath $(O))
U := $(abspath $(CURDIR)/..)
B := $(O)/pkg
ROOT := $(O)/pkg-root

# Cross-compilation (see the top-level Makefile): CROSS is a target-triple prefix, empty on
# an x86_64 host and autodetected as x86_64-linux-gnu- otherwise; inherited from the
# top-level Makefile's `export CROSS` when this is a sub-make, detected again here so
# `make -C user/pkg` also works on its own. /bin/pkg and /sbin/mountboot run inside kern36,
# so (unlike tools/pkg/Makefile, which builds host copies of the same sources) they must
# never be built with the host's own compiler.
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
STRIP := $(CROSS)strip
USER_FPU ?= $(shell grep -qs 'Floating point and SSE' $(U)/../docs/process.md && echo 1 || echo 0)
FPU_FLAGS := $(if $(filter 1,$(USER_FPU)),,-mgeneral-regs-only -D__K36_NO_FLOAT)
CFLAGS := -std=gnu11 -O2 -g -Wall -Wextra -ffreestanding -nostdinc -isystem $(U)/include \
          -fno-stack-protector -fno-pie -fno-pic -ffunction-sections -fdata-sections \
          -fno-omit-frame-pointer -DK36_LIBC $(FPU_FLAGS) -MMD -MP
LDFLAGS := -nostdlib -static -no-pie -Wl,-Ttext-segment=0x400000 -Wl,--gc-sections \
           -Wl,-z,noexecstack -Wl,--build-id=none
LIBC := $(O)/user/libk36c.a
CRT0 := $(O)/user/crt/crt0.o
UTIL := $(O)/user/libk36util.a
# http: support needs the socket API in the C library (networking's user/libc/socket.c)
HTTP_FLAGS := $(shell nm $(LIBC) 2>/dev/null | grep -q ' T getaddrinfo$$' || echo -DPKG_NO_HTTP)

CORE := util version control archive sign index db solver fetch http txn sha512 ed25519
OBJ := $(patsubst %,$(B)/%.o,$(CORE))

.PHONY: all install clean
all: install

$(B)/%.o: %.c
	@mkdir -p $(B)
	$(CC) $(CFLAGS) $(HTTP_FLAGS) -c $< -o $@

$(B)/pkg: $(OBJ) $(B)/pkg.o $(LIBC) $(CRT0)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $(CRT0) $(B)/pkg.o $(OBJ) $(LIBC)
$(B)/mountboot: $(B)/mountboot.o $(LIBC) $(CRT0) $(UTIL)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $(CRT0) $(B)/mountboot.o $(UTIL) $(LIBC)
$(B)/mountboot.o: mountboot.c
	@mkdir -p $(B)
	$(CC) $(CFLAGS) -I$(U)/lib -c $< -o $@

# $(ROOT) also gets the /boot mount point and the on-system manual
install: $(B)/pkg $(B)/mountboot
	@mkdir -p $(ROOT)/bin $(ROOT)/sbin $(ROOT)/boot $(ROOT)/usr/share/doc
	install -m 755 $(B)/pkg $(ROOT)/bin/pkg
	$(STRIP) $(ROOT)/bin/pkg
	install -m 755 $(B)/mountboot $(ROOT)/sbin/mountboot
	$(STRIP) $(ROOT)/sbin/mountboot
	install -m 644 pkg.txt $(ROOT)/usr/share/doc/pkg.txt

clean:
	rm -rf $(B) $(ROOT)

-include $(wildcard $(B)/*.d)
