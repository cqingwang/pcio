#!/usr/bin/env python3
"""Small site-owned authentication reverse proxy for the native pcio server.

ds41-serve binds loopback 127.0.0.1:<DS41_PORT> and has no authentication.
This gateway listens on the site API port (0.0.0.0:8888), requires the managed
Bearer API key for every route except /health, and forwards the request to the
loopback upstream.  It never modifies the upstream binary.
"""
from __future__ import annotations

import argparse
import http.client
import json
import os
import signal
import sys
import threading
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import urlsplit

HOP_BY_HOP = {
    "connection",
    "keep-alive",
    "proxy-authenticate",
    "proxy-authorization",
    "te",
    "trailer",
    "transfer-encoding",
    "upgrade",
}


class GatewayServer(ThreadingHTTPServer):
    allow_reuse_address = True
    daemon_threads = True

    def __init__(self, address, handler, upstream_port: int, api_key: str):
        super().__init__(address, handler)
        self.upstream_port = upstream_port
        self.api_key = api_key


class Handler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"
    server_version = "pcio-gateway/1"

    def log_message(self, fmt, *args):
        sys.stderr.write("%s - %s\n" % (self.address_string(), fmt % args))
        sys.stderr.flush()

    def _send_json(self, code: int, payload: dict) -> None:
        data = json.dumps(payload).encode("utf-8")
        self.send_response(code)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(data)))
        self.send_header("Connection", "close")
        self.end_headers()
        self.wfile.write(data)

    def _authorized(self) -> bool:
        path = urlsplit(self.path).path
        if path in ("/health", "/health_generate"):
            return True
        auth = self.headers.get("Authorization", "")
        if auth.startswith("Bearer ") and auth[7:].strip() == self.server.api_key:
            return True
        if self.headers.get("x-api-key", "").strip() == self.server.api_key:
            return True
        return False

    def _proxy(self) -> None:
        if not self._authorized():
            self._send_json(
                401,
                {"error": {"message": "Unauthorized", "type": "authentication_error"}},
            )
            return
        parsed = urlsplit(self.path)
        target = parsed.path + (f"?{parsed.query}" if parsed.query else "")
        length = int(self.headers.get("Content-Length") or 0)
        body = self.rfile.read(length) if length else None
        headers = {
            key: value
            for key, value in self.headers.items()
            if key.lower() not in HOP_BY_HOP and key.lower() not in ("host", "content-length")
        }
        headers["Host"] = f"127.0.0.1:{self.server.upstream_port}"
        headers["Connection"] = "close"
        if body is not None:
            headers["Content-Length"] = str(len(body))
        try:
            upstream = http.client.HTTPConnection(
                "127.0.0.1", self.server.upstream_port, timeout=3600
            )
            upstream.request(self.command, target, body=body, headers=headers)
            response = upstream.getresponse()
        except OSError as error:
            self._send_json(
                502,
                {"error": {"message": f"upstream unavailable: {error}", "type": "upstream_error"}},
            )
            return
        self.send_response(response.status, response.reason)
        content_length = response.getheader("Content-Length")
        for key, value in response.getheaders():
            lower = key.lower()
            if lower in HOP_BY_HOP or lower == "content-length":
                continue
            self.send_header(key, value)
        if content_length is not None:
            self.send_header("Content-Length", content_length)
            self.end_headers()
            while True:
                chunk = response.read(65536)
                if not chunk:
                    break
                self.wfile.write(chunk)
        else:
            self.send_header("Transfer-Encoding", "chunked")
            self.end_headers()
            read = getattr(response, "read1", response.read)
            while True:
                chunk = read(65536)
                if not chunk:
                    break
                self.wfile.write(f"{len(chunk):X}\r\n".encode("ascii") + chunk + b"\r\n")
                self.wfile.flush()
            self.wfile.write(b"0\r\n\r\n")
            self.wfile.flush()
        try:
            upstream.close()
        except OSError:
            pass

    do_GET = _proxy
    do_POST = _proxy
    do_PUT = _proxy
    do_DELETE = _proxy
    do_OPTIONS = _proxy


def _parse_hostport(text: str) -> tuple[str, int]:
    host, separator, port = text.rpartition(":")
    if not separator or not host or not port.isdigit():
        raise SystemExit(f"invalid listen address: {text}")
    return host, int(port)


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--listen", default="0.0.0.0:8888")
    parser.add_argument("--upstream", default="127.0.0.1:8199")
    parser.add_argument("--api-key", required=True)
    parser.add_argument("--pid-file", default="")
    args = parser.parse_args(argv)
    listen_host, listen_port = _parse_hostport(args.listen)
    _, upstream_port = _parse_hostport(args.upstream)
    server = GatewayServer((listen_host, listen_port), Handler, upstream_port, args.api_key)
    if args.pid_file:
        path = os.path.abspath(args.pid_file)
        os.makedirs(os.path.dirname(path), exist_ok=True, mode=0o700)
        with open(path, "w", encoding="utf-8") as stream:
            stream.write(f"{os.getpid()}\n")

    def stop(_signum, _frame):
        threading.Thread(target=server.shutdown, daemon=True).start()

    signal.signal(signal.SIGTERM, stop)
    signal.signal(signal.SIGINT, stop)
    try:
        server.serve_forever(poll_interval=0.25)
    finally:
        server.server_close()
        if args.pid_file:
            try:
                os.unlink(args.pid_file)
            except FileNotFoundError:
                pass
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
