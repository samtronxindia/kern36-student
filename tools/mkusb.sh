#!/usr/bin/env bash
# mkusb.sh - build a GPT disk image with one FAT32 EFI System Partition holding
#   /EFI/BOOT/BOOTX64.EFI   (the kern36 loader; the removable-media default path)
#   /kernel.elf
#   /kern36.cfg              (optional, first line = kernel command line)
# The result can be written raw to a USB stick:  sudo dd if=kern36-usb.img of=/dev/sdX bs=4M conv=fsync
#
# Usage: tools/mkusb.sh [-o out.img] [-s size_MiB] [-c kern36.cfg] [build_dir]
#   build_dir defaults to ./build and must contain BOOTX64.EFI and kernel.elf (run `make O=...`).
#   Defaults: out = <build_dir>/kern36-usb.img, size = 128 MiB.
# Needs: sgdisk (gdisk) or sfdisk (util-linux) for the GPT; mkfs.fat (dosfstools) or mformat
# for FAT32; mtools (mmd/mcopy) to populate it. No root, no loop devices.
set -euo pipefail

out="" size_mib=128 cfg=""
while getopts "o:s:c:h" opt; do
    case $opt in
        o) out=$OPTARG ;;
        s) size_mib=$OPTARG ;;
        c) cfg=$OPTARG ;;
        *) sed -n '2,12p' "$0"; exit 1 ;;
    esac
done
shift $((OPTIND - 1))
build=${1:-build}
out=${out:-$build/kern36-usb.img}

die() { echo "mkusb: $*" >&2; exit 1; }
have() { command -v "$1" >/dev/null 2>&1; }

[ -f "$build/BOOTX64.EFI" ] || die "$build/BOOTX64.EFI not found (run: make O=$build)"
[ -f "$build/kernel.elf" ]  || die "$build/kernel.elf not found (run: make O=$build)"
[ -z "$cfg" ] || [ -f "$cfg" ] || die "config file $cfg not found"
have mcopy && have mmd || die "mtools (mcopy, mmd) required: apt-get install mtools"
# FAT32 needs >= 65525 clusters; with 512-byte clusters that is ~33 MiB of partition.
[ "$size_mib" -ge 64 ] || die "size must be >= 64 MiB"

sector=512
total=$((size_mib * 1024 * 1024 / sector))
start=2048                                    # 1 MiB alignment
last_usable=$((total - 34))                   # backup GPT header + 32 sectors of entries
end=$(( (last_usable + 1) / 2048 * 2048 - 1 ))  # end on a 1 MiB boundary
psize=$((end - start + 1))
ESP_GUID=C12A7328-F81F-11D2-BA4B-00A0C93EC93B

tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

rm -f "$out"
truncate -s $((total * sector)) "$out"

# ---- partition table ----
if have sgdisk; then
    # (no -q: with gdisk 1.0.10, -q silently skips writing the table)
    sgdisk -o -n 1:$start:$end -t 1:EF00 -c 1:"EFI System" "$out" >/dev/null
elif have sfdisk; then
    printf 'label: gpt\nstart=%d, size=%d, type=%s, name="EFI System"\n' \
        "$start" "$psize" "$ESP_GUID" | sfdisk -q "$out" >/dev/null
else
    die "need sgdisk (apt-get install gdisk) or sfdisk (apt-get install fdisk)"
fi

# ---- FAT32 file system, built in a separate file then copied into place ----
part="$tmp/esp.img"
truncate -s $((psize * sector)) "$part"
if have mkfs.fat; then
    # -h: hidden sectors = partition offset (some firmware checks the BPB field)
    mkfs.fat -F 32 -n KERN36 -h $start "$part" >/dev/null
elif have mformat; then
    mformat -i "$part" -F -v KERN36 -H $start ::
else
    die "need mkfs.fat (apt-get install dosfstools) or mformat (mtools)"
fi
export MTOOLS_SKIP_CHECK=1
mmd -i "$part" ::/EFI ::/EFI/BOOT
mcopy -i "$part" "$build/BOOTX64.EFI" ::/EFI/BOOT/BOOTX64.EFI
mcopy -i "$part" "$build/kernel.elf" ::/kernel.elf
[ -z "$cfg" ] || mcopy -i "$part" "$cfg" ::/kern36.cfg

dd if="$part" of="$out" bs=$sector seek=$start conv=notrunc status=none

# Verify: the table must describe exactly one ESP at the expected place.
if have sgdisk; then
    sgdisk -v "$out" | grep -q 'No problems found' || die "GPT verification failed"
    sgdisk -i 1 "$out" | grep -q "$ESP_GUID" || die "partition 1 is not an ESP"
elif have sfdisk; then
    sfdisk -d "$out" | grep -qi "type=$ESP_GUID" || die "partition 1 is not an ESP"
fi
echo "mkusb: wrote $out ($size_mib MiB, ESP sectors $start-$end)"
mdir -i "$part" -/ -b :: | sed 's/^/  /' 
echo "Write it with: sudo dd if=$out of=/dev/sdX bs=4M conv=fsync   (sdX = the WHOLE USB device)"
