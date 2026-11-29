#!/bin/sh
# mkdisk.sh - build one bootable GPT disk image holding both the EFI System Partition
# (loader + kernel) and a K36FS root partition populated from rootfs/.
# Works as a UTM/QEMU drive and, written raw to a USB stick, on real hardware:
#   sudo dd if=kern36-disk.img of=/dev/sdX bs=4M conv=fsync
# Usage: tools/mkdisk.sh [-o out.img] [-s total_MiB] [-r rootdir] [build_dir]   (run from the repo root)
#   -r: the root file system contents (default: build_dir/rootfs-stage from `make fsimage`,
#       else rootfs/); `make release-image` passes its own staging directory.
set -eu
OUT=kern36-disk.img; SIZE=256; ROOT=
while getopts o:s:r: f; do case $f in o) OUT=$OPTARG;; s) SIZE=$OPTARG;; r) ROOT=$OPTARG;; *) exit 2;; esac; done
shift $((OPTIND - 1))
O=${1:-build}
[ -f "$O/BOOTX64.EFI" ] && [ -f "$O/kernel.elf" ] && [ -x "$O/host/mkfs.k36fs" ] || {
    echo "mkdisk: run 'make O=$O && make hosttools O=$O' first" >&2; exit 1; }
ESP_MB=64
rm -f "$OUT"; truncate -s "${SIZE}M" "$OUT"
sgdisk -o -n 1:2048:+${ESP_MB}M -t 1:ef00 -c 1:"EFI System" \
       -n 2:0:0 -t 2:4B333646-5331-4B45-8000-4B45524E3336 -c 2:"K36FS root" "$OUT" >/dev/null
ESP_OFF=$((2048 * 512))
P2_START=$(sgdisk -i 2 "$OUT" | awk '/First sector/ {print $3}')
P2_END=$(sgdisk -i 2 "$OUT" | awk '/Last sector/ {print $3}')
mformat -i "$OUT@@$ESP_OFF" -T $((ESP_MB * 2048)) -F -v K36BOOT ::
mmd -i "$OUT@@$ESP_OFF" ::/EFI ::/EFI/BOOT
mcopy -i "$OUT@@$ESP_OFF" "$O/BOOTX64.EFI" ::/EFI/BOOT/BOOTX64.EFI
mcopy -i "$OUT@@$ESP_OFF" "$O/kernel.elf" ::/kernel.elf
# mkfs wants a whole number of 4 KiB blocks; a partial block at the end stays unused.
REGION="$OUT@$((P2_START * 512)):$(((P2_END - P2_START + 1) / 8 * 4096))"
# Root contents: -r DIR, else the staged tree from `make stage` (rootfs/ + user programs) if
# present, else rootfs/.
if [ -z "$ROOT" ]; then ROOT=rootfs; [ -d "$O/rootfs-stage" ] && ROOT="$O/rootfs-stage"; fi
[ -d "$ROOT" ] || { echo "mkdisk: $ROOT: no such directory" >&2; exit 1; }
"$O/host/mkfs.k36fs" -L k36-root -d "$ROOT" "$REGION"
"$O/host/fsck.k36fs" "$REGION"
echo "wrote $OUT (${SIZE} MiB: ${ESP_MB} MiB EFI System Partition + K36FS root)"
