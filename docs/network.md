# Networking (milestone 5)

kern36 has a network stack written from scratch: a driver for Intel gigabit cards (the ones
QEMU and UTM emulate), Ethernet, ARP, IPv4 with fragment reassembly, ICMP, UDP and TCP in the
kernel; the BSD socket system calls with Linux numbers and structure layouts; a socket API,
address conversion and a DNS stub resolver in the C library; and the usual tools: `dhcp`,
`ifconfig`, `route`, `ping`, `host`, `nc`, `fetch`, `httpd`, `netstat`, `arp`. A guided demo
for users is in `/usr/share/doc/network.txt` (source: `rootfs/usr/share/doc/network.txt`).

Contents: 1 files - 2 the big picture - 3 a received packet, wire to `recv()` - 4 a sent
byte, `write()` to wire - 5 data structures - 6 TCP as implemented - 7 sockets and the
descriptor table - 8 drivers and interrupts - 9 the C library and the resolver - 10 running it
(QEMU, UTM, the laptop, Wi-Fi) - 11 testing - 12 limitations and known weaknesses.

## 1. Files

| File | What it is |
|---|---|
| `kernel/include/kernel/net.h` | the internal interface: packet buffers, `struct netif`, protocol entry points, `struct sock`, counters; **read its header comment on concurrency first** |
| `kernel/include/kernel/net_info.h` | `k36_netinfo(2)` formats (copy for programs: `user/include/k36_net.h`) |
| `kernel/net/core.c` | packet buffers, checksums, interface list, loopback `lo`, the thread `netd`, the tick hook, `net_init` |
| `kernel/net/arp.c` | Ethernet II framing, ARP cache and resolution queue |
| `kernel/net/ip.c` | IPv4 input/output, routing table, fragment reassembly |
| `kernel/net/icmp.c` | echo, error generation (rate limited), error delivery to sockets |
| `kernel/net/udp.c` | UDP and raw sockets: demultiplexing, checksums, output |
| `kernel/net/tcp.c` | TCP: control blocks, state machine, timers, congestion control, byte rings |
| `kernel/net/net_internal.h` | `struct tcb`, rings, scatter/gather buffers (private to `kernel/net/`) |
| `kernel/net/socket.c` | socket objects as open files; the socket system calls (41-55, 288) |
| `kernel/net/netctl.c` | `SIOC*` interface/route ioctls, `k36_netinfo` (system call 1010) |
| `kernel/net/net.mk` | `make run` options: `NET`, `NIC`, `NET_FWD`, `NETDEV` |
| `kernel/drivers/net/e1000.c` | Intel 82540EM / 82545EM / 82574L driver (QEMU `e1000`, `e1000-82545em`, `e1000e`) |
| `kernel/drivers/net/probe.c` | reports cards without a driver (the laptop's Realtek, Wi-Fi, virtio) |
| `user/include/{sys/socket.h,netinet/*.h,arpa/inet.h,netdb.h,net/if.h,net/route.h,sys/select.h,sys/sockio.h}` | the standard API |
| `user/libc/{socket,inet,resolv}.c` | system call wrappers, `select()`, byte order, `inet_*`, `getaddrinfo` & co. |
| `user/sbin/{dhcp,ifconfig,route}.c`, `user/bin/{ping,host,nc,fetch,httpd,netstat,arp}.c` | the programs |
| `kernel/tests/net/`, `user/tests/net/` | test harnesses and test programs (section 11) |

## 2. The big picture

```
 user   nc, fetch, httpd, dhcp ...   read/write/send/recv/poll/...      getaddrinfo (resolv.c)
 ------------------------------------------ system calls ----------------------------------
        descriptor -> struct file (ops = sock_fops) -> struct sock      kernel/net/socket.c
                         |                    \
                   SOCK_STREAM            SOCK_DGRAM / SOCK_RAW
                   struct tcb (tcp.c)     datagram queue (udp.c)
                         \                    /
                          ip_output / ip_input (ip.c) ---- icmp.c, routing table
                               |
                    ether_output_ip / ether_input, ARP (arp.c)      lo (core.c)
                               |
                    struct netif + netif_ops  ---- e1000.c (descriptor rings, DMA)
 ------------------------------------------ hardware ----------------------------------------
```

**Who runs the protocol code?** One kernel thread, `netd` (core.c), plus the system calls of
processes. Both are *process context*, and kernel code is not preempted (see the concurrency
model in `kernel/include/kernel/proc.h`), so all of the stack's state - interfaces, routes,
ARP, sockets, TCBs, queues - is touched by one piece of code at a time without locks, as long
as nobody sleeps in the middle of an update (nobody does: the only sleeps are in the socket
system calls, at points where the state is consistent). Interrupt handlers do almost nothing:
acknowledge the card, mask it, set `net_work`, wake `netd`.

Why not do the protocols in the interrupt handler, as small stacks often do? Then every socket
call would have to disable interrupts around every access to shared state - including while
copying to user memory, which can take page faults - and long TCP input processing would run
with interrupts off. The thread costs one context switch per *batch* of packets (it drains up
to 64 frames per card per round), and is Linux's NAPI design in miniature. Its price: when a
CPU-bound process holds the CPU, `netd` waits for the end of that process's time slice
(the scheduler preempts only on the way back to user mode).

`netd` is created by the first socket system call (the scheduler must exist; in the default
image that is `dhcp` in `/etc/rc`). Until then received frames simply stay in the card's
receive ring.

## 3. A received packet, from the wire to `recv()`

1. **The card** (e1000.c) DMAs the frame into the next buffer of its receive ring, writes the
   length and the DD ("descriptor done") bit into the descriptor, and raises an interrupt
   (cause RXT0 in ICR).
2. **The interrupt handler** `e1000_ack()` reads ICR (which clears it), masks all causes (IMC),
   and calls `net_kick()`: `net_work = 1` and `wq_wake_one(&net_wq)`. In polling mode there is
   no interrupt: the 1 kHz tick hook `net_tick()` looks at the DD bit of the next descriptor and
   kicks `netd` itself.
3. **netd** (`netd_main` -> `net_round`) calls `ops->poll(nif, 64)` = `e1000_poll`: for each
   descriptor with DD set it allocates a `struct pkt`, copies the frame out of the DMA buffer,
   returns the buffer to the card (RDT), and calls `netif_rx()`; then it re-enables the card's
   interrupts (IMS). If the card raised a cause meanwhile, the interrupt comes at once.
4. `netif_rx` -> **`ether_input`** (arp.c): checks the destination MAC (ours / broadcast;
   multicast is counted and dropped), strips the 14-byte header, dispatches on the EtherType:
   0x0806 -> `arp_input`, 0x0800 -> `ip_input`; everything else is dropped.
5. **`ip_input`** (ip.c): version 4, header length, total length, header checksum, martian
   sources; is it for us (our address, a broadcast, or anything while the interface has no
   address yet - DHCP)? Fragments go to `reasm_add`, which returns the whole datagram once
   every 8-byte block is present. Then the protocol: 1 `icmp_input`, 17 `udp_input`,
   6 `tcp_input`, others get ICMP "protocol unreachable".
6. **`tcp_input`** (tcp.c): checksum over the pseudo-header, options (MSS on SYNs), then
   `tcb_lookup` in a 512-bucket hash of (local address, local port, remote address, remote
   port); listeners are looked up separately. Then the RFC 793/9293 "segment arrives" steps
   (section 6). In-order data is copied into the connection's **receive ring**
   (`tcp_data`), the out-of-order bookkeeping is updated, an ACK is scheduled (delayed or
   immediate) and `sock_wake()` wakes the socket's wait queue and every `poll()`er.
7. **`recv()`** (socket.c `sys_recvfrom` -> `do_recv` -> `tcp_recv`): `fd_get` gives the
   `struct file`, its `priv` is the `struct sock`, `sk->tcb` the connection. If the ring is
   empty the process sleeps on `sk->wq` (`sock_wait`, the `wq_sleep` pattern of `sched.h`,
   interruptible: EINTR; SO_RCVTIMEO: EAGAIN). Woken, it copies the bytes out of the ring
   with `copy_to_user` (`tcp_read` -> `ring_put_uio`), consumes them and, if the window grew
   by two segments or half the buffer, sends a window update.

For UDP, step 6 is `udp_input`: checksum, find the best matching socket (connected and
bound-to-address sockets beat wildcard ones; broadcasts go to every match), and queue the
`struct pkt` itself on `sk->rxq` (with the sender in `pkt->src/sport`), within `SO_RCVBUF`.
`recvfrom` takes one datagram off the queue. No socket: ICMP "port unreachable".

## 4. A sent byte, from `write()` to the wire

1. `write(fd, ...)` -> `sys_write` (kernel/fs/sys_fd.c) -> `file_write_at` -> `sock_fops.write`
   = `sock_write` -> `do_send` -> `tcp_send` (socket.c). The same function serves `send`,
   `sendto` and `sendmsg` (which can carry several iovecs: `struct uio`).
2. `tcp_send` waits while the connection is still being set up or the **send ring** is full
   (non-blocking: EAGAIN; SO_SNDTIMEO), copies as much as fits with `copy_from_user`
   (`tcp_append`), and calls `tcp_output`. A dead connection: the pending error
   (ECONNRESET...) once, then EPIPE plus SIGPIPE (unless MSG_NOSIGNAL).
3. **`tcp_output`** decides what may go: `min(peer's window, congestion window)` minus the
   bytes in flight, cut into MSS-sized segments; Nagle holds back a small segment while
   earlier data is unacknowledged (TCP_NODELAY turns that off). `tcp_xmit` builds each segment:
   allocates a `pkt` with headroom, writes the TCP header (sequence number, ACK, window), copies
   the bytes out of the send ring (they stay there until acknowledged - for a retransmission),
   computes the checksum, starts the retransmission timer and the RTT measurement.
4. **`ip_output`** (ip.c): `route_lookup` picks the interface, next hop and source address
   (our own addresses always go over `lo`); refuses packets above the MTU (EMSGSIZE - kern36
   does not fragment on output); prepends the IP header with its checksum.
5. **`ether_output_ip`** (arp.c): the next hop's MAC from the ARP cache. Unknown: the packet
   waits in the entry's queue (at most 8), an ARP request goes out (retried every second, 3
   times); the reply flushes the queue. No reply: every waiting sender gets EHOSTUNREACH.
