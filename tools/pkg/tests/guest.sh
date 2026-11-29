# guest.sh REPODIR - package-manager tests that run INSIDE kern36 (as root), with the
# test repositories of e2e.sh on a disk mounted at REPODIR (see qemu_pkg.py). Uses only
# kern36's own shell and utilities. Prints PASS/FAIL lines and a summary line.
R=${1:-/mnt/repo/t}
P=0; F=0
pass() { P=$((P + 1)); echo "PASS: $*"; }
fail() { F=$((F + 1)); echo "FAIL: $*"; }
check() { d=$1; shift; if "$@" >/dev/null 2>&1; then pass "$d"; else fail "$d"; fi; }
checknot() { d=$1; shift; if "$@" >/dev/null 2>&1; then fail "$d"; else pass "$d"; fi; }
# installed version of a package (in the tree $2, default /)
ver() {
    # (not ${2:+--root $2}: kern36's sh does not field-split that expansion yet)
    if [ -n "${2:-}" ]; then pkg --root "$2" list --installed; else pkg list --installed; fi 2>/dev/null |
        while read n v rest; do [ "$n" = "$1" ] && echo "$v"; done
}
src() { echo "repo file://$R/$1 $2" > ${3:-}/etc/pkg/sources.list.d/e2e.list; }
noleft() { [ -z "$(find ${1:-/} -name '*.pkg-new' 2>/dev/null)" ] && [ ! -e ${1:-}/var/lib/pkg/journal ]; }

mkdir -p /etc/pkg/keys /etc/pkg/sources.list.d
cp $R/key.pub /etc/pkg/keys/e2e.pub
# only the test source: the default one (the published repository) is commented out for this run
cp /etc/pkg/sources.list /tmp/sources.list.saved
echo "# disabled by guest.sh" > /etc/pkg/sources.list
src r1

# ---- install, queries, verify ----------------------------------------------------------------
check "update (signed file: source on a second disk)" pkg update
check "install tapp tconf (tapp pulls in tbase)" pkg install -y tapp tconf
check "file conflict: tself's /bin/pkg belongs to the pkg package: refused" sh -c 'pkg install -y tself 2>&1 | grep -q "file conflict: /bin/pkg"' 
check "tapp 1.0 and tbase 1.0 installed" sh -c '[ "$(pkg list --installed | grep "^tapp " | while read a b c; do echo $b; done)" = 1.0 ]'
check "set-user-ID bit round-trips (4755)" [ "$(stat -c %a /bin/tapp)" = 4755 ]
check "owner from the package (1000:100)" [ "$(stat -c %u:%g /srv/t/f)" = 1000:100 ]
check "symlink installed" sh -c 'ls -l /bin/tapp-link | grep -q -- "-> tapp"'
check "postinst ran" grep -q "postinst tapp configure" /var/log/e2e.log
check "pkg verify clean" pkg verify
check "pkg owner /bin/tapp" sh -c 'pkg owner /bin/tapp | grep -q "^tapp:"'
check "pkg files tbase" sh -c 'pkg files tbase | grep -q /etc/tbase.conf'
check "pkg info tapp" sh -c 'pkg info tapp | grep -q "Depends: tbase"'
check "pkg search" sh -c 'pkg search conflict | grep -q tconflict'
check "no temporary files left" noleft /
echo "my local setting" > /etc/tconf.conf
check "modified conffile is reported but allowed" sh -c 'pkg verify | grep -q "modified configuration"'
echo garbage >> /usr/share/tbase/a.txt
checknot "verify detects a changed file" pkg verify
echo a1 > /usr/share/tbase/a.txt
check "non-root install refused: 'are you root?'" sh -c 'su student -c "pkg install tconflict" 2>&1 | grep -q "are you root"'
check "non-root query works" su student -c "pkg list --installed"

