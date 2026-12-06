#!/bin/sh
# cases.sh - functional checks of awk. Runs unchanged on the Linux host and inside kern36:
#     sh cases.sh AWK [REFAWK]
# AWK is the awk under test. REFAWK (optional, host only) is another awk: every case marked
# "both" is run with it too, and its output must match the same expected text, which shows
# the expected results are what awk is supposed to print and not just what this one prints.
# Prints one PASS/FAIL line per check and "cases: N passed, M failed"; exits 1 on a failure.
AWK=${1:?usage: sh cases.sh AWK [REFAWK]}
REF=${2:-}
W=${TMPDIR:-/tmp}/awkcases.$$
rm -rf "$W"
mkdir -p "$W" || exit 1
cd "$W" || exit 1
pass=0
fail=0

ok() { pass=$((pass + 1)); echo "PASS $1"; }
bad() { fail=$((fail + 1)); echo "FAIL $1"; }

# check NAME WHO 'COMMANDS' <<'EOF' ... EOF
# Runs COMMANDS (with $AWK set) in the work directory, stdout and stderr together, and
# compares them with the here-document. WHO is "both" (also checked with REFAWK) or "self".
check() {
    name=$1 who=$2 cmd=$3
    cat > "$W/expected"
    ( eval "$cmd" ) > "$W/got" 2>&1 < /dev/null
    if cmp -s "$W/expected" "$W/got"; then ok "$name"; else
        bad "$name"
        echo "--- expected"; cat "$W/expected"; echo "--- got"; cat "$W/got"; echo "---"
    fi
    if [ -n "$REF" ] && [ "$who" = both ]; then
        ( AWK=$REF; eval "$cmd" ) > "$W/gotref" 2>&1 < /dev/null
        if cmp -s "$W/expected" "$W/gotref"; then ok "$name (host awk agrees)"; else
            bad "$name (host awk agrees)"
            echo "--- host awk got"; cat "$W/gotref"; echo "---"
        fi
    fi
}

# ---- data -------------------------------------------------------------------------------
cat > emp.data <<'EOF'
Beth	4.00	0
Dan	3.75	0
Kathy	4.00	10
Mark	5.00	20
Mary	5.50	22
Susie	4.25	18
EOF
printf 'a:b:c\nd::f\n\ng:h\n' > colon.txt
printf 'one,two, three\nfour,,six\n' > comma.txt
printf '  lead   and   trail  \n' > spaces.txt
printf 'x 1\ny 2\n' > f1.txt
printf 'z 3\n' > f2.txt
printf 'START\nin1\nEND\nout\nSTART\nin2\nEND\n' > range.txt
printf 'apple\nbanana\ncherry\ndate\n' > fruit.txt
printf 'BEGIN { n = 0 }\n{ n += $3 }\nEND { print "total", n }\n' > prog.awk
printf 'function sq(x) { return x * x }\n' > lib.awk
printf 'BEGIN { print sq(7) }\n' > main.awk

# ---- fields -----------------------------------------------------------------------------
check fields-default both '$AWK "{ print \$1, NF }" emp.data' <<'EOF'
Beth 3
Dan 3
Kathy 3
Mark 3
Mary 3
Susie 3
EOF
check fields-blanks both '$AWK "{ print NF \":\" \$1 \":\" \$2 }" spaces.txt' <<'EOF'
3:lead:and
EOF
check fields-F-colon both '$AWK -F: "{ print NF, \$2 \"|\" }" colon.txt' <<'EOF'
3 b|
3 |
0 |
2 h|
EOF
check fields-F-comma both '$AWK -F, "{ print \$3 \"|\" NF }" comma.txt' <<'EOF'
 three|3
