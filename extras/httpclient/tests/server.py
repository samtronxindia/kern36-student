#!/usr/bin/env python3
"""server.py - local HTTP/HTTPS test servers for kern36's wget and curl (test helper).

    python3 -I server.py WORKDIR BASEPORT

WORKDIR holds the certificates made by mkcerts.sh and big.bin (the large file). Ports:
    BASE+0  plain HTTP                         BASE+5  HTTPS, EC (P-256) certificate
    BASE+1  HTTPS, good certificate            BASE+6  HTTPS, TLS 1.3 only
    BASE+2  HTTPS, expired certificate         BASE+7  TCP: accepts, never answers
    BASE+3  HTTPS, certificate for another     BASE+8  HTTPS, certificate not yet valid
            host name (other.test)             BASE+9  nothing (connection refused)
    BASE+4  HTTPS, certificate from an untrusted CA
Paths (on every HTTP/HTTPS port):
    /hello  /big (big.bin, Range supported)  /norange (big.bin, Range ignored)  /chunked
    /closedelim (no length, body until close)  /404  /500  /echo (method, headers, body)
    /r301 /r302 /r303 /r307 /r308 -> /hello (/r307 /r308 -> /echo)  /loop  /relative
    /tohttps -> https://good.test:BASE+1/hello   /stall (headers, 5 bytes, then silence)
    /empty (closes without answering)  /garbage (not HTTP)  /short (Content-Length too big)
Prints "ready" when listening; stops on SIGTERM."""
import http.server, os, socket, socketserver, ssl, sys, threading, time

WORK, BASE = sys.argv[1], int(sys.argv[2])
BIG = os.path.join(WORK, 'big.bin')
HELLO = b'hello from the kern36 test server\n'


class Handler(http.server.BaseHTTPRequestHandler):
    protocol_version = 'HTTP/1.1'

    def log_message(self, *a):
        pass

    def send_body(self, code, body, ctype='text/plain'):
        self.send_response(code)
        self.send_header('Content-Type', ctype)
        self.send_header('Content-Length', str(len(body)))
        self.send_header('Connection', 'close')
        self.end_headers()
        if self.command != 'HEAD':
            self.wfile.write(body)
        self.close_connection = True

    def redirect(self, code, loc):
        self.send_response(code)
        self.send_header('Location', loc)
        self.send_header('Content-Length', '9')
        self.send_header('Connection', 'close')
        self.end_headers()
        if self.command != 'HEAD':
            self.wfile.write(b'redirect\n')
        self.close_connection = True

    def big(self, ranges):
        size = os.path.getsize(BIG)
        start = 0
        rh = self.headers.get('Range')
        if ranges and rh and rh.startswith('bytes=') and rh.endswith('-'):
            start = int(rh[6:-1])
            if start >= size:
                self.send_response(416)
                self.send_header('Content-Range', 'bytes */%d' % size)
                self.send_header('Content-Length', '0')
                self.end_headers()
                self.close_connection = True
                return
            self.send_response(206)
            self.send_header('Content-Range', 'bytes %d-%d/%d' % (start, size - 1, size))
        else:
            self.send_response(200)
        self.send_header('Content-Type', 'application/octet-stream')
        self.send_header('Content-Length', str(size - start))
        self.send_header('Connection', 'close')
        self.end_headers()
        if self.command == 'HEAD':
            return
        with open(BIG, 'rb') as f:
            f.seek(start)
            while True:
                b = f.read(65536)
                if not b:
                    break
                self.wfile.write(b)
        self.close_connection = True

    def handle_any(self):
        p = self.path.split('?')[0]
        body = b''
        if 'Content-Length' in self.headers:
            body = self.rfile.read(int(self.headers['Content-Length']))
        if p == '/hello' or p == '/dir/hello' or p == '/':
            self.send_body(200, HELLO)
        elif p == '/big':
            self.big(True)
        elif p == '/norange':
            self.big(False)
        elif p == '/chunked':
            self.send_response(200)
            self.send_header('Transfer-Encoding', 'chunked')
            self.send_header('Connection', 'close')
            self.end_headers()
            for i in range(50):
                piece = ('chunk %d\n' % i).encode() * (i + 1)
                self.wfile.write(b'%x;ext=1\r\n%s\r\n' % (len(piece), piece))
            self.wfile.write(b'0\r\nX-Trailer: yes\r\n\r\n')
            self.close_connection = True
        elif p == '/closedelim':
            self.send_response(200)
            self.send_header('Connection', 'close')
            self.end_headers()
            self.wfile.write(b'no length, ends with the connection\n' * 100)
            self.close_connection = True
        elif p == '/404':
            self.send_body(404, b'not here\n')
        elif p == '/500':
            self.send_body(500, b'server broke\n')
        elif p == '/echo':
            out = ['method=%s' % self.command, 'path=%s' % self.path]
            for k, v in self.headers.items():
                out.append('h:%s=%s' % (k.lower(), v))
            out.append('body=%s' % body.decode('latin-1'))
            self.send_body(200, ('\n'.join(out) + '\n').encode('latin-1'))
        elif p in ('/r301', '/r302', '/r303'):
            self.redirect(int(p[2:]), '/hello')
        elif p in ('/r307', '/r308'):
            self.redirect(int(p[2:]), '/echo')
        elif p == '/loop':
            self.redirect(302, '/loop')
        elif p == '/relative':
            self.redirect(302, 'dir/../dir/./hello')
        elif p == '/tohttps':
            self.redirect(301, 'https://good.test:%d/hello' % (BASE + 1))
        elif p == '/toother':
            self.redirect(302, 'http://alias.test:%d/echo' % BASE)
        elif p == '/stall':
            self.send_response(200)
            self.send_header('Content-Length', '1000')
            self.end_headers()
            self.wfile.write(b'12345')
            self.wfile.flush()
            time.sleep(60)
            self.close_connection = True
        elif p == '/empty':
            self.close_connection = True
        elif p == '/garbage':
            self.wfile.write(b'SSH-2.0-OpenSSH_9.6\r\n')
            self.close_connection = True
        elif p == '/short':
            self.send_response(200)
            self.send_header('Content-Length', '100000')
            self.end_headers()
            self.wfile.write(b'x' * 1000)
            self.close_connection = True
        else:
            self.send_body(404, b'unknown path\n')

    do_GET = do_POST = do_PUT = do_DELETE = do_HEAD = do_PATCH = handle_any