6. **`ether_send`** prepends the Ethernet header and calls `ops->xmit` = `e1000_xmit`: copy
   into the next transmit buffer, fill the descriptor (EOP, IFCS, RS), write the tail register
   TDT. The card DMAs the frame and sets DD; the descriptor is reclaimed on a later send.
7. ACKs come back through section 3; `tcp_ack` frees acknowledged bytes from the send ring,
   updates RTT and the congestion window, and wakes writers waiting for room.

## 5. Data structures

* **`struct pkt`** (net.h): one buffer per packet, `PKT_HEADROOM` (128) bytes in front so each
  layer can `pkt_push` its header without copying; `data`/`len` is the current view.
  At most 4096 buffers / 16 MiB system-wide (`pkt_alloc` returns NULL beyond: the packet is
  dropped and counted). Queues: `struct pktq`.
* **`struct netif`**: name, MAC, MTU, flags (`IFF_UP`...), address/netmask/broadcast,
  counters, and `struct netif_ops` (`xmit`, `poll`, `rx_pending`, `irq_enable`,
  `set_rx_mode`, `link_up`) - the whole driver interface. A new driver fills one in and calls
  `netif_register(nif, "eth")`.
* **Routing table** (ip.c): 32 entries `{dst, mask, gateway, netif, flags, metric}`,
  longest prefix wins. Setting an address adds the connected route; `dhcp` / `route` add the
  default route.
