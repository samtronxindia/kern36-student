#!/bin/sh
# host.sh O - the compiler checks that need the Linux host (gcc, GNU binutils):
#
#   1. abi       abi_caller.c / abi_callee.c built by gcc and by our cc in all four
#                combinations (gcc+gcc, cc+gcc, gcc+cc, cc+cc); all must print the same
#   2. as        every test program: our cc -S, then GNU as and our as; the two objects must
#                disassemble to the same instructions and have identical data sections;
#                readelf -a must not complain about our objects and executables
#   3. ld        the gcc-built userland objects linked by our ld; the utility and shell
#                test suites must pass with those binaries
#   4. userland  kern36's userland built entirely by our cc (libk36util with cc -c and ar);
#                the utility and shell test suites must pass
#   5. self      cc compiles itself three times; stages 2, 3 and 4 must be identical and
#                stage 3 must pass the test suite
#   6. ldfeat    ld/common1.c + common2.c built by gcc with -fcommon -fPIC (COMMON symbols,
#                weak definitions and references, GOTPCREL relocations, .init_array and
#                __init_array_start/_end), linked by GNU ld and by ours: same output
#   7. stress    big inputs: a 200 000-term expression, a 30 000-branch else-if chain, a
#                100 000-element local initializer, 2000 functions; and too-deep nesting,
#                which must give an error, not a crash
#
# O is the build directory of `make -C user O=...` (the toolchain is O/user-root/bin).
# Usage: sh user/tests/cc/host.sh /tmp/x [abi as ld userland self]
#
# Every check here builds AND RUNS x86_64 binaries directly on the build machine, so it
# only works on an x86_64 host (not under the CROSS cross-compiler, docs/BUILDING.md).
case $(uname -s)-$(uname -m) in
    Linux-x86_64) ;;
    *) echo "SKIP: user/tests/cc/host.sh runs x86_64 binaries natively; host is $(uname -s) $(uname -m), not x86_64 Linux (see docs/BUILDING.md)"; exit 0 ;;
esac
O=${1:?usage: host.sh BUILD_DIR [checks...]}
shift
CHECKS=${*:-"abi as ld userland self ldfeat stress"}
HERE=$(cd "$(dirname "$0")" && pwd)
U=$(cd "$HERE/../.." && pwd)
ROOT=$O/user-root
CC=$ROOT/bin/cc
KCC_SYSROOT=$ROOT
K36_BUILD=$O
export KCC_SYSROOT K36_BUILD
G="$U/tools/k36-cc -w -O1"
W=$(mktemp -d)
r=0

for c in $CHECKS; do case $c in
abi)
    A=$HERE/abi
    $G -I$A -c $A/abi_caller.c -o $W/caller.g.o && $G -I$A -c $A/abi_callee.c -o $W/callee.g.o &&
    $CC -w -I$A -c $A/abi_caller.c -o $W/caller.k.o && $CC -w -I$A -c $A/abi_callee.c -o $W/callee.k.o &&
    $G -o $W/gg $W/caller.g.o $W/callee.g.o && $G -o $W/kg $W/caller.k.o $W/callee.g.o &&
    $G -o $W/gk $W/caller.g.o $W/callee.k.o && $CC -o $W/kk $W/caller.k.o $W/callee.k.o || { echo "abi: build failed"; r=1; continue; }
    $W/gg > $W/gg.out
    for x in kg gk kk; do
        $W/$x > $W/$x.out
        if cmp -s $W/gg.out $W/$x.out; then echo "abi $x: same as gcc ($(wc -l < $W/$x.out) lines)"; else echo "abi $x: DIFFERENT"; r=1; fi
    done ;;
