#!/usr/bin/env python3
"""peer_tests.py - packet-level tests of kern36's stack: a Python program on the host plays
the other machine on a private Ethernet link (QEMU "-netdev dgram": every UDP datagram is one
Ethernet frame) and sends crafted frames: ARP corner cases, ICMP, IP fragments (out of order,
duplicated, overlapping, missing, floods), TCP segments out of order / duplicated / across the
32-bit sequence wrap, lost segments that force retransmission (fast retransmit and RTO), zero
windows, RSTs in every state, SYN floods, malformed headers with oversized lengths, and tens of
thousands of random and mutated frames - checking kern36's answers and that it never panics.

    python3 kernel/tests/net/peer_tests.py BUILD_DIR [--nic e1000|e1000e] [--cmdline 'net=poll']
                                           [--fuzz N] [--only a,b]

BUILD_DIR must already hold disk.img and a k36fs.img with /tests/net (run_net_tests.py builds
one). The guest is 10.9.0.2 (MAC 52:54:00:12:34:56), the peer 10.9.0.1."""
import hashlib, os, random, re, socket, struct, sys, threading, time
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from k36net import Guest, free_port, make_disk
import pkt
from pkt import ACK, FIN, PSH, RST, SYN

GUEST_IP, PEER_IP = '10.9.0.2', '10.9.0.1'
GUEST_MAC, PEER_MAC = '52:54:00:12:34:56', '02:00:00:00:00:01'
results = []
numbers = {}


def check(name, cond, detail=''):
    results.append((name, bool(cond)))
    print('%s %s%s' % ('PASS' if cond else 'FAIL', name, '' if cond else ': ' + str(detail)[:700]), flush=True)
    return cond


class Peer:
    def __init__(self, lport, gport):
        self.s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.s.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4 << 20)
        self.s.bind(('127.0.0.1', lport))
        self.target = ('127.0.0.1', gport)
        self.q = []
        self.cv = threading.Condition()
        self.mac = PEER_MAC
        self.answer_arp = True
        self.rx_count = 0
        threading.Thread(target=self.loop, daemon=True).start()

    def loop(self):
        while True:
            raw, _ = self.s.recvfrom(65536)
            f = pkt.Frame(raw)
            self.rx_count += 1
            if f.arp and f.arp['op'] == 1 and f.arp['tpa'] == PEER_IP and self.answer_arp:
                self.send(pkt.eth(f.src, self.mac, 0x0806, pkt.arp(2, self.mac, PEER_IP, f.arp['sha'], f.arp['spa'])))
            with self.cv:
                self.q.append((time.time(), f))
                if len(self.q) > 20000: del self.q[:10000]
                self.cv.notify_all()

    def send(self, frame):
        # QEMU's dgram backend takes a zero-length datagram for "connection closed" and stops
        # reading the socket: never send one.
        self.s.sendto(frame or b'\0', self.target)

    def send_ip(self, ippkt, dst=GUEST_MAC):
        self.send(pkt.eth(dst, self.mac, 0x0800, ippkt))

    def wait(self, pred, timeout=5.0):
        end = time.time() + timeout
        with self.cv:
            while True:
                for i, (t, f) in enumerate(self.q):
                    try:
                        ok = pred(f)
                    except Exception:
                        ok = False
                    if ok:
                        del self.q[i]
                        self.last_time = t
                        return f
                left = end - time.time()
                if left <= 0: return None
                self.cv.wait(left)

    def collect(self, pred, duration):
        end = time.time() + duration
        out = []
        while True:
            f = self.wait(pred, max(0, end - time.time()))
            if not f: return out
            out.append((self.last_time, f))

    def clear(self):
        with self.cv:
            self.q = []


def is_tcp(sport=None, dport=None, flags=None, noflags=0):
    def p(f):
        if not f.tcp or f.ip['src'] != GUEST_IP: return False
        t = f.tcp
        if sport is not None and t['sport'] != sport: return False
        if dport is not None and t['dport'] != dport: return False
        if flags is not None and (t['flags'] & flags) != flags: return False
        if t['flags'] & noflags: return False
        return True
    return p


class Conn:
    """The peer's end of one TCP connection (sequence bookkeeping, segment helpers)."""
    def __init__(self, peer, lport, gport, iss):
        self.p, self.lport, self.gport = peer, lport, gport
        self.snd = iss & 0xffffffff
        self.rcv = 0
        self.got = b''

    def seg(self, flags, data=b'', seq=None, ack=None, win=65535, mss=None):
        f = pkt.tcp(PEER_IP, GUEST_IP, self.lport, self.gport, self.snd if seq is None else seq,
                    self.rcv if ack is None else ack, flags, win, data, mss)
        self.p.send_ip(pkt.ipv4(PEER_IP, GUEST_IP, 6, f, ident=random.randint(0, 65535)))
        if flags & FIN and seq is None:
            self.snd = (self.snd + len(data) + 1) & 0xffffffff     # our FIN takes a number

    def wait(self, flags=None, timeout=5, noflags=0, cond=None):
        pr = is_tcp(self.gport, self.lport, flags, noflags)
        return self.p.wait(lambda f: pr(f) and (cond is None or cond(f)), timeout)

    def connect(self, mss=1460):
        self.seg(SYN, mss=mss)
        r = self.wait(SYN | ACK)
        if not r: return None
        self.snd = (self.snd + 1) & 0xffffffff
        self.rcv = (r.tcp['seq'] + 1) & 0xffffffff
        self.seg(ACK)
        return r


def guest_server(g, port, cmd='tcpsink'):
    g.send('/tests/net/nettool %s %d' % (cmd, port))
    return g.expect(r'listening %d' % port, 20)


def accept_from_guest(peer, port, timeout=10, mss=1000, win=65535, iss=5000):
    """Wait for the guest's SYN to PEER_IP:port and complete the handshake."""
    syn = peer.wait(is_tcp(dport=port, flags=SYN, noflags=ACK), timeout)
    if not syn: return None, None
    c = Conn(peer, port, syn.tcp['sport'], iss)
    c.rcv = (syn.tcp['seq'] + 1) & 0xffffffff
    c.seg(SYN | ACK, mss=mss, win=win)
    c.snd = (c.snd + 1) & 0xffffffff
    a = c.wait(ACK, 5)
    return c, syn