* **ARP cache** (arp.c): 128 entries, INCOMPLETE (with a queue of waiting packets) or
  REACHABLE for 120 s; the oldest reachable entry is replaced when full.
* **Reassembly** (ip.c): 16 datagrams at once, 512 KiB of data in total, a bitmap of 8-byte
  blocks per datagram, 30 s timeout (then ICMP "time exceeded, reassembly", RFC 792).
* **`struct sock`** (net.h): what every socket has - type, wait queue, pending error, options,
  addresses, the datagram receive queue - and, for TCP, a pointer to its `struct tcb`.
* **`struct tcb`** (net_internal.h): the TCP connection - state, sequence variables, the send
  and receive **rings** (64 KiB each by default, allocated only when needed: the receive ring
  at ESTABLISHED, the send ring at the first write), out-of-order ranges, congestion and RTT
  state, timers as absolute milliseconds, and for listeners the SYN queue and accept queue.
  All socket buffers together are limited to 48 MiB (`NET_SOCKBUF_BYTES_MAX`).

Out-of-order data is stored **directly in the receive ring** at its final position
(`len + (seq - rcv_nxt)`), and only the sequence ranges are remembered (16 at most). When
the hole is filled, `ooo_advance` just extends `len` over the ranges that are now contiguous:
no second copy, no lists of segments.

