#!/usr/bin/env python3
"""run_tests.py - tests of kern36's wget or curl, on the Linux host and inside kern36.

    python3 -I extras/httpclient/tests/run_tests.py TOOL O_DIR [--host-only] [--no-build]

TOOL is wget or curl. Builds kern36, the image and the extras in O_DIR (unless --no-build),
makes a private test CA and server certificates (mkcerts.sh) and a 20 MiB random file,
starts the local HTTP/HTTPS servers (server.py; ports 18420-18429 for wget, 18440-18449 for
curl), and generates one shell script of checks (checks.sh), which runs
  1. on the host, with the TOOL binary directly (kern36 programs run on Linux), names
     resolved through K36_HOSTS (good.test etc. -> 127.0.0.1);
  2. inside kern36 under QEMU with user networking (the guest reaches the host's servers
     at 10.0.2.2; good.test etc. -> 10.0.2.2), the same checks with kern36's own sh;
then boots kern36 once more with RDRAND in the virtual CPU and the real-time clock set to
2019, to check the weak-randomness warning and what a wrong clock does to validation.
Prints PASS/FAIL per check and a total; exit status 1 if anything failed. The serial logs
are in O_DIR/https-test-TOOL/serial-*.log and are searched for crashes and OOM kills."""
import hashlib, os, re, shutil, signal, socket, subprocess, sys, threading, time

HERE = os.path.dirname(os.path.abspath(__file__))
TOP = os.path.abspath(os.path.join(HERE, '..', '..', '..'))
TOOL = sys.argv[1] if len(sys.argv) > 1 else ''
if TOOL not in ('wget', 'curl') or len(sys.argv) < 3:
    sys.exit(__doc__)
O = os.path.abspath(sys.argv[2])
HOST_ONLY = '--host-only' in sys.argv
NO_BUILD = '--no-build' in sys.argv
BASE = 18420 if TOOL == 'wget' else 18440
WORK = os.path.join(O, 'https-test-' + TOOL)
P = F = 0
TIMINGS = []


def result(ok, msg):
    global P, F
    if ok:
        P += 1
    else:
        F += 1
    print(('PASS: ' if ok else 'FAIL: ') + msg, flush=True)
    return ok


def sh(cmd, **kw):
    return subprocess.run(cmd, shell=True, check=True, **kw)


# ---- the checks ------------------------------------------------------------------------
# Each check: (name, expected exit status, command, patterns...). The command runs with sh
# in $D/run. Patterns: "+RE" must match stdout+stderr (grep -E), "-RE" must not, "@CMD" is a
# shell command that must succeed afterwards. Variables: $T tool, $H good host name, $IP the
# server's address, $P0..$P9 ports, $CA test CA file, $BUNDLE Mozilla set + test CA, $SHA
# the hash tool, $BIGSHA hash of /big, $D scratch directory, $TD test data directory.
U = 'http://$H:$P0'           # plain HTTP
S = 'https://$H:$P1'          # HTTPS, good certificate


def chunked_body():
    return b''.join(('chunk %d\n' % i).encode() * (i + 1) for i in range(50))


CHUNKSHA = hashlib.sha256(chunked_body()).hexdigest()
CLOSELEN = len(b'no length, ends with the connection\n' * 100)

