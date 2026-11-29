# tools/pkg/Makefile - host builds of the package tools (same sources as /bin/pkg).
#   make -C tools/pkg O=<abs dir>          k36pkg-build, k36pkg-repo, k36pkg-inspect, pkg-host
#                                          in $(O)/pkghost/
#   make -C tools/pkg O=<abs dir> test     unit tests (ASan + UBSan), the publication tool
#                                          k36publish.py, Ed25519 cross-check against
#                                          Python's `cryptography` if installed
#   make -C tools/pkg O=<abs dir> e2e      end-to-end tests on the host (tests/e2e.sh)
O ?= $(CURDIR)/../../build
override O := $(abspath $(O))
SRC := $(abspath $(CURDIR)/../../user/pkg)
LIBC_SHA := $(abspath $(CURDIR)/../../user/libc/sha256.c)
H := $(O)/pkghost
CC := gcc
CFLAGS := -std=gnu11 -O2 -g -Wall -Wextra -I$(SRC) -I$(H)/inc -MMD -MP
SANFLAGS := -fsanitize=address,undefined -fno-omit-frame-pointer -fno-sanitize-recover=all

CORE := util version control archive sign index db solver fetch http txn sha512 ed25519
OBJ := $(patsubst %,$(H)/obj/%.o,$(CORE)) $(H)/obj/sha256.o
SOBJ := $(patsubst %,$(H)/san/%.o,$(CORE)) $(H)/san/sha256.o
TOOLS := $(H)/k36pkg-build $(H)/k36pkg-repo $(H)/k36pkg-inspect $(H)/pkg-host

.PHONY: all test e2e clean
all: $(TOOLS)

$(H)/inc/sha256.h: $(abspath $(CURDIR)/../../user/include/sha256.h)
	@mkdir -p $(dir $@)
	cp $< $@

$(H)/obj/%.o: $(SRC)/%.c $(H)/inc/sha256.h
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@
$(H)/obj/sha256.o: $(LIBC_SHA) $(H)/inc/sha256.h
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@
$(H)/obj/%.o: %.c $(H)/inc/sha256.h
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@
$(H)/san/%.o: $(SRC)/%.c $(H)/inc/sha256.h
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $(SANFLAGS) -c $< -o $@
$(H)/san/sha256.o: $(LIBC_SHA) $(H)/inc/sha256.h
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $(SANFLAGS) -c $< -o $@
$(H)/san/%.o: %.c $(H)/inc/sha256.h
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $(SANFLAGS) -c $< -o $@

$(H)/k36pkg-%: $(H)/obj/k36pkg-%.o $(OBJ)
	$(CC) $(CFLAGS) -o $@ $^
# pkg itself built for the host with sanitizers (the e2e suite can run it instead of the
# kern36 binary: PKG=$(H)/pkg-host)
$(H)/pkg-host: $(H)/san/pkg.o $(SOBJ)
	$(CC) $(CFLAGS) $(SANFLAGS) -o $@ $^
$(H)/san/pkg.o: $(SRC)/pkg.c $(H)/inc/sha256.h
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $(SANFLAGS) -c $< -o $@

$(H)/test_pkg: $(H)/san/test_pkg.o $(SOBJ)
	$(CC) $(CFLAGS) $(SANFLAGS) -o $@ $^

test: $(H)/test_pkg $(H)/k36pkg-repo $(H)/k36pkg-build
	$(H)/test_pkg
	python3 tests/test_k36publish.py $(H)
	@if python3 -c 'import cryptography' 2>/dev/null; then \
	    python3 -I tests/ed25519_ref.py 3000 > $(H)/ed25519_vectors.txt && \
	    $(H)/test_pkg --vectors $(H)/ed25519_vectors.txt; \
	else echo "SKIP: Ed25519 cross-check (python3 'cryptography' not installed)"; fi

e2e: all
	sh tests/e2e.sh $(O)

clean:
	rm -rf $(H)

-include $(wildcard $(H)/obj/*.d $(H)/san/*.d)
