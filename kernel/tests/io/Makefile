# I/O subsystem test programs (kernel/tests/io). They run inside kern36:
#   freestanding programs: $(CROSS)gcc, static, no libc, linked at 0x400000 (sys.h + lib.c)
#   ABI conformance programs: $(MUSLCC) -static (stdio, dirent, termios)
# `make O=/tmp/io-build` installs them into $(O)/testroot/bin, to be staged with
#   make fsimage O=... ROOTFS_EXTRA=$(O)/testroot
# `make -C kernel/tests/io host O=...` builds and runs the host-side unit tests.
O ?= /tmp/io-build
# Cross-compilation (see the top-level Makefile): these programs run inside kern36, so they
# need an x86_64 compiler. CROSS is empty on an x86_64 host and x86_64-linux-gnu- otherwise.
# The musl programs need an x86_64 musl toolchain: musl-gcc on an x86_64 host; elsewhere a
# musl cross-compiler, by default x86_64-linux-musl-gcc (set MUSLCC=... for another name).
HOSTARCH := $(shell uname -m)
HOSTOS := $(shell uname -s)
ifeq ($(HOSTOS),Darwin)
# macOS (Apple Silicon or Intel): Apple's own compiler cannot produce ELF, use Homebrew's.
CROSS ?= x86_64-elf-
else ifeq ($(HOSTARCH),x86_64)
CROSS ?=
MUSLCC ?= musl-gcc
else
CROSS ?= x86_64-linux-gnu-
MUSLCC ?= x86_64-linux-musl-gcc
endif
CC := $(CROSS)gcc
NEED_MUSL = @command -v $(MUSLCC) >/dev/null 2>&1 || { echo "$(MUSLCC) not found: these tests need an x86_64 musl compiler (host is $(HOSTARCH)). Install one or set MUSLCC=<compiler>; see docs/BUILDING.md" >&2; exit 1; }
OUT := $(O)/io-tests
ROOT := $(O)/testroot
CFLAGS := -std=gnu11 -O2 -Wall -Wextra -ffreestanding -fno-builtin -fno-stack-protector \
          -fno-pie -no-pie -nostdlib -static -mno-sse -Wl,-Ttext-segment=0x400000 \
          -Wl,--build-id=none
FREE := t_io t_echo t_upper t_stress
MUSL := m_stdio m_dirent m_termios

.PHONY: all install host clean
all: install
$(OUT)/%: %.c lib.c sys.h ../../include/kernel/uapi_io.h
	@mkdir -p $(OUT)
	$(CC) $(CFLAGS) -o $@ $< lib.c
$(OUT)/m_%: m_%.c m_common.h
	@mkdir -p $(OUT)
	$(NEED_MUSL)
	$(MUSLCC) -static -no-pie -O2 -Wall -Wextra -o $@ $<
install: $(addprefix $(OUT)/,$(FREE) $(MUSL))
	@mkdir -p $(ROOT)/bin
	cp $^ $(ROOT)/bin/

host:
	$(MAKE) -C host O=$(abspath $(O))

clean:
	rm -rf $(OUT) $(ROOT)