six|3
EOF
check fields-F-regex both 'printf "a1b22c333d\n" | $AWK -F "[0-9]+" "{ print \$1 \$2 \$3 \$4, NF }"' <<'EOF'
abcd 4
EOF
check fields-F-tab both '$AWK -F "\t" "\$3 > 15 { print \$1 }" emp.data' <<'EOF'
Mark
Mary
Susie
EOF
check fields-FS-in-BEGIN both '$AWK "BEGIN { FS = \":\" } { print \$NF }" colon.txt' <<'EOF'
c
f

h
EOF
check fields-assign-rebuild both 'echo "a b c" | $AWK "{ \$2 = \"X\"; OFS = \"-\"; \$1 = \$1; print; print NF }"' <<'EOF'
a-X-c
3
EOF
check fields-NF-grow both 'echo "a b" | $AWK "{ \$5 = \"e\"; print; print NF }"' <<'EOF'
a b   e
5
EOF

# ---- patterns, ranges, BEGIN/END --------------------------------------------------------
check pattern-expr both '$AWK "\$2 * \$3 > 50 { printf \"%s %.2f\\n\", \$1, \$2 * \$3 }" emp.data' <<'EOF'
Mark 100.00
Mary 121.00
Susie 76.50
EOF
check pattern-regex both '$AWK "/^M/" emp.data' <<'EOF'
Mark	5.00	20
Mary	5.50	22
EOF
check pattern-compound both '$AWK "\$2 >= 4 && \$3 > 0 || \$1 == \"Dan\" { print \$1 }" emp.data' <<'EOF'
Dan
Kathy
Mark
Mary
Susie
EOF
check pattern-range both '$AWK "/START/,/END/" range.txt' <<'EOF'
START
in1
END
START
in2
END
EOF
check pattern-range-NR both '$AWK "NR == 2, NR == 3 { print NR \": \" \$0 }" fruit.txt' <<'EOF'
2: banana
3: cherry
EOF
check begin-end both '$AWK "BEGIN { print \"start\" } END { print NR, \"lines\" }" emp.data' <<'EOF'
start
6 lines
EOF
check begin-only both '$AWK "BEGIN { print 1 + 2 }"' <<'EOF'
3
EOF
check end-keeps-last both '$AWK "END { print \$1 }" emp.data' <<'EOF'
Susie
EOF
check next-exit both '$AWK "NR == 2 { next } NR == 4 { exit } { print }" fruit.txt' <<'EOF'
apple
cherry
EOF
check exit-status both '$AWK "BEGIN { exit 3 }"; echo "rc=$?"' <<'EOF'
rc=3
EOF

# ---- arrays -----------------------------------------------------------------------------
check array-sum both '$AWK "{ pay[\$2] += \$3 } END { for (k in pay) print k, pay[k] | \"sort\" }" emp.data' <<'EOF'
3.75 0
4.00 10
4.25 18
5.00 20
5.50 22
EOF
check array-in-delete both '$AWK "BEGIN { a[\"x\"] = 1; a[\"y\"] = 2; delete a[\"x\"]; print (\"x\" in a), (\"y\" in a); n = 0; for (k in a) n++; print n }"' <<'EOF'
0 1
1
EOF
check array-multi both '$AWK "BEGIN { a[1, 2] = 3; for (k in a) { split(k, p, SUBSEP); print p[1], p[2], a[k] }; print ((1, 2) in a) }"' <<'EOF'
1 2 3
1
EOF
check array-reverse both '$AWK "{ line[NR] = \$0 } END { for (i = NR; i > 0; i--) print line[i] }" fruit.txt' <<'EOF'
date
cherry
banana
apple
EOF
check array-delete-all both '$AWK "BEGIN { a[1]; a[2]; delete a; n = 0; for (k in a) n++; print n }"' <<'EOF'
0
EOF

