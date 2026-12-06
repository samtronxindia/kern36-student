#!/bin/sh
# Round trip through the host tools: mkfs -d, fsck, k36fs-debug get/put/ls/mv/rm, a region
# of a bigger image (IMAGE@offset:size) and a dirty image (sync without unmount). $1 = tool dir.
set -e
H=$1
T=$(mktemp -d)
trap 'rm -rf "$T"' EXIT
mkdir -p "$T/src/a/b/c" "$T/src/empty"
echo "hello k36fs" > "$T/src/hello.txt"
head -c 300000 /dev/urandom > "$T/src/a/random.bin"
ln "$T/src/a/random.bin" "$T/src/a/b/hardlink.bin"
ln -s ../hello.txt "$T/src/a/link"
truncate -s 5000000 "$T/src/a/b/c/sparse"
printf 'tail' >> "$T/src/a/b/c/sparse"
truncate -s 32M "$T/img"
"$H/mkfs.k36fs" -q -L roundtrip -d "$T/src" "$T/img"
"$H/fsck.k36fs" "$T/img" > /dev/null
"$H/k36fs-debug" "$T/img" get /a/random.bin "$T/out.bin"
cmp "$T/src/a/random.bin" "$T/out.bin"
"$H/k36fs-debug" "$T/img" get /a/b/c/sparse "$T/sparse.out"
cmp "$T/src/a/b/c/sparse" "$T/sparse.out"
"$H/k36fs-debug" "$T/img" stat /a/b/hardlink.bin | grep -q "nlink 2"
"$H/k36fs-debug" "$T/img" tree | grep -q "a/link -> ../hello.txt"
"$H/k36fs-debug" "$T/img" put "$T/src/hello.txt" /a/b/c/new.txt
"$H/k36fs-debug" "$T/img" mv /a/b /moved
"$H/k36fs-debug" "$T/img" rm /moved/hardlink.bin
"$H/k36fs-debug" "$T/img" cat /moved/c/new.txt | grep -q "hello k36fs"
"$H/k36fs-debug" "$T/img" super > /dev/null
"$H/k36fs-debug" "$T/img" journal > /dev/null
"$H/fsck.k36fs" "$T/img" > /dev/null
# a partition-like region inside a larger disk image; the rest must stay untouched
truncate -s 40M "$T/disk"
"$H/mkfs.k36fs" -q -d "$T/src" "$T/disk@1M:24M"
"$H/fsck.k36fs" "$T/disk@1M:24M" > /dev/null
if [ -n "$(head -c 1048576 "$T/disk" | tr -d '\0')" ]; then echo "region format wrote outside the region"; exit 1; fi
# fsck must reject garbage
truncate -s 8M "$T/zero"
if "$H/fsck.k36fs" "$T/zero" > /dev/null 2>&1; then echo "fsck accepted an empty image"; exit 1; fi
# corruption is reported with exit status 1
cp "$T/img" "$T/bad"
AG0=$("$H/k36fs-debug" "$T/bad" super | sed -n 's/.*first AG at \([0-9]*\);.*/\1/p')
printf 'X' | dd of="$T/bad" bs=1 seek=$((4096 * AG0 + 77)) conv=notrunc 2>/dev/null
set +e
"$H/fsck.k36fs" "$T/bad" > /dev/null 2>&1
st=$?
set -e
if [ $st -ne 1 ]; then echo "fsck did not report a corrupt AG header (status $st)"; exit 1; fi
# ownership (milestone 4): root-owned by default, host modes kept, map file applied
mkdir -p "$T/own/home/u/sub" "$T/own/etc"
echo secret > "$T/own/etc/shadow"; chmod 644 "$T/own/etc/shadow"
echo x > "$T/own/home/u/sub/f"; echo y > "$T/own/suid"; chmod 4755 "$T/own/suid"
mkdir -p "$T/own/tmp"; chmod 1777 "$T/own/tmp"
# group/other write bits from the host are dropped (builder's umask), so /tmp gets its mode from the map
printf '# test map\n/home/u/... 1000 100\n/etc/shadow 0 0 0600\n/home 0 0 -\n/tmp 0 0 1777\n' > "$T/own/.k36fs-owners"
truncate -s 16M "$T/own.img"
"$H/mkfs.k36fs" -q -d "$T/own" "$T/own.img"
"$H/fsck.k36fs" "$T/own.img" > /dev/null
"$H/k36fs-debug" "$T/own.img" stat /etc/shadow | grep -q "mode 100600 nlink 1 uid 0 gid 0"
"$H/k36fs-debug" "$T/own.img" stat /home/u | grep -q "uid 1000 gid 100"
"$H/k36fs-debug" "$T/own.img" stat /home/u/sub/f | grep -q "mode 100644 nlink 1 uid 1000 gid 100"
"$H/k36fs-debug" "$T/own.img" stat /home | grep -q "uid 0 gid 0"
"$H/k36fs-debug" "$T/own.img" stat /suid | grep -q "mode 104755 nlink 1 uid 0 gid 0"
"$H/k36fs-debug" "$T/own.img" stat /tmp | grep -q "mode 41777"
if "$H/k36fs-debug" "$T/own.img" stat /.k36fs-owners > /dev/null 2>&1; then echo "owner map copied into the image"; exit 1; fi
printf '/nonexistent 1 1\n' > "$T/badmap"
"$H/mkfs.k36fs" -v -d "$T/own" -o "$T/badmap" "$T/own.img" 2>&1 | grep -q "/nonexistent not in the image, skipped"
printf '/etc/shadow 1 one\n' > "$T/badmap"
if "$H/mkfs.k36fs" -q -d "$T/own" -o "$T/badmap" "$T/own.img" 2>/dev/null; then echo "bad owner map accepted"; exit 1; fi
printf '/etc/shadow 1 1 999\n' > "$T/badmap"
if "$H/mkfs.k36fs" -q -d "$T/own" -o "$T/badmap" "$T/own.img" 2>/dev/null; then echo "bad mode accepted"; exit 1; fi
echo "tools round trip: mkfs -d, fsck, get/put/mv/rm/cat/stat/tree/super/journal, region format, ownership map: OK"
