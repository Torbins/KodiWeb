#!/usr/bin/env python3
"""Static file server plus a logging Widevine license proxy (on the box).

GET  /<file>          serves files from the current directory (test pages).
POST /lic?tag=NAME    forwards the body to UPSTREAM and saves the request and
                      the response as dump/NAME-<n>-req.bin / -resp.bin.

usage: licproxy.py [port]   (default 8765, binds 127.0.0.1)
Point Shaka (drmplay.html?wv&proxy) or inputstream.adaptive's license_key at
http://127.0.0.1:8765/lic?tag=...
"""
import http.server
import itertools
import os
import sys
import urllib.parse
import urllib.request

UPSTREAM = "https://cwip-shaka-proxy.appspot.com/no_auth"
COUNTER = itertools.count(1)
os.makedirs("dump", exist_ok=True)


class Handler(http.server.SimpleHTTPRequestHandler):
    def end_headers(self):
        self.send_header("Cache-Control", "no-store")
        self.send_header("Access-Control-Allow-Origin", "*")
        super().end_headers()

    def do_OPTIONS(self):
        self.send_response(204)
        self.send_header("Access-Control-Allow-Methods", "POST, GET")
        self.send_header("Access-Control-Allow-Headers", "*")
        self.end_headers()

    def do_POST(self):
        url = urllib.parse.urlparse(self.path)
        if url.path != "/lic":
            self.send_error(404)
            return
        tag = urllib.parse.parse_qs(url.query).get("tag", ["x"])[0]
        body = self.rfile.read(int(self.headers.get("Content-Length", 0)))
        n = next(COUNTER)
        base = f"dump/{tag}-{n}"
        with open(base + "-req.bin", "wb") as f:
            f.write(body)
        req = urllib.request.Request(UPSTREAM, data=body, method="POST",
                                     headers={"Content-Type": "application/octet-stream"})
        try:
            with urllib.request.urlopen(req, timeout=20) as r:
                status, data = r.status, r.read()
        except urllib.error.HTTPError as e:
            status, data = e.code, e.read()
        with open(base + "-resp.bin", "wb") as f:
            f.write(data)
        sys.stderr.write(f"license {base}: req {len(body)} B -> {status}, {len(data)} B\n")
        self.send_response(status)
        self.send_header("Content-Type", "application/octet-stream")
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        self.wfile.write(data)


port = int(sys.argv[1]) if len(sys.argv) > 1 else 8765
http.server.ThreadingHTTPServer(("127.0.0.1", port), Handler).serve_forever()
