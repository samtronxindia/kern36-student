# Host-side unit test of the trace decoder (user/lib/tracefmt.c), compiled with the build
# machine's own compiler and C library (it is plain C99 + snprintf).
#   make -C kernel/tests/trace/host O=/tmp/k36-trace-host
O ?= /tmp/k36-trace-host
HOSTCC ?= cc
SRC := ../../../../user/lib/tracefmt.c
DEPS := $(SRC) ../../../../user/lib/tracefmt.h ../../../../user/include/k36_trace.h \
        ../../../include/kernel/syscall_list.h
.PHONY: all run clean
all: run
$(O)/test_tracefmt: test_tracefmt.c $(DEPS) Makefile
	@mkdir -p $(O)
	$(HOSTCC) -std=gnu11 -O2 -Wall -Wextra -Werror -o $@ test_tracefmt.c $(SRC)
run: $(O)/test_tracefmt
	$(O)/test_tracefmt
clean:
	rm -f $(O)/test_tracefmt