## 6. TCP as implemented

State machine (RFC 9293 figure 5) - all eleven states:

```
                      connect(): SYN                       listen()
   CLOSED ------------------------------> SYN_SENT    CLOSED ------> LISTEN
                                            |  SYN+ACK: ACK            | SYN: child in
                                            v                          v SYN_RCVD, SYN+ACK
                                       ESTABLISHED <------------- SYN_RCVD (ACK -> accept queue)
          close()/shutdown(WR): FIN    /           \   FIN received: ACK
                          FIN_WAIT_1 <               > CLOSE_WAIT
           ACK of FIN /      | FIN: ACK                    | close(): FIN
           FIN_WAIT_2    CLOSING                        LAST_ACK
           FIN: ACK \       | ACK of FIN                   | ACK of FIN
                     > TIME_WAIT (60 s) --------> CLOSED <-
```

Supported:

* active and passive open, **simultaneous open** (SYN_SENT + SYN -> SYN_RCVD) and
  **simultaneous close** (FIN_WAIT_1 + FIN -> CLOSING -> TIME_WAIT); half-close with
  `shutdown(SHUT_WR)`; TIME_WAIT of 2 MSL = 60 s, and a new SYN with a higher sequence number
  may reopen a connection in TIME_WAIT (RFC 1122 4.2.2.13).
* **Sequence arithmetic** with wraparound: every comparison is `SEQ_LT(a, b)` =
  `(int32_t)(a - b) < 0`; the peer tests send a stream across 2^32.
* **ISN** per RFC 6528: a 4 us clock plus SipHash-2-4 of the connection's addresses and ports
  with a boot-time key.
* **Sliding window**, receive buffering of out-of-order segments (above); the window never
  shrinks its right edge; receiver silly-window avoidance (no tiny window increases); sender
  side: **Nagle** (TCP_NODELAY).
* **Retransmission** (RFC 6298): SRTT/RTTVAR in milliseconds (scaled by 8 and 4, as BSD),
  RTO = SRTT + max(10 ms, 4 RTTVAR), clamped to [200 ms, 60 s] (the 200 ms minimum is Linux's;
  the RFC says 1 s); Karn's algorithm (no samples from retransmitted segments); exponential
  backoff; go-back-N from `snd_una` on a timeout. Limits: 5 SYN retransmissions (63 s, or
  `TCP_SYNCNT`), 3 for SYN-ACKs, 12 for data (about 9 minutes), then ETIMEDOUT (or the soft
  error an ICMP message left, e.g. EHOSTUNREACH).
* **Congestion control**: slow start, congestion avoidance (RFC 5681), fast retransmit on the
  third duplicate ACK and fast recovery with NewReno's partial-ACK rule (RFC 6582); initial
  window per RFC 3390.
* **Delayed ACKs**: every second full-sized segment is acknowledged at once, otherwise within
  40 ms; out-of-order segments and hole fills are acknowledged immediately.
* **MSS option** (sent on SYNs; MTU - 40), **zero-window probing** (persist timer with backoff;
  the probe is an ACK with sequence `snd_una - 1`, as Linux sends).
* **RST handling** in every state, with RFC 5961: a RST is accepted only with the exact
  expected sequence number (in-window ones get a "challenge ACK"), a SYN on an established
  connection gets a challenge ACK.
* **Listen backlog** (`listen(fd, n)`: at most n connections waiting for `accept`) and a SYN
  queue of at most `max(16, 2n)` (256) embryonic connections; when it is full the oldest one
  that already needed a SYN-ACK retransmission is evicted (a real client answers the first
  SYN-ACK), otherwise the new SYN is dropped. No SYN cookies.
* **Closing**: `close()` with unread data, or SO_LINGER {1, 0}, aborts with RST (RFC 2525);
  otherwise the connection finishes its FIN handshake without a socket ("orphan", at most 1024;
  orphans in FIN_WAIT_2 give up after 60 s). Data arriving for an orphan gets a RST. TIME_WAIT
  is bounded to 4096 connections (beyond that they are freed at once).
* Ephemeral ports 49152-65535, random start; `SO_REUSEADDR` with Linux semantics (share a port
  with TIME_WAIT and other reusing sockets, never with a listener).
