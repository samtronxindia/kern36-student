#!/bin/sh
# Regenerate ca-bundle.pem and cacerts.c (the built-in trust anchors of wget and curl).
#
#   extras/httpclient/mkcacerts.sh O_DIR [ca-certificates_VERSION_all.deb]
#   extras/httpclient/mkcacerts.sh --check O_DIR    (is cacerts.c what ca-bundle.pem gives?)
#
# O_DIR is a kern36 build directory (after `make`), for the C library. With a .deb of
# Ubuntu's ca-certificates package, ca-bundle.pem is first rebuilt from the Mozilla
# certificates in it (/usr/share/ca-certificates/mozilla/*.crt, sorted by file name, each
# preceded by "# NAME"); get one with `apt-get download ca-certificates`. Without it, the
# existing ca-bundle.pem is converted again. Both files are committed: the build machines
# need neither the .deb nor this script.
set -e
CHECK=
if [ "$1" = --check ]; then CHECK=1; shift; fi
O=$(cd "$1" && pwd)
DEB=$2
HERE=$(cd "$(dirname "$0")" && pwd)
TOP=$HERE/../..
TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT
if [ -n "$DEB" ]; then
    dpkg-deb -x "$DEB" "$TMP/x"
    VER=$(dpkg-deb -f "$DEB" Version)
    (cd "$TMP/x/usr/share/ca-certificates/mozilla" &&
     for f in $(ls | LC_ALL=C sort); do echo "# ${f%.crt}"; cat "$f"; done) > "$HERE/ca-bundle.pem"
    echo "ca-certificates $VER" > "$HERE/ca-bundle.version"
fi
ORIGIN="Mozilla CA set (MPL-2.0) from Ubuntu's $(cat "$HERE/ca-bundle.version") package, /usr/share/ca-certificates/mozilla"
B=$TOP/third_party/bearssl
gcc -std=gnu11 -O2 -ffreestanding -nostdinc -isystem "$TOP/user/include" -isystem "$(gcc -print-file-name=include)" \
    -fno-stack-protector -fno-pie -fno-pic -DK36_LIBC -DBR_USE_URANDOM=0 -DBR_USE_GETENTROPY=0 \
    -DBR_USE_UNIX_TIME=0 -DBR_RDRAND=0 -I"$B/inc" -I"$B/src" -I"$HERE" \
    -nostdlib -static -no-pie -o "$TMP/mkcacerts" "$O/user/crt/crt0.o" "$HERE/mkcacerts.c" "$HERE/hc_anchors.c" \
    $(ls "$B"/src/codec/*.c "$B"/src/x509/x509_decoder.c "$B"/src/x509/skey_decoder.c 2>/dev/null) \
    "$O/user/libk36util.a" "$O/user/libk36c.a"
"$TMP/mkcacerts" "$HERE/ca-bundle.pem" "$ORIGIN" > "$TMP/cacerts.c"
if [ -n "$CHECK" ]; then
    cmp -s "$TMP/cacerts.c" "$HERE/cacerts.c" && { echo "mkcacerts.sh: cacerts.c is up to date"; exit 0; }
    echo "mkcacerts.sh: cacerts.c differs from what ca-bundle.pem gives" >&2
    exit 1
fi
mv "$TMP/cacerts.c" "$HERE/cacerts.c"
echo "mkcacerts.sh: $(grep -c '^# ' "$HERE/ca-bundle.pem") certificates -> $HERE/cacerts.c"
