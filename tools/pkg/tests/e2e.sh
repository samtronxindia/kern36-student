#!/bin/sh
# tools/pkg/tests/e2e.sh O - end-to-end tests of pkg on the build host.
# Builds small repositories (version 1 and 2 of a handful of test packages, plus broken
# variants), then runs the kern36 pkg binary ($O/pkg/pkg; PKG=... to use another, e.g.
# $O/pkghost/pkg-host built with sanitizers) with --root against scratch system trees.
# Prints PASS/FAIL lines and a summary; exit status 1 if anything failed. Needs root
# (owners and set-user-ID bits are part of what is tested).
set -u
O=${1:?usage: e2e.sh BUILD_DIR}
H=$O/pkghost
PKG=${PKG:-$O/pkg/pkg}
W=$O/pkg-e2e
TESTS=$(cd "$(dirname "$0")" && pwd)
P=0; F=0; S=0
pass() { P=$((P + 1)); echo "PASS: $*"; }
fail() { F=$((F + 1)); echo "FAIL: $*"; }
skip() { S=$((S + 1)); echo "SKIP: $*"; }
check() { d=$1; shift; if "$@" >/dev/null 2>&1; then pass "$d"; else fail "$d"; fi; }
checknot() { d=$1; shift; if "$@" >/dev/null 2>&1; then fail "$d"; else pass "$d"; fi; }
[ "$(id -u)" = 0 ] || { echo "e2e.sh: run as root (owners and setuid bits are tested)"; exit 2; }
[ -x "$PKG" ] && [ -x "$H/k36pkg-build" ] || { echo "e2e.sh: build first: make pkgprogs pkgtools O=$O"; exit 2; }
rm -rf "$W"; mkdir -p "$W"
cd "$W" || exit 2

# ---- test packages ------------------------------------------------------------------------
# mkpkg NAME VERSION REPO "EXTRA CONTROL LINES" [postinst] [prerm]   (tree: src/NAME-VERSION)
mkpkg() {
    printf 'Package: %s\nVersion: %s\nDescription: e2e test package %s\nMaintainer: e2e\n%b' "$1" "$2" "$1" "$4" > ctl
    set -- "$@" "" ""
    args=""
    [ -n "$5" ] && { printf '%s\n' "$5" > pi.sh; args="$args --postinst pi.sh"; }
    [ -n "$6" ] && { printf '%s\n' "$6" > pr.sh; args="$args --prerm pr.sh"; }
    mkdir -p "$3"
    "$H/k36pkg-build" -c ctl $args -m owners -d "$3" "src/$1-$2" >/dev/null || { echo "mkpkg $1 $2 failed"; exit 2; }
}
cat > owners <<'EOF'
/bin/tapp 0 0 4755
/srv/t/... 1000 100
EOF
big() { dd if=/dev/urandom of="$1" bs=1024 count="$2" 2>/dev/null; }

d=src/tbase-1.0; mkdir -p $d/etc $d/usr/share/tbase/sub $d/srv/t
echo "tbase=1" > $d/etc/tbase.conf; echo a1 > $d/usr/share/tbase/a.txt; echo old > $d/usr/share/tbase/old.txt
echo x > $d/usr/share/tbase/sub/x; echo owned > $d/srv/t/f
d=src/tbase-1.1; mkdir -p $d/etc $d/usr/share/tbase $d/srv/t
echo "tbase=2" > $d/etc/tbase.conf; echo a2 > $d/usr/share/tbase/a.txt; echo new > $d/usr/share/tbase/new.txt; echo owned2 > $d/srv/t/f
d=src/tapp-1.0; mkdir -p $d/bin; printf 'app version 1\n' > $d/bin/tapp; chmod 755 $d/bin/tapp; ln -s tapp $d/bin/tapp-link
d=src/tapp-2.0; mkdir -p $d/bin; printf 'app version 2\n' > $d/bin/tapp; chmod 755 $d/bin/tapp; ln -s tapp $d/bin/tapp-link
d=src/tnew-1.0; mkdir -p $d/usr/share/tnew; echo new > $d/usr/share/tnew/n
d=src/tconf-1.0; mkdir -p $d/etc; echo "setting=1" > $d/etc/tconf.conf
d=src/tconf-2.0; mkdir -p $d/etc; echo "setting=2" > $d/etc/tconf.conf
d=src/tbig-1.0; mkdir -p $d/opt/big; for i in 1 2 3 4 5 6 7 8; do big $d/opt/big/f$i 512; done
d=src/tbig-2.0; mkdir -p $d/opt/big; for i in 1 2 3 4 5 6 7 8; do big $d/opt/big/f$i 512; done
d=src/tconflict-1.0; mkdir -p $d/opt/tc; echo c > $d/opt/tc/c
d=src/tclash-1.0; mkdir -p $d/bin; echo clash > $d/bin/tapp
d=src/tess-1.0; mkdir -p $d/opt/ess; echo e > $d/opt/ess/e
d=src/tezbase-1.0; mkdir -p $d/opt/tez; echo b > $d/opt/tez/b
d=src/tedep-1.0; mkdir -p $d/opt/ted; echo d > $d/opt/ted/d
d=src/tself-1.0; mkdir -p $d/bin; cp "$PKG" $d/bin/pkg
d=src/tself-2.0; mkdir -p $d/bin; cp "$PKG" $d/bin/pkg; printf 'x' >> $d/bin/pkg   # differs, still runs

