#!/usr/bin/env python3
"""The HTTP server apps/hello-fetch talks to: responses a real server gives (gzip, chunked, a redirect, 204/304,
HEAD) and ones cut short of what they announced, to see what fetch makes of each on a host.

    python3 apps/hello-fetch/server.py [port]        # 8724, on 127.0.0.1
    adb reverse tcp:8724 tcp:8724                    # a headset or phone reaches it as its own 127.0.0.1

It prints one line per request (what arrived, and for /slow when the last byte went out)."""
import gzip, json, socket, struct, sys, threading, time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import urlparse, parse_qs

PORT = int(sys.argv[1]) if len(sys.argv) > 1 else 8724


def body_sum(b):  # as bodySum in www/assets/main.js
    s = 0
    for i, c in enumerate(b):
        s = (s + c * (i % 251 + 1)) & 0xFFFFFFFF
    return s


TEXT = b''.join(b'%06d the quick brown fox jumps over the lazy dog\n' % i for i in range(40))      # 2 kB
BIG = b''.join(b'%06d pack my box with five dozen liquor jugs\n' % (i * 7919 % 100003) for i in range(8000))  # 352 kB
SUMS = {id(TEXT): body_sum(TEXT), id(BIG): body_sum(BIG)}
stats = {'slowDone': 0, 'requests': 0}
lock = threading.Lock()


