#!/usr/bin/env python3
"""run_net_tests.py - end-to-end network tests of kern36 in QEMU with user-mode networking.

    python3 kernel/tests/net/run_net_tests.py BUILD_DIR [--quick] [--nobuild] [--only NAME,...]

Builds the kernel, the userland, the test programs (user/tests/net) and a root image with
them (/tests/net), starts helper services on the host (an HTTP server with random files, the
fake DNS server, a UDP echo server, TCP sinks), then boots kern36 several times:

  main    e1000 (82540EM), INTx, DHCP at boot; everything below
  msi     e1000e (82574L), MSI: transfers, httpd load, socket API
  poll    e1000 with net=poll (no interrupts): transfers, socket API
  i82545  e1000-82545em: DHCP + ping
  nonic   no network card: boot, loopback only
  rtl     an RTL8139 (QEMU cannot emulate the laptop's RTL8168): the "no driver" line

Prints PASS/FAIL lines and a summary with throughput numbers; exit status 1 on failure.
Run directories of failed guests are kept (console.log inside)."""
import hashlib, http.server, os, random, re, socket, socketserver, subprocess, sys, threading, time
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from k36net import Guest, make_disk, free_port

TOP = os.path.abspath(os.path.join(os.path.dirname(__file__), '..', '..', '..'))
results = []
numbers = {}


def check(name, cond, detail=''):
    results.append((name, bool(cond)))
    print('%s %s%s' % ('PASS' if cond else 'FAIL', name, '' if cond else ': ' + str(detail)[:600]), flush=True)
    return cond


# ---- host services ------------------------------------------------------------------------

class Quiet(http.server.SimpleHTTPRequestHandler):
    def log_message(self, *a):
        pass


def start_http(root):
    port = free_port()
    handler = lambda *a, **k: Quiet(*a, directory=root, **k)
    srv = socketserver.ThreadingTCPServer(('0.0.0.0', port), handler)
    srv.daemon_threads = True
    threading.Thread(target=srv.serve_forever, daemon=True).start()
    return port


def start_udp_echo():
    port = free_port()
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.bind(('0.0.0.0', port))

    def loop():
        while True:
            d, a = s.recvfrom(65536)
            s.sendto(d, a)
    threading.Thread(target=loop, daemon=True).start()
    return port


class TcpSink:
    """Accepts one connection, reads to EOF (sha256), then answers and closes."""
    def __init__(self, reply=None, hold=False):
        self.port = free_port()
        self.ls = socket.socket()
        self.ls.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.ls.bind(('0.0.0.0', self.port))
        self.ls.listen(4)
        self.result = None
        self.event = threading.Event()
        self.reply, self.hold = reply, hold
        threading.Thread(target=self.run, daemon=True).start()

    def run(self):
        c, _ = self.ls.accept()
        h, n = hashlib.sha256(), 0
        try:
            while True:
                d = c.recv(65536)
                if not d: break
                h.update(d)
                n += len(d)
            self.result = ('eof', n, h.hexdigest())
            if self.reply: c.sendall(self.reply)
        except ConnectionResetError:
            self.result = ('rst', n, h.hexdigest())
        c.close()
        self.event.set()


def pattern_bytes(n, seed):
    out = bytearray(n)
    for i in range(n):
        out[i] = ((i * 2654435761 + seed) >> 13) & 0xff
    return bytes(out)


def counts(g):
    rc, out = g.run('/tests/net/nettool counts', 20)
    m = re.search(r'sockets=(\d+) tcbs=(\d+) timewait=(\d+) pkts=(\d+) sockbuf=(\d+) memfree_kb=(-?\d+)', out)
    return dict(zip(['sockets', 'tcbs', 'timewait', 'pkts', 'sockbuf', 'memfree'], map(int, m.groups()))) if m else None