# ---- string functions -------------------------------------------------------------------
check str-length both '$AWK "{ print length(), length(\$1) }" fruit.txt' <<'EOF'
5 5
6 6
6 6
4 4
EOF
check str-substr both '$AWK "BEGIN { s = \"hello world\"; print substr(s, 7); print substr(s, 1, 5); print substr(s, 1, 1); print substr(s, 10, 100) \"|\"; print substr(s, 20) \"|\" }"' <<'EOF'
world
hello
h
ld|
|
EOF
check str-index both '$AWK "BEGIN { print index(\"banana\", \"nan\"), index(\"banana\", \"x\"), index(\"abc\", \"c\") }"' <<'EOF'
3 0 3
EOF
check str-substr-zero self '$AWK "BEGIN { print substr(\"hello\", 0, 2), index(\"\", \"\") }"' <<'EOF'
he 0
EOF
check str-split both '$AWK "BEGIN { n = split(\"a:b::c\", p, \":\"); print n, p[1], p[4]; n = split(\"  x  y \", q); print n, q[1] q[2]; n = split(\"a1b22c\", r, /[0-9]+/); print n, r[3] }"' <<'EOF'
4 a c
2 xy
3 c
EOF
check str-sub-gsub both '$AWK "BEGIN { s = \"aaa bbb aaa\"; n = gsub(/a+/, \"<&>\", s); print n, s; t = \"hello\"; sub(/l/, \"L\", t); print t; u = \"x.y.z\"; gsub(/\\./, \"\\\\&\", u); print u }"' <<'EOF'
2 <aaa> bbb <aaa>
heLlo
x&y&z
EOF
check str-gsub-field both 'echo "foo bar foo" | $AWK "{ gsub(/foo/, \"baz\"); print; print \$3 }"' <<'EOF'
baz bar baz
baz
EOF
check str-match both '$AWK "BEGIN { print match(\"foobar\", /o+b/), RSTART, RLENGTH; print match(\"abc\", /z/), RSTART, RLENGTH }"' <<'EOF'
2 2 3
0 0 -1
EOF
check str-sprintf both '$AWK "BEGIN { s = sprintf(\"[%5s|%-5s|%.2s|%c|%c]\", \"ab\", \"cd\", \"xyz\", 65, \"hello\"); print s }"' <<'EOF'
[   ab|cd   |xy|A|h]
EOF
check str-case both '$AWK "BEGIN { print toupper(\"Hello, World 1\"), tolower(\"ABC def\") }"' <<'EOF'
HELLO, WORLD 1 abc def
EOF
check str-concat-compare both '$AWK "BEGIN { x = \"10\"; y = 9; print (x < y), (x + 0 < y), (\"abc\" < \"abd\"), 1 \" \" 2 }"' <<'EOF'
1 0 1 1 2
EOF