def receive_stream(c, total_timeout=60, drop=lambda idx, f: False, win=65535, on_seg=None, ack_each=True):
    """Act as a receiver: reassemble the guest's data until its FIN; ACK cumulatively (so a
    hole makes duplicate ACKs). drop(i, frame) -> True discards the i-th data segment."""
    ooo = {}
    idx = 0
    fin_seq = None
    end = time.time() + total_timeout
    log = []
    while time.time() < end:
        f = c.wait(None, max(0.1, end - time.time()))
        if not f: break
        t = f.tcp
        log.append((time.time(), t['seq'], len(t['data']), t['flags']))
        if t['flags'] & RST: return None, log
        if on_seg: on_seg(f)
        if t['data'] or t['flags'] & FIN:
            i = idx
            idx += 1
            if drop(i, f): continue
            if t['data']: ooo[t['seq']] = t['data']
            if t['flags'] & FIN: fin_seq = (t['seq'] + len(t['data'])) & 0xffffffff
            # advance
            moved = True
            while moved:
                moved = False
                for s, d in list(ooo.items()):
                    off = (c.rcv - s) & 0xffffffff
                    if off < 0x80000000 and off < len(d):
                        c.got += d[off:]
                        c.rcv = (c.rcv + len(d) - off) & 0xffffffff
                        del ooo[s]
                        moved = True
                    elif off < 0x80000000 and off >= len(d):
                        del ooo[s]
                        moved = True
            fin_now = fin_seq is not None and fin_seq == c.rcv
            if fin_now: c.rcv = (c.rcv + 1) & 0xffffffff
            if ack_each or fin_now: c.seg(ACK, win=win)
            if fin_now: return c.got, log
    return None, log


# ---- tests ---------------------------------------------------------------------------------------

def t_arp(g, p):
    p.clear()
    p.send(pkt.eth(pkt.BCAST, PEER_MAC, 0x0806, pkt.arp(1, PEER_MAC, PEER_IP, '00:00:00:00:00:00', GUEST_IP)))
    r = p.wait(lambda f: f.arp and f.arp['op'] == 2 and f.arp['spa'] == GUEST_IP, 3)
    check('arp: request answered with the guest MAC', r and r.arp['sha'] == GUEST_MAC and r.dst == PEER_MAC, r)
    p.send(pkt.eth(pkt.BCAST, PEER_MAC, 0x0806, pkt.arp(1, PEER_MAC, PEER_IP, '00:00:00:00:00:00', '10.9.0.77')))
    r = p.wait(lambda f: f.arp and f.arp['op'] == 2, 1)
    check('arp: request for another address ignored', r is None, r)
    # gratuitous ARP moves 10.9.0.1 to a new MAC: the guest's replies follow
    new = '02:00:00:00:00:99'
    p.send(pkt.eth(pkt.BCAST, new, 0x0806, pkt.arp(1, new, PEER_IP, '00:00:00:00:00:00', PEER_IP)))
    time.sleep(0.2)
    p.send_ip(pkt.ipv4(PEER_IP, GUEST_IP, 1, pkt.icmp(8, 0, 0x12340001, b'garp')))
    r = p.wait(lambda f: f.icmp and f.icmp['type'] == 0, 3)
    check('arp: gratuitous ARP updates the cache (reply goes to the new MAC)', r and r.dst == new, r and r.dst)
    p.send(pkt.eth(pkt.BCAST, PEER_MAC, 0x0806, pkt.arp(1, PEER_MAC, PEER_IP, '00:00:00:00:00:00', PEER_IP)))
    time.sleep(0.2)
    # someone else claims the guest's address
    p.send(pkt.eth(pkt.BCAST, '02:00:00:00:00:66', 0x0806, pkt.arp(2, '02:00:00:00:00:66', GUEST_IP, PEER_MAC, PEER_IP)))
    check('arp: address conflict detected and logged', g.expect(r'address conflict: 10\.9\.0\.2', 5), g.text()[-300:])
    for bad in (b'\x00\x01', pkt.arp(1, PEER_MAC, PEER_IP, '00:00:00:00:00:00', GUEST_IP)[:20],
                struct.pack('!HHBBH', 1, 0x0800, 8, 4, 1) + b'\0' * 24,
                pkt.arp(1, 'ff:ff:ff:ff:ff:ff', PEER_IP, '00:00:00:00:00:00', GUEST_IP)):
        p.send(pkt.eth(pkt.BCAST, PEER_MAC, 0x0806, bad))
    r = p.wait(lambda f: f.arp and f.arp['op'] == 2, 1)
    check('arp: malformed requests ignored', r is None, r)


def t_icmp(g, p):
    p.clear()
    data = bytes(range(256)) * 4
    p.send_ip(pkt.ipv4(PEER_IP, GUEST_IP, 1, pkt.icmp(8, 0, 0xbeef0007, data)))
    r = p.wait(lambda f: f.icmp and f.icmp['type'] == 0, 3)
    check('icmp: echo reply (id, seq, data, checksums)', r and r.icmp['rest'] == 0xbeef0007 and r.icmp['data'] == data
          and r.icmp['csum_ok'] and r.ip['csum_ok'] and r.ip['dst'] == PEER_IP, r)
    p.send_ip(pkt.ipv4(PEER_IP, '10.9.0.255', 1, pkt.icmp(8, 0, 1, b'b')), dst=pkt.BCAST)
    p.send_ip(pkt.ipv4(PEER_IP, '255.255.255.255', 1, pkt.icmp(8, 0, 1, b'b')), dst=pkt.BCAST)
    r = p.wait(lambda f: f.icmp and f.icmp['type'] == 0, 1)
    check('icmp: broadcast echo ignored', r is None, r)
    bad = bytearray(pkt.icmp(8, 0, 5, b'xx'))
    bad[2] ^= 1
    p.send_ip(pkt.ipv4(PEER_IP, GUEST_IP, 1, bytes(bad)))
    r = p.wait(lambda f: f.icmp and f.icmp['type'] == 0, 1)
    check('icmp: bad checksum dropped', r is None, r)
    p.send_ip(pkt.ipv4(PEER_IP, GUEST_IP, 99, b'unknown protocol'))
    r = p.wait(lambda f: f.icmp and f.icmp['type'] == 3, 2)
    check('icmp: protocol unreachable for protocol 99', r and r.icmp['code'] == 2, r)
    p.send_ip(pkt.ipv4(PEER_IP, GUEST_IP, 17, pkt.udp(PEER_IP, GUEST_IP, 5555, 4444, b'hello')))
    r = p.wait(lambda f: f.icmp and f.icmp['type'] == 3, 2)
    check('icmp: port unreachable for a closed UDP port, quoting our header',
          r and r.icmp['code'] == 3 and r.icmp['data'][20:24] == struct.pack('!HH', 5555, 4444), r)
    p.send_ip(pkt.ipv4(PEER_IP, GUEST_IP, 17, pkt.udp(PEER_IP, GUEST_IP, 5555, 4444, b'hello', bad_csum=True)))
    r = p.wait(lambda f: f.icmp, 1)
    check('udp: bad checksum dropped silently', r is None, r)
    # ICMP error about an ICMP error: never answered
    p.send_ip(pkt.ipv4(PEER_IP, GUEST_IP, 1, pkt.icmp(3, 3, 0, pkt.ipv4(GUEST_IP, PEER_IP, 99, b'12345678'))))
    r = p.wait(lambda f: f.icmp, 1)
    check('icmp: no error about an error', r is None, r)


