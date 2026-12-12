#!/usr/bin/env python3
"""A small HTTP/1.1 file server with Range support, for web seed (BEP 19) tests.

    python range_server.py --root DIR [--port N] [--log FILE]

Serves files under DIR with keep-alive, single-range `Range: bytes=a-b`
requests (206 + Content-Range), 416 for unsatisfiable ranges, and HEAD.
Test routes:

    /redir/<path>     302 to /<path>
    /loop/<path>      302 to itself (redirect loop)
    /flaky<N>/<path>  the first N requests answer 503 with Retry-After: 1, then /<path>
    /norange/<path>   ignores Range (always 200 with the whole file)

Every request is logged as one line: "<METHOD> <path> <range or -> <status>".
Standard library only; also importable (make_server) for in-process use.
"""
import argparse
import os
import posixpath
import re
import sys
import threading
import urllib.parse
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer


class Handler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"
    server_version = "RangeServer/1.0"

    def log_message(self, fmt, *args):  # quiet: we keep our own log
        pass

    def _log(self, status, rng):
        line = f"{self.command} {self.path} {rng or '-'} {status}\n"
        with self.server.log_lock:
            self.server.requests.append(line.strip())
            if self.server.log_file:
                with open(self.server.log_file, "a", encoding="utf-8") as f:
                    f.write(line)

    def _send(self, status, headers=(), body=b""):
        self.send_response(status)
        for k, v in headers:
            self.send_header(k, v)
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        if self.command != "HEAD" and body:
            self.wfile.write(body)

    def do_HEAD(self):
        self.do_GET()

    def do_GET(self):
        rng = self.headers.get("Range")
        parsed = urllib.parse.urlsplit(self.path)
        path = urllib.parse.unquote(parsed.path)
        honor_range = True
        if path.startswith("/redir/"):
            loc = path[len("/redir"):]
            self._log(302, rng)
            return self._send(302, [("Location", urllib.parse.quote(loc))])
        if path.startswith("/loop/"):
            self._log(302, rng)
            return self._send(302, [("Location", urllib.parse.quote(path))])
        m = re.match(r"^/flaky(\d+)(/.*)$", path)
        if m:
            key = m.group(2)
            with self.server.log_lock:
                n = self.server.flaky_counts.get(key, 0)
                self.server.flaky_counts[key] = n + 1
            if n < int(m.group(1)):
                self._log(503, rng)
                return self._send(503, [("Retry-After", "1")], b"busy")
            path = key
        if path.startswith("/norange/"):
            path = path[len("/norange"):]
            honor_range = False

        # Map to a file under the root; refuse anything that escapes it.
        rel = posixpath.normpath(path).lstrip("/")
        if rel.startswith("..") or "\x00" in rel:
            self._log(400, rng)
            return self._send(400)
        full = os.path.join(self.server.root, *rel.split("/"))
        if not os.path.isfile(full):
            self._log(404, rng)
            return self._send(404, [], b"not found")
        size = os.path.getsize(full)
        start, end = 0, size - 1
        status = 200
        if rng and honor_range:
            m = re.match(r"^\s*bytes\s*=\s*(\d*)\s*-\s*(\d*)\s*$", rng)
            if not m or (m.group(1) == "" and m.group(2) == ""):
                self._log(416, rng)
                return self._send(416, [("Content-Range", f"bytes */{size}")])
            if m.group(1) == "":  # suffix range
                n = int(m.group(2))
                start, end = max(0, size - n), size - 1
            else:
                start = int(m.group(1))
                end = int(m.group(2)) if m.group(2) else size - 1
                end = min(end, size - 1)
            if start >= size or start > end:
                self._log(416, rng)
                return self._send(416, [("Content-Range", f"bytes */{size}")])
            status = 206
        with open(full, "rb") as f:
            f.seek(start)
            body = f.read(end - start + 1) if size else b""
        headers = [("Content-Type", "application/octet-stream"), ("Accept-Ranges", "bytes")]
        if status == 206:
            headers.append(("Content-Range", f"bytes {start}-{end}/{size}"))
        self._log(status, rng)
        self._send(status, headers, body)


class Server(ThreadingHTTPServer):
    def handle_error(self, request, client_address):
        # Clients abort transfers on purpose (cancelled or rejected responses).
        if not isinstance(sys.exc_info()[1], (ConnectionError, TimeoutError)):
            super().handle_error(request, client_address)


def make_server(root, port=0, log_file=None, host="127.0.0.1"):
    srv = Server((host, port), Handler)
    srv.daemon_threads = True
    srv.root = os.path.abspath(root)
    srv.log_file = log_file
    srv.log_lock = threading.Lock()
    srv.requests = []
    srv.flaky_counts = {}
    return srv


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--root", required=True)
    ap.add_argument("--port", type=int, default=0)
    ap.add_argument("--log")
    a = ap.parse_args()
    srv = make_server(a.root, a.port, a.log)
    print(f"serving {srv.root} on http://127.0.0.1:{srv.server_address[1]}/", flush=True)
    try:
        srv.serve_forever()
    except KeyboardInterrupt:
        pass
    return 0


if __name__ == "__main__":
    sys.exit(main())