def http_load(port, path, expect_sha, conns, total):
    """`total` GETs over `conns` parallel connections; returns (ok, bad, seconds)."""
    ok = bad = 0
    lock = threading.Lock()
    todo = list(range(total))

    def worker():
        nonlocal ok, bad
        while True:
            with lock:
                if not todo: return
                todo.pop()
            try:
                s = socket.create_connection(('127.0.0.1', port), timeout=30)
                s.sendall(('GET %s HTTP/1.1\r\nHost: x\r\n\r\n' % path).encode())
                data = b''
                while True:
                    d = s.recv(65536)
                    if not d: break
                    data += d
                s.close()
                head, _, body = data.partition(b'\r\n\r\n')
                good = head.startswith(b'HTTP/1.1 200') and hashlib.sha256(body).hexdigest() == expect_sha
            except OSError:
                good = False
            with lock:
                if good: ok += 1
                else: bad += 1
    t0 = time.time()
    th = [threading.Thread(target=worker) for _ in range(conns)]
    for t in th: t.start()
    for t in th: t.join()
    return ok, bad, time.time() - t0


# ---- the guests -----------------------------------------------------------------------------

def user_net(nic, fwds=()):
    nd = 'user,id=n0' + ''.join(',hostfwd=%s' % f for f in fwds)
    return ['-netdev', nd, '-device', '%s,netdev=n0' % nic]


def boot(odir, net, name, cmdline=''):
    disk = make_disk(odir, cmdline, name) if cmdline else None
    g = Guest(odir, net=net, disk=disk, name=name)
    g.login()
    return g


def finish(g, failed_before):
    t = g.text()
    check('%s: no kernel panic' % g.dir.split('-')[-2], 'panic' not in t.lower())
    g.quit()
    if sum(1 for _, ok in results if not ok) == failed_before:
        g.cleanup()
    else:
        print('  (console kept in %s)' % g.dir)


def common_transfer_tests(g, tag, hport, dnsport, quick):
    rc, out = g.run('/tests/net/net_libc_test -s -d 10.0.2.2:%d' % dnsport, 180)
    m = re.search(r'net_libc_test: (\d+) passed, (\d+) failed', out)
    check('%s: socket API / resolver conformance (net_libc_test)' % tag, rc == 0 and m,
          '\n'.join(l for l in out.splitlines() if l.startswith('FAIL'))[:800] or out[-500:])
    if m: numbers['%s libc tests' % tag] = m.group(1)
    size = 4 if quick else 16
    rc, out = g.run('fetch -o /tmp/f.bin http://10.0.2.2:%d/f%dm.bin && /tests/net/nettool sha256 /tmp/f.bin' % (hport, size), 300)
    m = re.search(r'(\d+) bytes in ([\d.]+) s \((\d+) KiB/s\)', out)
    want = SHAS['f%dm.bin' % size]
    check('%s: fetch %d MiB from the host, SHA-256 matches' % (tag, size), rc == 0 and want in out, out[-400:])
    if m: numbers['%s fetch %d MiB (KiB/s)' % (tag, size)] = m.group(3)
    g.run('rm -f /tmp/f.bin', 20)


SHAS = {}