CURL = [
    ('http GET to stdout', 0, '$T -s ' + U + '/hello', '+^hello from the kern36 test server$'),
    ('https GET, good certificate (--cacert)', 0, '$T -sS --cacert $CA ' + S + '/hello', '+hello from the kern36'),
    ('https, ECDSA (P-256) certificate', 0, '$T -sS --cacert $CA https://$H:$P5/hello', '+hello from'),
    ('https with built-in Mozilla CAs: private CA rejected', 60, '$T -sS ' + S + '/hello',
     '+\\(60\\) SSL certificate problem: .*not signed by a trusted CA', '-hello from'),
    ('--cacert with the whole Mozilla bundle + test CA (113 PEM certs)', 0, '$T -sS --cacert $BUNDLE ' + S + '/hello',
     '+hello from'),
    ('expired certificate rejected', 60, '$T -sS --cacert $CA https://$H:$P2/hello', '+expired or is not yet valid',
     '-hello from'),
    ('not-yet-valid certificate rejected', 60, '$T -sS --cacert $CA https://$H:$P8/hello', '+expired or is not yet valid'),
    ('wrong host name rejected', 60, '$T -sS --cacert $CA https://$H:$P3/hello', '+not valid for this host name',
     '-hello from'),
    ('untrusted CA rejected', 60, '$T -sS --cacert $CA https://$H:$P4/hello', '+not signed by a trusted CA'),
    ('IP address URL: name check fails (no IP SANs in BearSSL)', 60, '$T -sS --cacert $CA https://$IP:$P1/hello',
     '+not valid for this host name'),
    ('TLS 1.3-only server: clear error', 35, '$T -sS --cacert $CA https://$H:$P6/hello', '+TLS 1.3'),
    ('-k on an expired certificate: works, warns', 0, '$T -k https://$H:$P2/hello', '+hello from',
     '+warning: --insecure: .*NOT verified .*expired'),
    ('--insecure on an untrusted CA: works, warns', 0, '$T --insecure https://$H:$P4/hello', '+hello from',
     '+NOT verified'),
    ('-k -s: no warning', 0, '$T -k -s https://$H:$P3/hello 2>$D/e && ! [ -s $D/e ]', '+hello from'),
    ('--cacert missing file: exit 77', 77, '$T -sS --cacert $D/nonexistent ' + S + '/hello', '+error setting certificate file'),
    ('--cacert file without certificates: exit 77', 77, '$T -sS --cacert $TD/hosts ' + S + '/hello',
     '+no usable CERTIFICATE'),
    ('-I: headers only (HEAD)', 0, '$T -sI ' + S + '/hello --cacert $CA', '+^HTTP/1.1 200 OK', '+Content-Length: 34',
     '-hello from'),
    ('-i: headers and body', 0, '$T -si ' + U + '/hello', '+^HTTP/1.1 200 OK', '+hello from'),
    ('-v: connection, TLS and headers on stderr', 0, '$T -v --cacert $CA ' + S + '/hello 2>$D/v; cat $D/v',
     '+SSL connection using TLSv1.2', '+^> GET /hello HTTP/1.1', '+^< HTTP/1.1 200 OK', '+handshake [0-9]+ ms'),
    ('-o FILE', 0, '$T -s -o out1 ' + U + '/hello', '@grep -q "hello from" out1'),
    ('-O: remote name', 0, 'rm -f hello; $T -s -O ' + U + '/hello?x=1', '@grep -q "hello from" hello'),
    ('-O without a file name: exit 23', 23, '$T -sS -O ' + U + '/', '+Remote file name has no length'),
    ('-o into a missing directory: exit 23', 23, '$T -sS -o /nonexistent/dir/f ' + U + '/hello', '+Failed to open'),
    ('301 without -L: not followed', 0, '$T -s -w "%{http_code}" ' + U + '/r301', '+^redirect', '+301$'),
    ('-L 301', 0, '$T -sL ' + U + '/r301', '+hello from'),
    ('-L 302', 0, '$T -sL ' + U + '/r302', '+hello from'),
    ('-L 303 turns POST into GET', 0, '$T -sL -v -d a=1 ' + U + '/r303', '+hello from', '+> GET /hello HTTP/1.1'),
    ('-L 307 keeps POST and body', 0, '$T -sL -d a=1 ' + U + '/r307', '+method=POST', '+body=a=1'),
    ('-L 308 keeps POST', 0, '$T -sL -d b=2 ' + U + '/r308', '+method=POST', '+body=b=2'),
    ('-L 302 turns POST into GET', 0, '$T -sL -v -d a=1 ' + U + '/r302', '+hello from', '+> GET /hello HTTP/1.1'),
    ('-L relative Location with ./ and ../', 0, '$T -sL ' + U + '/relative', '+hello from'),
    ('-L http -> https', 0, '$T -sSL --cacert $CA ' + U + '/tohttps -w "%{url_effective}"', '+hello from',
     '+https://good.test:[0-9]+/hello'),
    ('-L to another host drops Authorization', 0,
     '$T -sL -H "Authorization: Bearer secret" -H "X-Keep: yes" ' + U + '/toother', '+h:x-keep=yes',
     '-secret', '+h:host=alias.test'),
    ('-L redirect loop: exit 47', 47, '$T -sSL ' + U + '/loop', '+\\(47\\) Maximum \\(50\\) redirects followed'),
    ('--max-redirs 2', 47, '$T -sSL --max-redirs 2 ' + U + '/loop', '+Maximum \\(2\\)'),
    ('chunked body', 0, '$T -s ' + S + '/chunked --cacert $CA | $SHA', '+' + CHUNKSHA),
    ('body until close (no Content-Length)', 0, '$T -s ' + S + '/closedelim --cacert $CA | wc -c', '+%d' % CLOSELEN),
    ('404 without -f: body, exit 0', 0, '$T -s ' + U + '/404', '+not here'),
    ('404 with -f: exit 22', 22, '$T -sSf ' + U + '/404', '+The requested URL returned error: 404', '-not here'),
    ('500 with -f: exit 22', 22, '$T -f ' + U + '/500', '+returned error: 500'),
    ('-w %{http_code} on 404', 0, '$T -s -o /dev/null -w "%{http_code}\\n" ' + U + '/404', '+^404$'),
    ('-w size_download, num_redirects', 0, '$T -sL -o /dev/null -w "%{size_download} %{num_redirects}" ' + U + '/r301',
     '+^34 1$'),
    ('-d: POST form data', 0, '$T -s -d "a=1&b=2" ' + U + '/echo', '+method=POST', '+body=a=1&b=2',
     '+h:content-type=application/x-www-form-urlencoded', '+h:content-length=7'),
    ('-d @FILE strips newlines, several -d joined with &', 0, 'printf "x=1\\ny=2\\n" > post; $T -s -d @post -d z=3 ' + U + '/echo',
     '+body=x=1y=2&z=3'),
    ('-X PUT', 0, '$T -s -X PUT -d v ' + U + '/echo', '+method=PUT', '+body=v'),
    ('-X DELETE', 0, '$T -s -X DELETE ' + U + '/echo', '+method=DELETE'),
    ('-H and -A', 0, '$T -s -H "X-Foo: bar baz" -A agent/9 ' + S + '/echo --cacert $CA', '+h:x-foo=bar baz',
     '+h:user-agent=agent/9'),
    ('-H "Accept:" removes a header', 0, '$T -s -H "Accept:" ' + U + '/echo', '-h:accept=', '+method=GET'),
    ('DNS name that does not resolve: exit 6', 6, '$T -sS http://nonexistent.invalid:$P0/', '+Could not resolve host'),
    ('connection refused: exit 7', 7, '$T -sS http://$H:$P9/', '+Failed to connect .*refused'),
    ('stalled body, -m 3: exit 28', 28, '$T -sS -m 3 ' + U + '/stall', '+timed out'),
    ('server that never answers TLS, -m 3: exit 28', 28, '$T -sS -m 3 https://$H:$P7/', '+timed out'),
    ('empty reply: exit 52', 52, '$T -sS ' + U + '/empty', '+Empty reply from server'),
    ('not HTTP: exit 8', 8, '$T -sS ' + U + '/garbage', '+did not answer with HTTP'),
    ('body shorter than Content-Length: exit 18', 18, '$T -sS -o /dev/null ' + U + '/short', '+bytes remaining'),
    ('unsupported option -u: exit 2', 2, '$T -u a:b ' + U + '/hello', "+option -u: not supported in kern36's curl"),
    ('unsupported --compressed: exit 2', 2, '$T --compressed ' + U + '/hello', "+not supported in kern36's curl"),
    ('unsupported -r (range): exit 2', 2, '$T -r 0-5 ' + U + '/hello', '+not supported'),
    ('unsupported -w variable: exit 2', 2, '$T -w "%{time_namelookup}" ' + U + '/hello', '+not supported'),
    ('two URLs: exit 2', 2, '$T ' + U + '/hello ' + U + '/hello', '+not supported'),
    ('-I with -d: exit 2', 2, '$T -I -d x ' + U + '/hello', '+only select one HTTP request method'),
    ('no URL: exit 2', 2, '$T -s', '+no URL specified'),
    ('ftp:// URL: exit 1', 1, '$T -sS ftp://$H/x', '+Protocol "ftp" not supported'),
    ('malformed URL: exit 3', 3, '$T -sS http://:80/', '+no host name'),
    ('user:password@ URL refused: exit 3', 3, '$T -sS http://u:p@$H:$P0/hello', '+not supported'),
    ('pipeline: curl -s URL | wc -c', 0, '$T -s ' + U + '/big | wc -c', '+20971520'),
    ('pipeline closed early (| head -c 10): exit 23, no signal death', 0,
     '{ $T -sS ' + S + '/big --cacert $CA; echo "rc=$?" >&2; } | head -c 10 | wc -c', '+^ *10$', '+rc=23',
     '+Failure writing output'),
    ('20 MiB over https, SHA-256 equal', 0, '$T -sS --cacert $CA -o big ' + S + '/big && $SHA big', '+$BIGSHA'),
    ('20 MiB over http, SHA-256 equal', 0, '$T -sS ' + U + '/big | $SHA', '+$BIGSHA'),
    ('--version', 0, '$T --version', "+kern36's own curl"),
]

