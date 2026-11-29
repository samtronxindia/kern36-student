# Host-side unit tests of the virtual consoles' pure parts, with ASan + UBSan:
#   test_vtemu: kernel/drivers/vtemu.c (the terminal emulator on a cell grid: each console's
#               screen contents) - output, wrapping, scrolling, escape sequences, and two
#               consoles that do not disturb each other
#   test_vtkeys: kernel/drivers/vtkeys.c (which key + modifier combinations switch consoles,
#               and to which console)
O ?= /tmp/k36-vt
OUT := $(O)/vt-host
K := ../../../..
HOSTCC ?= cc
CFLAGS := -std=gnu11 -g -O1 -Wall -Wextra -fsanitize=address,undefined -fno-omit-frame-pointer \
          -I$(K)/kernel/include -I$(K)/include -I$(K)/kernel/drivers
.PHONY: all run
all: run
$(OUT)/test_vtemu: test_vtemu.c $(K)/kernel/drivers/vtemu.c $(K)/kernel/drivers/vtemu.h
	@mkdir -p $(OUT)
	$(HOSTCC) $(CFLAGS) -o $@ test_vtemu.c $(K)/kernel/drivers/vtemu.c
$(OUT)/test_vtkeys: test_vtkeys.c $(K)/kernel/drivers/vtkeys.c $(K)/kernel/include/kernel/vt.h
	@mkdir -p $(OUT)
	$(HOSTCC) $(CFLAGS) -o $@ test_vtkeys.c $(K)/kernel/drivers/vtkeys.c
run: $(OUT)/test_vtemu $(OUT)/test_vtkeys
	$(OUT)/test_vtemu
	$(OUT)/test_vtkeys
