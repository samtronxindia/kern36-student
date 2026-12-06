#!/bin/sh
# suite.sh MAKE CC [KIND] - the make checks. Runs unchanged on the Linux host and inside kern36.
#   MAKE  the make to test           CC  a C compiler that works with plain "CC -c x.c", "CC -o p x.o y.o"
#   KIND  pdp (default: the strict checks for pdpmake) or ref (a reference make such as GNU make:
#         the checks whose behaviour is not standard are skipped)
# Prints "PASS name", "FAIL name ..." or "SKIP name"; the last line is "TOTAL pass=N fail=N skip=N".
MAKE=$1
CCBIN=$2
KIND=${3:-pdp}
W=${TMPDIR:-/tmp}/mktest.$$
mkdir -p $W || exit 1
cd $W || exit 1
pass=0; fail=0; skip=0
ok()   { echo "PASS $1"; pass=$((pass + 1)); }
bad()  { echo "FAIL $1 ${2:+($2)}"; fail=$((fail + 1)); }
skp()  { echo "SKIP $1"; skip=$((skip + 1)); }
# check NAME GOT WANT
eq()   { if [ "$2" = "$3" ]; then ok "$1"; else bad "$1" "got '$2', want '$3'"; fi; }
CC=$CCBIN; export CC
mk()   { $MAKE "$@"; }
# a fresh, empty directory for each group of checks
fresh() { cd $W; d=$W/$1; mkdir $d && cd $d; }
# sane exit status: 1..127 (not 0, not killed by a signal)
sane() { [ "$1" -ge 1 ] && [ "$1" -le 127 ]; }
tick() { sleep 1; }

# ---------------------------------------------------------------- the C project
fresh proj
cat > util.h <<'X'
int add(int a, int b);
X
cat > util.c <<'X'
#include "util.h"
int add(int a, int b) { return a + b; }
X
cat > main.c <<'X'
#include <stdio.h>
#include "util.h"
int main(void) { printf("sum=%d\n", add(2, 3)); return 0; }
X
cat > Makefile <<'X'
OBJS = main.o util.o
PROG = demo
all: $(PROG)
$(PROG): $(OBJS)
	echo link >> log
	$(CC) -o $(PROG) $(OBJS)
main.o: main.c util.h
	echo cc-main >> log
	$(CC) -c main.c
util.o: util.c util.h
	echo cc-util >> log
	$(CC) -c util.c
clean:
	rm -f $(OBJS) $(PROG) log
.PHONY: all clean
X
mk > out.txt 2> err.txt; rc=$?
eq "proj: first build exits 0" $rc 0
eq "proj: program prints sum=5" "$(./demo)" "sum=5"
eq "proj: build order" "$(cat log | tr '\n' ' ')" "cc-main cc-util link "
mk > out2.txt 2>&1; rc=$?
eq "proj: second make exits 0" $rc 0
if grep -q -i -E "nothing to be done|up to date" out2.txt; then ok "proj: second make says up to date"; else bad "proj: second make says up to date" "$(cat out2.txt)"; fi
eq "proj: second make rebuilt nothing" "$(cat log | wc -l | tr -d ' ')" 3
tick; touch util.c; mk > /dev/null 2>&1
eq "proj: touch util.c rebuilds util.o and link only" "$(tail -n 2 log | tr '\n' ' ')" "cc-util link "
eq "proj: ... and nothing else" "$(cat log | wc -l | tr -d ' ')" 5
tick; touch util.h; mk > /dev/null 2>&1
eq "proj: touch util.h rebuilds both objects" "$(tail -n 3 log | tr '\n' ' ')" "cc-main cc-util link "
eq "proj: still prints sum=5" "$(./demo)" "sum=5"
tick; touch main.c; mk -n > dry.txt 2>&1
eq "proj: -n runs nothing" "$(cat log | wc -l | tr -d ' ')" 8
if grep -q "cc-main" dry.txt; then ok "proj: -n prints the recipes"; else bad "proj: -n prints the recipes" "$(cat dry.txt)"; fi
mk clean > /dev/null 2>&1; rc=$?
eq "proj: make clean exits 0" $rc 0
if [ ! -e demo ] && [ ! -e main.o ] && [ ! -e util.o ]; then ok "proj: clean removed the products"; else bad "proj: clean removed the products"; fi
mk main.o > /dev/null 2>&1
if [ -e main.o ] && [ ! -e util.o ] && [ ! -e demo ]; then ok "proj: a target on the command line builds only that"; else bad "proj: a target on the command line"; fi
mk > /dev/null 2>&1; eq "proj: rebuild after clean runs" "$(./demo)" "sum=5"