* ICMP errors: "port/protocol unreachable" aborts a connection attempt (ECONNREFUSED,
  ENOPROTOOPT); other unreachables and "time exceeded" are soft errors.

Not supported: window scaling (so at most 64 KiB in flight per connection), SACK, timestamps
(PAWS), keepalive probes (`SO_KEEPALIVE` is accepted and ignored), urgent data (URG is
ignored; MSG_OOB fails), SYN cookies, path MTU discovery, ECN, TCP Fast Open.

## 7. Sockets and the descriptor table

A socket is an ordinary open file description: `socket()` makes a `struct sock`, a
`struct file` with `ops = &sock_fops` and `priv = sk`, and installs it with `fd_install`
(`SOCK_CLOEXEC` -> FD_CLOEXEC, `SOCK_NONBLOCK` -> O_NONBLOCK in `f->flags`). Consequences,
all for free from `kernel/fs/`:

* `read`/`write`/`readv`/`writev` work (`sock_read`/`sock_write`), `lseek` fails with ESPIPE,
  `fstat` reports `S_IFSOCK`.
* `dup`, `dup2`, `fork` share the description; **only the last close** (`file_put` ->
  `sock_release`) closes the connection - the test `nettool forkclose` checks both orders.
  An exiting or killed process closes its descriptors like any other: FIN, or RST if unread
  data is left.
* `fcntl(F_SETFL, O_NONBLOCK)` and `ioctl(FIONBIO)` set the same flag the socket code reads.
* `poll()` calls `sock_poll` (readiness from `tcp_poll` / the datagram queue);
  `sock_wake()` calls `io_poll_wake()`, so pollers wake when data, room, a connection or an
  error arrives. `select()` is implemented in the C library on top of `poll`.
* Every system call holds a reference on the file while it runs (`fd_get` ... `file_put`), so
  a socket cannot be freed under a sleeping `recv` even if another thread closes the
  descriptor; and a TCB belongs to its socket until `tcp_close`, so `netd` never frees one a
  sleeper is looking at.

System calls (Linux x86_64 numbers): socket 41, connect 42, accept 43, sendto 44, recvfrom 45,
sendmsg 46, recvmsg 47, shutdown 48, bind 49, listen 50, getsockname 51, getpeername 52,
socketpair 53 (EOPNOTSUPP: no AF_UNIX), setsockopt 54, getsockopt 55, accept4 288, and the
kern36 call `k36_netinfo` 1010. Options: SO_REUSEADDR, SO_TYPE, SO_ERROR, SO_BROADCAST,
SO_SNDBUF/SO_RCVBUF, SO_RCVTIMEO/SO_SNDTIMEO, SO_LINGER, SO_KEEPALIVE (ignored), SO_DONTROUTE,
SO_ACCEPTCONN, SO_PROTOCOL, SO_DOMAIN; IP_TTL, IP_TOS; TCP_NODELAY, TCP_MAXSEG (read),
TCP_SYNCNT. Flags: MSG_PEEK, MSG_DONTWAIT, MSG_WAITALL, MSG_NOSIGNAL, MSG_TRUNC, MSG_DONTROUTE.
`ioctl`: FIONREAD, SIOCOUTQ, and the interface ioctls SIOCGIFCONF, SIOCG/SIFFLAGS, ADDR,
NETMASK, BRDADDR, MTU, SIOCGIFHWADDR, SIOCGIFINDEX, SIOCGIFNAME, SIOCADDRT/SIOCDELRT.

**Privileges** (docs/security.md): binding a port below 1024, raw sockets (so `ping`) and every
SIOCS* / route change need root (euid 0): EACCES / EPERM otherwise. Reading the
configuration and `k36_netinfo` is open to everybody.

## 8. Drivers and interrupts

`e1000.c` drives three Intel models with one code path (legacy descriptors, 256-entry rings of
2 KiB DMA buffers, CRC stripping, broadcast accept, promiscuous/all-multicast via RCTL). The
MAC comes from the EEPROM through EERD (whose bit layout differs between 8254x and 82574),
falling back to RAL/RAH. Link state (STATUS.LU) is polled every 250 ms by `netd` and logged
("eth0: link down/up"); while the link is down frames are dropped (TCP retransmits after).

Interrupt mode, chosen at boot and logged ("interrupts: msi / intx / poll"):