# ---- numbers ----------------------------------------------------------------------------
check printf-formats both '$AWK "BEGIN { printf \"%d %i %s %f %e %x %X %o %g %%\\n\", 42.9, -7, \"str\", 3.14159, 12345.678, 255, 255, 8, 0.0001 }"' <<'EOF'
42 -7 str 3.141590 1.234568e+04 ff FF 10 0.0001 %
EOF
check printf-width both '$AWK "BEGIN { printf \"[%8.3f][%-8d][%08.2f][%+d][%5.1e]\\n\", 3.14159, 42, -3.14159, 5, 123456 }"' <<'EOF'
[   3.142][42      ][-0003.14][+5][1.2e+05]
EOF
check printf-star both '$AWK "BEGIN { printf \"[%*d][%-*s]\\n\", 5, 42, 4, \"ab\" }"' <<'EOF'
[   42][ab  ]
EOF
check arith both '$AWK "BEGIN { print 7 / 2, 7 % 3, -7 % 3, 2 ^ 10, 2 ^ 3, int(-3.7), int(3.7), 1e3, 0.1 + 0.2 }"' <<'EOF'
3.5 1 -1 1024 8 -3 3 1000 0.3
EOF
check arith-math both '$AWK "BEGIN { printf \"%.6f %.6f %.6f %.6f %.6f %.6f\\n\", sqrt(2), exp(1), log(10), sin(1), cos(1), atan2(1, 1) * 4 }"' <<'EOF'
1.414214 2.718282 2.302585 0.841471 0.540302 3.141593
EOF
check arith-incr both '$AWK "BEGIN { x = 5; y = x++ + ++x; print x, y; x += 2; x -= 1; x *= 3; x /= 2; x %= 7; x ^= 2; print x }"' <<'EOF'
7 12
25
EOF
check arith-starstar self '$AWK "BEGIN { x = 2; x **= 3; print 2 ** 3, x }"' <<'EOF'
8 8
EOF
check OFMT both '$AWK "BEGIN { OFMT = \"%.2f\"; x = 3.14159; print x; print x \"\"; print 17 }"' <<'EOF'
3.14
3.14159
17
EOF
check CONVFMT both '$AWK "BEGIN { CONVFMT = \"%.3f\"; x = 3.14159; y = x \"\"; print y; a[x] = 1; for (k in a) print k }"' <<'EOF'
3.142
3.142
EOF
check big-numbers both '$AWK "BEGIN { print 2^53, 2^53 + 1, 1.5e-7, 123456789012, -2^31 }"' <<'EOF'
9007199254740992 9007199254740992 1.5e-07 123456789012 -2147483648
EOF
check big-integral self '$AWK "BEGIN { print 1e30 }"' <<'EOF'
1.00000000000000001988462483866e+30
EOF
check number-strings self 'printf "0x1A\n 12abc\n.5\n1e2\n" | $AWK "{ print \$1 + 0 }"' <<'EOF'
0
12
0.5
100
EOF
check srand-rand self '$AWK "BEGIN { srand(42); a = rand(); srand(42); b = rand(); print (a == b), (a >= 0 && a < 1), srand(7) }"' <<'EOF'
1 1 42
EOF

# ---- regular expressions ----------------------------------------------------------------
check re-classes both '$AWK "/^[[:upper:]][[:lower:]]+\$/ { n++ } /[[:digit:]]/ { d++ } END { print n + 0, d }" emp.data fruit.txt' <<'EOF'
0 6
EOF
check re-classes2 both 'printf "Abc\nabc\nA1\n_x\n \n" | $AWK "/^[[:upper:]][[:lower:]]+\$/ { print \"U\", \$0 } /^[[:alnum:]]+\$/ { print \"N\", \$0 } /^[[:space:]]*\$/ { print \"S\" } /^[^a-zA-Z0-9]/ { print \"P\", \"[\" \$0 \"]\" }"' <<'EOF'
U Abc
N Abc
N abc
N A1
P [_x]
S
P [ ]
EOF
check re-alternation both '$AWK "/^(apple|date)\$/" fruit.txt' <<'EOF'
apple
date
EOF
check re-anchors both '$AWK "/an/ { a++ } /^b/ { b++ } /y\$/ { c++ } /^\$/ { e++ } END { print a, b, c, e + 0 }" fruit.txt' <<'EOF'
1 1 1 0
EOF
check re-repetition both 'printf "ac\nabc\nabbc\nabbbc\n" | $AWK "/^ab*c\$/ { s++ } /^ab+c\$/ { p++ } /^ab?c\$/ { q++ } /^ab{2}c\$/ { r++ } /^ab{1,2}c\$/ { t++ } END { print s, p, q, r, t }"' <<'EOF'
4 3 2 1 2
EOF
check re-dynamic both '$AWK -v re="^(b|c)" "\$0 ~ re { print }" fruit.txt' <<'EOF'
banana
cherry
EOF
check re-escape both 'printf "a.b\naxb\na+b\n" | $AWK "/a\\.b/ { print \"dot\", \$0 } /a\\+b/ { print \"plus\", \$0 }"' <<'EOF'
dot a.b
plus a+b
EOF
check re-not-match both '$AWK "\$1 !~ /a/ { print \$1 }" emp.data' <<'EOF'
Beth
Susie
EOF