WGET = [
    ('http download, default file name', 0, 'mkdir -p w1 && cd w1 && $T -q ' + U + '/hello', '@grep -q "hello from" w1/hello'),
    ('same name again: hello.1', 0, 'cd w1 && $T -q ' + U + '/hello', '@test -f w1/hello.1'),
    ('-O - to stdout, -q', 0, '$T -qO- ' + U + '/hello', '+^hello from the kern36 test server$'),
    ('https, good certificate (--ca-certificate=)', 0, '$T -q --ca-certificate=$CA -O - ' + S + '/hello', '+hello from'),
    ('https, ECDSA (P-256) certificate', 0, '$T -q --ca-certificate $CA -O - https://$H:$P5/hello', '+hello from'),
    ('https with built-in Mozilla CAs: private CA rejected', 5, '$T -O - ' + S + '/hello',
     "+ERROR: cannot verify good.test's certificate: .*not signed by a trusted CA", "+--no-check-certificate"),
    ('--ca-certificate with the whole Mozilla bundle + test CA', 0, '$T -q --ca-certificate=$BUNDLE -O - ' + S + '/hello',
     '+hello from'),
    ('expired certificate rejected', 5, '$T -O - --ca-certificate=$CA https://$H:$P2/hello', '+expired', '-hello from'),
    ('not-yet-valid certificate rejected', 5, '$T -O - --ca-certificate=$CA https://$H:$P8/hello', '+not yet valid'),
    ('wrong host name rejected', 5, '$T -O - --ca-certificate=$CA https://$H:$P3/hello', '+not valid for this host name'),
    ('untrusted CA rejected', 5, '$T -O - --ca-certificate=$CA https://$H:$P4/hello', '+not signed by a trusted CA'),
    ('no file left behind after a rejected certificate', 0, 'mkdir -p w2 && cd w2 && ! $T -q https://$H:$P2/hello',
     '@! test -e w2/hello'),
    ('TLS 1.3-only server: exit 4', 4, '$T -O - --ca-certificate=$CA https://$H:$P6/hello', '+TLS 1.3'),
    ('--no-check-certificate on expired: works, warns', 0, '$T -O - --no-check-certificate https://$H:$P2/hello',
     '+hello from', '+WARNING: --no-check-certificate: .*NOT verified .*expired'),
    ('--no-check-certificate -q: no warning', 0, '$T -q -O - --no-check-certificate https://$H:$P4/hello 2>$D/e && ! [ -s $D/e ]',
     '+hello from'),
    ('--ca-certificate missing file: exit 5', 5, '$T -O - --ca-certificate=$D/none ' + S + '/hello',
     '+error setting certificate file'),
    ('404: exit 8, no file created', 8, 'mkdir -p w3 && cd w3 && $T ' + U + '/404', '+ERROR 404: Not Found\\.', '@! test -e w3/404'),
    ('500: exit 8', 8, '$T -O - ' + U + '/500', '+ERROR 500: Internal Server Error'),
    ('redirect followed, saved under the original name', 0, 'mkdir -p w4 && cd w4 && $T ' + U + '/r301',
     '+Location: .*/hello \\[following\\]', '@grep -q "hello from" w4/r301'),
    ('302, 303, 307, 308 followed', 0, 'for r in 302 303 307 308; do $T -qO- ' + U + '/r$r || exit 1; done',
     '+hello from', '+method=GET'),
    ('relative Location', 0, '$T -qO- ' + U + '/relative', '+hello from'),
    ('http -> https redirect', 0, '$T -qO- --ca-certificate=$CA ' + U + '/tohttps', '+hello from'),
    ('redirect loop: 20 redirections exceeded, exit 8', 8, '$T -O - ' + U + '/loop', '+20 redirections exceeded'),
    ('--max-redirect=0', 8, '$T -O - --max-redirect=0 ' + U + '/r302', '+0 redirections exceeded'),
    ('redirect to another host drops Authorization', 0,
     '$T -qO- --header="Authorization: Basic c2VjcmV0" --header="X-Keep: 1" ' + U + '/toother', '+h:x-keep=1',
     '-c2VjcmV0', '+h:host=alias.test'),
    ('chunked body', 0, '$T -qO- --ca-certificate=$CA ' + S + '/chunked | $SHA', '+' + CHUNKSHA),
    ('body until close', 0, '$T -qO- ' + U + '/closedelim | wc -c', '+%d' % CLOSELEN),
    ('--header and -U', 0, '$T -qO- --header="X-Foo: bar" -U agent/7 ' + U + '/echo', '+h:x-foo=bar',
     '+h:user-agent=agent/7', '+h:accept-encoding=identity'),
    ('DNS name that does not resolve: exit 4', 4, '$T -O - http://nonexistent.invalid:$P0/',
     "+unable to resolve host address 'nonexistent.invalid'"),
    ('connection refused: exit 4', 4, '$T -O - http://$H:$P9/', '+refused'),
    ('stalled body, -T 3: exit 4', 4, '$T -O /dev/null -T 3 ' + U + '/stall', '+timed out'),
    ('server that never answers TLS, --timeout=3: exit 4', 4, '$T -O - --timeout=3 https://$H:$P7/', '+timed out'),
    ('-q: errors are silent too (like GNU Wget)', 5, '$T -q -O - https://$H:$P2/hello 2>$D/e; r=$?; [ -s $D/e ] || exit $r'),
    ('empty reply: exit 4', 4, '$T -O - ' + U + '/empty', '+Empty reply'),
    ('not HTTP: exit 7', 7, '$T -O - ' + U + '/garbage', '+did not answer with HTTP'),
    ('short body: exit 4', 4, '$T -O /dev/null ' + U + '/short', '+bytes remaining'),
    ('two URLs, one 404: both tried, exit 8', 8, 'mkdir -p w5 && cd w5 && $T -q ' + U + '/404 ' + U + '/hello',
     '@test -f w5/hello'),
    ('-O FILE with two URLs: concatenated', 0, '$T -q -O two ' + U + '/hello ' + U + '/hello && wc -l < two', '+^ *2$'),
    ('-O unwritable: exit 3', 3, '$T -O /nonexistent/dir/f ' + U + '/hello', '+nonexistent'),
    ('unsupported -r: exit 2', 2, '$T -r ' + U + '/', "+option '-r': not supported in kern36's wget"),
    ('unsupported --mirror: exit 2', 2, '$T --mirror ' + U + '/', "+not supported in kern36's wget"),
    ('unsupported --tries=3: exit 2', 2, '$T --tries=3 ' + U + '/', "+'--tries': not supported"),
    ('bad -T value: exit 2', 2, '$T -T abc ' + U + '/hello', '+Invalid time period'),
    ('-c with -O -: exit 2', 2, '$T -c -O - ' + U + '/hello', '+cannot be used'),
    ('no URL: exit 2', 2, '$T', '+missing URL'),
    ('ftp:// URL: exit 1', 1, '$T ftp://$H/x', '+not supported'),
    ('pipeline: wget -qO- URL | wc -c', 0, '$T -qO- ' + U + '/big | wc -c', '+20971520'),
    ('pipeline closed early (| head -c 10)', 0, '$T -qO- ' + S + '/big --ca-certificate=$CA | head -c 10 | wc -c', '+^ *10$'),
    ('20 MiB over https, SHA-256 equal', 0, 'mkdir -p w6 && cd w6 && $T --ca-certificate=$CA ' + S + '/big 2>&1 | tail -n 2 && $SHA big',
     "+'big' saved \\[20971520/20971520\\]", '+$BIGSHA'),
    ('-c resumes a partial file (206)', 0,
     'mkdir -p w7 && head -c 5000000 w6/big > w7/big && cd w7 && $T -c --ca-certificate=$CA ' + S + '/big && $SHA big',
     '+15971520 \\(15.2M\\) remaining', '+$BIGSHA'),
    ('-c on a complete file: nothing to do', 0, 'cd w7 && $T -c --ca-certificate=$CA ' + S + '/big',
     '+already fully retrieved'),
    ('-c when the server ignores Range: refuses, file kept', 1,
     'mkdir -p w8 && head -c 1000 w6/big > w8/norange && cd w8 && $T -c ' + U + '/norange',
     '+Refusing to truncate', '@test "$(wc -c < w8/norange)" -eq 1000'),
    ('--version', 0, '$T --version', "+kern36's own wget"),
]


