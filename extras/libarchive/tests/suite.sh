# suite.sh FIXTURES WORKDIR - tests of tar and unzip; runs under sh on Linux and in kern36.
# Uses the tar and unzip found on PATH. Prints "T-PASS name" / "T-FAIL name" and a total.
F=$1; W=$2; P=0; N=0
rm -rf $W; mkdir -p $W; cd $W || exit 2
rm -f /tmp/escaped-abs-zip /tmp/escaped-abs-tar
ok()   { P=$((P + 1)); echo "T-PASS $1"; }
no()   { N=$((N + 1)); echo "T-FAIL $1"; }
t()    { n=$1; shift; if "$@"; then ok $n; else no $n; fi; }       # must succeed
f()    { n=$1; shift; if "$@"; then no $n; else ok $n; fi; }       # must fail, not crash
q()    { "$@" >$W/log 2>&1; r=$?; [ $r -lt 126 ] || { echo "T-FAIL crash rc=$r: $*"; N=$((N + 1)); }; return $r; }
gone() { [ ! -e "$1" ]; }
same() { # DIR: the six files are there and identical
    for x in hello.c sub/deep/note.txt empty big.bin "two words.txt" "café.txt"; do
        cmp -s "$F/exp/src/$x" "$1/src/$x" || { echo "differs: $x"; return 1; }
    done
}
new() { cd $W; rm -rf d; mkdir d; cd d; }

# ---- unzip
new; t unzip-x q unzip $F/good.zip;              t unzip-same same .
new; t unzip-stored q unzip $F/stored.zip;       t unzip-stored-same same .
new; t unzip-d q unzip -d out $F/good.zip;       t unzip-d-same same out
new; t unzip-d-after q unzip $F/good.zip -d out; t unzip-d-after-same same out
new; t unzip-list q unzip -l $F/good.zip;        t unzip-list-names grep -q 'src/sub/deep/note.txt' $W/log
t unzip-list-nothing-written gone src
t unzip-test q unzip -t $F/good.zip
new; t unzip-one q unzip $F/good.zip src/hello.c; t unzip-one-only gone src/big.bin
new; t unzip-glob q unzip $F/good.zip 'src/*.c';  t unzip-glob-got test -f src/hello.c; t unzip-glob-only gone src/empty
new; t unzip-exclude q unzip $F/good.zip -x src/big.bin; t unzip-exclude-ok gone src/big.bin
new; unzip -p $F/good.zip src/big.bin >p.out;    t unzip-p cmp -s p.out $F/exp/src/big.bin
new; t unzip-j q unzip -j $F/good.zip;           t unzip-j-flat test -f note.txt
new; mkdir src; echo mine >src/hello.c; t unzip-n q unzip -n $F/good.zip; t unzip-n-kept grep -q mine src/hello.c
t unzip-o q unzip -o $F/good.zip;                t unzip-o-same same .
new; t unzip-many q unzip $F/many.zip;           t unzip-many-300 test "$(ls m | wc -l)" -eq 300
new; t unzip-pw q unzip -P secret $F/pw.zip;     t unzip-pw-same cmp -s src/hello.c $F/exp/src/hello.c
new; f unzip-wrong-pw q unzip -P wrong $F/pw.zip
new; f unzip-missing q unzip nosuch.zip
new; f unzip-garbage q unzip $F/garbage.zip
new; f unzip-trunc q unzip $F/trunc.zip
new; f unzip-badcrc q unzip $F/badcrc.zip;       f unzip-t-badcrc q unzip -t $F/badcrc.zip
new; q unzip $F/empty.zip;                       ok unzip-empty-no-crash
new; q unzip $F/evil-dotdot.zip; t unzip-evil-dotdot gone $W/escaped-zip; t unzip-evil-dotdot2 gone $W/escaped-zip2
new; q unzip $F/evil-abs.zip;    t unzip-evil-abs gone /tmp/escaped-abs-zip
new; q unzip $F/evil-link.zip;   t unzip-evil-link gone $W/escaped-link-zip

# ---- tar
new; t tar-x q tar -xf $F/good.tar;              t tar-same same .
t tar-symlink sh -c "ls -l src/ln | grep -q -- '-> hello.c'"
new; t tar-xz q tar -xzf $F/good.tar.gz;         t tar-xz-same same .
new; t tar-auto q tar xf $F/good.tar.gz;         t tar-auto-same same .
new; t tar-stdin sh -c "cat $F/good.tar.gz | tar xzf -"; t tar-stdin-same same .
new; t tar-list q tar tf $F/good.tar.gz;         t tar-list-names grep -q 'src/sub/deep/note.txt' $W/log
new; t tar-zip q tar xf $F/good.zip;             t tar-zip-same same .
new; cp -r $F/exp/src .; chmod 750 src/hello.c;  t tar-c q tar -cf a.tar src; t tar-cz q tar czf a.tar.gz src
t tar-cz-smaller test "$(wc -c <a.tar.gz)" -lt "$(wc -c <a.tar)"
mkdir o1 o2 o3; t tar-round q tar xf a.tar -C o1; t tar-round-same same o1
t tar-mode test "$(ls -l o1/src/hello.c | cut -c1-10)" = -rwxr-x---
t tar-round-gz q tar xzf a.tar.gz -C o2;         t tar-round-gz-same same o2
t tar-pipe sh -c 'tar cf - src | tar xf - -C o3'; t tar-pipe-same same o3
t tar-exclude q tar cf e.tar --exclude big.bin src; tar tf e.tar >l; f tar-exclude-ok grep -q big.bin l
echo more >extra; t tar-append q tar rf a.tar extra; tar tf a.tar >l; t tar-append-ok grep -q '^extra$' l
t tar-strip q tar xf a.tar --strip-components 1; t tar-strip-ok test -f hello.c
t tar-c-zip q tar -c --format zip -f b.zip src;  mkdir o4; t tar-c-zip-unzip q unzip b.zip -d o4; t tar-c-zip-same same o4
new; f tar-missing q tar xf nosuch.tar
new; f tar-garbage q tar xf $F/garbage.zip
new; f tar-trunc q tar xzf $F/trunc.tar.gz
new; q tar xf $F/evil-dotdot.tar; t tar-evil-dotdot gone $W/escaped-tar
new; q tar xf $F/evil-abs.tar;    t tar-evil-abs gone /tmp/escaped-abs-tar
new; q tar xf $F/evil-link.tar;   t tar-evil-link gone $W/escaped-link-tar
cd /; rm -rf $W
echo "T-TOTAL pass=$P fail=$N"
[ $N -eq 0 ]