# ---------------------------------------------------------------- -f, -C, VAR=value
fresh opts
cat > other.mk <<'X'
MSG = default
all:
	@echo "msg=$(MSG)"
X
mk -f other.mk > out.txt 2>&1; eq "-f FILE" "$(cat out.txt)" "msg=default"
mk -f other.mk MSG=cmdline > out.txt 2>&1; eq "VAR=value on the command line wins" "$(cat out.txt)" "msg=cmdline"
MSG=fromenv mk -f other.mk > out.txt 2>&1; eq "a Makefile variable beats the environment" "$(cat out.txt)" "msg=default"
MSG=fromenv mk -e -f other.mk > out.txt 2>&1; eq "-e: the environment beats the Makefile" "$(cat out.txt)" "msg=fromenv"
mkdir sub
cp other.mk sub/Makefile
mk -C sub > out.txt 2>&1; rc=$?
if [ $rc -eq 0 ] && grep -q "msg=default" out.txt; then ok "-C DIR runs the Makefile in DIR"; else bad "-C DIR" "rc=$rc $(cat out.txt)"; fi
mk -s -f other.mk > out.txt 2>&1; eq "-s: recipes are not echoed" "$(cat out.txt)" "msg=default"
mk -f other.mk > out.txt 2>&1
printf 'all:\n\techo shown\n' > echo.mk
mk -f echo.mk > out.txt 2>&1
eq "recipes are echoed by default" "$(cat out.txt)" "echo shown
shown"
eq "-f missing file: exit status" "$(mk -f nosuch.mk > /dev/null 2>&1; echo $?)" "2"

# ---------------------------------------------------------------- automatic variables, suffix rules
fresh auto
echo one > a.in; echo two > b.in
cat > Makefile <<'X'
all: both.out
both.out: a.in b.in
	echo "at=$@ first=$< all=$^" > both.out
	echo "q=$?" >> both.out
	echo "star=$(@:.out=)" >> both.out
X
mk > /dev/null 2>&1; rc=$?
eq "auto: exit status" $rc 0
eq "auto: \$@ \$< \$^" "$(head -n 1 both.out)" "at=both.out first=a.in all=a.in b.in"
eq "auto: \$? lists the newer prerequisites" "$(head -n 2 both.out | tail -n 1)" "q=a.in b.in"
eq "auto: substitution reference" "$(head -n 3 both.out | tail -n 1)" "star=both"
fresh suffix
cat > hello.c <<'X'
#include <stdio.h>
int main(void) { puts("suffix ok"); return 0; }
X
cat > Makefile <<'X'
.SUFFIXES: .c .o
.c.o:
	echo "compiling $< into $@ (stem $*)" >> log
	$(CC) -c $<
hello: hello.o
	$(CC) -o hello hello.o
X
mk > /dev/null 2>&1; rc=$?
eq "suffix: exit status" $rc 0
eq "suffix: .c.o rule compiled it" "$(cat log)" "compiling hello.c into hello.o (stem hello)"
eq "suffix: program runs" "$(./hello)" "suffix ok"
mk > out.txt 2>&1
eq "suffix: second run does nothing" "$(cat log | wc -l | tr -d ' ')" 1
cat > Makefile <<'X'
.SUFFIXES: .c .o
CFLAGS = -DWHO=1
.c.o:
	echo cc >> log
	$(CC) $(CFLAGS) -c $<
hello: hello.o
	$(CC) -o $@ hello.o
X
tick; touch hello.c; mk > /dev/null 2>&1
eq "suffix: touching the source rebuilds via the inference rule" "$(cat log | wc -l | tr -d ' ')" 2

# ---------------------------------------------------------------- .PHONY, clean, macros
fresh phony
cat > Makefile <<'X'
.PHONY: clean all
all: file.txt
file.txt:
	echo made >> count; echo x > file.txt
