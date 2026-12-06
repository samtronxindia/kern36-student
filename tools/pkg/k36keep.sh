#!/bin/sh
# k36keep.sh - packages installed inside kern36 stay installed when the root disk is rebuilt.
#
# `make fsimage` throws the root disk away and makes a new one from the source tree. Without
# this script, everything a user installed with `sudo pkg install` inside kern36 would be gone
# after every rebuild (and `make run` rebuilds the disk whenever a user program changed). On
# Ubuntu a package stays until it is removed; this gives kern36 the same behaviour.
#
#   k36keep.sh save  K36FS_DEBUG OLD_IMAGE STAGE KEEPDIR [K36PKG_BUILD]   before the old disk is deleted
#   k36keep.sh apply PKG_HOST STAGE KEEPDIR                 after staging, before mkfs
#
# save   reads the package database of the OLD disk (/var/lib/pkg/status) with the host tool
#        k36fs-debug, and works out which installed packages are NOT part of the freshly
#        staged system (STAGE/var/lib/pkg/status): those are the ones the user added. Their
#        package files are copied out of the old disk's download cache
#        (/var/cache/pkg/archives) into KEEPDIR/archives, and KEEPDIR/list names them. If
#        a package file is not in the cache any more (after `pkg clean`), it is made again
#        from the package's installed files and database entry with k36pkg-build. A
#        package the user removed inside kern36 is no longer in the old database, so it drops
#        out of the list here: removed stays removed.
# apply  installs every package of KEEPDIR/list into the staged tree with the host build of
#        pkg (`pkg --root STAGE install FILE...`), exactly as pkg would inside kern36: files,
#        database entry, `pkg verify` clean. Maintainer scripts are not run on the host.
#
# Only added packages are kept. The base system on the new disk is always the one just built
# from the tree. Files a user created inside kern36 (a home directory, /tmp) are NOT kept.
# Nothing here can fail the build: a package that cannot be kept is named, with the reason,
# and the disk is built without it. KEEPDIR lives in the build directory, so `make clean`
# forgets the kept packages (like reinstalling the system). `make fsimage KEEP_PKGS=0` builds
# a disk without them and leaves the list alone.
set -u
mode=${1:-}; [ $# -ge 4 ] || { echo "usage: $0 save K36FS_DEBUG OLD_IMAGE STAGE KEEPDIR | apply PKG_HOST STAGE KEEPDIR" >&2; exit 2; }
say() { echo "packages: $*"; }

# "name version arch" for every installed package of a status file on stdin
installed() {
    awk 'BEGIN { RS = ""; FS = "\n" }
         { n = v = a = s = ""
           for (i = 1; i <= NF; i++) {
               if ($i ~ /^Package: /) n = substr($i, 10)
               else if ($i ~ /^Version: /) v = substr($i, 10)
               else if ($i ~ /^Architecture: /) a = substr($i, 15)
               else if ($i ~ /^Status: /) s = substr($i, 9)
           }
           if (n != "" && v != "" && a != "" && s ~ /^(installed|unconfigured)/) print n, v, a }'
}

# Make NAME's package file again from what is installed on the old disk: its database stanza
# gives the control fields and the list of files, k36fs-debug copies the files out, and
# k36pkg-build packs them. Only plain files and directories owned by root are handled (that
# is every package of the extras repository); anything else returns 1 and the caller says so.
rebuild() {   # NAME OUT
    [ -n "${BLD:-}" ] && [ -x "$BLD" ] || return 1
    S="$T/stanza"; R="$T/root.$1"; rm -rf "$R"; mkdir -p "$R" || return 1
    awk -v n="$1" 'BEGIN { RS = ""; FS = "\n" } $1 == "Package: " n { print; exit }' "$T/old.status" > "$S"
    awk '/^Files:/ { f = 1; next } f && /^ / { next } /^(Installed-Size|Status|Reason):/ { next } { print }' "$S" > "$T/control"
    awk '/^Files:/ { f = 1; next } f && /^ / { print }' "$S" > "$T/files"
    [ -s "$T/control" ] && [ -s "$T/files" ] || return 1
    while read -r t m u g size sha p more; do
        [ -z "$more" ] && [ "$u" = 0 ] && [ "$g" = 0 ] || return 1
        case $p in /*) ;; *) return 1;; esac
        case $p in *\\*|*/../*|*/..) return 1;; esac
        case $t in
        d) mkdir -p "$R$p" && chmod "$m" "$R$p" || return 1;;
        f) mkdir -p "$(dirname "$R$p")" || return 1
           "$DBG" "$OLD" get "$p" "$R$p" >/dev/null 2>&1 && chmod "$m" "$R$p" || return 1;;
        *) return 1;;
        esac
    done < "$T/files"
    set -- "$1" "$2"
    args=
    for s in postinst prerm; do
        if "$DBG" "$OLD" get "/var/lib/pkg/scripts/$1.$s" "$T/$s" >/dev/null 2>&1 && [ -s "$T/$s" ]; then args="$args --$s $T/$s"; fi
    done
    # shellcheck disable=SC2086
    "$BLD" -c "$T/control" $args -o "$2" "$R" >/dev/null 2>&1 && [ -s "$2" ]
}

