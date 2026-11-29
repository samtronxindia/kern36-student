# httpd.py ROOT PORTFILE - a small HTTP/1.1 test server for pkg's http client.
#   /PATH              the file ROOT/PATH with Content-Length
#   /chunked/PATH      the same file with Transfer-Encoding: chunked (odd chunk sizes)
#   /redirect/PATH     302 to /PATH (relative Location); /redirect-abs/PATH: absolute URL
#   /loop/...          redirects to itself forever
#   /stall/PATH        sends the headers, then nothing (client timeout test)
#   /short/PATH        Content-Length larger than what is sent, then closes
#   /to-other/PATH     302 to $OTHER_BASE/PATH: another host (default http://127.0.0.2:PORT)
# HTTP Basic authentication: with AUTH=user:password, every PATH (after the prefixes above)
# that starts with one of the space-separated $AUTH_PREFIX entries needs that password
# (401 otherwise). With AUTHLOG=FILE every request appends "HOST auth|none PATH" to FILE
# (HOST is the Host header), so tests can see where credentials were sent.
# Binds 127.0.0.1 on a free port (or $PORT) and writes the port number to PORTFILE; with
# OTHER_ADDR=127.0.0.2 it also listens there, on the same port (the "other host").
# Run with python3 -I.
import base64, http.server, os, sys, threading, time

root = os.path.abspath(sys.argv[1])

class H(http.server.BaseHTTPRequestHandler):
    protocol_version = 'HTTP/1.1'
    def log_message(self, *a): pass
    def data(self, rel):
        p = os.path.normpath(os.path.join(root, rel.lstrip('/')))
        if not p.startswith(root) or not os.path.isfile(p): return None
        with open(p, 'rb') as f: return f.read()
    def nf(self):
        self.send_response(404); self.send_header('Content-Length', '0'); self.end_headers()
    def authorized(self, rest):
        want = os.environ.get('AUTH')
        prefixes = os.environ.get('AUTH_PREFIX', '').split()
        if not want or not any(rest.startswith(p) for p in prefixes): return True
        got = self.headers.get('Authorization', '')
        return got == 'Basic ' + base64.b64encode(want.encode()).decode()
    def do_GET(self):
        path = self.path
        if os.environ.get('AUTHLOG'):
            with open(os.environ['AUTHLOG'], 'a') as f:
                f.write('%s %s %s\n' % (self.headers.get('Host', '-'), 'auth' if self.headers.get('Authorization') else 'none', path))
        for prefix in ('/chunked/', '/redirect/', '/redirect-abs/', '/loop/', '/stall/', '/short/', '/to-other/'):
            if path.startswith(prefix):
                kind, rest = prefix.strip('/'), path[len(prefix) - 1:]
                break
        else:
            kind, rest = 'plain', path
        if kind == 'to-other':
            base = os.environ.get('OTHER_BASE', 'http://127.0.0.2:%d' % self.server.server_port)
            self.send_response(302); self.send_header('Location', base + rest); self.send_header('Content-Length', '0'); self.end_headers(); return
        if not self.authorized(rest):
            self.send_response(401); self.send_header('WWW-Authenticate', 'Basic realm="kern36"')
            self.send_header('Content-Length', '0'); self.end_headers(); return
        if kind == 'loop':
            self.send_response(302); self.send_header('Location', path); self.send_header('Content-Length', '0'); self.end_headers(); return
        if kind in ('redirect', 'redirect-abs'):
            loc = rest if kind == 'redirect' else 'http://127.0.0.1:%d%s' % (self.server.server_port, rest)
            self.send_response(302); self.send_header('Location', loc); self.send_header('Content-Length', '0'); self.end_headers(); return
        d = self.data(rest)
        if d is None: return self.nf()
        self.send_response(200)
        if kind == 'chunked':
            self.send_header('Transfer-Encoding', 'chunked'); self.end_headers()
            i, n = 0, 1
            while i < len(d):
                c = d[i:i + n]; i += n; n = n * 3 + 7
                self.wfile.write(b'%x;ext=1\r\n' % len(c) + c + b'\r\n')
            self.wfile.write(b'0\r\nX-Trailer: 1\r\n\r\n')
        elif kind == 'stall':
            self.send_header('Content-Length', str(len(d))); self.end_headers(); self.wfile.flush(); time.sleep(30)
        elif kind == 'short':
            self.send_header('Content-Length', str(len(d) + 100)); self.end_headers(); self.wfile.write(d)
            self.close_connection = True
        else:
            self.send_header('Content-Length', str(len(d))); self.end_headers(); self.wfile.write(d)

s = http.server.ThreadingHTTPServer(('127.0.0.1', int(os.environ.get('PORT', '0'))), H)
if os.environ.get('OTHER_ADDR'):
    s2 = http.server.ThreadingHTTPServer((os.environ['OTHER_ADDR'], s.server_port), H)
    threading.Thread(target=s2.serve_forever, daemon=True).start()
with open(sys.argv[2], 'w') as f: f.write(str(s.server_port))
s.serve_forever()