clean:
	rm -f file.txt count
	echo cleaned
X
echo "this file is called clean" > clean
mk -s clean > out.txt 2>&1
eq ".PHONY: a file called clean does not stop make clean" "$(cat out.txt)" "cleaned"
mk > /dev/null 2>&1; mk > /dev/null 2>&1
eq "phony: a real target is built once" "$(wc -l < count | tr -d ' ')" 1
mk clean > /dev/null 2>&1; mk clean > /dev/null 2>&1; eq "phony: clean twice, exit 0" $? 0
cat > Makefile <<'X'
A = 1
B = $(A)2
C := $(A)3
A = 9
D = $(B:2=x)
all:
	echo "$(A) $(B) $(C) $(D)"
X
mk -s > out.txt 2>&1; eq "macros: recursive, immediate (:=) and substitution" "$(cat out.txt)" "9 92 13 9x"
cat > Makefile <<'X'
all: ; @echo "$$HOME_X-$(WHAT)"
WHAT ?= dflt
X
HOME_X=envval mk > out.txt 2>&1; eq "macros: \$\$ passes a dollar to the shell; ?=" "$(cat out.txt)" "envval-dflt"

# ---------------------------------------------------------------- failing recipes
fresh fail
cat > Makefile <<'X'
all: a b
a:
	echo run-a >> log
	false
	echo not-reached >> log
b:
	echo run-b >> log
ign:
	-false
	echo after-ignored >> log
ign2:
	false; echo same-line-continues >> log
X
mk > out.txt 2> err.txt; rc=$?
if sane $rc; then ok "fail: failing recipe gives a non-zero exit"; else bad "fail: failing recipe gives a non-zero exit" "rc=$rc"; fi
eq "fail: make stops (b and the rest not run)" "$(cat log | tr '\n' ' ')" "run-a "
if [ -s err.txt ] || [ -s out.txt ]; then ok "fail: an error message is printed"; else bad "fail: an error message is printed"; fi
rm -f log
mk -k > out.txt 2> err.txt; rc=$?
if sane $rc; then ok "fail: -k still exits non-zero"; else bad "fail: -k still exits non-zero" "rc=$rc"; fi
eq "fail: -k goes on with the independent target" "$(cat log | tr '\n' ' ')" "run-a run-b "
rm -f log
mk ign > /dev/null 2>&1; rc=$?
eq "fail: leading - ignores the error (exit status)" $rc 0
eq "fail: leading - ignores the error (next command runs)" "$(cat log)" "after-ignored"
rm -f log
mk -i a > /dev/null 2>&1; rc=$?
eq "fail: -i ignores errors (exit status)" $rc 0
rm -f log
mk ign2 > /dev/null 2>&1; rc=$?
eq "fail: one recipe line is one shell" "$(cat log)" "same-line-continues"
cat > Makefile <<'X'
all:
	exit 7
X
mk > /dev/null 2>&1; rc=$?
if sane $rc; then ok "fail: exit 7 in a recipe gives non-zero"; else bad "fail: exit 7" "rc=$rc"; fi
cat > Makefile <<'X'
all:
	/nonexistent/command
X
mk > /dev/null 2>&1; rc=$?
if sane $rc; then ok "fail: command not found gives non-zero"; else bad "fail: command not found" "rc=$rc"; fi
cat > Makefile <<'X'
all: x.o
x.o: x.c
	false
X
echo > x.c; mk > /dev/null 2>&1; rc=$?
if sane $rc; then ok "fail: a failing rule for an existing prerequisite"; else bad "fail: failing rule" "rc=$rc"; fi

# ---------------------------------------------------------------- -q
fresh quest
cat > Makefile <<'X'
t: s
	echo built >> log; touch t
s:
	echo > s
X
echo > s; tick; touch s
mk -q > /dev/null 2>&1; rc=$?
if sane $rc; then ok "-q: out of date gives non-zero"; else bad "-q out of date" "rc=$rc"; fi
tick; mk > /dev/null 2>&1; tick
mk -q > /dev/null 2>&1; eq "-q: up to date gives 0" $? 0

