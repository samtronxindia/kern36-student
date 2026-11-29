# Test programs of the scheduling/process observation suite (kernel/tests/observe-sched).
#   make -C kernel/tests/observe-sched TESTROOT=/tmp/k36-sched/osched-testroot -> $(TESTROOT)/ttest/
# tr_pace is built with musl -static (a real C library), like kernel/tests/trace's tr_ctl.
HOSTARCH := $(shell uname -m)
ifeq ($(HOSTARCH),x86_64)
MUSLCC ?= musl-gcc
else
MUSLCC ?= x86_64-linux-musl-gcc
endif
NEED_MUSL = @command -v $(MUSLCC) >/dev/null 2>&1 || { echo "$(MUSLCC) not found: these tests need an x86_64 musl compiler (host is $(HOSTARCH)); see docs/BUILDING.md" >&2; exit 1; }
TESTROOT ?= /tmp/k36-osched/testroot
OUT := $(TESTROOT)/ttest
MUSL := tr_pace

.PHONY: all clean
all: $(addprefix $(OUT)/,$(MUSL))
$(addprefix $(OUT)/,$(MUSL)): $(OUT)/%: %.c ../../../user/include/k36_trace.h Makefile
	@mkdir -p $(OUT)
	$(NEED_MUSL)
	$(MUSLCC) -static -no-pie -O2 -Wall -Wextra -Wl,-Ttext-segment=0x400000 -o $@ $<
clean:
	rm -rf $(OUT)