as)
    n=0 bad=0
    norm() { objdump -d --no-show-raw-insn "$1" | sed -n '/^ *[0-9a-f]*:/p' |
             sed 's/^ *[0-9a-f]*:\t//; s/ *#.*//; s/[0-9a-f]* <[^>]*>//; s/ *$//; s/-\?0x[0-9a-f]*(%rip)/X(%rip)/g'; }
    for f in $HERE/t/*.c $HERE/tt/*.c; do
        n=$((n + 1))
        $CC -w -S -o $W/a.s $f && as -o $W/gas.o $W/a.s && $CC -c -o $W/our.o $W/a.s || { echo "as: $f failed"; bad=1; continue; }
        norm $W/gas.o > $W/gas.d; norm $W/our.o > $W/our.d
        cmp -s $W/gas.d $W/our.d || { echo "as: $f: instructions differ"; bad=1; }
        for s in .data .rodata; do
            objcopy -O binary --only-section=$s $W/gas.o $W/g$s; objcopy -O binary --only-section=$s $W/our.o $W/o$s
            cmp -s $W/g$s $W/o$s || { echo "as: $f: $s differs"; bad=1; }
        done
        $CC -w -o $W/exe $f
        for x in $W/our.o $W/exe; do
            readelf -a -W $x > /dev/null 2> $W/re; [ -s $W/re ] && { echo "readelf complains about $x from $f"; bad=1; }
        done
    done
    [ $bad = 0 ] && echo "as: $n programs: same instructions and data as GNU as; readelf clean" || r=1 ;;
ld)
    B=$O/user L=$W/ldroot
    mkdir -p $L/bin $L/sbin
    n=0
    for o in $B/bin/*.o $B/sbin/*.o; do
        d=$(basename $(dirname $o))
        $ROOT/bin/ld --gc-sections -o $L/$d/$(basename $o .o) $B/crt/crt0.o $o $B/libk36util.a $B/libk36c.a || r=1
        n=$((n + 1))
    done
    $ROOT/bin/ld --gc-sections -o $L/bin/sh $B/crt/crt0.o $B/sh/*.o $B/libk36util.a $B/libk36c.a || r=1
    echo "ld: linked $n gcc-built programs and the shell"
    (cd $U && LC_ALL=C $L/bin/sh tests/run_util_tests.sh $L 2>&1 | tail -1)
    (cd $U && PATH=$L/bin:$L/sbin:$PATH LC_ALL=C $L/bin/sh tests/run_sh_tests.sh $L/bin/sh tests/sh 2>&1 | tail -1) ;;
userland)
    R=$W/ulroot
    mkdir -p $R/bin $R/sbin $W/obj
    (cd $W/obj && $CC -c -I$U/lib $U/lib/*.c) && $ROOT/bin/ar rcs $W/libk36util.a $W/obj/*.o || { r=1; continue; }
    ok=0 bad=""
    for f in $U/bin/*.c $U/sbin/*.c; do
        n=$(basename $f .c) d=$(basename $(dirname $f))
        if $CC -I$U/lib -o $R/$d/$n $f $W/libk36util.a 2> $W/err; then ok=$((ok + 1)); else bad="$bad $n"; fi
    done
    $CC -I$U/lib -o $R/bin/sh $U/sh/*.c $W/libk36util.a && ok=$((ok + 1)) || bad="$bad sh"
    echo "userland: $ok programs built by cc; not built:$bad"
    (cd $U && LC_ALL=C $R/bin/sh tests/run_util_tests.sh $R 2>&1 | tail -1)
    (cd $U && PATH=$R/bin:$R/sbin:$PATH LC_ALL=C $R/bin/sh tests/run_sh_tests.sh $R/bin/sh tests/sh 2>&1 | tail -1) ;;
self)
    S="util.c lex.c pp.c type.c parse.c gen.c as.c ld.c ar.c dump.c main.c"
    (cd $U/cc && $CC -o $W/cc2 $S && $W/cc2 -o $W/cc3 $S && $W/cc3 -o $W/cc4 $S) || { echo "self: build failed"; r=1; continue; }
    if cmp -s $W/cc2 $W/cc3 && cmp -s $W/cc3 $W/cc4; then echo "self: stages 2, 3 and 4 are identical"; else echo "self: stages differ"; r=1; fi
    CC=$W/cc3 sh $HERE/run.sh $ROOT | tail -1 ;;
ldfeat)
    for f in common1 common2; do $G -fcommon -fPIC -c $HERE/ld/$f.c -o $W/$f.o || r=1; done
    readelf -rW $W/common1.o | grep -q GOTPCREL || echo "ldfeat: (gcc made no GOT relocations)"
    $G -o $W/ld-gnu $W/common1.o $W/common2.o && $W/ld-gnu > $W/ld-gnu.out
    $ROOT/bin/ld -o $W/ld-ours $O/user/crt/crt0.o $W/common1.o $W/common2.o $O/user/libk36c.a && $W/ld-ours > $W/ld-ours.out
    if cmp -s $W/ld-gnu.out $W/ld-ours.out && [ -s $W/ld-ours.out ]; then echo "ldfeat: same as GNU ld: $(tr '\n' ';' < $W/ld-ours.out)"
    else echo "ldfeat: DIFFERENT"; cat $W/ld-gnu.out $W/ld-ours.out; r=1; fi ;;
stress)
    python3 - "$W" <<'PY'
import sys
w = sys.argv[1]
def put(name, text): open('%s/%s.c' % (w, name), 'w').write(text)
put('sum', 'int main(void) { int x = 1; long s = ' + ' + '.join(['x'] * 200000) + '; return s == 200000 ? 0 : 1; }\n')
put('elseif', 'int f(int v) {\n    if (v == 0) return 0;\n' + ''.join('    else if (v == %d) return %d;\n' % (i, 2 * i) for i in range(1, 30000)) +
    '    else return -1;\n}\nint main(void) { return f(29999) == 59998 && f(-5) == -1 ? 0 : 1; }\n')
put('localinit', 'int main(void) { int a[] = {' + ','.join(str(i % 7) for i in range(100000)) +
    '}; long s = 0; for (int i = 0; i < 100000; i++) s += a[i]; return s == %d ? 0 : 1; }\n' % sum(i % 7 for i in range(100000)))
put('funcs', ''.join('static int f%d(int x) { return x + %d; }\n' % (i, i) for i in range(2000)) +
    'int main(void) { int s = 0;\n' + ''.join('    s += f%d(1);\n' % i for i in range(2000)) + '    return s == %d ? 0 : 1; }\n' % sum(i + 1 for i in range(2000)))
put('parens', 'int main(void) { return ' + '(' * 5000 + '0' + ')' * 5000 + '; }\n')
put('blocks', 'int main(void) { int x = 0; ' + '{ x++; ' * 5000 + '}' * 5000 + ' return 0; }\n')
PY
    for t in sum elseif localinit funcs; do
        if $CC -o $W/$t $W/$t.c && $W/$t; then echo "stress $t: ok"; else echo "stress $t: FAILED"; r=1; fi
    done
    for t in parens blocks; do
        $CC -o $W/$t $W/$t.c > $W/msg 2>&1
        if [ $? = 1 ] && grep -q 'nested too deeply' $W/msg; then echo "stress $t: clean error"; else echo "stress $t: FAILED"; r=1; fi
    done ;;
esac; done
rm -rf $W
exit $r