class Server(socketserver.ThreadingMixIn, http.server.HTTPServer):
    daemon_threads = True
    allow_reuse_address = True
    request_queue_size = 64

    def __init__(self, port, ctx=None):
        self.ctx = ctx
        super().__init__(('0.0.0.0', port), Handler)

    def get_request(self):
        s, a = self.socket.accept()
        if self.ctx:   # handshake in the handler thread (a stalled client must not block us)
            s = self.ctx.wrap_socket(s, server_side=True, do_handshake_on_connect=False)
        return s, a

    def finish_request(self, request, client_address):
        try:
            if self.ctx:
                request.settimeout(30)
                request.do_handshake()
                request.settimeout(None)
            super().finish_request(request, client_address)
        except (ssl.SSLError, OSError):
            pass

    def handle_error(self, request, client_address):
        pass


def tls(cert, tls13=False):
    c = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    c.load_cert_chain(os.path.join(WORK, cert + '.chain.pem'), os.path.join(WORK, cert + '.key'))
    if tls13:
        c.minimum_version = ssl.TLSVersion.TLSv1_3
    return c


servers = [Server(BASE), Server(BASE + 1, tls('good')), Server(BASE + 2, tls('expired')),
           Server(BASE + 3, tls('wronghost')), Server(BASE + 4, tls('untrusted')),
           Server(BASE + 5, tls('ec')), Server(BASE + 6, tls('good', True)),
           Server(BASE + 8, tls('future'))]
silent = socket.socket()
silent.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
silent.bind(('0.0.0.0', BASE + 7))
silent.listen(16)      # never accepted: connections complete, nothing is ever sent
for s in servers:
    threading.Thread(target=s.serve_forever, daemon=True).start()
print('ready', flush=True)
try:
    while True:
        time.sleep(3600)
except KeyboardInterrupt:
    pass
