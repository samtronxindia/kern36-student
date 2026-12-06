# sed test cases, shared by the host run and the kern36 run of tests/run.sh.
#
#   t NAME gnu 'COMMAND'             output must equal GNU sed's (the host's /bin/sed) for
#                                    the same command, on the same input files
#   t NAME lit 'COMMAND' 'EXPECTED'  output must equal EXPECTED (plus a final newline)
#   t NAME ref 'COMMAND' 'REFERENCE' output must equal that of REFERENCE, a command that does
#                                    not use sed, run in the same place (host or kern36)
#
# COMMAND runs with sh in a scratch copy of the data directory that run.sh creates (files
# f, ab, text, nonl, empty, long, script.sed, nums). Its standard output is compared,
# followed by a line "rc=STATUS"; standard error is discarded unless COMMAND redirects it.
# COMMAND must work in kern36's sh and in the host's sh, with the tools both have.

# ---- options --------------------------------------------------------------------------
t opt-default     gnu 'sed "" f'
t opt-n           gnu 'sed -n 2p f'
t opt-e-multi     gnu 'sed -e "s/o/0/" -e "s/e/3/g" f'
t opt-f           gnu 'sed -f script.sed f'
t opt-f-and-e     gnu 'sed -e 1d -f script.sed -e "s/^/> /" f'
t opt-f-stdin     gnu 'echo 2p | sed -n -f - f'
t opt-E           gnu 'sed -E "s/(o+)|(e)/[\1\2]/g" f'
t opt-r           gnu 'sed -r "s/[0-9]+/N/g" text'
t opt-E-interval  gnu 'sed -E "s/l{2}/L/;s/[a-z]{4,}/W/" text'
t opt-files       gnu 'sed = f ab'
t opt-files-last  gnu 'sed -n "\$p" f ab empty'
t opt-stdin       gnu 'cat f | sed "s/^/> /"'
t opt-stdin-dash  gnu 'cat ab | sed p f - nonl'
t opt-ns          gnu 'sed -ne 2p -e 4p f'
t opt-u           gnu 'sed -u 1d ab'
t opt-end         gnu 'sed -n -- 1p f'

# ---- in-place editing -------------------------------------------------------------------
t i-plain         gnu 'cp f w1; sed -i "s/one/ONE/" w1; cat w1'
t i-suffix        gnu 'cp f w2; sed -i.bak "s/two/TWO/" w2; cat w2 w2.bak'
t i-bsd-empty     lit 'cp f w3; sed -i "" "\$d" w3; cat w3' 'one
two
three
four
rc=0'
t i-two-files     gnu 'cp f w4; cp ab w5; sed -i 1d w4 w5; cat w4 w5'
t i-perms         gnu 'cp f w6; chmod 640 w6; sed -i s/o/0/ w6; ls -l w6 | cut -c1-10; cat w6'
t i-perms-exec    gnu 'cp f w7; chmod 750 w7; sed -i.orig 2d w7; ls -l w7 | cut -c1-10; ls -l w7.orig | cut -c1-10'
t i-no-newline    gnu 'cp nonl w8; sed -i s/b/B/ w8; cat w8; echo "|"'
t i-stdin-error   lit 'echo x | sed -i p 2>&1' 'sed: -I or -i may not be used with stdin
rc=1'
t i-dir-error     lit 'mkdir -p d1; sed -i p d1 2>&1' 'sed: d1: in-place editing only works for regular files
rc=1'

# ---- s command --------------------------------------------------------------------------
t s-first         gnu 'sed s/o/0/ f'
t s-g             gnu 'sed s/o/0/g text'
t s-p             gnu 'sed -n s/o/0/p f'
t s-N             gnu 'sed s/o/0/2 text'
t s-I             gnu 'sed "s/HELLO/bye/I;s/the/THE/Ig" text'
t s-w             gnu 'sed -n "s/e/E/w sw.out" f; echo --; cat sw.out'
t s-amp           gnu 'sed "s/[a-z]*/<&>/" text'
t s-amp-escaped   gnu 'sed "s/o/\&/g" f'
t s-backref       gnu 'sed "s/\(.\)\(.\)/\2\1/" f'
t s-backref-ere   gnu 'sed -E "s/([a-z]+) ([a-z]+)/\2 \1/" text'
t s-backref-re    gnu 'sed -n "/\(.\)\1/p" text'
t s-backref-re-E  gnu 'sed -E -n "/(o)\1/p" text'
t s-newline       gnu 'sed "s/ /\n/g" text'
t s-tab           gnu 'sed "s/\t/<TAB>/" text'
t s-delim         gnu 'sed "s|/|:|g;s,o,0,g" text'
t s-empty-re      gnu 'sed "/o/s//0/g" f'
t s-anchors       gnu 'sed "s/^/[/;s/\$/]/" f'
t s-classes       gnu 'sed "s/[[:digit:]]\{1,\}/#/g;s/[[:upper:]]/U/g" text'
t s-empty-match   gnu 'sed "s/x*/-/g" ab'
t s-star          gnu 'sed "s/a*/X/g" ab'
t s-word          gnu 'sed "s/\<t/T/g;s/o\>/O/g" text'
t s-plus-quest    gnu 'sed "s/o\+/0/g;s/e\?l/_/" text'
t s-alternation   gnu 'sed "s/hello\|quick/X/" text'

