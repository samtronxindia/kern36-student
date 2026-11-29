# Tracing test programs (kernel/tests/trace). They run inside kern36:
#   tr_hello, tr_fork: freestanding (trlib.h), so strace sees exactly their system calls
#   tr_ctl, tr_fault, tr_bench: musl -static (a real C library, like the other suites)
#   make -C kernel/tests/trace TESTROOT=/tmp/k36-trace/testroot   -> $(TESTROOT)/ttest/
HOSTARCH := $(shell uname -m)
HOSTOS := $(shell uname -s)
ifeq ($(HOSTOS),Darwin)
CROSS ?= x86_64-elf-
else ifeq ($(HOSTARCH),x86_64)
CROSS ?=
MUSLCC ?= musl-gcc
else
CROSS ?= x86_64-linux-gnu-
MUSLCC ?= x86_64-linux-musl-gcc
endif
CC := $(CROSS)gcc
MUSLCC ?= x86_64-linux-musl-gcc
NEED_MUSL = @command -v $(MUSLCC) >/dev/null 2>&1 || { echo "$(MUSLCC) not found: these tests need an x86_64 musl compiler (host is $(HOSTARCH)). Install one or set MUSLCC=<compiler>; see docs/BUILDING.md" >&2; exit 1; }
TESTROOT ?= /tmp/k36-trace/testroot
OUT := $(TESTROOT)/ttest
CFLAGS := -std=gnu11 -O2 -Wall -Wextra -ffreestanding -fno-builtin -fno-stack-protector \
          -fno-pie -no-pie -nostdlib -static -mno-sse -Wl,-Ttext-segment=0x400000 \
          -Wl,--build-id=none -Wl,-z,noexecstack
FREE := tr_hello tr_fork
MUSL := tr_ctl tr_fault tr_bench

.PHONY: all clean
all: $(addprefix $(OUT)/,$(FREE) $(MUSL))
$(addprefix $(OUT)/,$(FREE)): $(OUT)/%: %.c trlib.h Makefile
	@mkdir -p $(OUT)
	$(CC) $(CFLAGS) -o $@ $<
$(addprefix $(OUT)/,$(MUSL)): $(OUT)/%: %.c ../../../user/include/k36_trace.h Makefile
	@mkdir -p $(OUT)
	$(NEED_MUSL)
	$(MUSLCC) -static -no-pie -O2 -Wall -Wextra -Wl,-Ttext-segment=0x400000 -o $@ $<
clean:
	rm -rf $(OUT)