case $mode in
save)
    DBG=$2; OLD=$3; STAGE=$4; KEEP=$5; BLD=${6:-}
    [ -f "$OLD" ] || exit 0                 # no old disk: whatever KEEPDIR lists stays listed
    # The old disk was built with KEEP_PKGS=0: it lacks the kept packages on purpose, so it
    # says nothing about what the user wants. Keep the list as it is.
    if [ -f "$KEEP/built-without" ]; then rm -f "$KEEP/built-without"; exit 0; fi
    [ -x "$DBG" ] && [ -f "$STAGE/var/lib/pkg/status" ] || exit 0
    T=$(mktemp -d "${TMPDIR:-/tmp}/k36keep.XXXXXX") || exit 0
    trap 'rm -rf "$T"' EXIT INT TERM
    if ! "$DBG" "$OLD" cat /var/lib/pkg/status > "$T/old.status" 2>/dev/null || [ ! -s "$T/old.status" ]; then
        say "the old disk's package database could not be read; keeping the previous list"
        exit 0
    fi
    installed < "$T/old.status" > "$T/old.list"
    installed < "$STAGE/var/lib/pkg/status" | cut -d' ' -f1 > "$T/base.names"
    mkdir -p "$KEEP/archives" || exit 0
    : > "$T/new.list"
    while read -r n v a; do
        grep -qxF "$n" "$T/base.names" && continue          # part of the system just built
        case "$n$v$a" in *[!A-Za-z0-9.+~_-]*) continue;; esac   # never build a path from odd names
        f="${n}_${v}_${a}.k36pkg"
        if [ ! -s "$KEEP/archives/$f" ]; then
            if ! "$DBG" "$OLD" get "/var/cache/pkg/archives/$f" "$KEEP/archives/$f" >/dev/null 2>&1 || [ ! -s "$KEEP/archives/$f" ]; then
                rm -f "$KEEP/archives/$f"
                if ! rebuild "$n" "$KEEP/archives/$f"; then
                    rm -f "$KEEP/archives/$f"
                    say "cannot keep $n $v: its package file is not in kern36's download cache and could not be made again from the installed files. Install it again with: sudo pkg install $n"
                    continue
                fi
            fi
        fi
        echo "$n $v $a" >> "$T/new.list"
    done < "$T/old.list"
    # forget package files that are no longer wanted (removed inside kern36, or upgraded)
    for p in "$KEEP"/archives/*.k36pkg; do
        [ -e "$p" ] || continue
        b=$(basename "$p" .k36pkg)
        awk -v b="$b" '$1 "_" $2 "_" $3 == b { found = 1 } END { exit !found }' "$T/new.list" || rm -f "$p"
    done
    cp "$T/new.list" "$KEEP/list"
    ;;
apply)
    PKG=$2; STAGE=$3; KEEP=$4
    [ -s "$KEEP/list" ] || exit 0
    if [ ! -x "$PKG" ]; then say "the host pkg tool is missing ($PKG); the disk is built without the packages installed inside kern36"; exit 0; fi
    files=; names=
    while read -r n v a; do
        f="$KEEP/archives/${n}_${v}_${a}.k36pkg"
        [ -s "$f" ] || continue
        files="$files $f"; names="$names $n"
    done < "$KEEP/list"
    [ -n "$files" ] || exit 0
    # all together first (they may depend on each other); if that fails, one at a time
    # shellcheck disable=SC2086
    if ASAN_OPTIONS=detect_leaks=0 "$PKG" --root "$STAGE" -y --no-scripts install $files > "$KEEP/last.log" 2>&1; then
        say "kept (installed inside kern36):$names"
    else
        kept=; lost=
        while read -r n v a; do
            f="$KEEP/archives/${n}_${v}_${a}.k36pkg"
            [ -s "$f" ] || continue
            if ASAN_OPTIONS=detect_leaks=0 "$PKG" --root "$STAGE" -y --no-scripts install "$f" >> "$KEEP/last.log" 2>&1; then kept="$kept $n"; else lost="$lost $n"; fi
        done < "$KEEP/list"
        [ -z "$kept" ] || say "kept (installed inside kern36):$kept"
        [ -z "$lost" ] || say "could NOT be put back:$lost (details: $KEEP/last.log). Install again with: sudo pkg install$lost"
    fi
    # the staged tree must not carry the host run's lock or download cache
    rm -f "$STAGE/var/lib/pkg/lock"
    ;;
*) echo "k36keep.sh: unknown mode $mode" >&2; exit 2;;
esac
exit 0