def main():
    odir = os.path.abspath(sys.argv[1])
    quick = '--quick' in sys.argv
    only = None
    if '--only' in sys.argv:
        only = set(sys.argv[sys.argv.index('--only') + 1].split(','))
    want = lambda n: only is None or n in only
    os.makedirs(odir, exist_ok=True)
    print('building ...', flush=True)
    if '--nobuild' not in sys.argv:       # --nobuild: keep the kernel/disk.img already in odir
        subprocess.run(['make', '-s', '-j2', '-C', TOP, 'O=' + odir], check=True, stdout=subprocess.DEVNULL)
    extra = os.path.join(odir, 'net-tests-root')
    subprocess.run(['rm', '-rf', extra], check=True)
    subprocess.run([os.path.join(TOP, 'kernel/tests/net/build_tests.sh'), odir, extra + '/tests/net'], check=True)
    subprocess.run(['make', '-s', '-C', TOP, 'fsimage', 'O=' + odir, 'ROOTFS_EXTRA=' + extra, 'PKG=0'], check=True,
                   stdout=subprocess.DEVNULL)

    www = os.path.join(odir, 'net-www')
    os.makedirs(www, exist_ok=True)
    rnd = random.Random(36)
    for mb in (1, 4, 16):
        data = bytes(rnd.getrandbits(8) for _ in range(mb << 20)) if mb == 1 else None
        if data is None:
            data = (SHA_BASE * ((mb << 20) // len(SHA_BASE) + 1))[:mb << 20]
        open(os.path.join(www, 'f%dm.bin' % mb), 'wb').write(data)
        SHAS['f%dm.bin' % mb] = hashlib.sha256(data).hexdigest()
    hport = start_http(www)
    dnsport = free_port()
    dns = subprocess.Popen([sys.executable, os.path.join(TOP, 'kernel/tests/net/fakedns.py'), str(dnsport)],
                           stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    uport = start_udp_echo()
    time.sleep(0.5)
    try:
        if want('main'): test_main(odir, hport, dnsport, uport, quick)
        if want('msi'): test_variant(odir, 'msi', 'e1000e', '', hport, dnsport, quick, 'msi')
        if want('poll'): test_variant(odir, 'poll', 'e1000', 'net=poll', hport, dnsport, quick, 'poll')
        if want('i82545'): test_small(odir, 'i82545', 'e1000-82545em', r'82545EM.*interrupts: intx')
        if want('nonic'): test_nonic(odir)
        if want('rtl'): test_rtl(odir)
    finally:
        dns.kill()
    failed = [n for n, ok in results if not ok]
    print('\n==== network tests: %d passed, %d failed' % (len(results) - len(failed), len(failed)))
    for k, v in numbers.items():
        print('  %-48s %s' % (k, v))
    for n in failed:
        print('  FAILED: ' + n)
    sys.exit(1 if failed else 0)


SHA_BASE = bytes(random.Random(7).getrandbits(8) for _ in range(1 << 20))


def test_main(odir, hport, dnsport, uport, quick):
    f0 = sum(1 for _, ok in results if not ok)
    p_http, p_nc, p_udp = free_port(), free_port(), free_port()
    g = boot(odir, user_net('e1000', ['tcp::%d-:80' % p_http, 'tcp::%d-:7000' % p_nc, 'udp::%d-:7001' % p_udp]), 'main')
    t = g.text()
    check('main: driver line at boot', re.search(r'net: eth0: e1000 \(Intel 82540EM\).*interrupts: intx, link up', t), t[-2000:])
    check('main: DHCP lease at boot', re.search(r'dhcp: eth0: 10\.0\.2\.15 netmask 255\.255\.255\.0 gateway 10\.0\.2\.2', t))
    rc, out = g.run('ifconfig eth0; route -n; cat /etc/resolv.conf', 30)
    check('main: ifconfig/route/resolv.conf', 'inet 10.0.2.15' in out and re.search(r'0\.0\.0\.0\s+10\.0\.2\.2\s+0\.0\.0\.0\s+UG', out)
          and 'nameserver 10.0.2.3' in out, out)
    rc, out = g.run('ping -c 3 10.0.2.2', 30)
    check('main: ping the gateway', rc == 0 and '3 received' in out, out)
    rc, out = g.run('ping -c 2 -W 2 10.0.2.77', 30)
    check('main: ping an absent LAN host (ARP fails, no reply)', rc == 1 and '0 received' in out, out)
    rc, out = g.run('host nonexistent.invalid', 60)
    check('main: DNS through QEMU\'s resolver (answer: no such name)', 'not found' in out, out)
    rc, out = g.run('echo "nameserver 10.0.2.2" > /tmp/rc.conf; K36_RESOLV_CONF=/tmp/rc.conf K36_DNS_PORT=%d host www.chain.test' % dnsport, 60)
    check('main: DNS CNAME chain through the guest stack', 'b.chain.test has address 10.3.3.3' in out and 'is an alias for' in out, out)
    common_transfer_tests(g, 'main', hport, dnsport, quick)

    # httpd in the guest, many concurrent connections from the host through the forward
    rc, out = g.run('cp /tmp/x /dev/null 2>/dev/null; fetch -q -o /var/www/f1m.bin http://10.0.2.2:%d/f1m.bin && httpd -q' % hport, 120)
    check('main: httpd starts', rc == 0 and 'serving /var/www on port 80' in out, out)
    time.sleep(1)
    ok, bad, secs = http_load(p_http, '/f1m.bin', SHAS['f1m.bin'], 16, 60 if quick else 200)
    check('main: httpd: concurrent 1 MiB downloads, all SHA-256 correct', bad == 0 and ok > 0, '%d ok %d bad' % (ok, bad))
    numbers['main httpd 1 MiB GETs x16 parallel (req/s)'] = '%.1f (%d requests, %.1f MiB/s)' % (ok / secs, ok, ok / secs)
    ok, bad, secs = http_load(p_http, '/index.html', hashlib.sha256(open(os.path.join(TOP, 'rootfs/var/www/index.html'), 'rb').read()).hexdigest(),
                              32, 300 if quick else 2000)
    check('main: httpd: small pages, 32 parallel connections', bad == 0, '%d ok %d bad' % (ok, bad))
    numbers['main httpd small pages x32 (req/s)'] = '%.0f (%d requests)' % (ok / secs, ok)
    s = socket.create_connection(('127.0.0.1', p_http), timeout=10)
    s.sendall(b'GET /../etc/shadow HTTP/1.0\r\n\r\n')
    resp = s.recv(4096)
    check('main: httpd refuses ".."', resp.startswith(b'HTTP/1.1 403'), resp[:80])

    # nc: host -> guest, 16 MiB, half-close; guest answers after EOF
    n = 4 << 20 if quick else 16 << 20
    g.send('/tests/net/nettool tcpsink 7000')
    g.expect(r'listening 7000', 20)
    time.sleep(0.2)
    data = (SHA_BASE * (n // len(SHA_BASE) + 1))[:n]
    t0 = time.time()
    s = socket.create_connection(('127.0.0.1', p_nc), timeout=60)
    s.sendall(data)
    s.shutdown(socket.SHUT_WR)
    reply = b''
    while True:
        d = s.recv(4096)
        if not d: break
        reply += d
    dt = time.time() - t0
    g.expect(r'[#$] ', 30)
    check('main: host->guest TCP %d MiB with half-close, guest replies after EOF' % (n >> 20),
          reply.decode().strip() == 'OK %d %s' % (n, hashlib.sha256(data).hexdigest()), reply[:200])
    numbers['main host->guest TCP (MiB/s)'] = '%.1f' % (n / dt / 1048576)
    # guest -> host
    sink = TcpSink(reply=b'THANKS\n')
    t0 = time.time()
    rc, out = g.run('/tests/net/nettool tcpsrc 10.0.2.2 %d %d 5' % (sink.port, n), 300)
    dt = time.time() - t0
    sink.event.wait(10)
    exp = hashlib.sha256(pattern_bytes(n, 5)).hexdigest() if n <= 4 << 20 else None
    m = re.search(r'SENT (\d+) ([0-9a-f]+)', out)
    check('main: guest->host TCP %d MiB, half-close, reply received' % (n >> 20),
          rc == 0 and m and sink.result and sink.result[0] == 'eof' and sink.result[1] == n and sink.result[2] == m.group(2)
          and 'REPLY THANKS' in out and (exp is None or exp == m.group(2)), (out, sink.result))
    numbers['main guest->host TCP (MiB/s)'] = '%.1f' % (n / dt / 1048576)
    # nc itself, both directions
    open(os.path.join(odir, 'net-www', 'nc.txt'), 'w').write('hello from the host\n' * 1000)
    sink2 = TcpSink(reply=b'bye\n')
    rc, out = g.run('fetch -q -o /tmp/nc.txt http://10.0.2.2:%d/nc.txt && nc -w 20 10.0.2.2 %d < /tmp/nc.txt' % (hport, sink2.port), 60)
    sink2.event.wait(10)
    check('main: nc client: stdin to the host, half-close, reply printed',
          'bye' in out and sink2.result and sink2.result[1] == 20000, (out[-200:], sink2.result))
    g.send('nc -l 7000 > /tmp/ncl.out')
    time.sleep(2.0)
    for attempt in range(5):                     # slirp resets us if nc is not listening yet
        try:
            s = socket.create_connection(('127.0.0.1', p_nc), timeout=20)
            s.sendall(b'line one\nline two\n')
            break
        except OSError:
            time.sleep(1)
    s.shutdown(socket.SHUT_WR)
    eof = s.recv(10)
    s.close()
    g.expect(r'[#$] ', 20)
    rc, out = g.run('cat /tmp/ncl.out', 20)
    check('main: nc -l: receives until EOF and exits', 'line one\nline two' in out and eof == b'', out)

    # UDP
    rc, out = g.run('/tests/net/nettool udpping 10.0.2.2 %d 200 1400' % uport, 120)
    check('main: UDP echo through the host, 200 x 1400 bytes', rc == 0 and 'UDPPING ok=' in out, out)
    g.send('/tests/net/nettool udpsink 7001 3')
    g.expect(r'listening 7001', 10)
    u = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    payloads = [b'a' * 10, b'b' * 1000, b'c' * 1472]
    for p in payloads:
        u.sendto(p, ('127.0.0.1', p_udp))
        time.sleep(0.2)
    g.expect(r'[#$] ', 20)
    t = g.text()
    check('main: UDP host->guest datagrams intact',
          all(('UDP %d %s' % (len(p), hashlib.sha256(p).hexdigest())) in t for p in payloads), t[-600:])

    # error paths
    rc, out = g.run('/tests/net/nettool connect 10.0.2.2 1', 30)
    check('main: connect refused -> ECONNREFUSED', 'CONNECT ECONNREFUSED' in out, out)
    rc, out = g.run('/tests/net/nettool connect 10.0.2.77 80', 30)
    check('main: connect to an absent LAN host -> EHOSTUNREACH (ARP)', 'CONNECT EHOSTUNREACH' in out, out)
    rc, out = g.run('route del default; /tests/net/nettool connect 192.0.2.1 80; route add default gw 10.0.2.2', 30)
    check('main: no route -> ENETUNREACH', 'CONNECT ENETUNREACH' in out, out)
    # a TCP blackhole: drop everything to 10.0.2.2 port 9 at the guest's own route? Use the
    # gateway route to an unrouted host with SYN retries 2: 1 + 2 + 4 s
    rc, out = g.run('route add -host 10.0.2.99 gw 10.0.2.2; /tests/net/nettool connect 10.0.2.99 81 2; route del -host 10.0.2.99', 60)
    check('main: connect timeout (TCP_SYNCNT 2) -> ETIMEDOUT or refused by slirp',
          re.search(r'CONNECT (ETIMEDOUT|ECONNREFUSED|EHOSTUNREACH)', out), out)
    numbers['main connect timeout case'] = (re.search(r'CONNECT \S+ \d+ms', out) or [out[-80:]])[0]

    # sockets and processes
    rc, out = g.run('/tests/net/nettool pollmany 200', 120)
    check('main: poll/select readiness over 200 TCP pairs', rc == 0 and 'errors=0' in out, out)
    rc, out = g.run('/tests/net/nettool forkclose', 60)
    check('main: socket shared across fork, closed in every order', rc == 0 and 'errors=0' in out, out)
    for unread in (False, True):
        sink = TcpSink(hold=True)
        g.send('/tests/net/nettool hold 10.0.2.2 %d%s &' % (sink.port, ' unread' if unread else ''))
        m = g.expect(r'HOLDING pid (\d+)', 20)
        time.sleep(0.5)
        if m:
            g.run('kill -9 %s' % m.group(1), 20)
        sink.event.wait(10)
        check('main: killed process closes its connection (%s)' % ('peer sees FIN' if not unread else 'FIN, nothing unread'),
              sink.result and sink.result[0] == 'eof', sink.result)
    # killing with unread data -> RST. Through QEMU's user networking the host only sees what
    # slirp makes of it (it closes its host socket either way), so check the guest's counter.
    ls = socket.socket()
    ls.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    port = free_port()
    ls.bind(('0.0.0.0', port))
    ls.listen(1)
    rc, out = g.run('netstat -s | grep tcp_rst_out', 20)
    rst0 = int((re.search(r'tcp_rst_out\s+(\d+)', out) or [0, '0'])[1])
    g.send('/tests/net/nettool hold 10.0.2.2 %d unread &' % port)
    m = g.expect(r'HOLDING pid (\d+)', 20)
    c, _ = ls.accept()
    c.sendall(b'data the guest never reads')
    time.sleep(0.5)
    g.run('kill -9 %s' % (m.group(1) if m else '0'), 20)
    time.sleep(0.5)
    rc, out = g.run('netstat -s | grep tcp_rst_out', 20)
    rst1 = int((re.search(r'tcp_rst_out\s+(\d+)', out) or [0, '0'])[1])
    check('main: killed process with unread data resets the connection (RST sent)', rst1 == rst0 + 1, (rst0, rst1))
    c.close()
    ls.close()

    # unprivileged user
    rc, out = g.run('su student -c "/tests/net/nettool perms; ping -c 1 10.0.2.2"', 30)
    check('main: unprivileged: no raw sockets, no ports < 1024, no interface changes', 'PERMS errors=0' in out
          and 'raw sockets need root' in out, out)

    # link down / up during a transfer: 48 MiB guest -> host, cable pulled for 3 s
    n = 48 << 20
    sink = TcpSink(reply=b'DONE\n')
    g.send('/tests/net/nettool tcpsrc 10.0.2.2 %d %d 9' % (sink.port, n))
    time.sleep(1.5)
    g.monitor('set_link n0 off')
    time.sleep(3)
    g.monitor('set_link n0 on')
    m = g.expect(r'SENT (\d+) ([0-9a-f]{64})', 300)
    sink.event.wait(30)
    t = g.text()
    check('main: cable unplugged for 3 s during a 48 MiB transfer: link down/up logged, data intact',
          'eth0: link down' in t and 'eth0: link up' in t and m and sink.result and sink.result[1] == n and
          sink.result[2] == m.group(2), (t[-600:], sink.result))
    g.expect(r'[#$] ', 10)
    rc, out = g.run('netstat -s | grep -E "tcp_rexmt|tcp_timeouts|tcp_fast"', 20)
    numbers['main retransmissions after link toggle'] = ' '.join(out.split())

    # leak check: stress, then wait for TIME_WAIT to drain and compare to the baseline
    base = counts(g)
    rc, out = g.run('/tests/net/nettool stress %d 8' % (300 if quick else 3000), 900)
    check('main: %d loopback connections (8 at a time), data checked' % (300 if quick else 3000), rc == 0 and 'bad=0' in out, out)
    ok, bad, secs = http_load(p_http, '/index.html', hashlib.sha256(open(os.path.join(TOP, 'rootfs/var/www/index.html'), 'rb').read()).hexdigest(),
                              16, 200 if quick else 1000)
    check('main: more httpd load during the leak test', bad == 0, '%d ok %d bad' % (ok, bad))
    mid = counts(g)
    time.sleep(65)                                   # TIME_WAIT is 60 s
    after = counts(g)
    print('  counts: base %s, after stress %s, after 65 s %s' % (base, mid, after), flush=True)
    check('main: no leak: sockets/TCBs/packets/socket buffers back to baseline, free memory stable',
          base and after and after['sockets'] == base['sockets'] and
          after['tcbs'] == base['tcbs'] - base['timewait'] and
          after['pkts'] == 0 and after['sockbuf'] == base['sockbuf'] and after['timewait'] == 0 and
          abs(after['memfree'] - base['memfree']) < 2048, (base, mid, after))
    numbers['main peak TIME_WAIT during stress'] = mid['timewait'] if mid else '?'
    g.run('kill $(cat /var/run/dhcp.eth0.pid) 2>/dev/null; true', 10)
    finish(g, f0)


def test_variant(odir, tag, nic, cmdline, hport, dnsport, quick, mode):
    f0 = sum(1 for _, ok in results if not ok)
    p_http = free_port()
    g = boot(odir, user_net(nic, ['tcp::%d-:80' % p_http]), tag, cmdline)
    t = g.text()
    check('%s: %s card, interrupts: %s' % (tag, nic, mode), re.search(r'net: eth0: .*interrupts: %s, link up' % mode, t), t[-1500:])
    check('%s: DHCP lease' % tag, 'dhcp: eth0: 10.0.2.15' in t)
    rc, out = g.run('ping -c 3 10.0.2.2', 30)
    check('%s: ping the gateway' % tag, rc == 0 and '3 received' in out, out)
    common_transfer_tests(g, tag, hport, dnsport, quick)
    rc, out = g.run('fetch -q -o /var/www/f1m.bin http://10.0.2.2:%d/f1m.bin && httpd -q' % hport, 120)
    time.sleep(1)
    ok, bad, secs = http_load(p_http, '/f1m.bin', SHAS['f1m.bin'], 8, 40 if quick else 100)
    check('%s: httpd concurrent downloads' % tag, bad == 0 and ok > 0, '%d ok %d bad' % (ok, bad))
    numbers['%s httpd 1 MiB GETs x8 (MiB/s)' % tag] = '%.1f' % (ok / secs)
    rc, out = g.run('/tests/net/nettool pollmany 50; /tests/net/nettool stress 200 4', 300)
    check('%s: poll + loopback stress' % tag, 'POLLMANY n=50 errors=0' in out and 'bad=0' in out, out)
    finish(g, f0)


def test_small(odir, tag, nic, regex):
    f0 = sum(1 for _, ok in results if not ok)
    g = boot(odir, user_net(nic), tag)
    t = g.text()
    check('%s: driver line' % tag, re.search(regex, t), t[-1500:])
    rc, out = g.run('ping -c 2 10.0.2.2', 30)
    check('%s: DHCP + ping' % tag, 'dhcp: eth0: 10.0.2.15' in t and rc == 0, out)
    finish(g, f0)


def test_nonic(odir):
    f0 = sum(1 for _, ok in results if not ok)
    g = Guest(odir, net=['-net', 'none'], name='nonic')
    t0 = time.time()
    g.login()
    t = g.text()
    check('nonic: boots without a card, says so, no DHCP delay',
          'no supported network card found' in t and 'dhcp' not in t and time.time() - t0 < 90, t[-1500:])
    rc, out = g.run('ifconfig; /tests/net/net_libc_test | tail -1', 120)
    check('nonic: loopback works (socket API tests)', 'lo: flags' in out and 'eth0' not in out and ' 0 failed' in out, out)
    finish(g, f0)


def test_rtl(odir):
    f0 = sum(1 for _, ok in results if not ok)
    g = Guest(odir, net=['-netdev', 'user,id=n0', '-device', 'rtl8139,netdev=n0'], name='rtl')
    g.login()
    t = g.text()
    check('rtl: Realtek card reported with "no driver yet"', re.search(r'net: .*10ec:8139 Realtek RTL8139.*no driver yet', t), t[-1500:])
    finish(g, f0)


if __name__ == '__main__':
    main()