def t_fragments(g, p):
    p.clear()
    g.send('/tests/net/nettool udpsink 7100 4')
    g.expect('listening 7100', 10)
    rnd = random.Random(1)
    d1 = bytes(rnd.getrandbits(8) for _ in range(4000))
    u = pkt.udp(PEER_IP, GUEST_IP, 6000, 7100, d1)
    fr = pkt.fragments(PEER_IP, GUEST_IP, 17, u, 1480, 0x4242)
    for f in (fr[2], fr[0], fr[0], fr[1]):        # out of order, with a duplicate
        p.send_ip(f)
    m = g.expect(r'UDP 4000 ([0-9a-f]{64})', 5)
    check('ip: fragments out of order + duplicate reassembled', m and m.group(1) == hashlib.sha256(d1).hexdigest(), g.text()[-300:])
    d2 = bytes(rnd.getrandbits(8) for _ in range(3000))
    u = pkt.udp(PEER_IP, GUEST_IP, 6000, 7100, d2)
    small = pkt.fragments(PEER_IP, GUEST_IP, 17, u, 512, 0x4343)
    big = pkt.fragments(PEER_IP, GUEST_IP, 17, u, 1024, 0x4343)
    for f in small[::2] + big[1:2] + small[1::2]:  # overlapping pieces of the same datagram
        p.send_ip(f)
    m = g.expect(r'UDP 3000 ([0-9a-f]{64})', 5)
    check('ip: overlapping fragments reassembled', m and m.group(1) == hashlib.sha256(d2).hexdigest(), g.text()[-300:])
    d3 = bytes(rnd.getrandbits(8) for _ in range(200))
    tiny = pkt.fragments(PEER_IP, GUEST_IP, 17, pkt.udp(PEER_IP, GUEST_IP, 6000, 7100, d3), 8, 0x4444)
    rnd.shuffle(tiny)
    for f in tiny: p.send_ip(f)
    m = g.expect(r'UDP 200 ([0-9a-f]{64})', 5)
    check('ip: 26 tiny 8-byte fragments, shuffled', m and m.group(1) == hashlib.sha256(d3).hexdigest(), g.text()[-300:])
    # the first fragment alone: ICMP time exceeded (reassembly) after 30 s
    p.clear()
    p.send_ip(pkt.ipv4(PEER_IP, GUEST_IP, 17, pkt.udp(PEER_IP, GUEST_IP, 6001, 7101, b'q' * 2000)[:1480], ident=0x7777, mf=True))
    r = p.wait(lambda f: f.icmp and f.icmp['type'] == 11 and f.icmp['data'][4:6] == b'\x77\x77', 40)
    check('ip: reassembly timeout -> ICMP time exceeded (code 1) quoting the fragment',
          r and r.icmp['code'] == 1 and struct.unpack('!H', r.icmp['data'][4:6])[0] == 0x7777, r)
    # a datagram that would exceed 65535 bytes
    p.send_ip(pkt.ipv4(PEER_IP, GUEST_IP, 17, b'x' * 1000, ident=0x4545, off=65000, mf=True))
    p.send_ip(pkt.ipv4(PEER_IP, GUEST_IP, 17, b'x' * 1000, ident=0x4545, off=64800))
    # a flood of incomplete datagrams: bounded table
    for i in range(300):
        p.send_ip(pkt.ipv4(PEER_IP, GUEST_IP, 17, pkt.udp(PEER_IP, GUEST_IP, 6000, 7100, b'z' * 1472)[:1480],
                           ident=10000 + i, mf=True))
    time.sleep(1)
    g.send('\x03')                      # stop udpsink
    g.expect(r'[#$] ', 5)
    rc, out = g.run('netstat -s | grep -E "ip_reasm|ip_frag"', 20)
    pend = int((re.search(r'ip_reasm_pending\s+(\d+)', out) or [0, '99'])[1])
    check('ip: 300 incomplete datagrams: reassembly table stays bounded', pend <= 16, out)