* **MSI** (82574L): a vector from `irq_alloc_vector`, the MSI capability programmed with
  address 0xFEE00000 | APIC ID << 12 and data = vector. Checked with a self-raised interrupt
  (write LSC to ICS); if nothing arrives within 100 ms the driver falls back.
* **INTx** (82540EM, or the 82574L with `net=intx`): `setup_intx()` first asks the ACPI code
  (`irq_register_pci()`, docs/acpi.md section 5), which finds the GSI in the firmware's
  `_PRT` and shares the level-triggered line with other devices; boot log
  `e1000: eth0: INTx pin A, ACPI _PRT routing -> vector 0x41 (level, shared)`. When ACPI
  cannot route (`acpi=off`, `acpi=noaml`, no `_PRT` entry) or the self-raised interrupt does
  not arrive, the old method is used: on the **Intel ICH9 chipset** (QEMU's and UTM's q35
  machine, identified by the LPC bridge 8086:2918 at 00:1f.0) the driver checks that one of
  the PIRQ routing registers (LPC config 0x60-0x63, 0x68-0x6b) routes a PIRQ to the IRQ the
  firmware wrote into the card's Interrupt Line register; only then does it register that
  ISA IRQ (10 or 11: level-triggered through the MADT override) and verifies it with a
  self-raised interrupt. Any other chipset without ACPI: no INTx.
* **Polling**: the tick hook checks the next receive descriptor 1000 times a second and wakes
  `netd`. Always available; `net=poll` on the kernel command line forces it. Latency up to
  1 ms, no interrupt cost.

`net=off` disables the network drivers (lo still works).

## 9. The C library and the resolver

`user/libc/socket.c` has one wrapper per system call, `select()` (on `poll`: builds a
`pollfd` array from the three sets, maps POLLIN/HUP/ERR to "readable", POLLOUT/ERR to
"writable", returns EBADF for closed descriptors and updates the timeout like Linux),
`htons` & co. and `if_nametoindex`. `inet.c`: `inet_pton/ntop` (strict dotted quad),
`inet_aton/addr` (also the old forms "127.1", hex, octal), `inet_ntoa`.

`resolv.c` resolves a name in this order: numeric address; `/etc/hosts`; DNS. The DNS part is a
stub resolver (RFC 1035): it builds one query (type A, class IN, recursion desired, random
id), sends it over a **connected UDP socket** to each `nameserver` of `/etc/resolv.conf` (so an
ICMP "port unreachable" fails fast with ECONNREFUSED instead of waiting), waits `timeout`
seconds (default 5) with `poll`, `attempts` times (default 2). An answer is accepted only if
id, question name, type and class match (a stray or forged packet is ignored). It follows the
CNAME chain inside the answer (any order, at most 8 hops) and, if the chain ends in a name
whose A records were not included, asks again for that name. Name compression is decoded with
a bound on pointer jumps (a looping pointer is rejected). NXDOMAIN, NODATA, SERVFAIL and
timeouts map to the EAI_* / h_errno values glibc uses. `search`/`domain` and `ndots` are
honoured. Not done: TCP fallback for truncated answers (a truncated answer is used as far as it
goes), IPv6 (AAAA), PTR (reverse lookups use `/etc/hosts` only), DNSSEC, caching. The test
hooks `K36_RESOLV_CONF`, `K36_HOSTS` and `K36_DNS_PORT` redirect the files and the port.

`getaddrinfo` supports AI_PASSIVE, AI_CANONNAME, AI_NUMERICHOST, AI_NUMERICSERV, numeric
and named services (a built-in table: http, https, domain, ssh, ...), hints for family and
socket type; `getnameinfo` (numeric, or `/etc/hosts`), `gethostbyname/addr`, `herror`,
`getservbyname/port`, `getprotobyname/number`.

## 10. Running it

