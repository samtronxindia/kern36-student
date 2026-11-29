#!/bin/sh
# Build $O/k36fs.img from rootfs/ + $O/user-root (if built) + $O/testroot, like
# `make fsimage ROOTFS_EXTRA=$O/testroot`, but without rebuilding user/ (so a broken
# userland build does not block the I/O tests). Usage: [NO_USER=1] mkimage.sh O [SIZE_MB]
set -e
O=$1; MB=${2:-64}
cd "$(dirname "$0")/../../.."
make -s hosttools O="$O" >/dev/null
S="$O/io-stage"
rm -rf "$S" && mkdir -p "$S" && cp -a rootfs/. "$S/"
[ -d "$O/user-root" ] && [ -z "$NO_USER" ] && cp -a "$O/user-root/." "$S/"
cp -a "$O/testroot/." "$S/"
rm -f "$O/k36fs.img" && truncate -s ${MB}M "$O/k36fs.img"
"$O/host/mkfs.k36fs" -L k36-root -d "$S" "$O/k36fs.img" >/dev/null
"$O/host/fsck.k36fs" "$O/k36fs.img"