def t_tcp_passive(g, p):
    p.clear()
    guest_server(g, 7200)
    c = Conn(p, 41000, 7200, 1000)
    c.seg(SYN, mss=1000)
    r = c.wait(SYN | ACK)
    check('tcp: SYN-ACK with our ISN acked and an MSS option', r and r.tcp['ack'] == 1001 and r.tcp['mss'] == 1460, r)
    if not r: return
    c.snd, c.rcv = 1001, (r.tcp['seq'] + 1) & 0xffffffff
    c.seg(ACK)
    data = bytes(random.Random(2).getrandbits(8) for _ in range(3000))
    S = lambda a, b: c.seg(ACK | PSH, data[a:b], seq=1001 + a)
    p.clear()
    S(1000, 2000)
    r1 = c.wait(ACK, 2)
    S(2000, 3000)
    r2 = c.wait(ACK, 2)
    S(1000, 2000)
    r3 = c.wait(ACK, 2)
    S(500, 1500)
    r4 = c.wait(ACK, 2)
    check('tcp: out-of-order, duplicate and overlapping segments get immediate duplicate ACKs',
          all(x and x.tcp['ack'] == 1001 for x in (r1, r2, r3, r4)), (r1, r2, r3, r4))
    S(0, 1000)
    r5 = c.wait(ACK, 2, cond=lambda f: f.tcp['ack'] == 4001)
    check('tcp: the missing segment fills the hole: cumulative ACK of everything', r5 is not None, r5)
    c.snd = 4001
    c.seg(FIN | ACK)
    reply, log = receive_stream(c, 10)
    sha = hashlib.sha256(data).hexdigest()
    check('tcp: data intact, EOF, reply and FIN from the guest', reply and reply.decode().strip() == 'OK 3000 %s' % sha, (reply, log[-5:]))
    g.expect(r'[#$] ', 5)

    # across the 32-bit wrap
    guest_server(g, 7200)
    c = Conn(p, 41001, 7200, 0xffffffff - 1500)
    r = c.connect()
    data = bytes(random.Random(3).getrandbits(8) for _ in range(6000))
    for off in range(0, 6000, 1000):
        c.seg(ACK, data[off:off + 1000], seq=(c.snd + off) & 0xffffffff)
    c.snd = (c.snd + 6000) & 0xffffffff
    c.seg(FIN | ACK)
    reply, log = receive_stream(c, 10)
    check('tcp: sequence numbers wrap around 2^32 inside the stream',
          reply and reply.decode().strip() == 'OK 6000 %s' % hashlib.sha256(data).hexdigest(), (reply, log[-4:]))
    g.expect(r'[#$] ', 5)

    # FIN before the gap is filled: no early EOF
    guest_server(g, 7200)
    c = Conn(p, 41002, 7200, 77777)
    c.connect()
    c.seg(ACK | FIN, b'B' * 500, seq=c.snd + 500)
    time.sleep(0.3)
    c.seg(ACK, b'A' * 500)
    c.snd += 1001                                # 1000 data bytes + our FIN
    reply, log = receive_stream(c, 10)
    check('tcp: early (out-of-order) FIN delivered only after the gap',
          reply and reply.decode().strip() == 'OK 1000 %s' % hashlib.sha256(b'A' * 500 + b'B' * 500).hexdigest(), reply)
    g.expect(r'[#$] ', 5)

    # delayed ACKs: one small segment is acked late, the second full segment at once
    guest_server(g, 7200)
    c = Conn(p, 41003, 7200, 1)
    c.connect(mss=1460)
    p.clear()
    t0 = time.time()
    c.seg(ACK | PSH, b'x' * 100)
    a = c.wait(ACK, 2)
    dt1 = time.time() - t0
    c.snd += 100
    t0 = time.time()
    c.seg(ACK, b'y' * 1460)
    c.seg(ACK, b'z' * 1460, seq=c.snd + 1460)
    a2 = c.wait(ACK, 2, cond=lambda f: f.tcp['ack'] == (c.snd + 2920) & 0xffffffff)
    dt2 = time.time() - t0
    c.snd += 2920
    check('tcp: delayed ACK for a lone segment (~40 ms), immediate ACK every 2nd full segment',
          a and a2 and dt1 >= 0.02 and dt2 < dt1, (dt1, dt2))
    numbers['delayed ACK delay (ms)'] = '%.0f (2 full segments: %.0f)' % (dt1 * 1000, dt2 * 1000)
    c.seg(FIN | ACK)
    receive_stream(c, 10)
    g.expect(r'[#$] ', 5)


def t_tcp_rst(g, p):
    # SYN_RCVD + RST: the embryonic connection disappears
    p.clear()
    guest_server(g, 7200)
    c = Conn(p, 42000, 7200, 500)
    c.seg(SYN)
    r = c.wait(SYN | ACK)
    c.seg(RST, seq=501, ack=0)
    time.sleep(0.2)
    c.seg(ACK, seq=501, ack=(r.tcp['seq'] + 1) if r else 0)
    rr = c.wait(RST, 2)
    check('tcp RST in SYN_RCVD: embryonic connection dropped (later ACK gets RST)', r and rr, (r, rr))
    # ESTABLISHED: in-window RST with the wrong sequence -> challenge ACK, connection lives
    c = Conn(p, 42001, 7200, 900)
    c.connect()
    p.clear()
    c.seg(RST, seq=c.snd + 100)
    ch = c.wait(ACK, 2, noflags=RST)
    c.seg(RST, seq=c.snd + 10000000)
    none = c.wait(None, 0.5)
    c.seg(SYN, seq=c.snd)                        # SYN in a synchronized state
    ch2 = c.wait(ACK, 2, noflags=SYN | RST)
    c.seg(ACK | PSH, b'still alive')
    c.snd += 11
    c.seg(FIN | ACK)
    reply, log = receive_stream(c, 10)
    check('tcp RST in ESTABLISHED, wrong sequence: challenge ACK (RFC 5961), connection survives',
          ch is not None and reply is not None and reply.startswith(b'OK 11'), (ch, reply))
    check('tcp: RST outside the window ignored, SYN gets a challenge ACK', none is None and ch2 is not None, (none, ch2))
    g.expect(r'[#$] ', 5)
    # ESTABLISHED: exact RST resets the guest's reader
    guest_server(g, 7200)
    c = Conn(p, 42002, 7200, 1300)
    c.connect()
    c.seg(ACK, b'partial')
    c.snd += 7
    time.sleep(0.2)
    c.seg(RST, seq=c.snd)
    m = g.expect(r'read error: (Connection reset by peer)', 5)
    check('tcp RST in ESTABLISHED (exact sequence): the reader gets ECONNRESET', m, g.text()[-300:])
    g.expect(r'[#$] ', 5)
    # SYN_SENT: RST|ACK -> ECONNREFUSED
    p.clear()
    g.send('/tests/net/nettool connect %s 8001' % PEER_IP)
    syn = p.wait(is_tcp(dport=8001, flags=SYN), 5)
    if syn:
        p.send_ip(pkt.ipv4(PEER_IP, GUEST_IP, 6, pkt.tcp(PEER_IP, GUEST_IP, 8001, syn.tcp['sport'], 0,
                                                         syn.tcp['seq'] + 1, RST | ACK, 0)))
    m = g.expect(r'CONNECT (\S+) (\d+)ms', 10)
    check('tcp RST in SYN_SENT -> ECONNREFUSED', m and m.group(1) == 'ECONNREFUSED', m and m.group(0))
    # an unacceptable RST|ACK in SYN_SENT is ignored; the SYN is retransmitted
    g.send('/tests/net/nettool connect %s 8009 1' % PEER_IP)
    syn = p.wait(is_tcp(dport=8009, flags=SYN), 5)
    if syn:
        p.send_ip(pkt.ipv4(PEER_IP, GUEST_IP, 6, pkt.tcp(PEER_IP, GUEST_IP, 8009, syn.tcp['sport'], 0,
                                                         syn.tcp['seq'] + 1000, RST | ACK, 0)))
    again = p.wait(is_tcp(dport=8009, flags=SYN), 3)
    m = g.expect(r'CONNECT (\S+) (\d+)ms', 10)
    check('tcp: RST with a wrong ACK in SYN_SENT ignored (SYN retransmitted)', again and m and m.group(1) == 'ETIMEDOUT', m and m.group(0))
    # FIN_WAIT_1 / FIN_WAIT_2 / CLOSE_WAIT / LAST_ACK via guest-as-client connections
    for state, script in (('FIN_WAIT_2', 'ackfin'), ('FIN_WAIT_1', 'nofin'), ('LAST_ACK', 'lastack')):
        p.clear()
        g.send('/tests/net/nettool tcpsrc %s 8010 1000' % PEER_IP)
        c, syn = accept_from_guest(p, 8010)
        if not c:
            check('tcp RST in %s' % state, False, 'no SYN')
            continue
        fin = None
        end = time.time() + 5
        while time.time() < end:
            f = c.wait(None, 1)
            if not f: continue
            if f.tcp['data']:
                c.rcv = (f.tcp['seq'] + len(f.tcp['data'])) & 0xffffffff
            if f.tcp['flags'] & FIN:
                fin = f
                break
        if script == 'ackfin':
            c.rcv = (c.rcv + 1) & 0xffffffff
            c.seg(ACK)                       # guest -> FIN_WAIT_2
        elif script == 'lastack':
            c.rcv = (c.rcv + 1) & 0xffffffff
            c.seg(ACK | PSH, b'OK\n')
            c.snd += 3
            c.seg(FIN | ACK)                       # guest reads EOF, closes -> LAST_ACK... it acks our FIN
            c.wait(ACK, 2)
        time.sleep(0.3)
        rc, out = g.run('netstat -t -a | grep 8010 | head -3', 10) if script != 'nofin' else (0, '')
        c.seg(RST, seq=c.snd)
        m = g.expect(r'SENT 1000|REPLY|[#$] ', 10)
        time.sleep(0.3)
        rc2, out2 = g.run('netstat -t -a | grep ":8010" | grep -v TIME_WAIT | wc -l', 10)
        check('tcp RST in %s (guest closing): connection gone' % state, fin is not None and out2.strip().endswith('0'),
              (fin, out, out2))