# ---- I/O --------------------------------------------------------------------------------
check getline-file both '$AWK "BEGIN { while ((getline line < \"fruit.txt\") > 0) n++; print n, line; close(\"fruit.txt\"); getline line < \"fruit.txt\"; print line; print (getline x < \"/no/such/file\") }"' <<'EOF'
4 date
apple
-1
EOF
check getline-plain both '$AWK "NR == 1 { getline; print \"after getline:\", \$0, NR } END { print NR }" fruit.txt' <<'EOF'
after getline: banana 2
4
EOF
check getline-cmd both '$AWK "BEGIN { while ((\"echo one; echo two\" | getline l) > 0) print \"got\", l; \"echo a b c\" | getline; print NF, \$2 }"' <<'EOF'
got one
got two
3 b
EOF
check output-pipe both '$AWK "{ print \$1 | \"sort -r\" } END { close(\"sort -r\"); print \"done\" }" fruit.txt' <<'EOF'
date
cherry
banana
apple
done
EOF
check output-file both '$AWK "{ print \$1 > \"out.txt\" } END { close(\"out.txt\"); while ((getline l < \"out.txt\") > 0) n++; print n }" emp.data; cat out.txt | wc -l | tr -d " "' <<'EOF'
6
6
EOF
check output-append both 'echo first > app.txt; $AWK "BEGIN { print \"second\" >> \"app.txt\" }"; cat app.txt' <<'EOF'
first
second
EOF
check output-two-files both '$AWK "{ print > (\$2 > 4.5 ? \"hi.txt\" : \"lo.txt\") }" emp.data; wc -l < hi.txt | tr -d " "; wc -l < lo.txt | tr -d " "' <<'EOF'
2
4
EOF
check output-stderr both '$AWK "BEGIN { print \"to-err\" > \"/dev/stderr\"; print \"to-out\" }" 2>/dev/null' <<'EOF'
to-out
EOF
check system both '$AWK "BEGIN { r = system(\"echo from-sh; exit 4\"); print \"rc\", r; print system(\"true\") }"' <<'EOF'
from-sh
rc 4
0
EOF
check system-flush both '$AWK "BEGIN { printf \"before \"; system(\"echo middle\"); print \"after\" }"' <<'EOF'
before middle
after
EOF
check pipe-both-ways both '$AWK "BEGIN { print \"b\na\nc\" | \"sort > sorted.txt\"; close(\"sort > sorted.txt\"); while ((getline l < \"sorted.txt\") > 0) printf \"%s\", l; print \"\" }"' <<'EOF'
abc
EOF
check printf-to-pipe both '$AWK "BEGIN { for (i = 3; i >= 1; i--) printf \"%d\\n\", i | \"sort -n\" }"' <<'EOF'
1
2
3
EOF
check RS-paragraph both 'printf "a\nb\n\nc\nd\n\n\ne\n" | $AWK "BEGIN { RS = \"\" } { print NR \": \" \$1 \"-\" \$NF }"' <<'EOF'
1: a-b
2: c-d
3: e-e
EOF
check RS-char both 'printf "a;b;c" | $AWK "BEGIN { RS = \";\" } { print NR, \$0 }"' <<'EOF'
1 a
2 b
3 c
EOF
check ORS-OFS both '$AWK "BEGIN { OFS = \"-\"; ORS = \"|\" } { print \$1, \$2 } END { printf \"\\n\" }" f1.txt' <<'EOF'
x-1|y-2|
EOF

