# Thread tests (pthreads on kern36). Builds into $(TESTROOT)/ttest/:
#   th_*: linked with kern36's own C library (user/libc), which must be built first
#         (make user O=...): it tests the kernel and the library's pthreads together;
#   mt_*: musl-gcc -static -pthread, an ABI check against a real Linux C library;
#   init_<policy>: "#!/ttest/th_run <policy>" scripts used as init by run.sh.
#   make -C kernel/tests/threads O=/tmp/threads-build TESTROOT=/tmp/threads-build/testroot
O ?= /tmp/threads-build
TESTROOT ?= $(O)/testroot
OUT := $(TESTROOT)/ttest
TOP := $(abspath ../../..)
UB := $(O)/user
HOSTARCH := $(shell uname -m)
ifeq ($(HOSTARCH),x86_64)
CROSS ?=
MUSLCC ?= musl-gcc
else
CROSS ?= x86_64-linux-gnu-
MUSLCC ?= x86_64-linux-musl-gcc
endif
CC := $(CROSS)gcc
CFLAGS := -std=gnu11 -O2 -g -Wall -Wextra -ffreestanding -nostdinc -isystem $(TOP)/user/include \
          -fno-stack-protector -fno-pie -fno-pic -fno-omit-frame-pointer
LDFLAGS := -nostdlib -static -no-pie -Wl,-Ttext-segment=0x400000 -Wl,-z,noexecstack -Wl,--build-id=none
LIBS := $(UB)/crt/crt0.o $(UB)/libk36c.a
TH_SRCS := $(wildcard th_*.c)
MT_SRCS := $(wildcard mt_*.c)
BINS := $(patsubst %.c,$(OUT)/%,$(TH_SRCS) $(MT_SRCS))
SCRIPTS := $(OUT)/init_rr $(OUT)/init_fifo $(OUT)/init_mlfq

all: $(BINS) $(SCRIPTS)

$(OUT)/th_%: th_%.c thlib.h Makefile $(LIBS)
	@mkdir -p $(OUT)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $(UB)/crt/crt0.o $< $(UB)/libk36c.a

$(OUT)/mt_%: mt_%.c Makefile
	@mkdir -p $(OUT)
	$(MUSLCC) -static -no-pie -O2 -Wall -Wextra -pthread -Wl,-Ttext-segment=0x400000 -o $@ $<

$(OUT)/init_%: Makefile
	@mkdir -p $(OUT)
	printf '#!/ttest/th_run $*\n' > $@ && chmod 755 $@

clean:
	rm -rf $(OUT)
.PHONY: all clean