POSTINST='mkdir -p "$PKG_ROOT/var/log"; echo "postinst $PKG_NAME $*" >> "$PKG_ROOT/var/log/e2e.log"'
PRERM='mkdir -p "$PKG_ROOT/var/log"; echo "prerm $PKG_NAME $*" >> "$PKG_ROOT/var/log/e2e.log"'
mkpkg tbase 1.0 r1 'Conffiles: /etc/tbase.conf\n'
mkpkg tapp 1.0 r1 'Depends: tbase (>= 1.0)\n' "$POSTINST" "$PRERM"
mkpkg tconf 1.0 r1 'Conffiles: /etc/tconf.conf\n'
mkpkg tbig 1.0 r1 ''
mkpkg tconflict 1.0 r1 'Conflicts: tapp\n'
mkpkg tclash 1.0 r1 ''
mkpkg tess 1.0 r1 'Essential: yes\n'
mkpkg tself 1.0 r1 ''
mkpkg tezbase 1.0 r1 'Essential: yes\n'
mkpkg tedep 1.0 r1 'Essential: yes\nDepends: tezbase\n'
mkpkg tbase 1.1 r2 'Conffiles: /etc/tbase.conf\n'
mkpkg tapp 2.0 r2 'Depends: tbase (>= 1.1), tnew\n' "$POSTINST" "$PRERM"
mkpkg tnew 1.0 r2 ''
mkpkg tconf 2.0 r2 'Conffiles: /etc/tconf.conf\n'
mkpkg tbig 2.0 r2 ''
mkpkg tconflict 1.0 r2 'Conflicts: tapp\n'
mkpkg tess 1.0 r2 'Essential: yes\n'
mkpkg tself 2.0 r2 ''
mkpkg tezbase 1.0 r2 'Essential: yes\n'
mkpkg tedep 1.0 r2 'Essential: yes\nDepends: tezbase\n'
# the permissions of tapp 2.0 change: rebuild it with mode 4750
sed -i 's|/bin/tapp 0 0 4755|/bin/tapp 0 0 4750|' owners
mkpkg tapp 2.0 r2 'Depends: tbase (>= 1.1), tnew\n' "$POSTINST" "$PRERM"

"$H/k36pkg-repo" keygen key.sec key.pub "e2e key" >/dev/null
"$H/k36pkg-repo" keygen evil.sec evil.pub "attacker key" >/dev/null
"$H/k36pkg-repo" index -k key.sec --serial 100 r1 >/dev/null
"$H/k36pkg-repo" index -k key.sec --serial 200 r2 >/dev/null
# broken variants of r2
cp -a r2 r-evil && "$H/k36pkg-repo" index -k evil.sec --serial 300 r-evil >/dev/null       # signed by another key
cp -a r2 r-badsig && sed -i 's/^Serial: 200/Serial: 301/' r-badsig/INDEX                    # changed after signing
cp -a r2 r-nosig && rm r-nosig/INDEX.sig && sed -i 's/^Serial: 200/Serial: 302/' r-nosig/INDEX
cp -a r2 r-tamper && "$H/k36pkg-repo" index -k key.sec --serial 303 r-tamper >/dev/null && \
    printf 'X' | dd of=r-tamper/tapp_2.0_x86_64.k36pkg bs=1 seek=200 conv=notrunc 2>/dev/null   # package changed after indexing
