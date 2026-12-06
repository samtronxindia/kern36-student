# wget: kern36's own HTTP/HTTPS client (see wget.1); the HTTP and TLS code is shared with the
# other one in httpclient/, TLS is BearSSL (third_party/bearssl).
include httpclient/bearssl.mk
wget_SRCS := $(HTTPCLIENT_SRCS)
wget_CFLAGS := $(HTTPCLIENT_CFLAGS)
wget_LIBS := $(BEARSSL_A)
