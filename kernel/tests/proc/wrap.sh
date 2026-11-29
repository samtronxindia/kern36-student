#!/bin/sh
# Belt and braces: the top-level Makefile now leaves kernel/tests/ out of the kernel build,
# but each test source is also wrapped in #ifndef KFS_KERNEL (a macro only the kernel build
# defines) so it compiles to nothing if it is ever picked up. This script adds the guard to
# any test source that lacks it.
for f in "$@"; do
    head -1 "$f" | grep -q '^#ifndef KFS_KERNEL' && continue
    { echo '#ifndef KFS_KERNEL /* user-space test: empty in the kernel build (see wrap.sh) */'; cat "$f"; echo '#endif'; } > "$f.tmp" && mv "$f.tmp" "$f"
done