# ---- other commands ---------------------------------------------------------------------
t c-d             gnu 'sed 2,4d f'
t c-p             gnu 'sed p ab'
t c-q             gnu 'sed 3q f'
t c-q-dollar      gnu 'sed -n "\$p;3q" f'
t c-a             gnu 'sed "2a\\
added" f'
t c-a-oneline     gnu 'sed "\$a the end" f'
t c-a-range       gnu 'sed "2,3a ++" f'
t c-i             gnu 'sed "1i\\
first" f'
t c-i-oneline     gnu 'sed "3i inserted" f'
t c-c             gnu 'sed "3c\\
changed" f'
t c-c-range       gnu 'sed "2,4c\\
middle" f'
t c-c-oneline     gnu 'sed "/two/,/four/c X" f'
t c-a-multiline   gnu 'sed "1a\\
line A\\
line B" ab'
t c-y             gnu 'sed "y/abcdefghij/ABCDEFGHIJ/" text'
t c-y-escapes     gnu 'sed "y/\\/o/\/0/" text'
t c-equals        gnu 'sed = ab'
t c-equals-last   gnu 'sed -n "\$=" f ab'
t c-n             gnu 'sed "n;d" f'
t c-N             gnu 'sed "\$!N;s/\n/ /" f'
t c-N-join        gnu 'sed = f | sed "N;s/\n/ /"'
t c-D-P           gnu 'sed "\$!N;P;D" f'
t c-uniq          gnu 'printf "a\na\nb\nb\nb\nc\n" | sed "\$!N;/^\(.*\)\n\1\$/!P;D"'
t c-h-g           gnu 'sed -n "1h;3{g;p}" f'
t c-H-x           gnu 'sed "H;\$!d;x;s/\n/,/g" f'
t c-G             gnu 'sed G ab'
t c-tac           gnu 'sed "1!G;h;\$!d" f'
t c-x             gnu 'sed x f'
t c-l             gnu 'printf "a\tb\001c\\\\\n" | sed -n l'
t c-r             gnu 'sed "2r ab" f'
t c-r-last        gnu 'sed "\$r ab" f'
t c-r-missing     gnu 'sed "1r no-such-file" ab'
t c-w             gnu 'sed -n "/o/w wout" f; cat wout'
t c-b-label       gnu 'sed ":a;s/^\([^,]*\) /\1,/;ta" text'
t c-b-join        gnu 'sed ":a;N;\$!ba;s/\n/+/g" f'
t c-b-end         gnu 'sed "/two/b;s/\$/ !/" f'
t c-t             gnu 'sed "s/o/O/;ta;s/\$/ no/;b;:a;s/\$/ yes/" f'
t c-labels-lines  gnu 'sed -f labels.sed f'
t c-block         gnu 'sed -n "/two/,/four/{=;p}" f'
t c-block-nested  gnu 'sed -n "2,4{/e/{s/e/E/g;p}}" f'
t c-block-semi    gnu 'sed -n "/o/{s/o/0/;p;}" f'
t c-not           gnu 'sed "2,4!d" f'
t c-not-re        gnu 'sed "/o/!s/^/-/" f'
t c-not-block     gnu 'sed -n "/t/!{p}" f'
t c-comment       gnu 'sed -f comments.sed f'

# ---- addresses --------------------------------------------------------------------------
t a-line          gnu 'sed -n 3p f'
t a-last          gnu 'sed -n "\$p" f'
t a-re            gnu 'sed -n /th/p f'
t a-re-I          gnu 'sed -n "/ONE/Ip" f'
t a-re-delim      gnu 'sed -n "\%/%p" text'
t a-range-num     gnu 'sed -n 2,4p f'
t a-range-re      gnu 'sed -n "/two/,/four/p" f'
t a-range-mixed   gnu 'sed -n "2,/f/p;/^t/,3p" f'
t a-range-last    gnu 'sed -n "3,\$p" f'
t a-range-back    gnu 'sed -n 4,2p f'
t a-range-plus    gnu 'sed -n "/two/,+2p" f'
t a-step          gnu 'sed -n "1~3p" nums'
t a-step-zero     gnu 'sed "0~4d" nums'
t a-step-not      gnu 'sed "2~5!d" nums'
t a-re-repeat     gnu 'sed -n "/t/,/t/p" f'

