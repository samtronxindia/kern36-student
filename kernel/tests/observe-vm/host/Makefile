# Host-side unit test of the virtual-memory event decoder (user/lib/tracefmt_vm.c),
# compiled with the build machine's own compiler and C library.
#   make -C kernel/tests/observe-vm/host O=/tmp/k36-vm-host
O ?= /tmp/k36-vm-host
HOSTCC ?= cc
SRC := ../../../../user/lib/tracefmt_vm.c
DEPS := $(SRC) ../../../../user/lib/tracefmt_vm.h ../../../../user/include/k36_trace.h
.PHONY: all run clean
all: run
$(O)/test_tracefmt_vm: test_tracefmt_vm.c $(DEPS) Makefile
	@mkdir -p $(O)
	$(HOSTCC) -std=gnu11 -O2 -Wall -Wextra -Werror -o $@ test_tracefmt_vm.c $(SRC)
run: $(O)/test_tracefmt_vm
	$(O)/test_tracefmt_vm
clean:
	rm -f $(O)/test_tracefmt_vm
