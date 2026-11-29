#!/usr/bin/env python3
"""fakedns.py - a scripted DNS server for the resolver tests (host-side).

    python3 fakedns.py PORT [BIND_ADDR]

Answers A queries (class IN) from the table below over UDP. Special names exercise the
resolver's corner cases: CNAME chains (in one answer and split over several queries), a
CNAME loop, several A records, NODATA, NXDOMAIN, SERVFAIL, no answer at all (timeout), a
stray answer with the wrong id before the real one, a truncated answer, and a hostile
compression-pointer loop. Prints one line per query to stdout."""
import socket, struct, sys

TABLE = {
    "host.test": [("A", "10.1.1.1")],
    "multi.test": [("A", "10.2.0.1"), ("A", "10.2.0.2"), ("A", "10.2.0.3")],
    "www.chain.test": [("CNAME", "a.chain.test")],
    "a.chain.test": [("CNAME", "b.chain.test")],
    "b.chain.test": [("A", "10.3.3.3")],
    "split.test": [("CNAME", "far.test")],          # A of far.test only on its own query
    "far.test": [("A", "10.4.4.4")],
    "loop.test": [("CNAME", "loop2.test")],
    "loop2.test": [("CNAME", "loop.test")],
    "nodata.test": [],
    "kern36.test": [("A", "10.0.2.2")],           # the QEMU host as seen from the guest
}
INLINE_CHAIN = {"www.chain.test"}                 # answer includes the whole chain

def name_wire(n):
    out = b""
    for label in n.rstrip(".").split("."):
        out += bytes([len(label)]) + label.encode()
    return out + b"\0"

def parse_q(d):
    pos, labels = 12, []
    while True:
        l = d[pos]
        if l == 0:
            pos += 1
            break
        labels.append(d[pos + 1:pos + 1 + l].decode("latin-1"))
        pos += 1 + l
    qtype, qclass = struct.unpack(">HH", d[pos:pos + 4])
    return ".".join(labels).lower(), qtype, qclass, d[12:pos + 4]

def rr(name, typ, data):
    if typ == "A":
        return name_wire(name) + struct.pack(">HHIH", 1, 1, 60, 4) + socket.inet_aton(data)
    w = name_wire(data)
    return name_wire(name) + struct.pack(">HHIH", 5, 1, 60, len(w)) + w

def answer(qid, flags_rcode, question, answers, tc=False):
    flags = 0x8180 | flags_rcode | (0x0200 if tc else 0)
    return struct.pack(">HHHHHH", qid, flags, 1, len(answers), 0, 0) + question + b"".join(answers)

def main():
    port = int(sys.argv[1])
    bind = sys.argv[2] if len(sys.argv) > 2 else "0.0.0.0"
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    s.bind((bind, port))
    print("fakedns: listening on %s:%d" % (bind, port), flush=True)
    while True:
        d, peer = s.recvfrom(4096)
        try:
            qid = struct.unpack(">H", d[:2])[0]
            name, qtype, qclass, question = parse_q(d)
        except Exception:
            continue
        print("fakedns: query %s type %d from %s" % (name, qtype, peer[0]), flush=True)
        if name == "slow.test":
            continue                                   # never answer: timeout
        if name == "fail.test":
            s.sendto(answer(qid, 2, question, []), peer)   # SERVFAIL
            continue
        if name == "wrongid.test":
            s.sendto(answer(qid ^ 0x5555, 0, question, [rr(name, "A", "6.6.6.6")]), peer)
            s.sendto(answer(qid, 0, question, [rr(name, "A", "10.5.5.5")]), peer)
            continue
        if name == "trunc.test":
            s.sendto(answer(qid, 0, question, [rr(name, "A", "10.6.6.6")], tc=True), peer)
            continue
        if name == "evil.test":
            # answer whose owner name is a compression pointer to itself
            p = 12 + len(question)
            evil = struct.pack(">H", 0xC000 | p) + struct.pack(">HHIH", 1, 1, 60, 4) + socket.inet_aton("1.2.3.4")
            s.sendto(answer(qid, 0, question, [evil]), peer)
            continue
        if name == "garbage.test":
            s.sendto(d[:2] + b"\x81\x80" + b"\xff" * 40, peer)
            continue
        if name not in TABLE:
            s.sendto(answer(qid, 3, question, []), peer)   # NXDOMAIN
            continue
        recs = []
        cur = name
        for _ in range(10):
            entries = TABLE.get(cur, [])
            recs += [rr(cur, t, v) for t, v in entries]
            cn = [v for t, v in entries if t == "CNAME"]
            if not cn or name not in INLINE_CHAIN:
                break
            cur = cn[0]
        s.sendto(answer(qid, 0, question, recs), peer)

if __name__ == "__main__":
    main()
