# Host-side unit tests of the I/O subsystem's pure parts, with ASan + UBSan:
#   test_ldisc: kernel/tty/ldisc.c (line discipline)
#   test_bb:    kernel/ipc/bounded_buffer.c (pipe buffer) with real threads standing in for
#               processes; mutex/condvar emulated with pthreads (host_sched.c).
O ?= /tmp/io-build
OUT := $(O)/io-host
K := ../../../..
CFLAGS := -std=gnu11 -g -O1 -Wall -Wextra -fsanitize=address,undefined -fno-omit-frame-pointer \
          -I$(K)/kernel/include -I$(K)/include -I$(K)/kernel/tty -I$(K)/kernel/ipc -pthread
.PHONY: all run
all: run
$(OUT)/test_ldisc: test_ldisc.c $(K)/kernel/tty/ldisc.c $(K)/kernel/tty/ldisc.h
	@mkdir -p $(OUT)
	gcc $(CFLAGS) -o $@ test_ldisc.c $(K)/kernel/tty/ldisc.c
$(OUT)/test_bb: test_bb.c host_sched.c $(K)/kernel/ipc/bounded_buffer.c $(K)/kernel/ipc/bounded_buffer.h
	@mkdir -p $(OUT)
	gcc $(CFLAGS) -o $@ test_bb.c host_sched.c $(K)/kernel/ipc/bounded_buffer.c
run: $(OUT)/test_ldisc $(OUT)/test_bb
	$(OUT)/test_ldisc
	$(OUT)/test_bb
