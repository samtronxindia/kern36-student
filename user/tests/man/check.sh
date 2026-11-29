#!/bin/sh
# check.sh [--mine] BUILD_DIR - check the installed kern36 manual (man(7) describes the rules).
#
# Looks at BUILD_DIR/user-root (made by `make -C user O=BUILD_DIR` or `make O=BUILD_DIR`):
#   - every page under usr/share/man/man<S>/<name>.<S>:
#       file name and directory agree; plain ASCII (no tab, escape or other control
#       character); at most 78 columns; first line NAME(S) / "kern36 manual" centred /
#       NAME(S) ending at column 78, then a blank line; headings at column 1 only from
#       NAME SYNOPSIS DESCRIPTION OPTIONS EXAMPLES "EXIT STATUS" "RETURN VALUE" ERRORS FILES
#       "DIFFERENCES FROM LINUX" "SEE ALSO", in that order, starting with NAME; NAME is one
#       line "       name[, name...] - description" that includes the page's name; every
#       other line indented at least 7 spaces; every name(S) in SEE ALSO exists.
#   - every program in bin/ and sbin/ (aliases such as halt included) has a page in
#     section 1 or 8: a file of its name, or its name in the NAME line of such a page.
# --mine: check only the pages that are present (no list of programs without a page, and
# SEE ALSO entries that point to missing pages are notes, not failures).
# Exit status 0 if everything is right, 1 if not, 2 for a usage error.
# Runs on the build host (POSIX sh, awk, grep).
LC_ALL=C
export LC_ALL
MINE=0
if [ "$1" = "--mine" ]; then MINE=1; shift; fi
if [ $# -ne 1 ]; then echo "usage: check.sh [--mine] BUILD_DIR" >&2; exit 2; fi
ROOT=$1/user-root
MAN=$ROOT/usr/share/man
if [ ! -d "$MAN" ]; then
    echo "check.sh: $MAN does not exist: build first (make -C user O=$1)" >&2
    exit 2
fi
TMP=${TMPDIR:-/tmp}/mancheck.$$
mkdir -p "$TMP" || exit 2
trap 'rm -rf "$TMP"' EXIT INT TERM
: > "$TMP/problems"
: > "$TMP/notes"
: > "$TMP/names"
TAB=$(printf '\t')
ESC=$(printf '\033')
npages=0

for page in "$MAN"/man*/*; do
    [ -f "$page" ] || continue
    npages=$((npages + 1))
    rel=${page#"$MAN"/}
    dir=${rel%%/*}
    sect=${dir#man}
    file=${rel#*/}
    name=${file%.*}
    fsect=${file##*.}
    if [ "$fsect" != "$sect" ] || [ "$name" = "$file" ]; then
        echo "$rel: the file name must be NAME.$sect in $dir/" >> "$TMP/problems"
        continue
    fi
    grep -n "$TAB" "$page" | sed "s|^\([0-9]*\):.*|$rel:\1: tab character|" >> "$TMP/problems"
    grep -n "$ESC" "$page" | sed "s|^\([0-9]*\):.*|$rel:\1: escape character|" >> "$TMP/problems"
    grep -n '[^ -~]' "$page" | grep -v "$TAB" | grep -v "$ESC" |
        sed "s|^\([0-9]*\):.*|$rel:\1: character that is not printable ASCII|" >> "$TMP/problems"
    awk -v rel="$rel" -v name="$name" -v sect="$sect" -v names="$TMP/names" -v see="$TMP/see" '
    function problem(msg) { printf "%s:%d: %s\n", rel, NR, msg }
    BEGIN {
        n = split("NAME|SYNOPSIS|DESCRIPTION|OPTIONS|EXAMPLES|EXIT STATUS|RETURN VALUE|ERRORS|FILES|DIFFERENCES FROM LINUX|SEE ALSO", H, "|")
        for (i = 1; i <= n; i++) rank[H[i]] = i
        last = 0; cur = ""; namelines = 0
        t1 = toupper(name) "(" sect ")"; t2 = name "(" sect ")"
    }
    { sub(/\r$/, "") }
    length($0) > 78 { problem("longer than 78 columns (" length($0) ")") }
    NR == 1 {
        t = substr($0, 1, length(t1))
        if (t != t1 && t != t2) problem("first line must start with " t1)
        else if (length($0) != 78 || substr($0, 79 - length(t)) != t) problem("first line must end with " t " at column 78")
        p = index($0, "kern36 manual")
        if (p < 33 || p > 34) problem("first line must have \"kern36 manual\" centred (at column 33)")
        next
    }
    NR == 2 { if ($0 != "") problem("second line must be empty"); next }
    /^$/ { next }
    /^[^ ]/ {
        if (!($0 in rank)) { problem("unknown heading \"" $0 "\" (see man(7))"); cur = $0; next }
        if (last == 0 && $0 != "NAME") problem("the first heading must be NAME")
        if (rank[$0] <= last) problem("heading " $0 " is out of order or repeated")
        if (rank[$0] > last) last = rank[$0]
        if ($0 == "NAME") sawname = 1
        cur = $0
        next
    }
    !/^       / { problem("body text must be indented at least 7 spaces") }
    cur == "" { problem("text before the NAME heading") }
    cur == "NAME" {
        namelines++
        if (namelines > 1) { problem("NAME must be a single line"); next }
        line = $0; sub(/^ +/, "", line)
        d = index(line, " - ")
        if (d == 0) { problem("NAME line must be \"name - description\""); next }
        list = substr(line, 1, d - 1)
        if (substr(line, d + 3) == "") problem("NAME line has no description")
        k = split(list, L, ", ")
        found = 0
        for (i = 1; i <= k; i++) {
            if (L[i] !~ /^[A-Za-z0-9_.+-]+$/) problem("bad name \"" L[i] "\" in NAME line")
            if (L[i] == name) found = 1
            print sect " " L[i] >> names
        }
        if (!found) problem("NAME line does not list " name)
    }
    cur == "SEE ALSO" {
        s = $0
        while (match(s, /[A-Za-z0-9_.+-]+\([0-9][a-z]*\)/)) {
            ref = substr(s, RSTART, RLENGTH)
            print NR " " ref >> see
            s = substr(s, RSTART + RLENGTH)
        }
    }
    END {
        if (NR < 3) problem("page is too short")
        if (!sawname) problem("no NAME section")
        else if (namelines == 0) problem("the NAME section is empty")
    }' "$page" >> "$TMP/problems"
    if [ -f "$TMP/see" ]; then
        while read -r ln ref; do
            rn=${ref%%(*}
            rs=${ref#*(}
            rs=${rs%)}
            [ -f "$MAN/man$rs/$rn.$rs" ] && continue
            if [ $MINE = 1 ]; then echo "$rel:$ln: SEE ALSO $ref: no such page (yet)" >> "$TMP/notes"
            else echo "$rel:$ln: SEE ALSO $ref: no such page" >> "$TMP/problems"; fi
        done < "$TMP/see"
        rm -f "$TMP/see"
    fi
done

missing=""
nmissing=0
nprogs=0
if [ $MINE = 0 ]; then
    for p in "$ROOT"/bin/* "$ROOT"/sbin/*; do
        [ -f "$p" ] || continue
        nprogs=$((nprogs + 1))
        b=${p##*/}
        [ -f "$MAN/man1/$b.1" ] || [ -f "$MAN/man8/$b.8" ] && continue
        grep -qx "[18] $b" "$TMP/names" && continue
        missing="$missing $b"
        nmissing=$((nmissing + 1))
    done
fi

nprob=$(wc -l < "$TMP/problems" | tr -d ' ')
if [ "$nprob" -gt 0 ]; then
    echo "Pages that break the rules of man(7):"
    sed 's/^/  /' "$TMP/problems"
fi
if [ -s "$TMP/notes" ]; then
    echo "Notes (not failures with --mine):"
    sed 's/^/  /' "$TMP/notes"
fi
if [ $nmissing -gt 0 ]; then
    echo "Programs in /bin and /sbin without a page in section 1 or 8 ($nmissing):"
    for b in $missing; do echo "$b"; done | awk '{ printf "  %-16s", $0; if (NR % 4 == 0) printf "\n" } END { if (NR % 4) printf "\n" }'
fi
if [ $MINE = 1 ]; then what="$npages pages (--mine: programs not checked)"
else what="$npages pages, $nprogs programs"; fi
if [ "$nprob" -eq 0 ] && [ $nmissing -eq 0 ]; then
    echo "man check: OK ($what)"
    exit 0
fi
echo "man check: FAILED ($what: $nprob problems, $nmissing programs without a page)"
exit 1