COMMON = [
    ('built-in CA table: every Mozilla root verifies with its anchor', 0, '$AT $TD/ca-bundle.pem', '+112/112 ok'),
]
CURL += COMMON
WGET += COMMON


def quote(s):
    return "'" + s.replace("'", "'\\''") + "'"


CHK = r'''
chk() {   # NAME WANT CMD [PATTERN...]
    n=$1; want=$2; cmd=$3; shift 3
    ( cd "$D/run" && eval "$cmd" ) > "$D/out" 2> "$D/err" < /dev/null
    rc=$?
    why=""
    [ "$rc" = "$want" ] || why="exit $rc, expected $want"
    cat "$D/out" "$D/err" > "$D/all"
    for p in "$@"; do
        case $p in
        +*) grep -E -q -e "${p#+}" "$D/all" || why="$why; no match for ${p#+}";;
        -*) grep -E -q -e "${p#-}" "$D/all" && why="$why; unexpected ${p#-}";;
        @*) ( cd "$D/run" && eval "${p#@}" ) > /dev/null 2>&1 || why="$why; failed: ${p#@}";;
        esac
    done
    if [ -z "$why" ]; then echo "PASS: $TN: $n"
    else echo "FAIL: $TN: $n ($why)"; head -c 600 "$D/all"; echo; fi
}
'''


