# Virtual-memory observation tests (kernel/tests/observe-vm, run.sh).
# Builds the demo programs user/demo/vm-*.c and alloc-*.c with kern36's own C library (as
# /bin programs are built) into $(TESTROOT)/vtest/, so the suite does not depend on the
# demo install rule (agent `sched`'s, round 2). The overhead check uses kernel/tests/trace/tr_bench.
#   make -C kernel/tests/observe-vm O=/tmp/k36-vm TESTROOT=/tmp/k36-vm/vm-testroot
# O must hold a built userland (make -C user O=...): $(O)/user/libk36c.a and crt0.o.
O ?= /tmp/k36-vm
TESTROOT ?= $(O)/vm-testroot
OUT := $(TESTROOT)/vtest
TOP := $(abspath ../../..)
HOSTARCH := $(shell uname -m)
HOSTOS := $(shell uname -s)
ifeq ($(HOSTOS),Darwin)
CROSS ?= x86_64-elf-
else ifeq ($(HOSTARCH),x86_64)
CROSS ?=
else
CROSS ?= x86_64-linux-gnu-
endif
CC := $(CROSS)gcc
CFLAGS := -std=gnu11 -O2 -Wall -Wextra -ffreestanding -nostdinc -isystem $(TOP)/user/include \
          -fno-stack-protector -fno-pie -fno-pic -fno-omit-frame-pointer -DK36_LIBC
LDFLAGS := -nostdlib -static -no-pie -Wl,-Ttext-segment=0x400000 -Wl,-z,noexecstack -Wl,--build-id=none
LIBC := $(O)/user/libk36c.a
CRT0 := $(O)/user/crt/crt0.o
DEMOS := $(notdir $(basename $(wildcard $(TOP)/user/demo/vm-*.c $(TOP)/user/demo/alloc-*.c)))
PROGS := $(addprefix $(OUT)/,$(DEMOS))
TESTS := $(OUT)/vt_off

.PHONY: all clean
all: $(PROGS) $(TESTS)
$(PROGS): $(OUT)/%: $(TOP)/user/demo/%.c $(LIBC) $(CRT0) Makefile
	@mkdir -p $(OUT)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $(CRT0) $< $(LIBC)
$(OUT)/vt_off: vt_off.c $(LIBC) $(CRT0) Makefile
	@mkdir -p $(OUT)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $(CRT0) $< $(LIBC)
clean:
	rm -rf $(OUT)