def t_tcp_active(g, p):
    # SYN retransmission timing and ETIMEDOUT
    p.clear()
    g.send('/tests/net/nettool connect %s 8002 2' % PEER_IP)
    syns = p.collect(is_tcp(dport=8002, flags=SYN), 9)
    m = g.expect(r'CONNECT (\S+) (\d+)ms', 15)
    gaps = [b[0] - a[0] for a, b in zip(syns, syns[1:])]
    check('tcp: SYN retransmitted with exponential backoff (1 s, 2 s), then ETIMEDOUT',
          len(syns) == 3 and 0.8 < gaps[0] < 1.6 and 1.7 < gaps[1] < 3.0 and m and m.group(1) == 'ETIMEDOUT', (gaps, m and m.group(0)))
    if m: numbers['connect timeout with TCP_SYNCNT=2'] = m.group(2) + ' ms'
    # ICMP port unreachable: hard error
    g.send('/tests/net/nettool connect %s 8003' % PEER_IP)
    syn = p.wait(is_tcp(dport=8003, flags=SYN), 5)
    if syn:
        p.send_ip(pkt.ipv4(PEER_IP, GUEST_IP, 1, pkt.icmp(3, 3, 0, syn.ip['raw'][:28])))
    m = g.expect(r'CONNECT (\S+) (\d+)ms', 10)
    check('tcp: ICMP port unreachable aborts the connection attempt (ECONNREFUSED)', m and m.group(1) == 'ECONNREFUSED' and int(m.group(2)) < 900, m and m.group(0))
    # ICMP host unreachable: soft error reported at the timeout
    g.send('/tests/net/nettool connect %s 8004 1' % PEER_IP)
    syn = p.wait(is_tcp(dport=8004, flags=SYN), 5)
    if syn:
        p.send_ip(pkt.ipv4(PEER_IP, GUEST_IP, 1, pkt.icmp(3, 1, 0, syn.ip['raw'][:28])))
    m = g.expect(r'CONNECT (\S+) (\d+)ms', 10)
    check('tcp: ICMP host unreachable is soft: EHOSTUNREACH at the timeout', m and m.group(1) == 'EHOSTUNREACH' and int(m.group(2)) > 2500, m and m.group(0))

    # loss of one segment in a stream: fast retransmit after 3 duplicate ACKs
    n = 200000
    p.clear()
    g.send('/tests/net/nettool tcpsrc %s 8005 %d 11' % (PEER_IP, n))
    c, syn = accept_from_guest(p, 8005, mss=1000)
    first_drop = {}

    def drop(i, f):
        if i == 10 and 'x' not in first_drop:
            first_drop['x'] = (time.time(), f.tcp['seq'])
            return True
        return False
    rexmit = []

    def on_seg(f):
        if 'x' in first_drop and f.tcp['seq'] == first_drop['x'][1] and f.tcp['data']:
            rexmit.append(time.time())
    got, log = receive_stream(c, 60, drop=drop, on_seg=on_seg)
    c.seg(ACK | PSH, b'OK\n')
    c.snd += 3
    c.seg(FIN | ACK)
    m = g.expect(r'SENT (\d+) ([0-9a-f]{64})', 20)
    ok = got is not None and m and len(got) == n and hashlib.sha256(got).hexdigest() == m.group(2)
    dt = rexmit[0] - first_drop['x'][0] if rexmit and 'x' in first_drop else None
    check('tcp: a lost segment is recovered by fast retransmit (well before the RTO), data intact',
          ok and dt is not None and dt < 0.5, (dt, got and len(got), log[-3:]))
    if dt is not None: numbers['fast retransmit after loss (ms)'] = '%.0f' % (dt * 1000)
    c.wait(ACK, 2)
    g.expect(r'[#$] ', 5)

    # loss of the last segment: only the retransmission timer can recover it
    n = 5000
    p.clear()
    g.send('/tests/net/nettool tcpsrc %s 8006 %d 12' % (PEER_IP, n))
    c, syn = accept_from_guest(p, 8006, mss=1000)
    drops = {}

    def drop_last(i, f):
        if f.tcp['flags'] & FIN and 'fin' not in drops:
            drops['fin'] = time.time()
            return True
        return False
    times = []
    got, log = receive_stream(c, 30, drop=drop_last, on_seg=lambda f: times.append((time.time(), f.tcp['flags'] & FIN)))
    fin_times = [t for t, fl in times if fl]
    c.seg(ACK | PSH, b'OK\n')
    c.snd += 3
    c.seg(FIN | ACK)
    m = g.expect(r'SENT (\d+) ([0-9a-f]{64})', 20)
    rto = fin_times[1] - fin_times[0] if len(fin_times) >= 2 else None
    check('tcp: a lost FIN is retransmitted by the RTO timer (>= 200 ms), stream intact',
          got and len(got) == n and m and hashlib.sha256(got).hexdigest() == m.group(2) and rto and rto >= 0.18, (rto, got and len(got)))
    if rto: numbers['RTO for a lost FIN (ms)'] = '%.0f' % (rto * 1000)
    c.wait(ACK, 2)
    g.expect(r'[#$] ', 5)

    # zero window: the guest probes, then continues when the window opens
    n = 30000
    p.clear()
    g.send('/tests/net/nettool tcpsrc %s 8007 %d 13' % (PEER_IP, n))
    c, syn = accept_from_guest(p, 8007, mss=1000, win=2000)
    buf = b''
    end = time.time() + 5
    while len(buf) < 2000 and time.time() < end:
        f = c.wait(None, 1)
        if f and f.tcp['data'] and f.tcp['seq'] == c.rcv:
            buf += f.tcp['data']
            c.rcv = (c.rcv + len(f.tcp['data'])) & 0xffffffff
    c.seg(ACK, win=0)
    probes = p.collect(is_tcp(sport=c.gport, dport=8007), 3.0)
    c.got = buf
    c.seg(ACK, win=65535)                         # window opens
    got, log = receive_stream(c, 30)
    c.seg(ACK | PSH, b'OK\n')
    c.snd += 3
    c.seg(FIN | ACK)
    m = g.expect(r'SENT (\d+) ([0-9a-f]{64})', 20)
    check('tcp: zero window: the guest sends window probes and resumes when it opens',
          len(probes) >= 1 and all(len(f.tcp['data']) == 0 for _, f in probes) and got and len(got) == n
          and m and hashlib.sha256(got).hexdigest() == m.group(2), (len(probes), got and len(got)))
    numbers['zero-window probes in 3 s'] = len(probes)
    c.wait(ACK, 2)
    g.expect(r'[#$] ', 5)

    # simultaneous close: our FIN crosses the guest's FIN -> CLOSING -> TIME_WAIT
    p.clear()
    g.send('/tests/net/nettool tcpsrc %s 8008 10 14' % PEER_IP)
    c, syn = accept_from_guest(p, 8008)
    fin = c.wait(FIN, 5)
    if fin:
        c.rcv = (fin.tcp['seq'] + len(fin.tcp['data'])) & 0xffffffff
        c.seg(FIN | ACK)                          # does not acknowledge the guest's FIN
        a = c.wait(ACK, 2, cond=lambda f: f.tcp['ack'] == c.snd)
        c.rcv = (c.rcv + 1) & 0xffffffff
        c.seg(ACK)
    time.sleep(0.5)
    rc, out = g.run('netstat -t -a | grep ":8008"', 10)
    check('tcp: simultaneous close ends in TIME_WAIT', fin and 'TIME_WAIT' in out, out)
    g.expect(r'[#$] ', 3)

    # killing a process: FIN when nothing is unread, RST with unread data
    for unread in (False, True):
        p.clear()
        g.send('/tests/net/nettool hold %s 8011%s &' % (PEER_IP, ' unread' if unread else ''))
        c, syn = accept_from_guest(p, 8011)
        m = g.expect(r'HOLDING pid (\d+)', 10)
        if c:
            c.seg(ACK | PSH, b'data')
            c.snd += 4
            c.wait(ACK, 2)
        if m: g.run('kill -9 %s' % m.group(1), 10)
        f = c.wait(None, 3, cond=lambda f: f.tcp['flags'] & (FIN | RST)) if c else None
        want = RST if unread else FIN
        check('tcp: killed process: %s' % ('RST (unread data)' if unread else 'FIN'), f and f.tcp['flags'] & want, f)
        if c and f and not unread:
            c.rcv = (f.tcp['seq'] + 1) & 0xffffffff
            c.seg(FIN | ACK)
        g.expect(r'[#$] ', 2)