**QEMU** (`make run`, `run-term`, `run-headless`): a card is attached by default
(`kernel/net/net.mk`): `-netdev user,id=n0 -device e1000,netdev=n0`. QEMU's user-mode network
gives the guest 10.0.2.15 by DHCP (done by `/etc/rc`), the gateway/host is 10.0.2.2, DNS 10.0.2.3.
It passes TCP and UDP to the outside world but not ICMP (only 10.0.2.2 answers ping).
`NIC=e1000e` for the 82574L (MSI); `NET=0` for no card; `NET_FWD=tcp::8080-:80` to reach a
server in the guest from the host (http://localhost:8080 with `sudo httpd` running);
`make run CMDLINE="net=poll"` to try polling.

**UTM** (Mac): the default card of an x86_64 "Standard PC (Q35 + ICH9)" machine is the Intel
e1000 (82540EM): keep it (*Network* -> *Emulated Network Card*: "Intel Gigabit Ethernet
(e1000)", or "e1000e" for MSI), mode "Shared Network". Do not choose virtio-net or rtl8139:
kern36 has no driver for them (it says so at boot).

**The laptop (Acer Nitro 5)**: its wired Ethernet is a Realtek RTL8111/8168-family chip
(PCI 10ec:8168, or a Killer E2x00 on some variants). QEMU cannot emulate it, so no driver was
written - untested driver code would be worse than none. kern36 detects it and prints
`net: ... 10ec:8168 Realtek RTL8111/8168/8411 PCIe Gigabit Ethernet: no driver yet`.
What a driver would need (a good student project, with the Linux `r8169` driver and the
RTL8111 data sheet as references):
* map BAR2 (MMIO; BAR0 is I/O ports), enable bus mastering, MSI (the chip supports it);
* reset (ChipCmd bit 4) and wait; read the MAC from IDR0-5; unlock the config registers
  (Cfg9346 = 0xC0);
* the "C+" descriptor format: 16-byte descriptors with OWN/EOR/FS/LS bits in the first word,
  rings of up to 1024 entries whose base addresses go in TNPDS (0x20) and RDSAR (0xE4), RMS
  (receive max size), TxConfig/RxConfig, and the transmit doorbell TxPoll (0x38);
* **PHY setup** over the MDIO registers (PHYAR) and, for many revisions, chip-specific
  "hardware quirks" (the Linux driver has a table of dozens of MAC versions with different PHY
  firmware patches - the main reason this needs real hardware to develop);
* link state from PHYstatus, interrupt status/mask ISR/IMR (write 1 to clear).
The `struct netif` interface (section 5) is all the rest of the stack needs.

**Wi-Fi is out of scope**: it needs a driver for the Intel/Killer wireless chip, its
proprietary firmware, 802.11 association and WPA2 (a supplicant with real cryptography).
kern36 reports Wi-Fi adapters at boot as having no driver.

## 11. Testing

All tests run in QEMU (TCG) on the build host; one command each:

* `python3 kernel/tests/net/run_net_tests.py /tmp/<you>-net [--quick]` - builds everything,
  starts host services (HTTP server with random files, a fake DNS server, UDP echo, TCP sinks)
  and boots kern36 six times: **main** (e1000, INTx: DHCP, ping, DNS, the socket conformance
  test, fetch with SHA-256 check, httpd under parallel load, nc both ways with half-close,
  UDP, error paths, poll/select over 200 sockets, fork inheritance, killed processes,
  unprivileged user, cable unplugged during a transfer, a leak check after thousands of
  connections), **msi** (e1000e), **poll** (`net=poll`), **i82545**, **nonic** (no card),
  **rtl** (an RTL8139: "no driver" message).
* `python3 kernel/tests/net/peer_tests.py BUILD_DIR [--nic e1000e] [--cmdline net=poll]
  [--fuzz N]` - a Python program plays the other host on a `-netdev dgram` link and sends
  crafted frames (section "peer tests" in its header): ARP (gratuitous, conflicts, malformed),
  ICMP, fragments (out of order, duplicated, overlapping, 8-byte, missing -> ICMP time
  exceeded after 30 s, floods), TCP out of order / duplicated / across the sequence wrap /
  early FIN / delayed ACKs, RST in SYN_RCVD, ESTABLISHED (exact and in-window), SYN_SENT,
  FIN_WAIT_1/2, LAST_ACK, SYN timeouts with backoff, ICMP hard and soft errors, a dropped
  segment (fast retransmit) and a dropped FIN (RTO), zero window with probes, simultaneous
  close, killed processes (FIN vs RST), a 4000-SYN flood, malformed headers with oversized
  lengths, and tens of thousands of random and mutated frames.
* `user/tests/net/net_libc_test.c` - the socket API, `inet_*`, `getaddrinfo`, the resolver
  against `fakedns.py`, `select`: built with libk36c, it runs **on the Linux host** (checking
  the library against Linux) and inside kern36 (checking kern36 against the same
  expectations): `kernel/tests/net/build_tests.sh BUILD_DIR OUT` then
  `OUT/net_libc_test -d 127.0.0.1:PORT -x` with `python3 kernel/tests/net/fakedns.py PORT`.

Results at the end of milestone 5 (QEMU 8.2 TCG - every guest instruction emulated - on a
shared 2-CPU build machine, so absolute speeds are modest and vary with the host's load):

| what | result |
|---|---|
| `run_net_tests.py` (6 boots) | 58 / 58 checks pass |
| `peer_tests.py` e1000 INTx, e1000e MSI, e1000 `net=poll` | 51 / 51 each |
| `net_libc_test` | 95 checks in kern36 (each NIC mode); 96 on the Linux host |
| fuzz | 80,000 random/mutated frames (30k + 30k + 20k) plus 36 hand-made malformed ones: no panic, still answering |
| `fetch` 16 MiB from the host (slirp) | 16-23 MiB/s, SHA-256 equal |
| TCP host -> guest / guest -> host, 16 MiB, half-close | 11-16 / 2-15 MiB/s (the latter very load-sensitive) |
| `httpd`: 200 x 1 MiB over 16 parallel connections | 18-28 MiB/s, all checksums equal |
| `httpd`: small page, 32 parallel connections | 850-2000 requests/s; 12,000 requests in a row without an error |
| leak check | 3000 loopback connections + 1000 HTTP requests: TIME_WAIT peaks at its 4096 limit, then sockets, TCBs, packet buffers, socket-buffer bytes and free memory return exactly to the baseline |
| timers | delayed ACK 42-49 ms; fast retransmit 1-2 ms after the 3rd duplicate ACK; RTO for a lost FIN 201-211 ms; SYN retries at 1 s and 2 s (ETIMEDOUT after 7.0 s with `TCP_SYNCNT` 2) |
| SYN flood | 4000 SYNs in 1 s: 256 embryonic connections at most, 3789 dropped, a real client connects 1.5 s later |

The regression suites of the other subsystems (process core `rr`, I/O, permissions, K36FS,
the userland suites on the host and inside kern36) pass with the network code in the kernel.

A testing lesson: QEMU's `-netdev dgram` backend treats a zero-length datagram as "connection
closed" and stops delivering frames, which looked exactly like a hung network stack until the
peer harness bisected it (it never sends empty frames now). And QEMU's e1000 keeps its missed
packet counter (MPC) as a plain counter while the data sheet says it clears on read; the
driver detects which one it has.

## 12. Limitations and known weaknesses

* IPv4 only: no IPv6 at all (AF_INET6 sockets fail with EAFNOSUPPORT, IPv6 frames are dropped).
  No IP multicast (no IGMP; multicast frames are dropped), no forwarding (kern36 is a host,
  not a router), no fragmentation on output (datagrams above the MTU fail with EMSGSIZE; TCP
  never needs it), IP options ignored.
* No AF_UNIX sockets (`socketpair` fails), no packet sockets (so no `tcpdump`), raw sockets
  for ICMP only; `ping` needs root.
* TCP: see section 6 (no window scaling - at most 64 KiB in flight, which limits throughput on
  long fat links; no SACK, timestamps, keepalive, urgent data, SYN cookies).
* One `netd` thread does all protocol work and is not preemptible: a flood of packets delays
  user processes (it yields every 4 batches of 64 frames), and a CPU-bound process delays
  packet processing by up to its time slice.
* `poll` wakes every poller on any socket event (the I/O subsystem's single poll queue).
* The routing of limited broadcasts (255.255.255.255) uses the first Ethernet interface; there
  is no SO_BINDTODEVICE. Several cards work but were tested one at a time.
* `/dev/random`-quality randomness (TSC-seeded) for ISNs, ports and DNS ids: unpredictable to
  an off-path attacker in practice, but not cryptographic.
* The DHCP client handles one interface, does no ARP probe of the offered address (RFC 5227),
  and ignores options beyond address, mask, router, DNS, domain and lease times.
* `fetch` has no HTTPS (no TLS library); `httpd` serves static files only, one request per
  connection.
* Only QEMU/UTM-style hardware was tested. On real Intel cards the PHY takes seconds to
  negotiate (the link is reported up when it is); INTx routing on chipsets other than ICH9
  depends on the firmware's `_PRT` (ACPI; without it: polling); the laptop's Realtek card has no driver (section 10).
* virtio-net has no driver (the probe only reports it).
