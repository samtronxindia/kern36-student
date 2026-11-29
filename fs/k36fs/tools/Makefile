# K36FS host tools and tests. Called from the top-level Makefile as
#   make -C fs/k36fs/tools O=<abs build dir>          -> $(O)/host/{mkfs.k36fs,fsck.k36fs,k36fs-debug}
#   make -C fs/k36fs/tools O=<abs build dir> test     -> builds and runs the test suite
# The library sources (fs/k36fs/*.c) are compiled twice for the host: plain (-O2 -g) for the
# tools and the fast test run, and with AddressSanitizer + UBSan for the checked test run.
# TEST_LEVEL=quick|full scales the randomised tests (default: full).
O ?= $(abspath ../../../build)
H := $(O)/host
LIBDIR := ..
TESTDIR := ../tests
CC ?= gcc

CFLAGS_COMMON := -std=gnu11 -Wall -Wextra -g -I$(LIBDIR) -I$(TESTDIR) -I. -MMD -MP
CFLAGS := $(CFLAGS_COMMON) -O2
SANFLAGS := $(CFLAGS_COMMON) -O1 -fsanitize=address,undefined -fno-omit-frame-pointer -fno-sanitize-recover=undefined

LIB_SRC := $(sort $(wildcard $(LIBDIR)/*.c))
LIB_OBJ := $(patsubst $(LIBDIR)/%.c,$(H)/obj/lib/%.o,$(LIB_SRC))
LIB_SAN := $(patsubst $(LIBDIR)/%.c,$(H)/san/lib/%.o,$(LIB_SRC))
# Student tree (labs/manifest.txt `prebuilt fs/k36fs/X.c`): a library source that is absent is
# replaced by prebuilt/host/{obj,san}/lib/X.o, compiled from the instructor version. Those are
# objects for THIS machine, so there is one set per kind of machine students build on:
# prebuilt/host (x86-64 Linux) and prebuilt/host-aarch64 (ARM64 Linux, e.g. Ubuntu in UTM on an
# Apple Silicon Mac).
K36_HOSTARCH := $(shell uname -m)
PREBUILT_HOST := $(abspath ../../../prebuilt/host$(if $(filter x86_64 amd64,$(K36_HOSTARCH)),,-$(K36_HOSTARCH)))
ifneq ($(wildcard ../../../prebuilt/host),)
ifneq ($(shell uname -s),Linux)
$(error The student tree builds on Ubuntu 24.04 only (WSL2 on Windows, UTM on a Mac), not on $(shell uname -s))
endif
ifeq ($(wildcard $(PREBUILT_HOST)),)
$(error The student tree has no prebuilt objects for a $(K36_HOSTARCH) machine: use Ubuntu 24.04 on x86-64 or ARM64)
endif
endif
LIB_OBJ += $(foreach o,$(wildcard $(PREBUILT_HOST)/obj/lib/*.o),$(if $(wildcard $(LIBDIR)/$(basename $(notdir $(o))).c),,$(o)))
LIB_SAN += $(foreach o,$(wildcard $(PREBUILT_HOST)/san/lib/*.o),$(if $(wildcard $(LIBDIR)/$(basename $(notdir $(o))).c),,$(o)))
TOOLS := $(H)/mkfs.k36fs $(H)/fsck.k36fs $(H)/k36fs-debug
TESTS := test_func test_crash test_corrupt test_model
TEST_COMMON := memdev model
TEST_BIN := $(addprefix $(H)/,$(TESTS)) $(addprefix $(H)/,$(addsuffix -san,$(TESTS)))
TEST_LEVEL ?= full

.PHONY: all test test-quick clean
all: $(TOOLS)

$(H)/obj/lib/%.o: $(LIBDIR)/%.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@
$(H)/san/lib/%.o: $(LIBDIR)/%.c
	@mkdir -p $(dir $@)
	$(CC) $(SANFLAGS) -c $< -o $@
$(H)/obj/tools/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@
$(H)/obj/tests/%.o: $(TESTDIR)/%.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@
$(H)/san/tests/%.o: $(TESTDIR)/%.c
	@mkdir -p $(dir $@)
	$(CC) $(SANFLAGS) -c $< -o $@

$(H)/mkfs.k36fs: $(H)/obj/tools/mkfs_k36fs.o $(H)/obj/tools/imgdev.o $(LIB_OBJ)
	$(CC) $(CFLAGS) $^ -o $@
$(H)/fsck.k36fs: $(H)/obj/tools/fsck_k36fs.o $(H)/obj/tools/imgdev.o $(LIB_OBJ)
	$(CC) $(CFLAGS) $^ -o $@
$(H)/k36fs-debug: $(H)/obj/tools/k36fs_debug.o $(H)/obj/tools/imgdev.o $(LIB_OBJ)
	$(CC) $(CFLAGS) $^ -o $@

$(H)/test_%: $(H)/obj/tests/test_%.o $(addprefix $(H)/obj/tests/,$(addsuffix .o,$(TEST_COMMON))) $(LIB_OBJ)
	$(CC) $(CFLAGS) $^ -o $@
$(H)/test_%-san: $(H)/san/tests/test_%.o $(addprefix $(H)/san/tests/,$(addsuffix .o,$(TEST_COMMON))) $(LIB_SAN)
	$(CC) $(SANFLAGS) $^ -o $@

# Plain build first (fast, full-size workloads), then everything again under ASan/UBSan with
# smaller workloads. Each test prints its own numbers; any failure stops make.
test: $(TOOLS) $(TEST_BIN)
	@echo "=== K36FS tests ($(TEST_LEVEL)), plain build ==="
	@for t in $(TESTS); do echo "--- $$t"; $(H)/$$t $(TEST_LEVEL) || exit 1; done
	@echo "=== K36FS tests, AddressSanitizer + UBSan build ==="
	@for t in $(TESTS); do echo "--- $$t-san"; ASAN_OPTIONS=detect_leaks=1 $(H)/$$t-san quick || exit 1; done
	@echo "=== tool round trip ==="
	@sh $(TESTDIR)/tools_test.sh $(H)
	@echo "=== all K36FS tests passed ==="

test-quick:
	$(MAKE) test TEST_LEVEL=quick

clean:
	rm -rf $(H)

-include $(wildcard $(H)/obj/*/*.d $(H)/san/*/*.d)
