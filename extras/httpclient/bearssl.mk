# Shared by extras/wget and extras/curl (included from their build.mk; this directory has no
# `control` file, so it is not a package). Builds BearSSL (third_party/bearssl) once, as
# $(E)/bearssl/libbearssl.a, and lists the shared HTTP/TLS client sources.
ifndef HTTPCLIENT_MK
HTTPCLIENT_MK := 1

BEARSSL_DIR := ../third_party/bearssl
BEARSSL_SRCS := $(sort $(wildcard $(BEARSSL_DIR)/src/*.c $(BEARSSL_DIR)/src/*/*.c))
BEARSSL_OBJS := $(patsubst $(BEARSSL_DIR)/src/%.c,$(E)/bearssl/%.o,$(BEARSSL_SRCS))
BEARSSL_A := $(E)/bearssl/libbearssl.a
# The compiler's own freestanding headers (x86intrin.h, cpuid.h) come after our C library's,
# for BearSSL's AES-NI/PCLMUL/SSE2 code, which it uses only if CPUID says the CPU has them.
# No OS randomness or time from BearSSL itself: the client seeds it from getrandom() and
# gives it the time (httpclient/hc_tls.c).
BEARSSL_CFLAGS := -I$(BEARSSL_DIR)/inc -I$(BEARSSL_DIR)/src -isystem $(shell $(CC) -print-file-name=include) \
                  -Wno-error -DBR_USE_URANDOM=0 -DBR_USE_GETENTROPY=0 -DBR_USE_UNIX_TIME=0 -DBR_RDRAND=0

$(E)/bearssl/%.o: $(BEARSSL_DIR)/src/%.c
	@mkdir -p $(dir $@)
	@$(CC) $(CFLAGS) $(BEARSSL_CFLAGS) -c -o $@ $<

$(BEARSSL_A): $(BEARSSL_OBJS)
	rm -f $@
	$(CROSS)ar rcs $@ $^

HTTPCLIENT_SRCS := $(filter-out httpclient/mkcacerts.c,$(wildcard httpclient/*.c))
HTTPCLIENT_CFLAGS := -Ihttpclient -I$(BEARSSL_DIR)/inc
endif
