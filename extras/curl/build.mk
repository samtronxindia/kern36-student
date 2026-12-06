# curl: kern36's own HTTP/HTTPS client (see curl.1); the HTTP and TLS code is shared with the
# other one in httpclient/, TLS is BearSSL (third_party/bearssl).
include httpclient/bearssl.mk
curl_SRCS := $(HTTPCLIENT_SRCS)
curl_CFLAGS := $(HTTPCLIENT_CFLAGS)
curl_LIBS := $(BEARSSL_A)