# ---------------------------------------------------------------- bad input
fresh bad
mk > out.txt 2> err.txt; rc=$?
if sane $rc && [ -s err.txt ]; then ok "no Makefile: message and non-zero exit"; else bad "no Makefile" "rc=$rc"; fi
cat > Makefile <<'X'
all:
	echo hi
X
mk nosuchtarget > out.txt 2> err.txt; rc=$?
if sane $rc && [ -s err.txt ]; then ok "missing target: message and non-zero exit"; else bad "missing target" "rc=$rc"; fi
cat > Makefile <<'X'
this line is not a rule or a macro
all:
	echo hi
X
mk > out.txt 2> err.txt; rc=$?
if sane $rc && [ -s err.txt ]; then ok "syntax error: message and non-zero exit"; else bad "syntax error" "rc=$rc"; fi
cat > Makefile <<'X'
	echo recipe line before any rule
all:
	echo hi
X
mk > out.txt 2> err.txt; rc=$?
if sane $rc && [ -s err.txt ]; then ok "recipe before any target: message and non-zero exit"; else bad "recipe before target" "rc=$rc"; fi
cat > Makefile <<'X'
a: b
	echo a
b: c
	echo b
c: a
	echo c
X
if [ $KIND = pdp ]; then
  mk > out.txt 2> err.txt; rc=$?
  if sane $rc && [ -s err.txt ]; then ok "dependency cycle: message and non-zero exit"; else bad "dependency cycle" "rc=$rc $(cat err.txt)"; fi
else skp "dependency cycle (a reference make only warns)"; fi
cat > Makefile <<'X'
all:
	echo hi
X
mk -Z > out.txt 2> err.txt; rc=$?
if sane $rc && [ -s err.txt ]; then ok "unknown option -Z: message and non-zero exit"; else bad "unknown option" "rc=$rc"; fi
mk -f > out.txt 2> err.txt; rc=$?
if sane $rc && [ -s err.txt ]; then ok "-f without argument: message and non-zero exit"; else bad "-f without argument" "rc=$rc"; fi
mk -C /nonexistent/dir > out.txt 2> err.txt; rc=$?
if sane $rc && [ -s err.txt ]; then ok "-C to a missing directory: message and non-zero exit"; else bad "-C missing dir" "rc=$rc"; fi
printf 'all:\n\techo no newline at the end' > Makefile
mk -s > out.txt 2> err.txt; rc=$?
eq "no newline at the end of the Makefile" "$rc:$(cat out.txt)" "0:no newline at the end"
: > Makefile
mk > out.txt 2> err.txt; rc=$?
if sane $rc; then ok "empty Makefile: no target, non-zero"; else bad "empty Makefile" "rc=$rc"; fi
cat > Makefile <<'X'
all: missing.c
	echo hi
X
mk > out.txt 2> err.txt; rc=$?
if sane $rc && [ -s err.txt ]; then ok "missing prerequisite with no rule: message and non-zero exit"; else bad "missing prerequisite" "rc=$rc"; fi

# ---------------------------------------------------------------- includes, comments, continuation, wildcards
fresh misc
cat > inc.mk <<'X'
FROM_INC = yes
X
cat > Makefile <<'X'
# a comment
include inc.mk
LONG = one \
   two \
   three
all: # trailing comment
	@echo $(FROM_INC) $(LONG)
X
mk -s > out.txt 2>&1; eq "include, comments, line continuation" "$(cat out.txt)" "yes one two three"
cat > Makefile <<'X'
-include nothere.mk
all:
	echo ok
X
mk -s > out.txt 2>&1; eq "-include of a missing file is silent" "$(cat out.txt)" "ok"
cat > Makefile <<'X'
include nothere.mk
all:
	echo ok
X
mk -s > out.txt 2> err.txt; rc=$?
if sane $rc && [ -s err.txt ]; then ok "include of a missing file is an error"; else bad "include of missing file" "rc=$rc"; fi
fresh wild
echo 1 > a.txt; echo 2 > b.txt; echo 3 > c.dat
cat > Makefile <<'X'
all: a.txt b.txt c.dat
	echo "$^" > list
.PHONY: all
X
mk -s > /dev/null 2>&1; eq "explicit prerequisites" "$(cat list)" "a.txt b.txt c.dat"
cat > Makefile <<'X'
all: *.txt
	echo "$^" > list