def t_synflood(g, p):
    p.clear()
    guest_server(g, 7300)
    rnd = random.Random(5)
    t0 = time.time()
    N = 4000
    for i in range(N):
        sp = rnd.randint(1024, 65000)
        p.send_ip(pkt.ipv4(PEER_IP, GUEST_IP, 6, pkt.tcp(PEER_IP, GUEST_IP, sp, 7300, rnd.getrandbits(32), 0, SYN)))
    synacks = p.collect(is_tcp(sport=7300, flags=SYN | ACK), 1.0)
    numbers['SYN flood: SYNs sent / SYN-ACKs seen'] = '%d / %d in %.1f s' % (N, len(synacks), time.time() - t0)
    time.sleep(1.5)                                # the embryonic ones have now retransmitted
    c = Conn(p, 60999, 7300, 4242)
    ok = None
    for attempt in range(8):
        c.seg(SYN)
        ok = c.wait(SYN | ACK, 1.0, cond=lambda f: f.tcp['ack'] == 4243)
        if ok: break
    if ok:
        c.snd, c.rcv = 4243, (ok.tcp['seq'] + 1) & 0xffffffff
        c.seg(ACK)
        c.seg(ACK | PSH, b'legit')
        c.snd += 5
        c.seg(FIN | ACK)
        reply, log = receive_stream(c, 10)
    else:
        reply = None
    check('tcp: SYN flood of %d: kernel bounded and alive, a real client still connects' % N,
          reply and reply.startswith(b'OK 5'), (ok, reply))
    g.expect(r'[#$] ', 5)
    rc, out = g.run('netstat -s | grep -E "tcp_synq_drop|tcbs"', 10)
    check('tcp: SYN queue limit enforced (drops counted)', re.search(r'tcp_synq_drop\s+[1-9]', out), out)