cp -a r2 r-same && echo "Origin: x" >> r-same/INDEX && "$H/k36pkg-repo" sign -k key.sec r-same/INDEX >/dev/null  # serial 200, other content
mkdir r-expired && cp r2/*.k36pkg r-expired/ && "$H/k36pkg-repo" index -k key.sec --serial 400 --date 1000000 --valid-days 1 r-expired >/dev/null

# `e2e.sh O --repos DIR`: only build the test repositories and keys into DIR (used by the
# kern36 test, tools/pkg/tests/qemu_pkg.py, which puts them on a disk for the guest)
if [ "${2:-}" = "--repos" ]; then
    mkdir -p "$3" && cp -a r1 r2 r-evil r-badsig r-nosig r-tamper key.pub "$3"/ && echo "test repositories in $3"
    exit 0
fi

# ---- helpers ---------------------------------------------------------------------------------
newroot() {   # newroot DIR REPO [extra source options]
    rm -rf "$1"; mkdir -p "$1/etc/pkg/keys"
    cp key.pub "$1/etc/pkg/keys/e2e.pub"
    echo "repo file://$W/$2 ${3:-}" > "$1/etc/pkg/sources.list"
}
setsrc() { echo "repo file://$W/$2 ${3:-}" > "$1/etc/pkg/sources.list"; }
pk() { r=$1; shift; "$PKG" --root "$r" "$@"; }
dbver() { awk -v p="$2" '$1=="Package:"{n=$2} $1=="Version:" && n==p {print $2}' "$1/var/lib/pkg/status" 2>/dev/null; }
mode() { stat -c %a "$1"; }
owner() { stat -c %u:%g "$1"; }
noleftovers() { [ -z "$(find "$1" -name '*.pkg-new' -o -name '*.pkg-tmp' -o -name '*.part' 2>/dev/null)" ] && [ ! -e "$1/var/lib/pkg/journal" ] && [ ! -e "$1/var/lib/pkg/status.new" ]; }

# ---- 1. install from a signed file: repository ---------------------------------------------------
R=$W/root1
newroot $R r1
check "update: signed index accepted" pk $R update
check "install tapp (pulls tbase)" pk $R install -y tapp
check "tapp installed at 1.0" [ "$(dbver $R tapp)" = 1.0 ]
check "dependency tbase installed" [ "$(dbver $R tbase)" = 1.0 ]
check "tbase marked automatic" grep -q "Reason: auto" $R/var/lib/pkg/status
check "set-user-ID bit round-trips (4755)" [ "$(mode $R/bin/tapp)" = 4755 ]
check "owner from the ownership map (1000:100)" [ "$(owner $R/srv/t/f)" = 1000:100 ]
check "symlink installed" [ "$(readlink $R/bin/tapp-link)" = tapp ]
check "postinst ran with 'configure'" grep -q "postinst tapp configure" $R/var/log/e2e.log
check "verify is clean" pk $R verify
check "no temporary files left" noleftovers $R
check "owner query" sh -c "'$PKG' --root $R owner /bin/tapp | grep -q '^tapp:'"
check "files query" sh -c "'$PKG' --root $R files tbase | grep -q /etc/tbase.conf"
check "info query" sh -c "'$PKG' --root $R info tapp | grep -q 'Depends: tbase'"
check "search query" sh -c "'$PKG' --root $R search tconf | grep -q tconf"
check "list shows available packages" sh -c "'$PKG' --root $R list | grep -q tclash"
check "install tconf tbig tess tself" pk $R install -y tconf tbig tess tself
echo "my local setting" > $R/etc/tconf.conf
check "verify reports the modified conffile as allowed" sh -c "'$PKG' --root $R verify | grep -q 'modified configuration file'"
check "verify exit status stays 0 for modified conffiles" pk $R verify
echo "corrupt" >> $R/usr/share/tbase/a.txt
checknot "verify detects a changed file" pk $R verify
echo a1 > $R/usr/share/tbase/a.txt
chmod 755 $R/bin/tapp
checknot "verify detects a changed mode" pk $R verify
chmod 4755 $R/bin/tapp

# ---- 2. refusals that must change nothing ------------------------------------------------------------
# everything but the cache and the database directory itself (its mtime changes with the
# lock file), plus the database contents
snap() { (cd "$1" && { find . -path ./var/cache -prune -o -path ./var/lib/pkg -prune -o -print | sort | \
          xargs -d '\n' stat -c '%n %a %u %g %s %Y' 2>/dev/null; cat var/lib/pkg/status; } | md5sum); }
before=$(snap $R)
out=$(echo n | "$PKG" --root $R install tconflict 2>&1)
check "conflict: installing tconflict would remove tapp" sh -c "echo '$out' | grep -A1 REMOVED | grep -q tapp"
check "answering 'n' changes nothing" [ "$(snap $R)" = "$before" ]
out=$("$PKG" --root $R install -y tclash 2>&1)
check "file conflict refused (tclash also has /bin/tapp)" sh -c "echo '$out' | grep -q 'file conflict: /bin/tapp'"
check "  ... and nothing changed" [ "$(snap $R)" = "$before" ]
checknot "essential package removal refused" pk $R remove -y tess
check "  ... and nothing changed" [ "$(snap $R)" = "$before" ]
# the message names the package the user asked for (tezbase), not the dependent (tedep) that
# would go with it; an essential dependent alone is named as itself
E=$W/root-ess; newroot $E r1; pk $E update >/dev/null 2>&1
pk $E install -y tezbase tedep >/dev/null 2>&1
out=$(pk $E remove -y tezbase 2>&1)
check "essential refusal names the requested package" sh -c "echo '$out' | grep -q 'pkg: tezbase is essential'"
checknot "  ... and does not name the dependent instead" sh -c "echo '$out' | grep -q 'pkg: tedep is essential'"
out=$(pk $E remove -y tedep tezbase 2>&1)
check "  ... both requested: one of them is named" sh -c "echo '$out' | grep -qE 'pkg: (tedep|tezbase) is essential'"
check "  ... nothing was removed" [ -n "$(dbver $E tezbase)" ]
check "--force-remove-essential still removes them" pk $E remove -y --force-remove-essential tezbase
check "  ... the dependent went with it" [ -z "$(dbver $E tedep)" ]
# options after the command: --verbose like -v
V=$W/root-verbose; newroot $V r1; pk $V update >/dev/null 2>&1
out=$(pk $V install -y --verbose tapp 2>&1)
check "install --verbose (after the command) is accepted" sh -c "echo '$out' | grep -q 'solver: tapp needs tbase'"
newroot $V r1; pk $V update >/dev/null 2>&1
out=$(pk $V install -y -v tapp 2>&1)
check "install -v (after the command) still works" sh -c "echo '$out' | grep -q 'solver: tapp needs tbase'"
newroot $V r1; pk $V update >/dev/null 2>&1
out=$(pk $V --verbose install -y tapp 2>&1)
check "--verbose before the command works" sh -c "echo '$out' | grep -q 'solver: tapp needs tbase'"
checknot "unknown package" pk $R install -y nosuchpkg
check "  ... and nothing changed" [ "$(snap $R)" = "$before" ]

# ---- 3. repository attacks -------------------------------------------------------------------------
cp -a $R $W/root1-saved
setsrc $R r-evil;   checknot "index signed by an untrusted key refused" pk $R update
setsrc $R r-badsig; checknot "index modified after signing refused (bad signature)" pk $R update
setsrc $R r-nosig;  checknot "unsigned index refused" pk $R update
setsrc $R r-nosig "[trusted=yes]"
check "unsigned index accepted with [trusted=yes] (with a warning)" sh -c "'$PKG' --root $R update 2>&1 | grep -q 'NOT authenticated'"
rm -rf $R; cp -a $W/root1-saved $R
setsrc $R r-same;   checknot "same serial with different content refused" pk $R update
setsrc $R r-expired; checknot "expired index (Valid-Until) refused" pk $R update
setsrc $R r-tamper
check "update of the tamper repository (signed, valid)" pk $R update
out=$("$PKG" --root $R upgrade -y 2>&1)
check "tampered package refused before unpacking" sh -c "echo '$out' | grep -q 'does not match the signed index'"
check "  ... still version 1.0 everywhere" [ "$(dbver $R tapp)" = 1.0 ] && [ "$(cat $R/bin/tapp)" = "app version 1" ]
check "  ... verify clean" pk $R verify
setsrc $R r2
check "update to the version-2 repository" pk $R update
# a mirror URL that first serves version 2, then (attacker or stale mirror) version 1 again
cp -a r2 mirror
setsrc $R mirror
check "update from a mirror (serial 200)" pk $R update
rm -rf mirror; cp -a r1 mirror
checknot "rollback: the mirror now serves an older index (serial 100 < 200): refused" pk $R update
out=$("$PKG" --root $R update 2>&1)
check "  ... with an explanation" sh -c "echo '$out' | grep -q 'refusing an older index'"
check "  ... the stored index is still the newer one" sh -c "'$PKG' --root $R list --upgradable | grep -q 'tapp.*2.0'"
setsrc $R r2
check "list --upgradable after update" sh -c "'$PKG' --root $R list --upgradable | grep -q 'tapp.*upgradable to 2.0'"

# ---- 4. upgrade ----------------------------------------------------------------------------------------
cp -a $R $W/root-v1   # installed 1.0 with a modified conffile, r2 index fetched: base for crash tests
check "upgrade -y" pk $R upgrade -y
check "tapp 2.0" [ "$(dbver $R tapp)" = 2.0 ] && [ "$(cat $R/bin/tapp)" = "app version 2" ]
check "new dependency tnew installed" [ "$(dbver $R tnew)" = 1.0 ] && [ -f $R/usr/share/tnew/n ]
check "changed mode applied (4750)" [ "$(mode $R/bin/tapp)" = 4750 ]
check "unmodified conffile replaced" [ "$(cat $R/etc/tbase.conf)" = tbase=2 ]
check "modified conffile kept" [ "$(cat $R/etc/tconf.conf)" = "my local setting" ]
check "  ... new version written as .pkgnew" [ "$(cat $R/etc/tconf.conf.pkgnew)" = setting=2 ]
check "file no longer shipped removed" [ ! -e $R/usr/share/tbase/old.txt ] && [ ! -e $R/usr/share/tbase/sub/x ]
check "emptied directory removed" [ ! -d $R/usr/share/tbase/sub ]
check "new file added" [ -f $R/usr/share/tbase/new.txt ]
check "prerm of the old version ran with 'upgrade 2.0'" grep -q "prerm tapp upgrade 2.0" $R/var/log/e2e.log
check "verify clean after upgrade" pk $R verify
check "no temporary files left" noleftovers $R
check "second upgrade has nothing to do" sh -c "'$PKG' --root $R upgrade -y | grep -q 'Nothing to do'"

# ---- 5. remove --------------------------------------------------------------------------------------------
check "remove tapp" pk $R remove -y tapp
check "  ... files gone" [ ! -e $R/bin/tapp ] && [ ! -e $R/bin/tapp-link ]
check "  ... prerm ran with 'remove'" grep -q "prerm tapp remove" $R/var/log/e2e.log
check "  ... shared directory /bin kept (tself owns it)" [ -d $R/bin ]
check "  ... dependency tnew stays" [ "$(dbver $R tnew)" = 1.0 ]
check "remove tconf keeps the locally modified conffile" sh -c "'$PKG' --root $R remove -y tconf && [ -f $R/etc/tconf.conf ]"
check "removing tbase is refused while... (nothing depends on it now: allowed)" pk $R remove -y tbase
check "  ... its unmodified conffile is gone" [ ! -e $R/etc/tbase.conf ]
check "verify clean" pk $R verify

# ---- 6. privileges, locking, add-repo/remove-repo, clean ------------------------------------------------
if command -v setpriv >/dev/null; then
    out=$(setpriv --reuid=65534 --regid=65534 --clear-groups "$PKG" install x 2>&1)
    check "non-root install: 'are you root?'" sh -c "echo '$out' | grep -q 'are you root'"
    chmod 755 $W
    # the unprivileged user must be able to reach the build directory at all: on some machines
    # (GitHub's runners: /home/runner is mode 750) a parent directory shuts it out, which says
    # nothing about pkg
    if setpriv --reuid=65534 --regid=65534 --clear-groups sh -c "[ -x '$PKG' ] && [ -r '$R/var/lib/pkg' ]" 2>/dev/null; then
        check "non-root queries work" setpriv --reuid=65534 --regid=65534 --clear-groups "$PKG" --root $R list --installed
    else skip "the build directory is not reachable by an unprivileged user: non-root queries"; fi
else skip "setpriv not available: privilege tests"; fi
sleep 30 & SP=$!
echo $SP > $R/var/lib/pkg/lock
checknot "a live lock blocks a second pkg" pk $R install -y tbase
kill $SP; wait $SP 2>/dev/null
check "a stale lock is removed" pk $R install -y tbase
setsrc $R r1
check "add-repo with a key" pk $R add-repo "file://$W/r2" $W/key.pub
check "  ... key installed" sh -c "ls $R/etc/pkg/keys/ | grep -q file_"
check "  ... update with two sources" pk $R update
check "remove-repo" pk $R remove-repo "file://$W/r2"
check "  ... list file and key gone" sh -c "! ls $R/etc/pkg/sources.list.d/ 2>/dev/null | grep -q list && ! ls $R/etc/pkg/keys | grep -q file_"
check "clean empties the cache" sh -c "'$PKG' --root $R clean && [ -z \"\$(ls $R/var/cache/pkg/archives)\" ]"

# ---- 7. replacing the running pkg ---------------------------------------------------------------------------
R2=$W/root-self
cp -a $W/root-v1 $R2
check "pkg upgrades the package that contains the running pkg binary" sh -c "$R2/bin/pkg --root $R2 upgrade -y"
check "  ... tself 2.0 in place" [ "$(dbver $R2 tself)" = 2.0 ]
check "  ... verify clean" pk $R2 verify

# ---- 8. interruptions: a simulated crash at every stage, then recovery ---------------------------------------
# The base state (root-v1): version 1 installed, the version-2 index fetched. Each run crashes
# the upgrade at one point (PKG_CRASH makes pkg _exit(99) there, like a power cut), then runs
# pkg again (any command that changes the system recovers first) and checks that the system
# is entirely version 1 (crash before the commit point) or entirely version 2 (after it).
consistent() {   # consistent DIR EXPECTED_TAPP_VERSION
    v=$(dbver $1 tapp)
    [ "$v" = "$2" ] || { echo "   tapp is '$v', expected $2"; return 1; }
    noleftovers $1 || { echo "   leftovers"; return 1; }
    "$PKG" --root $1 verify >/dev/null 2>&1 || { "$PKG" --root $1 verify | grep -v 'modified configuration' | head -5; return 1; }
    if [ "$2" = 2.0 ]; then [ "$(cat $1/bin/tapp)" = "app version 2" ] && [ ! -e $1/usr/share/tbase/old.txt ]
    else [ "$(cat $1/bin/tapp)" = "app version 1" ] && [ -e $1/usr/share/tbase/old.txt ]; fi
}
crashtest() {   # crashtest POINT EXPECTED
    C=$W/crash; rm -rf $C; cp -a $W/root-v1 $C
    PKG_CRASH=$1 "$PKG" --root $C upgrade -y >$W/crash.log 2>&1; st=$?
    if [ $st != 99 ]; then fail "crash at $1: pkg did not stop there (status $st)"; return; fi
    "$PKG" --root $C recover >$W/recover.log 2>&1 || { fail "crash at $1: recovery failed"; cat $W/recover.log; return; }
    if consistent $C $2; then pass "crash at $1 -> recovered to $2"; else fail "crash at $1 -> not consistent"; fi
    # and the interrupted upgrade can then be done
    "$PKG" --root $C upgrade -y >/dev/null 2>&1 && consistent $C 2.0 >/dev/null || fail "crash at $1: upgrade afterwards failed"
}
for n in 1 2 5 9 13 20; do crashtest stage:$n 1.0; done
crashtest staged 1.0
crashtest precommit 1.0
crashtest committed 2.0
for n in 1 3 7 15; do crashtest commit:$n 2.0; done
crashtest remove:1 2.0
crashtest remove:3 2.0
crashtest postcommit 2.0
C=$W/crash; rm -rf $C; cp -a $W/root-v1 $C
PKG_CRASH=postinst "$PKG" --root $C upgrade -y >/dev/null 2>&1
check "crash before postinst: package left unconfigured" grep -q "Status: unconfigured" $C/var/lib/pkg/status
check "  ... the next run configures it" sh -c "'$PKG' --root $C configure && ! grep -q 'Status: unconfigured' $C/var/lib/pkg/status"
check "  ... consistent" consistent $C 2.0

# SIGKILL at random moments (real kill, not a simulated crash)
k=0; ok=0
while [ $k -lt 25 ]; do
    C=$W/kill; rm -rf $C; cp -a $W/root-v1 $C
    "$PKG" --root $C upgrade -y >/dev/null 2>&1 & pid=$!
    usleep=$(( (k * 37) % 400 ))
    sleep "0.$(printf %03d $usleep)"
    kill -9 $pid 2>/dev/null; wait $pid 2>/dev/null
    "$PKG" --root $C recover >/dev/null 2>&1
    v=$(dbver $C tapp)
    if consistent $C "$v" >/dev/null 2>&1 && { [ "$v" = 1.0 ] || [ "$v" = 2.0 ]; }; then ok=$((ok + 1))
    else echo "   kill test $k (after ${usleep} ms): inconsistent (tapp=$v)"; consistent $C "$v"; find $C -name '*.p*' | grep -v pkgnew; fi
    k=$((k + 1))
done
check "SIGKILL at 25 random moments: always recovered to version 1 or 2 ($ok/25)" [ $ok = 25 ]

# Ctrl+C (SIGINT) while unpacking: pkg rolls back by itself
C=$W/int; rm -rf $C; cp -a $W/root-v1 $C
PKG_CRASH= "$PKG" --root $C upgrade -y >$W/int.log 2>&1 & pid=$!
sleep 0.05; kill -INT $pid; wait $pid
v=$(dbver $C tapp)
check "SIGINT: consistent afterwards (tapp $v)" consistent $C "$v"

# full disk: the root on a tmpfs just big enough for version 1 and the downloaded
# packages, so unpacking version 2 runs out of space (needs mount privileges)
C=$W/full; mkdir -p $C
sz=$(du -sk $W/root-v1 | cut -f1)
"$PKG" --root $W/root-v1 list >/dev/null 2>&1
if mount -t tmpfs -o size=$((sz + 700))k tmpfs $C 2>/dev/null; then
    cp -a $W/root-v1/. $C/ 2>/dev/null
    out=$("$PKG" --root $C upgrade -y 2>&1); st=$?
    if [ $st != 0 ] && echo "$out" | grep -q "No space left"; then pass "full disk: upgrade fails cleanly (No space left on device)"
    else fail "full disk: status $st"; echo "$out" | tail -3; fi
    check "  ... state still consistent at 1.0" consistent $C 1.0
    umount $C
else skip "full disk test (cannot mount a tmpfs here)"; fi

# ---- 9. http: sources (the BSD-socket HTTP/1.1 client) ----------------------------------------------------
if command -v python3 >/dev/null; then
    rm -f $W/port
    python3 -I "$TESTS/httpd.py" $W $W/port & HP=$!
    i=0; while [ ! -s $W/port ] && [ $i -lt 50 ]; do sleep 0.1; i=$((i + 1)); done
    PORT=$(cat $W/port)
    U=http://127.0.0.1:$PORT
    for kind in "" chunked/ redirect/ redirect-abs/; do
        R=$W/root-http; newroot $R r1
        echo "repo $U/${kind}r1" > $R/etc/pkg/sources.list
        check "http ${kind:-plain}: update" pk $R update
        check "http ${kind:-plain}: install tapp tbig (4 MiB)" pk $R install -y tapp tbig
        check "http ${kind:-plain}: verify" pk $R verify
        echo "repo $U/${kind}r2" > $R/etc/pkg/sources.list
        check "http ${kind:-plain}: update + upgrade to version 2" sh -c "'$PKG' --root $R update && '$PKG' --root $R upgrade -y"
        check "http ${kind:-plain}: version 2 consistent" consistent $R 2.0
    done
    R=$W/root-http; newroot $R r1
    echo "repo $U/nonexistent" > $R/etc/pkg/sources.list
    out=$("$PKG" --root $R update 2>&1)
    check "http: 404 reported" sh -c "echo '$out' | grep -q 'answered 404'"
    echo "repo $U/loop/r1" > $R/etc/pkg/sources.list
    out=$("$PKG" --root $R update 2>&1)
    check "http: redirect loop stopped" sh -c "echo '$out' | grep -q 'too many redirects'"
    echo "repo $U/short/r1" > $R/etc/pkg/sources.list
    out=$("$PKG" --root $R update 2>&1)
    check "http: truncated body detected" sh -c "echo '$out' | grep -q 'before the end'"
    echo "repo $U/stall/r1" > $R/etc/pkg/sources.list
    out=$(PKG_HTTP_TIMEOUT=2 "$PKG" --root $R update 2>&1)
    check "http: stalled server times out" sh -c "echo '$out' | grep -q 'timed out'"
    echo "repo http://127.0.0.1:1/r1" > $R/etc/pkg/sources.list
    out=$("$PKG" --root $R update 2>&1)
    check "http: connection refused reported" sh -c "echo '$out' | grep -q 'refused'"
    kill $HP
else skip "http tests (no python3 for the test server)"; fi

# ---- 10. HTTP Basic authentication ([auth=NAME], /etc/pkg/auth/NAME) -------------------------------
# The server wants user e2e / password s3cret:pw for everything under /secure/; a second
# address (127.0.0.2, the same server) plays "another host" for the redirect test.
if command -v python3 >/dev/null && python3 -c 'import socket; s=socket.socket(); s.bind(("127.0.0.2", 0))' 2>/dev/null; then
    mkdir -p $W/secure && cp -a r1 r2 $W/secure/
    rm -f $W/port $W/authlog
    AUTH=e2e:s3cret:pw AUTH_PREFIX=/secure/ AUTHLOG=$W/authlog OTHER_ADDR=127.0.0.2 \
        python3 -I "$TESTS/httpd.py" $W $W/port & HP=$!
    i=0; while [ ! -s $W/port ] && [ $i -lt 50 ]; do sleep 0.1; i=$((i + 1)); done
    PORT=$(cat $W/port)
    U=http://127.0.0.1:$PORT
    R=$W/root-auth; newroot $R r1
    has() { printf '%s\n' "$out" | grep -q -- "$1"; }
    authfile() { mkdir -p $R/etc/pkg/auth && chmod 700 $R/etc/pkg/auth && printf '%s\n' "$1" > $R/etc/pkg/auth/e2e.auth && chmod "$2" $R/etc/pkg/auth/e2e.auth; }
    echo "repo $U/secure/r1" > $R/etc/pkg/sources.list
    out=$(pk $R update 2>&1)
    check "auth: no auth= option: 401 explained" sh -c "echo '$out' | grep -q 'wants a password'"
    echo "repo $U/secure/r1 [auth=e2e.auth]" > $R/etc/pkg/sources.list
    out=$(pk $R update 2>&1); st=$?
    check "auth: missing auth file refused with a hint" sh -c "[ $st != 0 ] && echo '$out' | grep -q 'does not exist: create it'"
    authfile 'e2e:s3cret:pw' 644
    : > $W/authlog
    out=$(pk $R update 2>&1); st=$?
    check "auth: auth file with mode 0644 refused" sh -c "[ $st != 0 ] && echo '$out' | grep -q 'mode 0644'"
    check "auth: ... and nothing was requested" sh -c "[ ! -s $W/authlog ]"
    chmod 600 $R/etc/pkg/auth/e2e.auth; chmod 777 $R/etc/pkg/auth
    out=$(pk $R update 2>&1)
    check "auth: a world-writable /etc/pkg/auth refused" sh -c "echo '$out' | grep -q 'writable only by root'"
    authfile 'no-colon-here' 600
    out=$(pk $R update 2>&1)
    check "auth: a file without 'user:password' refused" has "expected one line 'user:password'"
    authfile 'e2e:wrong' 600
    out=$(pk $R update 2>&1); st=$?
    check "auth: wrong password: 401, not accepted" sh -c "[ $st != 0 ]" && check "auth: ... message: not accepted" has 'was not accepted'

    authfile 'e2e:s3cret:pw' 600
    check "auth: right password (a ':' inside the password too): update" pk $R update
    check "auth: install tapp over HTTP with credentials" pk $R install -y tapp
    check "auth: pkg sources shows auth=e2e.auth" sh -c "'$PKG' --root $R sources | grep -q 'auth=e2e.auth'"
    echo "repo $U/redirect/secure/r2 [auth=e2e.auth]" > $R/etc/pkg/sources.list
    check "auth: relative redirect on the same host keeps the credentials (update + upgrade)" \
        sh -c "'$PKG' --root $R update && '$PKG' --root $R upgrade -y"
    check "auth: ... version 2 consistent" consistent $R 2.0
    newroot $R r1; authfile 'e2e:s3cret:pw' 600
    echo "repo $U/redirect-abs/secure/r1 [auth=e2e.auth]" > $R/etc/pkg/sources.list
    check "auth: absolute redirect to the same host and port keeps the credentials" pk $R update
    : > $W/authlog
    echo "repo $U/to-other/secure/r1 [auth=e2e.auth]" > $R/etc/pkg/sources.list
    out=$(pk $R update 2>&1); st=$?
    check "auth: redirect to another host fails" [ $st != 0 ]
    check "auth: ... 401 explained: credentials not sent to another host" has 'not sent to a host other'

    check "auth: ... the source host got them, the other host saw no Authorization header" \
        sh -c "grep -q '^127.0.0.1:$PORT auth /to-other/' $W/authlog && grep -q '^127.0.0.2:$PORT none ' $W/authlog && ! grep -q '^127.0.0.2:$PORT auth' $W/authlog"
    echo "repo http://e2e:s3cret@127.0.0.1:$PORT/secure/r1" > $R/etc/pkg/sources.list
    out=$(pk $R update 2>&1)
    check "auth: user:password@ in a URL still refused" sh -c "echo '$out' | grep -q 'user names in URLs are not supported'"
    echo "repo file://$W/r1 [auth=e2e.auth]" > $R/etc/pkg/sources.list
    out=$(pk $R update 2>&1)
    check "auth: auth= on a file: source is an error" sh -c "echo '$out' | grep -q 'applies only to http://'"
    kill $HP
else skip "HTTP authentication tests (no python3 or no 127.0.0.2)"; fi

# ---- 11. held packages (/etc/pkg/hold) ---------------------------------------------------------------
R=$W/root-hold; newroot $R r1
pk $R update >/dev/null 2>&1; pk $R install -y tapp >/dev/null 2>&1
printf '# test\ntapp   built from your own code: rebuild instead\n' > $R/etc/pkg/hold
setsrc $R r2; pk $R update >/dev/null 2>&1
out=$(pk $R upgrade -y 2>&1); st=$?
check "hold: upgrade succeeds" [ $st = 0 ]
check "hold: one line names the held package and the reason" \
    sh -c "echo '$out' | grep -q 'not changing tapp 1.0 (2.0 available) (held in /etc/pkg/hold): built from your own code: rebuild instead'"
check "hold: tapp stays at 1.0" [ "$(dbver $R tapp)" = 1.0 ]
check "hold: tbase (not held) upgraded to 1.1" [ "$(dbver $R tbase)" = 1.1 ]
out=$(pk $R install -y tapp=2.0 2>&1); st=$?
check "hold: install tapp=2.0 refused" sh -c "[ $st != 0 ] && echo '$out' | grep -q 'tapp is held'"
out=$(pk $R remove -y tapp 2>&1); st=$?
check "hold: remove tapp refused" sh -c "[ $st != 0 ] && [ '$(dbver $R tapp)' = 1.0 ]"
check "hold: pkg list --installed shows 'held'" sh -c "'$PKG' --root $R list --installed | grep -q '^tapp .*,held'"
check "hold: verify clean" pk $R verify
rm $R/etc/pkg/hold
check "hold: without the hold, upgrade to 2.0" sh -c "'$PKG' --root $R upgrade -y && [ \"\$(awk '\$1==\"Package:\"{n=\$2} \$1==\"Version:\" && n==\"tapp\" {print \$2}' $R/var/lib/pkg/status)\" = 2.0 ]"

echo "e2e: $P passed, $F failed, $S skipped"
[ $F = 0 ]