class Handler(BaseHTTPRequestHandler):
    protocol_version = 'HTTP/1.1'

    def log_message(self, fmt, *args):
        pass

    def note(self, extra=''):
        print('%s %s accept-encoding=%r %s' % (self.command, self.path, self.headers.get('Accept-Encoding'), extra), flush=True)

    def head(self, status, headers, decoded=None):
        self.send_response(status)
        for k, v in headers.items():
            self.send_header(k, str(v))
        if decoded is not None:  # what the page should end up with, whatever the transfer did to it
            self.send_header('X-Body-Length', str(len(decoded)))
            self.send_header('X-Body-Sum', str(SUMS.get(id(decoded)) if id(decoded) in SUMS else body_sum(decoded)))
        self.send_header('X-Seen-Accept-Encoding', self.headers.get('Accept-Encoding') or '')
        self.end_headers()

    def cut(self, reset=False):  # end the connection here: a clean close, or a reset
        self.wfile.flush()
        if reset:
            self.connection.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack('ii', 1, 0))
        self.close_connection = True

    def chunks(self, data, size, finish=True):
        for i in range(0, len(data), size):
            part = data[i:i + size]
            self.wfile.write(b'%x\r\n' % len(part) + part + b'\r\n')
        if finish:
            self.wfile.write(b'0\r\n\r\n')

    def do_HEAD(self):
        self.note()
        self.head(200, {'Content-Type': 'text/plain', 'Content-Length': len(TEXT)}, TEXT)

    def do_POST(self):
        n = int(self.headers.get('Content-Length') or 0)
        if self.headers.get('Transfer-Encoding', '').lower() == 'chunked':
            data = b''
            while True:
                size = int(self.rfile.readline().split(b';')[0], 16)
                if size == 0:
                    self.rfile.readline()
                    break
                data += self.rfile.read(size)
                self.rfile.readline()
        else:
            data = self.rfile.read(n)
        self.note('body=%d bytes sum=%d %r' % (len(data), body_sum(data), data[:40]))
        out = json.dumps({'method': self.command, 'length': len(data), 'sum': body_sum(data), 'contentType': self.headers.get('Content-Type'),
                          'text': data[:200].decode('utf-8', 'replace'), 'extra': self.headers.get('X-Extra')}).encode()
        self.head(200, {'Content-Type': 'application/json', 'Content-Length': len(out)}, out)
        self.wfile.write(out)

    do_PUT = do_POST

    def do_GET(self):
        u = urlparse(self.path)
        q = {k: v[0] for k, v in parse_qs(u.query).items()}
        p = u.path
        with lock:
            stats['requests'] += 1
        if p != '/stats':
            self.note()
        gz = lambda b: gzip.compress(b, 6, mtime=0)
        if p == '/stats':
            out = json.dumps(stats).encode()
            self.head(200, {'Content-Type': 'application/json', 'Content-Length': len(out)}, out)
            self.wfile.write(out)
        elif p == '/identity' or p == '/big':
            data = BIG if p == '/big' else TEXT
            self.head(200, {'Content-Type': 'text/plain', 'Content-Length': len(data)}, data)
            self.wfile.write(data)
        elif p == '/empty':
            self.head(200, {'Content-Type': 'text/plain', 'Content-Length': 0}, b'')
        elif p == '/gzip' or p == '/gzip-big':  # compressed, with the compressed length announced
            data = BIG if p == '/gzip-big' else TEXT
            z = gz(data)
            self.head(200, {'Content-Type': 'text/plain', 'Content-Encoding': 'gzip', 'Content-Length': len(z), 'X-Wire-Length': len(z)}, data)
            self.wfile.write(z)
        elif p == '/gzip-chunked':
            self.head(200, {'Content-Type': 'text/plain', 'Content-Encoding': 'gzip', 'Transfer-Encoding': 'chunked'}, BIG)
            self.chunks(gz(BIG), 3000)
        elif p == '/chunked':
            self.head(200, {'Content-Type': 'text/plain', 'Transfer-Encoding': 'chunked'}, BIG)
            self.chunks(BIG, 20000)
        elif p == '/close':  # no length at all: the body ends when the connection does
            self.head(200, {'Content-Type': 'text/plain', 'Connection': 'close'}, TEXT)
            self.wfile.write(TEXT)
            self.cut()
        elif p == '/short' or p == '/short-reset':  # 2 kB announced, 800 bytes sent
            self.head(200, {'Content-Type': 'text/plain', 'Content-Length': len(TEXT)}, TEXT)
            self.wfile.write(TEXT[:800])
            self.cut(reset=p == '/short-reset')
        elif p == '/short-big':  # cut after several reads' worth
            self.head(200, {'Content-Type': 'text/plain', 'Content-Length': len(BIG)}, BIG)
            self.wfile.write(BIG[:200000])
            self.cut()
        elif p == '/short-gzip':
            z = gz(BIG)
            self.head(200, {'Content-Type': 'text/plain', 'Content-Encoding': 'gzip', 'Content-Length': len(z)}, BIG)
            self.wfile.write(z[:len(z) // 2])
            self.cut()
        elif p == '/short-chunked':  # the last chunk never comes
            self.head(200, {'Content-Type': 'text/plain', 'Transfer-Encoding': 'chunked'}, BIG)
            self.chunks(BIG[:100000], 20000, finish=False)
            self.cut()
        elif p == '/204':
            self.head(204, {})
        elif p == '/304':  # a 304 may carry the length of the body it is not sending
            self.head(304, {'Content-Length': len(TEXT), 'ETag': '"x"'})
        elif p == '/404':
            out = b'nothing here\n'
            self.head(404, {'Content-Type': 'text/plain', 'Content-Length': len(out)}, out)
            self.wfile.write(out)
        elif p == '/redirect':
            out = b'moved\n'
            self.head(302, {'Location': '/identity?from=redirect', 'Content-Length': len(out)})
            self.wfile.write(out)
        elif p == '/slow':  # 1.5 s of body: headers and a fifth at once, the rest in four steps
            self.head(200, {'Content-Type': 'text/plain', 'Content-Length': len(TEXT)}, TEXT)
            step = len(TEXT) // 5
            try:
                for i in range(5):
                    self.wfile.write(TEXT[i * step:(i + 1) * step if i < 4 else len(TEXT)])
                    self.wfile.flush()
                    if i < 4:
                        time.sleep(float(q.get('ms', 1500)) / 4000)
                with lock:
                    stats['slowDone'] += 1
                print('GET /slow: last byte sent', flush=True)
            except OSError as e:
                print('GET /slow: client went away (%s)' % e, flush=True)
                self.close_connection = True
        else:
            self.head(404, {'Content-Length': 0})


if __name__ == '__main__':
    srv = ThreadingHTTPServer(('127.0.0.1', PORT), Handler)
    srv.daemon_threads = True
    print('hello-fetch server on http://127.0.0.1:%d' % PORT, flush=True)
    srv.serve_forever()