X
if [ $KIND = pdp ]; then
  mk -s > /dev/null 2>&1; eq "wildcard prerequisite *.txt (pdpmake extension)" "$(cat list)" "a.txt b.txt"
else skp "wildcard prerequisite"; fi
cat > Makefile <<'X'
all: x y
	echo done
x y:
	echo "build $@"
X
mk -s > out.txt 2>&1; eq "one rule for two targets" "$(cat out.txt | tr '\n' ' ')" "build x build y done "
cat > Makefile <<'X'
all: t
	echo "done"
t:
	echo "m1"
t: u
u:
	echo "u"
X
mk -s > out.txt 2>&1; eq "a second dependency line adds prerequisites" "$(cat out.txt | tr '\n' ' ')" "u m1 done "
cat > Makefile <<'X'
all:
	echo "start"
	sleep 0
	echo "end"
X
mk -s > out.txt 2>&1; eq "several recipe lines, each its own shell" "$(cat out.txt | tr '\n' ' ')" "start end "
cat > Makefile <<'X'
all:
	cd /tmp && pwd
	pwd | grep -q mktest && echo cwd-kept
	echo $$PPID_TEST | wc -c
X
mk -s > out.txt 2>&1; eq "cd in one recipe line does not leak into the next" "$(head -n 2 out.txt | tr '\n' ' ')" "/tmp cwd-kept "
cat > Makefile <<'X'
all:
	echo "MAKEFLAGS ok" ; test -n "$(MAKE)" && echo "MAKE set"
X
mk -s > out.txt 2>&1; eq "\$(MAKE) is set" "$(tail -n 1 out.txt)" "MAKE set"
cat > Makefile <<'X'
all:
	$(MAKE) -f sub.mk
X
cat > sub.mk <<'X'
all:
	echo recursive
X
mk -s > out.txt 2>&1; eq "recursive \$(MAKE)" "$(tail -n 1 out.txt)" "recursive"
cat > Makefile <<'X'
SHELL_OUT != echo from-shell
all:
	echo "$(SHELL_OUT)"
X
if [ $KIND = pdp ]; then
  mk -s > out.txt 2>&1; eq "VAR != command (uses popen)" "$(cat out.txt)" "from-shell"
else skp "VAR != command"; fi

# ---------------------------------------------------------------- a few hundred targets
fresh big
N=400
{
  printf 'all: t%d\n' $N
  i=1
  while [ $i -le $N ]; do
    if [ $i -eq 1 ]; then printf 't1:\n'; else printf 't%d: t%d\n' $i $((i - 1)); fi
    printf '\t@echo t%d >> order; touch t%d\n' $i $i
    i=$((i + 1))
  done
  printf 'clean:\n\trm -f t[0-9]* order\n.PHONY: all clean\n'
} > Makefile
mk -s > out.txt 2>&1; rc=$?
eq "big: 400-target chain exits 0" $rc 0
eq "big: 400 targets built" "$(wc -l < order | tr -d ' ')" 400
eq "big: built in dependency order" "$(head -n 1 order),$(head -n 200 order | tail -n 1),$(tail -n 1 order)" "t1,t200,t400"
mk > out2.txt 2>&1; eq "big: second run does nothing" "$(wc -l < order | tr -d ' ')" 400
tick; touch t200; mk -s > /dev/null 2>&1
eq "big: touching t200 rebuilds t201..t400 only" "$(wc -l < order | tr -d ' ')" 600
{
  printf 'all:'
  i=1; while [ $i -le 300 ]; do printf ' w%d' $i; i=$((i + 1)); done
  printf '\n'
  i=1; while [ $i -le 300 ]; do printf 'w%d:\n\t@echo w%d >> wide\n' $i $i; i=$((i + 1)); done
} > Makefile
mk -s > out.txt 2>&1; rc=$?
eq "big: 300 independent targets" "$rc:$(wc -l < wide | tr -d ' ')" "0:300"
rm -f order t[0-9]*
mk clean > /dev/null 2>&1

cd $W/..
rm -rf $W
echo "TOTAL pass=$pass fail=$fail skip=$skip"
[ $fail -eq 0 ]
