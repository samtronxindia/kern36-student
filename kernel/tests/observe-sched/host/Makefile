# Host-side unit test of the scheduling/process event sentences (user/lib/tracefmt_sched.c),
# compiled with the build machine's own compiler and C library (plain C + snprintf).
#   make -C kernel/tests/observe-sched/host O=/tmp/k36-osched-host
O ?= /tmp/k36-osched-host
HOSTCC ?= cc
LIB := ../../../../user/lib
SRC := $(LIB)/tracefmt_sched.c $(LIB)/tracefmt.c
DEPS := $(SRC) $(LIB)/tracefmt_sched.h $(LIB)/tracefmt.h ../../../../user/include/k36_trace.h \
        ../../../include/kernel/syscall_list.h
.PHONY: all run clean
all: run
$(O)/test_tracefmt_sched: test_tracefmt_sched.c $(DEPS) Makefile
	@mkdir -p $(O)
	$(HOSTCC) -std=gnu11 -O2 -Wall -Wextra -Werror -o $@ test_tracefmt_sched.c $(SRC)
run: $(O)/test_tracefmt_sched
	$(O)/test_tracefmt_sched
clean:
	rm -f $(O)/test_tracefmt_sched