def make_script(checks, path, bigsha):
    with open(path, 'w') as f:
        f.write('#!/bin/sh\n# generated by run_tests.py\n')
        f.write('rm -rf "$D/run"; mkdir -p "$D/run"\n')
        f.write(CHK)
        for c in checks:
            name, want, cmd = c[0], c[1], c[2]
            pats = ' '.join(quote(p.replace('$BIGSHA', bigsha)) for p in c[3:])
            f.write('chk %s %d %s %s\n' % (quote(name), want, quote(cmd), pats))
        f.write('rm -rf "$D/run"\necho "CHECKS""-DONE"\n')


# ---- host side ---------------------------------------------------------------------------
def build():
    if NO_BUILD:
        return
    for t in ('', 'fsimage', 'extras'):
        r = subprocess.run('make -j2 %s O=%s' % (t, O), shell=True, cwd=TOP, stdout=subprocess.DEVNULL,
                           stderr=subprocess.PIPE, text=True)
        if r.returncode:
            print(r.stderr[-3000:])
            sys.exit('build failed: make %s' % t)


def build_anchors_test():
    out = os.path.join(WORK, 'anchors_test')
    hc = os.path.join(HERE, '..')
    sh('gcc -std=gnu11 -O2 -Wall -Wextra -Werror -ffreestanding -nostdinc -isystem %s/user/include '
       '-fno-stack-protector -fno-pie -fno-pic -DK36_LIBC -I%s -I%s/third_party/bearssl/inc -nostdlib -static -no-pie '
       '-o %s %s/user/crt/crt0.o %s/anchors_test.c %s/hc_anchors.c %s/cacerts.c %s/extras/bearssl/libbearssl.a '
       '%s/user/libk36util.a %s/user/libk36c.a' % (TOP, hc, TOP, out, O, HERE, hc, hc, O, O, O))
    return out


def build_sha():
    out = os.path.join(WORK, 'k36sha256')
    sh('gcc -std=gnu11 -O2 -Wall -Wextra -Werror -ffreestanding -nostdinc -isystem %s/user/include '
       '-fno-stack-protector -fno-pie -fno-pic -DK36_LIBC -nostdlib -static -no-pie -o %s %s/user/crt/crt0.o '
       '%s/k36sha256.c %s/user/libk36util.a %s/user/libk36c.a' % (TOP, out, O, HERE, O, O))
    return out


def port_free(p):
    s = socket.socket()
    s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    try:
        s.bind(('0.0.0.0', p))
        return True
    except OSError:
        return False
    finally:
        s.close()