def malformed_frames():
    G, P = GUEST_IP, PEER_IP
    good_tcp = pkt.tcp(P, G, 1234, 7200, 1, 0, SYN)
    frames = [
        pkt.ipv4(P, G, 6, good_tcp)[:10],                              # truncated IP header
        pkt.ipv4(P, G, 6, good_tcp, bad_csum=True),                    # header checksum
        pkt.ipv4(P, G, 6, good_tcp, ihl=15),                           # IHL past the packet
        pkt.ipv4(P, G, 6, good_tcp, ihl=3),                            # IHL < 5
        pkt.ipv4(P, G, 6, good_tcp, tot_len=65535),                    # total length > frame
        pkt.ipv4(P, G, 6, good_tcp, tot_len=10),                       # total length < header
        bytes([0x65]) + pkt.ipv4(P, G, 6, good_tcp)[1:],               # IPv6 version nibble
        pkt.ipv4(P, G, 6, pkt.tcp(P, G, 1234, 7200, 1, 0, SYN, doff=15)),      # TCP doff > len
        pkt.ipv4(P, G, 6, pkt.tcp(P, G, 1234, 7200, 1, 0, SYN, doff=2)),       # TCP doff < 5
        pkt.ipv4(P, G, 6, pkt.tcp(P, G, 1234, 7200, 1, 0, SYN, options=b'\x02\x00\x05\xb4')),   # MSS len 0
        pkt.ipv4(P, G, 6, pkt.tcp(P, G, 1234, 7200, 1, 0, SYN, options=b'\x02\x28\x05\xb4')),   # option past end
        pkt.ipv4(P, G, 6, pkt.tcp(P, G, 1234, 7200, 1, 0, SYN | FIN | RST | 0x20)),             # christmas tree
        pkt.ipv4(P, G, 6, pkt.tcp(P, G, 0, 7200, 1, 0, SYN)),                                   # port 0
        pkt.ipv4(P, G, 6, good_tcp[:12]),                              # truncated TCP
        pkt.ipv4(P, G, 6, pkt.tcp(P, G, 1234, 7200, 1, 0, SYN, bad_csum=True)),
        pkt.ipv4(P, G, 17, pkt.udp(P, G, 1, 7100, b'abc', length=65535)),   # UDP length > datagram
        pkt.ipv4(P, G, 17, pkt.udp(P, G, 1, 7100, b'abc', length=3)),       # UDP length < 8
        pkt.ipv4(P, G, 17, b'\x00\x01'),                               # truncated UDP
        pkt.ipv4(P, G, 1, b'\x08'),                                    # truncated ICMP
        pkt.ipv4(P, G, 1, pkt.icmp(3, 3, 0, b'\x45' + b'\0' * 7)),     # error quoting garbage
        pkt.ipv4(P, G, 1, pkt.icmp(3, 3, 0, b'\x4f' + b'\0' * 30)),    # quoted IHL 15
        pkt.ipv4(P, G, 17, b'x' * 100, off=8, mf=False, ident=99),    # last fragment only
        pkt.ipv4(P, G, 17, b'x' * 7, off=0, mf=True, ident=98),       # fragment not multiple of 8
        pkt.ipv4(P, G, 17, b'', off=0, mf=True, ident=97),            # empty fragment
        pkt.ipv4(P, G, 6, good_tcp, options=b'\x07\x27' + b'\0' * 37, ihl=15),  # options
        pkt.ipv4('255.255.255.255', G, 1, pkt.icmp(8, 0, 1, b'x')),   # martian source
        pkt.ipv4('127.0.0.1', G, 1, pkt.icmp(8, 0, 1, b'x')),         # loopback from the wire
        pkt.ipv4('224.0.0.1', G, 1, pkt.icmp(8, 0, 1, b'x')),         # multicast source
        pkt.ipv4(P, '10.9.0.99', 1, pkt.icmp(8, 0, 1, b'x')),         # not for us
    ]
    return frames


def t_malformed(g, p):
    p.clear()
    guest_server(g, 7200)
    for f in malformed_frames():
        p.send_ip(f)
    for f in (b'\0', b'\0' * 13, pkt.eth(GUEST_MAC, PEER_MAC, 0x0800, b'')[:14], pkt.eth(GUEST_MAC, PEER_MAC, 0x86dd, b'\x60' * 60),
              pkt.eth(GUEST_MAC, PEER_MAC, 0x8100, b'\0' * 60), b'\xff' * 1514, b'\x00' * 3000):
        p.send(f)
    time.sleep(0.5)
    answered = p.collect(lambda f: f.ip and f.ip['src'] == GUEST_IP and f.icmp and f.icmp['type'] == 0, 0.5)
    check('malformed: no echo answered from martian/broadcast/loopback sources', not answered, answered)
    p.send_ip(pkt.ipv4(PEER_IP, GUEST_IP, 1, pkt.icmp(8, 0, 0x5150001, b'alive?')))
    r = p.wait(lambda f: f.icmp and f.icmp['type'] == 0 and f.icmp['rest'] == 0x5150001, 3)
    check('malformed: %d bad frames, guest alive and answering' % (len(malformed_frames()) + 7), r, r)
    c = Conn(p, 43000, 7200, 1)
    c.connect()
    c.seg(ACK | PSH, b'ok')
    c.snd += 2
    c.seg(FIN | ACK)
    reply, log = receive_stream(c, 10)
    check('malformed: TCP still works afterwards', reply and reply.startswith(b'OK 2'), reply)
    g.expect(r'[#$] ', 5)


def mutate(rnd, frame):
    b = bytearray(frame)
    for _ in range(rnd.randint(1, 6)):
        i = rnd.randrange(14, len(b)) if len(b) > 14 else 0
        b[i] = rnd.getrandbits(8)
    if rnd.random() < 0.2:
        b = b[:rnd.randint(14, len(b))]
    if rnd.random() < 0.1:
        b += bytes(rnd.getrandbits(8) for _ in range(rnd.randint(1, 200)))
    return bytes(b)


