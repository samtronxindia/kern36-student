# Process-core test programs. Builds static user binaries into $(TESTROOT)/ptest/ plus the
# "#!" init scripts that select the scheduling policy under test.
#   make -C kernel/tests/proc TESTROOT=/tmp/proc-build/testroot
# Freestanding tests (t_*): $(CROSS)gcc, -nostdlib, our own tlib.c, linked at 0x400000.
# musl tests (m_*): $(MUSLCC) -static, an ABI conformance check against a real libc.
TESTROOT ?= /tmp/proc-build/testroot
OUT := $(TESTROOT)/ptest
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
CFLAGS := -O2 -g -Wall -Wextra -ffreestanding -fno-stack-protector -fno-pie -mno-red-zone \
          -fno-builtin -fno-asynchronous-unwind-tables
LDFLAGS := -static -nostdlib -no-pie -Wl,-Ttext-segment=0x400000 -Wl,-z,noexecstack -Wl,--build-id=none
T_SRCS := $(filter-out tlib.c,$(wildcard t_*.c))
M_SRCS := $(wildcard m_*.c)
T_BINS := $(patsubst %.c,$(OUT)/%,$(T_SRCS))
M_BINS := $(patsubst %.c,$(OUT)/%,$(M_SRCS))
SCRIPTS := $(OUT)/init_rr $(OUT)/init_fifo $(OUT)/init_mlfq $(OUT)/script_args $(OUT)/garbage \
           $(OUT)/trunc_elf $(OUT)/loop_script

all: $(T_BINS) $(M_BINS) $(SCRIPTS)

$(OUT)/t_%: t_%.c tlib.c tlib.h Makefile
	@mkdir -p $(OUT)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $< tlib.c

$(OUT)/m_%: m_%.c Makefile
	@mkdir -p $(OUT)
	$(NEED_MUSL)
	$(MUSLCC) -static -no-pie -O2 -Wall -Wextra -Wl,-Ttext-segment=0x400000 -o $@ $<

$(OUT)/init_%: Makefile
	@mkdir -p $(OUT)
	printf '#!/ptest/t_init $*\n' > $@ && chmod 755 $@

# exec test inputs: a script with an interpreter argument, garbage, a truncated ELF, and a
# script whose interpreter is itself a script (must fail with ELOOP).
$(OUT)/script_args: Makefile
	@mkdir -p $(OUT)
	printf '#!/ptest/t_exec   interp-arg  \necho not reached\n' > $@ && chmod 755 $@
$(OUT)/loop_script: Makefile
	@mkdir -p $(OUT)
	printf '#!/ptest/script_args\n' > $@ && chmod 755 $@
$(OUT)/garbage: Makefile
	@mkdir -p $(OUT)
	head -c 4096 /dev/urandom > $@ && chmod 755 $@
$(OUT)/trunc_elf: $(OUT)/t_hello
	head -c 100 $< > $@ && chmod 755 $@

clean:
	rm -rf $(OUT)
.PHONY: all clean
