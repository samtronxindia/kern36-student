"""pkt.py - just enough packet building and parsing for the peer tests (Ethernet II, ARP,
IPv4 with fragments, ICMP, UDP, TCP with options). Addresses are strings ('10.9.0.1',
'02:00:00:00:00:01'); everything returns/accepts bytes."""
import socket, struct

BCAST = 'ff:ff:ff:ff:ff:ff'


def mac_b(m):
    return bytes(int(x, 16) for x in m.split(':'))


def mac_s(b):
    return ':'.join('%02x' % x for x in b)


def ip_b(a):
    return socket.inet_aton(a)


def ip_s(b):
    return socket.inet_ntoa(b)


def csum(data):
    if len(data) % 2:
        data += b'\0'
    s = sum(struct.unpack('!%dH' % (len(data) // 2), data))
    while s >> 16:
        s = (s & 0xffff) + (s >> 16)
    return (~s) & 0xffff


def eth(dst, src, etype, payload):
    return mac_b(dst) + mac_b(src) + struct.pack('!H', etype) + payload


def arp(op, sha, spa, tha, tpa):
    return struct.pack('!HHBBH', 1, 0x0800, 6, 4, op) + mac_b(sha) + ip_b(spa) + mac_b(tha) + ip_b(tpa)


def ipv4(src, dst, proto, payload, ident=1, ttl=64, df=False, mf=False, off=0, tot_len=None, ihl=5,
         options=b'', bad_csum=False):
    flags = (0x4000 if df else 0) | (0x2000 if mf else 0) | (off // 8)
    hl = ihl * 4
    h = struct.pack('!BBHHHBBH4s4s', 0x40 | ihl, 0, tot_len if tot_len is not None else hl + len(payload),
                    ident, flags, ttl, proto, 0, ip_b(src), ip_b(dst)) + options
    h = h[:hl].ljust(hl, b'\0') if len(h) >= 20 else h
    c = csum(h)
    if bad_csum:
        c ^= 0x1234
    return h[:10] + struct.pack('!H', c) + h[12:] + payload


def fragments(src, dst, proto, payload, size, ident):
    """Split a transport payload into IP fragments of `size` data bytes (multiple of 8)."""
    out = []
    for off in range(0, len(payload), size):
        part = payload[off:off + size]
        out.append(ipv4(src, dst, proto, part, ident=ident, mf=off + size < len(payload), off=off))
    return out


def icmp(typ, code, rest, data):
    h = struct.pack('!BBHI', typ, code, 0, rest) + data
    return h[:2] + struct.pack('!H', csum(h)) + h[4:]


def udp(src, dst, sport, dport, data, bad_csum=False, length=None):
    ln = length if length is not None else 8 + len(data)
    h = struct.pack('!HHHH', sport, dport, ln, 0) + data
    ph = ip_b(src) + ip_b(dst) + struct.pack('!BBH', 0, 17, 8 + len(data))
    c = csum(ph + h) or 0xffff
    if bad_csum:
        c ^= 0x00ff
    return h[:6] + struct.pack('!H', c) + h[8:]


FIN, SYN, RST, PSH, ACK, URG = 1, 2, 4, 8, 16, 32


def tcp(src, dst, sport, dport, seq, ack, flags, win=65535, data=b'', mss=None, options=b'',
        doff=None, bad_csum=False):
    opts = options
    if mss is not None:
        opts += struct.pack('!BBH', 2, 4, mss)
    while len(opts) % 4:
        opts += b'\1'
    hl = 20 + len(opts)
    off = doff if doff is not None else hl // 4
    h = struct.pack('!HHIIBBHHH', sport, dport, seq & 0xffffffff, ack & 0xffffffff, off << 4, flags,
                    win, 0, 0) + opts + data
    ph = ip_b(src) + ip_b(dst) + struct.pack('!BBH', 0, 6, len(h))
    c = csum(ph + h)
    if bad_csum:
        c ^= 0x0f0f
    return h[:16] + struct.pack('!H', c) + h[18:]


class Frame:
    """A parsed received frame (fields present depending on the protocol)."""
    def __init__(self, raw):
        self.raw = raw
        self.dst, self.src = mac_s(raw[0:6]), mac_s(raw[6:12])
        self.etype = struct.unpack('!H', raw[12:14])[0]
        self.arp = self.ip = self.icmp = self.udp = self.tcp = None
        p = raw[14:]
        if self.etype == 0x0806 and len(p) >= 28:
            op = struct.unpack('!H', p[6:8])[0]
            self.arp = dict(op=op, sha=mac_s(p[8:14]), spa=ip_s(p[14:18]), tha=mac_s(p[18:24]), tpa=ip_s(p[24:28]))
        elif self.etype == 0x0800 and len(p) >= 20:
            hl = (p[0] & 15) * 4
            tot = struct.unpack('!H', p[2:4])[0]
            self.ip = dict(src=ip_s(p[12:16]), dst=ip_s(p[16:20]), proto=p[9], ttl=p[8], id=struct.unpack('!H', p[4:6])[0],
                           frag=struct.unpack('!H', p[6:8])[0], csum_ok=csum(p[:hl]) == 0, hl=hl, raw=p[:tot])
            t = p[hl:tot]
            self.ip_payload = t
            if p[9] == 1 and len(t) >= 8:
                self.icmp = dict(type=t[0], code=t[1], rest=struct.unpack('!I', t[4:8])[0], data=t[8:], csum_ok=csum(t) == 0)
            elif p[9] == 17 and len(t) >= 8:
                sp, dp, ln, _ = struct.unpack('!HHHH', t[:8])
                self.udp = dict(sport=sp, dport=dp, data=t[8:ln])
            elif p[9] == 6 and len(t) >= 20:
                sp, dp, seq, ack, off, fl, win = struct.unpack('!HHIIBBH', t[:16])
                hl2 = (off >> 4) * 4
                ph = p[12:20] + struct.pack('!BBH', 0, 6, len(t))
                mss = None
                o = t[20:hl2]
                i = 0
                while i < len(o):
                    if o[i] == 0: break
                    if o[i] == 1: i += 1; continue
                    if i + 1 >= len(o) or o[i + 1] < 2: break
                    if o[i] == 2 and o[i + 1] == 4: mss = struct.unpack('!H', o[i + 2:i + 4])[0]
                    i += o[i + 1]
                self.tcp = dict(sport=sp, dport=dp, seq=seq, ack=ack, flags=fl, win=win, data=t[hl2:],
                                mss=mss, csum_ok=csum(ph + t) == 0)

    def __repr__(self):
        if self.tcp:
            t = self.tcp
            fl = ''.join(c for c, b in zip('FSRPAU', (1, 2, 4, 8, 16, 32)) if t['flags'] & b)
            return '<tcp %s:%d>%s:%d %s seq=%d ack=%d win=%d len=%d>' % (self.ip['src'], t['sport'], self.ip['dst'],
                                                                        t['dport'], fl, t['seq'], t['ack'], t['win'], len(t['data']))
        if self.icmp: return '<icmp %d/%d %s>%s>' % (self.icmp['type'], self.icmp['code'], self.ip['src'], self.ip['dst'])
        if self.udp: return '<udp %d>%d %d bytes>' % (self.udp['sport'], self.udp['dport'], len(self.udp['data']))
        if self.arp: return '<arp op%d %s is-at %s for %s>' % (self.arp['op'], self.arp['spa'], self.arp['sha'], self.arp['tpa'])
        return '<frame %04x %d bytes>' % (self.etype, len(self.raw))