# ---- attacks -----------------------------------------------------------------------------------
src r-evil;   checknot "index signed by an untrusted key refused" pkg update
src r-badsig; checknot "index modified after signing refused" pkg update
src r-nosig;  checknot "unsigned index refused" pkg update
src r-tamper
check "tamper repository: index itself is fine" pkg update
check "tampered package refused before unpacking" sh -c 'pkg upgrade -y 2>&1 | grep -q "does not match the signed index"'
check "  ... nothing changed (tapp 1.0, verify clean)" sh -c '[ "$(cat /bin/tapp)" = "app version 1" ] && pkg verify'

# ---- upgrade -----------------------------------------------------------------------------------
src r2
check "update to version 2" pkg update
check "upgrade -y" pkg upgrade -y
check "tapp 2.0 content" [ "$(cat /bin/tapp)" = "app version 2" ]
check "new dependency tnew installed" [ -f /usr/share/tnew/n ]
check "changed mode applied (4750)" [ "$(stat -c %a /bin/tapp)" = 4750 ]
check "unmodified conffile replaced" [ "$(cat /etc/tbase.conf)" = tbase=2 ]
check "modified conffile kept" [ "$(cat /etc/tconf.conf)" = "my local setting" ]
check "  ... new version as .pkgnew" [ "$(cat /etc/tconf.conf.pkgnew)" = setting=2 ]
check "file no longer shipped removed" [ ! -e /usr/share/tbase/old.txt ]
check "emptied directory removed" [ ! -d /usr/share/tbase/sub ]
check "pkg verify clean after upgrade" pkg verify
check "no temporary files left" noleft /
# a mirror (same URL) that serves version 2's index, then version 1's again
mkdir -p /var/tmp/mirror
cp $R/r2/INDEX $R/r2/INDEX.sig /var/tmp/mirror/
echo "repo file:///var/tmp/mirror" > /etc/pkg/sources.list.d/e2e.list
check "update from a mirror (serial 200)" pkg update
cp $R/r1/INDEX $R/r1/INDEX.sig /var/tmp/mirror/
checknot "rollback: the mirror now serves an older index (serial 100 < 200): refused" pkg update
check "  ... with an explanation" sh -c 'pkg update 2>&1 | grep -q "refusing an older index"'
rm -rf /var/tmp/mirror
src r2
check "remove tapp tnew" pkg remove -y tapp tnew
check "  ... files gone" [ ! -e /bin/tapp ]
check "  ... prerm ran" grep -q "prerm tapp remove" /var/log/e2e.log
check "pkg verify clean after remove" pkg verify

# ---- simulated crashes at every stage, in a scratch tree -----------------------------------------
T=/var/tmp/ct
fresh() {
    rm -rf $T; mkdir -p $T/etc/pkg/keys $T/etc/pkg/sources.list.d
    cp $R/key.pub $T/etc/pkg/keys/e2e.pub
    src r1 "" $T
    pkg --root $T update >/dev/null 2>&1 && pkg --root $T install -y tapp tconf >/dev/null 2>&1 &&
        src r2 "" $T && pkg --root $T update >/dev/null 2>&1
}
for point in stage:1 stage:6 staged precommit committed commit:2 remove:1 postcommit; do
    case $point in stage*|staged|precommit) want=1.0 ;; *) want=2.0 ;; esac
    if ! fresh; then fail "crash at $point: setup failed"; continue; fi
    PKG_CRASH=$point pkg --root $T upgrade -y >/dev/null 2>&1
    st=$?
    if [ $st != 99 ]; then fail "crash at $point: pkg did not stop there ($st)"; continue; fi
    pkg --root $T recover >/dev/null 2>&1
    v=$(ver tapp $T)
    if [ "$v" = "$want" ] && noleft $T && pkg --root $T verify >/dev/null 2>&1; then pass "crash at $point -> recovered to $want"
    else fail "crash at $point -> tapp '$v', expected $want"; pkg --root $T verify | tail -3; fi
done
rm -rf $T
cp /tmp/sources.list.saved /etc/pkg/sources.list
rm -f /etc/pkg/sources.list.d/e2e.list /etc/pkg/keys/e2e.pub
echo "guest: $P passed, $F failed"