# ---- edge cases -------------------------------------------------------------------------
t e-empty         gnu 'sed p empty; sed -n "\$=" empty; sed "\$a X" empty'
t e-nonl          gnu 'sed s/b/B/ nonl; echo "|"'
t e-nonl-p        gnu 'sed p nonl; echo "|"'
t e-nonl-a        gnu 'sed "\$a X" nonl'
t e-nonl-files    gnu 'sed "" nonl f nonl; echo "|"'
t e-long-g        gnu 'sed s/a/b/g long | wc -c'
t e-long-check    gnu 'sed s/a/b/g long | sed -n "/^b*\$/="'
t e-long-backref  gnu 'sed -n "s/\(a*\)\(a\)\$/\2/p" long'
t e-long-hold     gnu 'sed -n "1h;2{G;s/\n.*//p}" long | wc -c'
t e-long-many     gnu 'sed "s/a/&&/g" long | wc -c'
t e-crlf          gnu 'printf "a\r\nb\r\n" | sed "s/\r\$//" | wc -c'
t e-big           gnu 'seq 100000 > big; sed -n "\$p" big; sed s/0/o/g big | tail -3; sed -n "99998,\$p" big; sed p big | wc -l'
t e-big-regex     gnu 'seq 100000 | sed -n "/^\(.\)\1\1\1\1\$/p"'
t e-big-delete    gnu 'seq 100000 | sed "/[13579]\$/d" | wc -l'

# ---- errors (message and status; never a crash) -----------------------------------------
t x-unterminated  lit 'sed s/x/ f 2>&1' 'sed: 1: "s/x/
": unescaped newline inside substitute pattern
rc=1'
t x-unknown-cmd   lit 'sed k f 2>&1' 'sed: 1: "k
": invalid command code k
rc=1'
t x-bad-re        lit 'sed "s/\(/x/" f 2>&1' 'sed: 1: "s/\(/x/
": RE error: Missing '"')'"'
rc=1'
t x-bad-ere       lit 'sed -E "s/a{2,1}//" f 2>&1' 'sed: 1: "s/a{2,1}//
": RE error: Invalid contents of {}
rc=1'
t x-no-label      lit 'sed "b nowhere" f 2>&1' 'sed: 2: "b nowhere
": undefined label '"'nowhere'"'
rc=1'
t x-backref-undef lit 'sed "s/\(a\)/\3/" f 2>&1' 'sed: 1: "s/\(a\)/\3/
": \3 not defined in the RE
rc=1'
t x-open-brace    lit 'sed "{p" f 2>&1' 'sed: 2: "{p
": unexpected EOF (pending }'"'"'s)
rc=1'
t x-close-brace   lit 'sed "}" f 2>&1' 'sed: 1: "}
": unexpected }
rc=1'
t x-y-length      lit 'sed y/abc/xy/ f 2>&1' 'sed: 1: "y/abc/xy/
": transform strings are not the same length
rc=1'
t x-s-flag        lit 'sed s/a/b/z f 2>&1' 'sed: 1: "s/a/b/z
": bad flag in substitute command: '"'z'"'
rc=1'
t x-extra-chars   lit 'sed "p x" f 2>&1' 'sed: 1: "p x
": extra characters at the end of p command
rc=1'
t x-missing-file  lit 'sed -n 1p no-such-file f 2>&1' 'sed: no-such-file: No such file or directory
one
rc=1'
t x-missing-only  lit 'sed p no-such-file 2>&1' 'sed: no-such-file: No such file or directory
rc=1'
t x-missing-f     lit 'sed -f no-such.sed f 2>&1' 'sed: no-such.sed: No such file or directory
rc=1'
t x-bad-option    lit 'sed -z p f 2>&1 | sed -n 1p' 'sed: invalid option -- '"'z'"'
rc=0'
t x-bad-option-rc lit 'sed -z p f 2>/dev/null' 'rc=1'
t x-no-script     lit 'sed < f 2>&1 | sed -n 1p' 'usage: sed [-Ealnru] [-i[extension]] script [file ...]
rc=0'
t x-w-bad-file    lit 'sed "w /no-such-dir/x" f 2>&1' 'sed: /no-such-dir/x: No such file or directory
rc=1'
t x-a-no-text     lit 'sed a f 2>&1' 'sed: 1: "a
": command a expects \ followed by text
rc=1'
t x-too-many-addr lit 'sed "1,2=" f 2>&1' 'sed: 1: "1,2=
": command = expects up to 1 address(es), found 2
rc=1'
t x-dir-input     lit 'mkdir -p d2; sed -n 1p d2 f 2>&1 | sed "s/:.*//"; sed -n 1p d2 f 2>/dev/null; echo "st=$?"' 'sed
one
one
st=1
rc=0'

# ---- pipelines --------------------------------------------------------------------------
t p-ls-head       ref 'ls /bin | sed -n "1,5p"' 'ls /bin | head -n 5'
t p-passwd-names  ref 'cat /etc/passwd | sed "s/:.*//"' 'cut -d: -f1 /etc/passwd'
t p-passwd-shells ref 'sed -n "s/.*://p" /etc/passwd | sort | uniq' 'cut -d: -f7 /etc/passwd | sort | uniq'
t p-chain         gnu 'seq 20 | sed -n "p;n" | sed "s/\$/!/" | sed 3q'
t p-wc            ref 'seq 1000 | sed -n "/5/p" | wc -l' 'seq 1000 | grep 5 | wc -l'
