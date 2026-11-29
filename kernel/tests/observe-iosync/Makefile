# Test programs and demos of the observe-iosync suite, built against kern36's own C library
# (the one `make -C user` builds into $(O)/user) and staged for ROOTFS_EXTRA:
#   make -C kernel/tests/observe-iosync O=/tmp/k36-iosync TESTROOT=/tmp/k36-iosync/ios-root
# -> $(TESTROOT)/ios/<demo and test programs>
CROSS ?=
CC := $(CROSS)gcc
O ?= /tmp/k36-iosync
TESTROOT ?= $(O)/ios-root
UB := $(O)/user
TOP := ../../..
DEMOS := $(notdir $(basename $(wildcard $(TOP)/user/demo/*.c)))
TESTS := ios_pipe ios_fs ios_off ios_bench
CFLAGS := -std=gnu11 -O2 -g -Wall -Wextra -ffreestanding -nostdinc -isystem $(TOP)/user/include \
          -fno-stack-protector -fno-pie -fno-pic -fno-omit-frame-pointer -DK36_LIBC -MMD -MP
LDFLAGS := -nostdlib -static -no-pie -Wl,-Ttext-segment=0x400000 -Wl,--gc-sections \
           -Wl,-z,noexecstack -Wl,--build-id=none
OUT := $(TESTROOT)/ios
.PHONY: all clean
all: $(addprefix $(OUT)/,$(DEMOS) $(TESTS))
$(addprefix $(OUT)/,$(DEMOS)): $(OUT)/%: $(TOP)/user/demo/%.c
	@mkdir -p $(OUT)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $(UB)/crt/crt0.o $< $(UB)/libk36util.a $(UB)/libk36c.a
$(addprefix $(OUT)/,$(TESTS)): $(OUT)/%: %.c
	@mkdir -p $(OUT)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $(UB)/crt/crt0.o $< $(UB)/libk36util.a $(UB)/libk36c.a
clean:
	rm -rf $(OUT)
-include $(wildcard $(OUT)/*.d)