# ---- command line -----------------------------------------------------------------------
check v-assign both '$AWK -v n=5 -v s="a b" "BEGIN { print n * 2, s }"' <<'EOF'
10 a b
EOF
check v-escape both '$AWK -v s="x\\ty" "BEGIN { print s }"' <<'EOF'
x	y
EOF
check operand-assign both '$AWK "{ print v, \$1 }" v=1 f1.txt v=2 f2.txt' <<'EOF'
1 x
1 y
2 z
EOF
check f-progfile both '$AWK -f prog.awk emp.data' <<'EOF'
total 70
EOF
check f-two-progfiles both '$AWK -f lib.awk -f main.awk' <<'EOF'
49
EOF
check multi-files both '$AWK "{ print FILENAME, NR, FNR, NF }" f1.txt f2.txt' <<'EOF'
f1.txt 1 1 2
f1.txt 2 2 2
f2.txt 3 1 2
EOF
check FNR-NR-join both '$AWK "NR == FNR { a[\$1] = \$2; next } { print \$1, a[\$1] + 0 }" f1.txt f1.txt' <<'EOF'
x 1
y 2
EOF
check stdin-dash both 'echo piped | $AWK "{ print FILENAME \":\" \$0 }" f2.txt -' <<'EOF'
f2.txt:z 3
-:piped
EOF
check ARGV-ARGC both '$AWK "BEGIN { for (i = 1; i < ARGC; i++) print i, ARGV[i] }" a "b c" d' <<'EOF'
1 a
2 b c
3 d
EOF
check ENVIRON both 'K36VAR=hello $AWK "BEGIN { print ENVIRON[\"K36VAR\"] }"' <<'EOF'
hello
EOF
check functions both '$AWK "function fib(n) { return n < 2 ? n : fib(n - 1) + fib(n - 2) } function fill(a, n,   i) { for (i = 1; i <= n; i++) a[i] = i * i } BEGIN { print fib(20); fill(sq, 4); print sq[3] + sq[4] }"' <<'EOF'
6765
25
EOF
check control-flow both '$AWK "BEGIN { for (i = 0; i < 10; i++) { if (i == 2) continue; if (i == 5) break; s = s i }; while (j < 3) j++; do k++; while (k < 0); print s, j, k }"' <<'EOF'
0134 3 1
EOF
check uninitialized both '$AWK "BEGIN { print x + 0, \"[\" x \"]\", length(x) }"' <<'EOF'
0 [] 0
EOF
check version self '$AWK --version' <<'EOF'
awk version 20261106
EOF
check csv self 'printf "a,\"b,c\",d\n" | $AWK --csv "{ print NF, \$2 }"' <<'EOF'
3 b,c
EOF

# ---- errors (message on stderr, non-zero exit, no crash) --------------------------------
check err-syntax self '$AWK "BEGIN { print 1 " 2>err.txt; echo "rc=$?"; grep -c "syntax error" err.txt' <<'EOF'
rc=2
1
EOF
check err-syntax-garbage self '$AWK "{ print \$1 ))) }" emp.data 2>err.txt; echo "rc=$?"; grep -c "syntax error" err.txt' <<'EOF'
rc=2
1
EOF
check err-missing-file self '$AWK "{ print }" /no/such/file 2>err.txt; echo "rc=$?"; grep -c "can.t open file /no/such/file" err.txt' <<'EOF'
rc=2
1
EOF
check err-missing-file-after-good self '$AWK "{ print }" f2.txt /no/such/file 2>err.txt; echo "rc=$?"; grep -c "can.t open file" err.txt' <<'EOF'
z 3
rc=2
1
EOF
check err-missing-progfile self '$AWK -f /no/such/prog.awk 2>err.txt; echo "rc=$?"; grep -c "can.t open file /no/such/prog.awk" err.txt' <<'EOF'
rc=2
1
EOF
check err-no-program self '$AWK 2>err.txt; echo "rc=$?"; grep -c "usage" err.txt' <<'EOF'
rc=1
1
EOF
check err-bad-v self '$AWK -v 1x=3 "BEGIN { }" 2>err.txt; echo "rc=$?"; grep -c "invalid -v option" err.txt' <<'EOF'
rc=2
1
EOF
check err-unknown-option self '$AWK -z "BEGIN { print \"ran\" }" 2>err.txt; echo "rc=$?"; grep -c "unknown option -z" err.txt' <<'EOF'
ran
rc=0
1
EOF
check err-div-zero self '$AWK "BEGIN { x = 0; print 1 / x }" 2>err.txt; echo "rc=$?"; grep -c "division by zero" err.txt' <<'EOF'
rc=2
1
EOF
check err-bad-output-file self '$AWK "BEGIN { print \"x\" > \"/no/such/dir/f\" }" 2>err.txt; echo "rc=$?"; grep -c "can.t" err.txt' <<'EOF'
rc=2
1
EOF
check err-bad-regex self '$AWK "/a(b/" emp.data 2>err.txt; echo "rc=$?"; grep -c "syntax error in regular expression" err.txt' <<'EOF'
rc=2
1
EOF
check err-math-domain self '$AWK "BEGIN { print log(-1); print exp(1000) }" 2>err.txt; echo "rc=$?"; grep -c "out of" err.txt' <<'EOF'
1
1
rc=0
2
EOF
check err-unknown-cmd self '$AWK "BEGIN { \"no-such-command-k36\" | getline x; print \"[\" x \"]\"; print (system(\"no-such-command-k36\") != 0) }" 2>/dev/null' <<'EOF'
[]
1
EOF
check err-binary-input self 'printf "a\0b c\n\377\376\n" | $AWK "{ n += NF } END { print NR, n }"' <<'EOF'
2 2
EOF

