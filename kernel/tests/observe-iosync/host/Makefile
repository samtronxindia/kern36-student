# Host-side unit test of the iosync sentence formatter (user/lib/tracefmt_iosync.c), built
# with the build machine's own compiler and C library (plain C99 + snprintf), plus a layout
# check of the new event records.
#   make -C kernel/tests/observe-iosync/host O=/tmp/k36-ios-host
O ?= /tmp/k36-ios-host
HOSTCC ?= cc
SRC := ../../../../user/lib/tracefmt_iosync.c
DEPS := $(SRC) ../../../../user/lib/tracefmt_iosync.h ../../../../user/include/k36_trace.h
.PHONY: all run clean
all: run
$(O)/test_tracefmt_iosync: test_tracefmt_iosync.c $(DEPS) Makefile
	@mkdir -p $(O)
	$(HOSTCC) -std=gnu11 -O2 -Wall -Wextra -Werror -o $@ test_tracefmt_iosync.c $(SRC)
run: $(O)/test_tracefmt_iosync
	$(O)/test_tracefmt_iosync
clean:
	rm -f $(O)/test_tracefmt_iosync