def env_for(T, H, IP, TD, D):
    e = dict(os.environ)
    e.update(T=T, H=H, IP=IP, TD=TD, D=D, TN=TOOL, CA=TD + '/ca.crt', BUNDLE=TD + '/bundle-plus-test.pem',
             K36_HOSTS=TD + '/hosts')
    for i in range(10):
        e['P%d' % i] = str(BASE + i)
    return e


def parse_results(text, where):
    n = 0
    for line in text.splitlines():
        m = re.match(r'(PASS|FAIL): (.*)', line.strip('\r'))
        if m:
            n += 1
            result(m.group(1) == 'PASS', '[%s] %s' % (where, m.group(2)))
        elif F and line.strip() and not line.startswith(('chk', 'n=')):
            pass
    return n


# ---- guest side --------------------------------------------------------------------------
class Guest:
    """One QEMU boot with user networking; serial on a unix socket read by a thread (the
    approach of tools/pkg/tests/qemu_pkg.py)."""

    def __init__(self, work, tag, cpu='qemu64,+x2apic', extra=()):
        self.ser = os.path.join(work, 'ser-%s.sock' % tag)
        if os.path.exists(self.ser):
            os.unlink(self.ser)
        vars_fd = os.path.join(work, 'OVMF_VARS.fd')
        shutil.copy('/usr/share/OVMF/OVMF_VARS_4M.fd', vars_fd)
        cmd = ['timeout', '1500', 'qemu-system-x86_64', '-machine', 'q35', '-cpu', cpu, '-m', '512M',
               '-drive', 'if=pflash,format=raw,readonly=on,file=/usr/share/OVMF/OVMF_CODE_4M.fd',
               '-drive', 'if=pflash,format=raw,file=' + vars_fd, '-no-reboot',
               '-drive', 'format=raw,file=' + os.path.join(work, 'disk.img'),
               '-drive', 'format=raw,file=' + os.path.join(work, 'k36fs.img'),
               '-netdev', 'user,id=n0', '-device', 'e1000,netdev=n0',
               '-display', 'none', '-serial', 'unix:%s,server=on,wait=off' % self.ser] + list(extra)
        self.qemu = subprocess.Popen(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        for _ in range(100):
            if os.path.exists(self.ser):
                break
            time.sleep(0.1)
        self.sock = socket.socket(socket.AF_UNIX)
        for _ in range(50):
            try:
                self.sock.connect(self.ser)
                break
            except OSError:
                time.sleep(0.1)
        self.buf = b''
        self.mark = 0
        self.lock = threading.Lock()
        self.logpath = os.path.join(work, 'serial-%s.log' % tag)
        self.log = open(self.logpath, 'wb')
        threading.Thread(target=self._reader, daemon=True).start()

    def _reader(self):
        while True:
            try:
                d = self.sock.recv(65536)
            except OSError:
                return
            if not d:
                return
            with self.lock:
                self.buf += d
            self.log.write(d)
            self.log.flush()

    def text(self, start=0):
        with self.lock:
            return self.buf[start:].decode('utf-8', 'replace')

    def expect(self, regex, timeout=120):
        end = time.time() + timeout
        r = re.compile(regex)
        while time.time() < end:
            t = self.text(self.mark)
            m = r.search(t)
            if m:
                self.mark += len(t[:m.end()].encode('utf-8', 'replace'))
                return m
            if self.qemu.poll() is not None:
                return None
            time.sleep(0.05)
        return None

    def send(self, s):
        for ch in s.encode():
            self.sock.send(bytes([ch]))
            time.sleep(0.002)

    def login(self):
        if not self.expect(r'login: ', 180):
            return False
        self.send('root\n')
        if not self.expect(r'Password: ', 30):
            return False
        self.send('root\n')
        return self.expect(r'[#$] $|[#$] \x1b', 30) is not None

    def stop(self):
        try:
            self.qemu.send_signal(signal.SIGTERM)
            self.qemu.wait(10)
        except Exception:
            self.qemu.kill()
        self.log.close()


def guest_image(sha_bin, bigsha):
    """Stage TOOL, k36sha256 and the test data, build the image, copy it to WORK, and
    rebuild O's normal image afterwards."""
    stage = os.path.join(WORK, 'stage')
    shutil.rmtree(stage, ignore_errors=True)
    os.makedirs(stage + '/usr/bin')
    td = stage + '/usr/share/k36test'
    os.makedirs(td)
    shutil.copy(os.path.join(O, 'extras', TOOL, 'prog'), stage + '/usr/bin/' + TOOL)
    shutil.copy(sha_bin, stage + '/usr/bin/k36sha256')
    for f in ('ca.crt', 'bundle-plus-test.pem'):
        shutil.copy(os.path.join(WORK, 'certs', f), td)
    shutil.copy(os.path.join(HERE, '..', 'ca-bundle.pem'), td)
    shutil.copy(os.path.join(WORK, 'anchors_test'), stage + '/usr/bin/anchors_test')
    with open(td + '/hosts', 'w') as f:
        f.write('127.0.0.1 localhost kern36\n10.0.2.2 good.test alias.test other.test qemu-host\n')
    shutil.copy(os.path.join(WORK, 'checks.sh'), td)
    with open(td + '/env.sh', 'w') as f:
        f.write('T=%s; H=good.test; IP=10.0.2.2; TD=/usr/share/k36test; D=/tmp/k36test; TN=%s\n' % (TOOL, TOOL))
        f.write('CA=$TD/ca.crt; BUNDLE=$TD/bundle-plus-test.pem; SHA=k36sha256; AT=anchors_test; BIGSHA=%s\n' % bigsha)
        f.write(' '.join('P%d=%d;' % (i, BASE + i) for i in range(10)) + '\n')
        f.write('K36_HOSTS=$TD/hosts\nexport T H IP TD D TN CA BUNDLE SHA AT BIGSHA P0 P1 P2 P3 P4 P5 P6 P7 P8 P9 K36_HOSTS\n')
    for t, extra in (('fsimage', 'ROOTFS_EXTRA=%s FSIMG_MB=192' % stage), ):
        sh('make %s O=%s %s >/dev/null' % (t, O, extra), cwd=TOP)
    shutil.copy(os.path.join(O, 'disk.img'), WORK)
    shutil.copy(os.path.join(O, 'k36fs.img'), WORK)
    sh('make fsimage O=%s >/dev/null' % O, cwd=TOP)


def scan_log(path, where):
    with open(path, 'rb') as f:
        t = f.read().decode('utf-8', 'replace')
    bad = [l for l in t.splitlines() if re.search(r'killed by SIG|panic|out of memory', l, re.I)]
    result(not bad, '[%s] serial log: no crash, panic or OOM kill%s' % (where, (': ' + bad[0][:150]) if bad else ''))
    return t


def guest_tests(bigsha):
    # boot 1: the default CPU (qemu64 without RDRAND, as `make run`), the right time
    g = Guest(WORK, 'main')
    try:
        if not result(g.login(), '[kern36] boot and log in (QEMU user networking)'):
            return
        g.send('. /usr/share/k36test/env.sh; mkdir -p $D; date -u; echo "==""READY"\n')
        result(g.expect(r'\n==READY', 30) is not None, '[kern36] test environment loaded')
        start = g.mark
        t0 = time.time()
        g.send('sh $TD/checks.sh 2>&1; echo "==""GUEST-DONE"\n')
        done = g.expect(r'\n==GUEST-DONE', 1200)
        result(done is not None, '[kern36] checks finished (%.0f s)' % (time.time() - t0))
        n = parse_results(g.text(start), 'kern36')
        result(n >= len(WGET if TOOL == 'wget' else CURL), '[kern36] all %d checks reported (%d)' %
               (len(WGET if TOOL == 'wget' else CURL), n))
        # timings under emulation
        if TOOL == 'curl':
            for what, url, extra in (('hello over https (RSA-2048 server, ECDHE)', 'https://$H:$P1/hello', ''),
                                     ('hello over https (ECDSA P-256 server)', 'https://$H:$P5/hello', ''),
                                     ('hello over plain http', 'http://$H:$P0/hello', ''),
                                     ('20 MiB over https', 'https://$H:$P1/big', ''),
                                     ('20 MiB over plain http', 'http://$H:$P0/big', '')):
                mk = g.mark
                g.send('$T -s --cacert $CA -o /dev/null -w "T%%{time_connect} %%{time_appconnect} %%{time_total}X\\n" %s; '
                       'echo "==""TIMED"\n' % url)
                m = g.expect(r'\nT([0-9.]+) ([0-9.]+) ([0-9.]+)X', 300)
                g.expect(r'\n==TIMED', 30)
                if m:
                    c, a, tt = (float(x) for x in m.groups())
                    TIMINGS.append('%s: connect %.3f s, TLS handshake done at %.3f s (%.3f s), total %.3f s' %
                                   (what, c, a, a - c if a else 0, tt))
                    if 'MiB' in what:
                        TIMINGS[-1] += ' (%.1f MiB/s)' % (20 / tt)
        else:
            g.send('cd $D && $T --ca-certificate=$CA -O /dev/null https://$H:$P1/big 2>&1 | tail -n 2; echo "==""TIMED"\n')
            m = g.expect(r"\((\S+B/s)\) - '/dev/null' saved", 300)
            g.expect(r'\n==TIMED', 30)
            if m:
                TIMINGS.append('wget 20 MiB over https: %s' % m.group(1))
        # without RDRAND (qemu64) kern36's getrandom() is a PRNG: the programs must say so
        st = g.mark
        g.send('$T %s https://$H:$P1/hello 2>&1 | grep -c "no RDRAND"; echo "==""RC"\n' %
               ('--cacert $CA' if TOOL == 'curl' else '-O /dev/null --ca-certificate=$CA'))
        m = g.expect(r'\n(\d+)\r?\n==RC', 120)
        result(m is not None and m.group(1) == '1', '[kern36 qemu64] weak-randomness warning printed (no RDRAND)')
        g.send('cd /; rm -rf $D; echo "==""CLEAN"\n')
        g.expect(r'\n==CLEAN', 60)
    finally:
        g.stop()
    text = scan_log(g.logpath, 'kern36')
    m = re.search(r'random source ([^\r\n]+)', text)
    if m:
        TIMINGS.append('kernel random source with -cpu qemu64: ' + m.group(1))
    # boot 2: RDRAND in the CPU, and a real-time clock that is wrong (2019)
    g = Guest(WORK, 'rdrand-clock', cpu='qemu64,+x2apic,+rdrand', extra=('-rtc', 'base=2019-06-01T12:00:00'))
    try:
        if not result(g.login(), '[kern36 +rdrand, clock 2019] boot and log in'):
            return
        g.send('. /usr/share/k36test/env.sh; date -u; echo "==""READY"\n')
        g.expect(r'\n==READY', 30)
        st = g.mark
        if TOOL == 'curl':
            g.send('$T -sS https://$H:$P1/hello --cacert $CA; echo "==""RC=$?"\n')
            want = '60'
        else:
            g.send('$T -O - https://$H:$P1/hello --ca-certificate=$CA; echo "==""RC=$?"\n')
            want = '5'
        m = g.expect(r'\n==RC=(\d+)', 120)
        out = g.text(st)
        result(m is not None and m.group(1) == want and 'system clock: 2019-06-01' in out and 'not yet valid' in out,
               '[kern36 clock 2019] valid certificate rejected as not yet valid, clock shown (exit %s)' %
               (m.group(1) if m else '?'))
        st = g.mark
        g.send('$T %s https://$H:$P4/hello; echo "==""RC=$?"\n' % ('-k' if TOOL == 'curl' else '-O - --no-check-certificate'))
        m = g.expect(r'\n==RC=(\d+)', 120)
        out = g.text(st)
        result(m is not None and m.group(1) == '0' and 'NOT verified' in out and 'RDRAND' not in out,
               '[kern36 +rdrand] insecure mode works; no weak-randomness warning with RDRAND')
    finally:
        g.stop()
    text = scan_log(g.logpath, 'kern36 +rdrand')
    m = re.search(r'random source ([^\r\n]+)', text)
    if m:
        TIMINGS.append('kernel random source with -cpu qemu64,+rdrand: ' + m.group(1))


def main():
    build()
    shutil.rmtree(WORK, ignore_errors=True)
    os.makedirs(WORK)
    sh('sh %s/mkcerts.sh %s/certs' % (HERE, WORK), stdout=subprocess.DEVNULL)
    big = os.path.join(WORK, 'certs', 'big.bin')
    with open(big, 'wb') as f:
        f.write(os.urandom(20 * 1024 * 1024))
    with open(big, 'rb') as f:
        bigsha = hashlib.sha256(f.read()).hexdigest()
    sha_bin = build_sha()
    at_bin = build_anchors_test()
    for i in range(10):
        if not port_free(BASE + i):
            sys.exit('port %d is in use: stop whatever runs there first' % (BASE + i))
    srv = subprocess.Popen([sys.executable, '-I', os.path.join(HERE, 'server.py'), os.path.join(WORK, 'certs'), str(BASE)],
                           stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True)
    try:
        if srv.stdout.readline().strip() != 'ready':
            sys.exit('test server did not start')
        checks = WGET if TOOL == 'wget' else CURL
        make_script(checks, os.path.join(WORK, 'checks.sh'), bigsha)
        td = os.path.join(WORK, 'td')
        os.makedirs(td)
        for f in ('ca.crt', 'bundle-plus-test.pem'):
            shutil.copy(os.path.join(WORK, 'certs', f), td)
        shutil.copy(os.path.join(HERE, '..', 'ca-bundle.pem'), td)
        with open(td + '/hosts', 'w') as f:
            f.write('127.0.0.1 localhost good.test alias.test other.test\n')
        e = env_for(os.path.join(O, 'extras', TOOL, 'prog'), 'good.test', '127.0.0.1', td, os.path.join(WORK, 'scratch'))
        e.update(SHA=sha_bin, AT=at_bin, BIGSHA=bigsha)
        os.makedirs(e['D'])
        print('== host: %s (%d checks)' % (TOOL, len(checks)), flush=True)
        r = subprocess.run(['sh', os.path.join(HERE, '..', 'mkcacerts.sh'), '--check', O], stdout=subprocess.PIPE,
                           stderr=subprocess.STDOUT, text=True)
        result(r.returncode == 0, '[host] built-in CA table (cacerts.c) = the 112 certificates of ca-bundle.pem '
               'parsed by the same code as --cacert')
        r = subprocess.run(['timeout', '900', 'sh', os.path.join(WORK, 'checks.sh')], env=e, stdout=subprocess.PIPE,
                           stderr=subprocess.STDOUT, text=True, errors='replace')
        n = parse_results(r.stdout, 'host')
        result(n == len(checks) and 'CHECKS-DONE' in r.stdout, '[host] all %d checks reported (%d)' % (len(checks), n))
        if F:
            print(r.stdout[-4000:])
        if not HOST_ONLY:
            print('== kern36 (QEMU): %s' % TOOL, flush=True)
            guest_image(sha_bin, bigsha)
            guest_tests(bigsha)
    finally:
        srv.terminate()
        srv.wait()
    for t in TIMINGS:
        print('INFO: ' + t)
    print('%s: %d passed, %d failed' % (TOOL, P, F))
    sys.exit(1 if F else 0)


main()
