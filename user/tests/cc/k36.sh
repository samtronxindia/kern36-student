#!/bin/sh
# k36.sh - the compiler checks that run inside kern36, as an ordinary user:
#   sh /tests/cc/k36.sh [quick]
# Writes files with the shell, compiles them, runs them; compiles the examples; checks
# error messages, a missing file and running out of memory; compiles the kern36 shell
# (~5000 lines) and runs the shell test suite with it; compiles the compiler itself
# (~12500 lines) and checks the result; runs the test suite. Prints timings.
T=/tests/cc
W=${TMPDIR:-/tmp}/k36cc.$$
mkdir -p $W && cd $W || exit 1
failures=0
now() { date +%s; }
step() { echo; echo "=== $*"; STEP_START=$(now); }
took() { echo "--- $1: $(( $(now) - STEP_START )) s"; }
check() { if [ "$1" = "$2" ]; then echo "ok: $3"; else echo "FAILED: $3 (got '$1', expected '$2')"; failures=$((failures + 1)); fi; }

echo "user: $(whoami)  uid: $(id -u)  dir: $W"

step "write a program with the shell, compile it, run it"
cat > hello.c <<'X'
#include <stdio.h>
int main(int argc, char **argv) {
    printf("hello from %s with %d argument(s)\n", argv[0], argc - 1);
    return 3;
}
X
cc hello.c -o hello
check $? 0 "cc hello.c"
./hello one two
check $? 3 "exit status of hello"
took "hello"

step "compile with -v (time per phase)"
cc -v -o hello2 hello.c
./hello2 | grep -q hello
check $? 0 "hello2 runs"

step "separate compilation, -c, -S, assembler and linker by hand, ar, nm, size"
cat > lib1.c <<'X'
int twice(int x) { return 2 * x; }
X
cat > lib2.c <<'X'
int square(int x) { return x * x; }
X
cat > main.c <<'X'
#include <stdio.h>
int twice(int); int square(int);
int main(void) { printf("%d\n", twice(square(7))); return 0; }
X
cc -c lib1.c && cc -S lib2.c && as -o lib2.o lib2.s && ar rcs libmy.a lib1.o lib2.o && ar t libmy.a
check "$(ar t libmy.a | wc -l | tr -d ' ')" 2 "ar t"
cc -c main.c && ld -o prog /usr/lib/crt0.o main.o -L. -lmy /usr/lib/libk36c.a
check "$(./prog)" 98 "hand-linked program"
nm lib1.o
size prog
cc -o prog2 main.c -L. -lmy
check "$(./prog2)" 98 "cc with -L -l"
took "separate compilation"

step "the examples in /usr/share/examples"
for f in /usr/share/examples/*.c; do
    n=$(basename $f .c)
    s=$(now)
    cc -Wall -o $n $f
    check $? 0 "cc $n.c ($(( $(now) - s )) s)"
done
./hello
./list 5 3 9 1
./sieve 100000
./structs
./float
./pipe
printf 'echo hi there\nls /usr/share/examples\nexit\n' | ./tinysh
took "examples"

step "error messages"
cat > bad.c <<'X'
#include <stdio.h>
int main(void) {
    int x = 5
    printf("%d\n", y);
    return x +;
}
X
cc bad.c -o bad
check $? 1 "cc bad.c fails"
step "missing file"
cc nosuch.c -o nosuch
check $? 1 "cc nosuch.c fails"
step "a 16384-term expression made by macros, a 2000-branch else-if chain"
{
    echo '#define T0 x + x'
    i=1
    while [ $i -le 13 ]; do echo "#define T$i T$((i - 1)) + T$((i - 1))"; i=$((i + 1)); done
    echo 'int main(void) { int x = 1; return T13 == 16384 ? 0 : 1; }'
} > deep.c
{
    echo 'int f(int v) {'
    echo '    if (v == 0) return 0;'
    i=1
    while [ $i -lt 2000 ]; do echo "    else if (v == $i) return $i;"; i=$((i + 1)); done
    echo '    return -1;'
    echo '}'
    echo 'int main(void) { return f(1999) == 1999 ? 0 : 1; }'
} > chain.c
cc -v -o deep deep.c && ./deep
check $? 0 "deep expression"
cc -v -o chain chain.c && ./chain
check $? 0 "else-if chain"

step "running out of memory (a macro that expands to 2^26 tokens)"
{
    echo '#define A0 x x'
    i=1
    while [ $i -le 26 ]; do echo "#define A$i A$((i - 1)) A$((i - 1))"; i=$((i + 1)); done
    echo 'int x = A26;'
} > bomb.c
cc -c bomb.c
check $? 1 "cc bomb.c fails cleanly"
free

if [ "$1" != quick ]; then
step "compile the kern36 shell (sh + libk36util sources) and run the shell tests with it"
cp -r $T/src/sh $T/src/lib $T/src/shtests .
wc -l sh/*.c lib/*.c | tail -1
mkdir libobj && (cd libobj && cc -c -I../lib ../lib/*.c) && ar rcs libk36util.a libobj/*.o
check $? 0 "libk36util.a built with cc -c and ar"
cc -v -Ilib -o mysh sh/*.c libk36util.a
check $? 0 "cc of the shell"
ls -l mysh
PATH=/bin:/sbin LC_ALL=C ./mysh shtests/run_sh_tests.sh $W/mysh shtests/sh > shtests.log 2>&1
tail -1 shtests.log
took "shell"

step "the compiler compiles itself"
cp -r $T/src/cc .
wc -l cc/*.c cc/*.h | tail -1
cc -v -o cc1 cc/util.c cc/lex.c cc/pp.c cc/type.c cc/parse.c cc/gen.c cc/as.c cc/ld.c cc/ar.c cc/dump.c cc/main.c
check $? 0 "stage 1: cc compiles cc"
./cc1 -o hello3 hello.c && ./hello3 > /dev/null
check $? 3 "stage-1 compiler works"
took "self-compilation"
fi

step "the compiler test suite"
if [ "$1" = quick ]; then QUICK=1 TESTS="t e abi" sh $T/run.sh /; else sh $T/run.sh /; fi
r=$?
check $r 0 "test suite"
took "test suite"

cd /
rm -rf $W
echo
echo "k36.sh: $failures failure(s)"
[ $failures = 0 ]