def t_fuzz(g, p, count):
    p.clear()
    guest_server(g, 7200)
    rnd = random.Random(1234)
    G, P = GUEST_IP, PEER_IP
    seeds = [
        pkt.eth(GUEST_MAC, PEER_MAC, 0x0800, pkt.ipv4(P, G, 6, pkt.tcp(P, G, 1111, 7200, 5, 0, SYN, mss=1200))),
        pkt.eth(GUEST_MAC, PEER_MAC, 0x0800, pkt.ipv4(P, G, 6, pkt.tcp(P, G, 1112, 7200, 5, 9, ACK | PSH, data=b'q' * 300))),
        pkt.eth(GUEST_MAC, PEER_MAC, 0x0800, pkt.ipv4(P, G, 17, pkt.udp(P, G, 3, 7100, b'u' * 200))),
        pkt.eth(GUEST_MAC, PEER_MAC, 0x0800, pkt.ipv4(P, G, 1, pkt.icmp(8, 0, 7, b'i' * 64))),
        pkt.eth(GUEST_MAC, PEER_MAC, 0x0800, pkt.ipv4(P, G, 1, pkt.icmp(3, 3, 0, pkt.ipv4(G, P, 6, pkt.tcp(G, P, 7200, 1111, 1, 1, SYN))))),
        pkt.eth(GUEST_MAC, PEER_MAC, 0x0800, pkt.ipv4(P, G, 17, b'f' * 800, ident=5, mf=True)),
        pkt.eth(GUEST_MAC, PEER_MAC, 0x0800, pkt.ipv4(P, G, 17, b'g' * 64, ident=5, off=800)),
        pkt.eth(pkt.BCAST, PEER_MAC, 0x0806, pkt.arp(1, PEER_MAC, P, '00:00:00:00:00:00', G)),
        pkt.eth(GUEST_MAC, PEER_MAC, 0x0806, pkt.arp(2, PEER_MAC, P, GUEST_MAC, G)),
    ]
    t0 = time.time()
    for i in range(count):
        r = rnd.random()
        if r < 0.15:
            f = bytes(rnd.getrandbits(8) for _ in range(rnd.randint(1, 1600)))          # pure garbage
        elif r < 0.3:
            f = mac_guest_header(rnd) + bytes(rnd.getrandbits(8) for _ in range(rnd.randint(0, 1500)))
        else:
            f = mutate(rnd, rnd.choice(seeds))
        p.send(f)
        if i % 200 == 199:
            time.sleep(0.005)                       # do not overrun the host socket buffers
        if i % 5000 == 4999:
            print('  fuzz: %d frames' % (i + 1), flush=True)
    dt = time.time() - t0
    numbers['fuzz frames sent'] = '%d in %.0f s' % (count, dt)
    time.sleep(2)
    p.clear()
    p.send_ip(pkt.ipv4(PEER_IP, GUEST_IP, 1, pkt.icmp(8, 0, 0x77770001, b'after fuzz')))
    r = p.wait(lambda f: f.icmp and f.icmp['type'] == 0 and f.icmp['rest'] == 0x77770001, 5)
    check('fuzz: %d random and mutated frames, guest alive and answering ping' % count, r, r)
    c = Conn(p, 44000, 7200, 99)
    if not c.connect():
        c = Conn(p, 44001, 7200, 99)
        c.connect()
    c.seg(ACK | PSH, b'post-fuzz')
    c.snd += 9
    c.seg(FIN | ACK)
    reply, log = receive_stream(c, 10)
    check('fuzz: TCP connection works afterwards', reply and reply.startswith(b'OK 9'), reply)
    g.expect(r'[#$] ', 5)


def mac_guest_header(rnd):
    return pkt.mac_b(GUEST_MAC) + pkt.mac_b(PEER_MAC) + rnd.choice([b'\x08\x00', b'\x08\x06'])


def main():
    odir = os.path.abspath(sys.argv[1])
    nic = 'e1000'
    fuzz = 20000
    only = None
    a = sys.argv[2:]
    if '--nic' in a: nic = a[a.index('--nic') + 1]
    if '--fuzz' in a: fuzz = int(a[a.index('--fuzz') + 1])
    if '--only' in a: only = set(a[a.index('--only') + 1].split(','))
    cmdline = a[a.index('--cmdline') + 1] if '--cmdline' in a else ''
    lport, gport = free_port(), free_port()
    net = ['-netdev', 'dgram,id=n0,local.type=inet,local.host=127.0.0.1,local.port=%d,'
                      'remote.type=inet,remote.host=127.0.0.1,remote.port=%d' % (gport, lport),
           '-device', '%s,netdev=n0' % nic]
    p = Peer(lport, gport)
    g = Guest(odir, net=net, name='peer', disk=make_disk(odir, cmdline, 'peer') if cmdline else None)
    try:
        g.login(timeout=180)
        rc, out = g.run('kill $(cat /var/run/dhcp.eth0.pid 2>/dev/null) 2>/dev/null; ifconfig eth0 %s netmask 255.255.255.0 && '
                        'route add default gw %s && ifconfig eth0' % (GUEST_IP, PEER_IP), 20)
        check('setup: static address on the peer link (%s)' % nic, 'inet 10.9.0.2' in out, out)
        tests = [('arp', t_arp), ('icmp', t_icmp), ('frag', t_fragments), ('passive', t_tcp_passive),
                 ('rst', t_tcp_rst), ('active', t_tcp_active), ('synflood', t_synflood),
                 ('malformed', t_malformed), ('fuzz', lambda g, p: t_fuzz(g, p, fuzz))]
        for name, fn in tests:
            if only and name not in only: continue
            print('-- %s' % name, flush=True)
            try:
                fn(g, p)
            except Exception as e:
                import traceback
                traceback.print_exc()
                check('%s: ran without a harness error' % name, False, repr(e))
            if not g.alive():
                check('guest still running after %s' % name, False, g.text()[-1500:])
                break
        rc, out = g.run('/tests/net/nettool counts; netstat -t -a; netstat -s | grep -E "bad|fail|drop|challenge|probes|rexmt"', 20)
        print(out)
        check('no kernel panic, the system still runs commands', rc == 0 and not g.panicked(), g.text()[-1500:])
    finally:
        g.quit()
    failed = [n for n, ok in results if not ok]
    print('\n==== peer tests (%s%s): %d passed, %d failed' % (nic, ' ' + cmdline if cmdline else '', len(results) - len(failed), len(failed)))
    for k, v in numbers.items():
        print('  %-45s %s' % (k, v))
    for n in failed:
        print('  FAILED: ' + n)
    if not failed: g.cleanup()
    else: print('  console: %s/console.log' % g.dir)
    sys.exit(1 if failed else 0)


if __name__ == '__main__':
    main()
