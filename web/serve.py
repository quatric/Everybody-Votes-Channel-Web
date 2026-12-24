#!/usr/bin/env python3
"""Serves the page next to this file on http://localhost:8000/. The page needs a few headers
(COOP and COEP) so the browser lets the game use threads, and, for a channel that goes online, the same two
/proxy/ paths the real site has (below).  A browser can't reach those servers itself."""

import http.client
import http.server
import os
import sys
from pathlib import Path


# Everybody Votes' servers. Only these two names are ever fetched, and only over plain HTTP, as the channel does.
PROXIES = {"/proxy/vt/": "vt.wii.rc24.xyz", "/proxy/vtp/": "vtp.wii.rc24.xyz"}


class Handler(http.server.SimpleHTTPRequestHandler):
    extensions_map = {
        **http.server.SimpleHTTPRequestHandler.extensions_map,
        ".wasm": "application/wasm",
        ".js": "text/javascript",
    }

    def proxy(self):
        """Answers a /proxy/ request from the real server; False if the path isn't one."""
        for prefix, host in PROXIES.items():
            if not self.path.startswith(prefix):
                continue
            if "cgi-bin" in self.path and os.environ.get("BLOCK_CGI"):  # For test runs: no real votes or suggestions.
                print("BLOCKED", self.command, self.path, file=sys.stderr, flush=True)
                self.send_response(403)
                self.send_header("Content-Length", "0")
                self.end_headers()
                return True
            length = int(self.headers.get("Content-Length") or 0)
            body = self.rfile.read(length) if length else None
            headers = {"Host": host}
            if self.headers.get("Content-Type"):
                headers["Content-Type"] = self.headers["Content-Type"]
            try:
                connection = http.client.HTTPConnection(host, 80, timeout=20)
                connection.request(self.command, "/" + self.path[len(prefix) :], body, headers)
                upstream = connection.getresponse()
                data = upstream.read()
            except OSError:
                self.send_error(502)
                return True
            self.send_response(upstream.status)
            for name in ("Content-Type", "Last-Modified", "ETag"):
                if upstream.getheader(name):
                    self.send_header(name, upstream.getheader(name))
            # A HEAD answer carries the length of the file it stands for, but no bytes.
            head = self.command == "HEAD"
            self.send_header(
                "Content-Length", (upstream.getheader("Content-Length") or "0") if head else str(len(data))
            )
            self.end_headers()
            if not head:
                self.wfile.write(data)
            return True
        return False

    def do_GET(self):
        if not self.proxy():
            super().do_GET()

    def do_HEAD(self):
        if not self.proxy():
            super().do_HEAD()

    def do_POST(self):
        if not self.proxy():
            self.send_error(405)

    def end_headers(self):
        self.send_header("Cross-Origin-Opener-Policy", "same-origin")
        self.send_header("Cross-Origin-Embedder-Policy", "require-corp")
        self.send_header("Cross-Origin-Resource-Policy", "same-origin")
        self.send_header("Cache-Control", "no-cache")
        super().end_headers()


if __name__ == "__main__":
    port = int(sys.argv[1]) if len(sys.argv) > 1 else 8000
    folder = Path(__file__).resolve().parent / "site"
    handler = lambda *a, **k: Handler(*a, directory=str(folder), **k)  # noqa: E731
    # Only this computer may connect: the page holds Nintendo's code.
    http.server.ThreadingHTTPServer(("127.0.0.1", port), handler).serve_forever()