# ---- large input ------------------------------------------------------------------------
check large-sum both 'seq 1 100000 | $AWK "{ s += \$1; n++ } END { print n, s }"' <<'EOF'
100000 5000050000
EOF
check large-fields both 'seq 1 100000 | $AWK "{ print \$1, \$1 % 7, \"x\" \$1 }" > big.txt; $AWK "{ c[\$2]++; t += length(\$3) } END { print NR, c[0], c[6], t }" big.txt' <<'EOF'
100000 14285 14285 588895
EOF
check large-array both '$AWK "{ a[\$3] = \$1 } END { n = 0; for (k in a) n++; print n, a[\"x77777\"] }" big.txt' <<'EOF'
100000 77777
EOF
check large-long-line both '$AWK "BEGIN { for (i = 0; i < 20000; i++) printf \"w%d \", i; print \"\" }" > long.txt; $AWK "{ print NF, length(\$0), \$NF }" long.txt' <<'EOF'
20000 128890 w19999
EOF
check large-gsub both '$AWK "{ n += gsub(/7/, \"seven\") } END { print n }" big.txt' <<'EOF'
100000
EOF

# ---- pipelines --------------------------------------------------------------------------
check pipeline-ls-sum both 'ls -l emp.data fruit.txt colon.txt | $AWK "{ s += \$5 } END { print s }"; cat emp.data fruit.txt colon.txt | wc -c | tr -d " "' <<'EOF'
118
118
EOF
check pipeline-wc both '$AWK "{ w += NF; c += length(\$0) + 1 } END { print NR, w, c }" emp.data; wc emp.data | $AWK "{ print \$1, \$2, \$3 }"' <<'EOF'
6 18 77
6 18 77
EOF
check pipeline-sort-uniq both '$AWK "{ print \$2 }" emp.data | sort | uniq -c | $AWK "\$1 > 1 { print \$2 }"' <<'EOF'
4.00
EOF
check pipeline-ps self 'ps | $AWK "NR == 1 { print \$1 } NR > 1 && \$1 ~ /^[0-9]+\$/ { n++ } END { print (n > 0) }"' <<'EOF'
PID
1
EOF
check pipeline-oneliners both 'cat fruit.txt | $AWK "length > 5" | $AWK "{ \$1 = \$1; print NR \". \" \$0 }" | tail -1' <<'EOF'
2. cherry
EOF

cd /
rm -rf "$W"
echo "cases: $pass passed, $fail failed"
[ "$fail" -eq 0 ]
