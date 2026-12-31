#!/usr/bin/env python3
"""Small site-owned authentication reverse proxy for the native pcio server.

ds41-serve binds loopback 127.0.0.1:<DS41_PORT> and has no authentication.
This gateway listens on the site API port (0.0.0.0:8888), requires the managed
API key for every route except /health, and forwards the request to the
loopback upstream.  It never modifies the upstream binary.

Site-owned defect fixes carried on this branch (independent of any sidecar
model):
  * Bounded retry of the upstream's explicit 503 `server_is_overloaded`
    admission rejection (DeepSeek submit rc=-3) instead of failing the client.
  * Constant-time API-key comparison and support for the common key header
    shapes (Bearer, x-api-key, api-key, x-goog-api-key, ?key=).
  * Prometheus-style `/metrics` for the proxy itself (request/token counters).
  * Friendly path aliases `/responses`, `/messages`, `/models` -> `/v1/...`.
"""
from __future__ import annotations

import argparse
import hmac
import http.client
import json
import os
import signal
import sys
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import parse_qs, urlsplit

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

    def __init__(self, address, handler, upstream_port: int, api_key: str,
                 overload_retry_seconds: float = 300.0,
                 overload_retry_interval: float = 0.5):
        super().__init__(address, handler)
        self.upstream_port = upstream_port
        self.api_key = api_key
        self.overload_retry_seconds = max(0.0, overload_retry_seconds)
        self.overload_retry_interval = max(0.05, overload_retry_interval)
        self.metrics_lock = threading.Lock()
        self.metrics_running = 0
        self.metrics_requests = 0
        self.metrics_prompt_tokens = 0
        self.metrics_generation_tokens = 0

    def metrics_begin(self) -> None:
        with self.metrics_lock:
            self.metrics_running += 1
            self.metrics_requests += 1

    def metrics_end(self, prompt_tokens: int = 0, generation_tokens: int = 0) -> None:
        with self.metrics_lock:
            self.metrics_running = max(0, self.metrics_running - 1)
            self.metrics_prompt_tokens += max(0, int(prompt_tokens))
            self.metrics_generation_tokens += max(0, int(generation_tokens))

    def metrics_text(self) -> str:
        with self.metrics_lock:
            running = self.metrics_running
            requests = self.metrics_requests
            prompt_tokens = self.metrics_prompt_tokens
            generation_tokens = self.metrics_generation_tokens
        label = 'model_name="pcio"'
        lines = [
            '# HELP vllm:num_requests_running Number of requests currently running.',
            '# TYPE vllm:num_requests_running gauge',
            f'vllm:num_requests_running{{{label}}} {running}',
            '# HELP vllm:request_success_total Number of accepted chat requests.',
            '# TYPE vllm:request_success_total counter',
            f'vllm:request_success_total{{{label}}} {requests}',
            '# HELP vllm:prompt_tokens_total Number of prompt tokens completed.',
            '# TYPE vllm:prompt_tokens_total counter',
            f'vllm:prompt_tokens_total{{{label}}} {prompt_tokens}',
            '# HELP vllm:generation_tokens_total Number of generated tokens completed.',
            '# TYPE vllm:generation_tokens_total counter',
            f'vllm:generation_tokens_total{{{label}}} {generation_tokens}',
            '# HELP vllm:kv_cache_usage_perc KV cache usage ratio (native server does not export it).',
            '# TYPE vllm:kv_cache_usage_perc gauge',
            f'vllm:kv_cache_usage_perc{{{label}}} 0.0',
            '',
        ]
        return '\n'.join(lines)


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

    def _send_metrics(self) -> None:
        sections = []
        upstream = self._upstream_metrics()
        if upstream.strip():
            sections.append(upstream.rstrip('\n'))
        sections.append(self.server.metrics_text().rstrip('\n'))
        data = ('\n'.join(sections) + '\n').encode('utf-8')
        self.send_response(200)
        self.send_header('Content-Type', 'text/plain; version=0.0.4; charset=utf-8')
        self.send_header('Content-Length', str(len(data)))
        self.send_header('Connection', 'close')
        self.end_headers()
        self.wfile.write(data)

    def _upstream_metrics(self) -> str:
        """Fetch engine Prometheus metrics so ds41_* stays visible via the gateway."""
        max_bytes = 4 * 1024 * 1024
        upstream = None
        try:
            upstream = http.client.HTTPConnection(
                "127.0.0.1", self.server.upstream_port, timeout=5
            )
            upstream.request("GET", "/metrics")
            response = upstream.getresponse()
            body = response.read(max_bytes + 1)
            if response.status != 200:
                self.log_message("upstream metrics answered HTTP %d", response.status)
                return ""
            if len(body) > max_bytes:
                self.log_message("upstream metrics exceeded %d bytes", max_bytes)
                return ""
            return body.decode("utf-8", errors="replace")
        except (OSError, http.client.HTTPException) as error:
            self.log_message("upstream metrics unavailable: %s", error)
            return ""
        finally:
            if upstream is not None:
                try:
                    upstream.close()
                except OSError:
                    pass

    def _authorized(self) -> bool:
        parsed = urlsplit(self.path)
        path = parsed.path
        if path in ("/health", "/health_generate"):
            return True

        def matches(value: str) -> bool:
            return bool(value) and hmac.compare_digest(value, self.server.api_key)

        auth = self.headers.get("Authorization", "")
        if auth.startswith("Bearer ") and matches(auth[7:].strip()):
            return True
        if matches(self.headers.get("x-api-key", "").strip()):
            return True
        if matches(self.headers.get("x-goog-api-key", "").strip()):
            return True
        if matches(self.headers.get("api-key", "").strip()):
            return True
        if any(matches(value) for value in parse_qs(parsed.query).get("key", [])):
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
        if self.command == 'GET' and parsed.path == '/metrics':
            self._send_metrics()
            return
        upstream_path = parsed.path
        if upstream_path == '/responses':
            upstream_path = '/v1/responses'
        elif upstream_path in ('/messages', '/messages/count_tokens'):
            upstream_path = '/v1' + upstream_path
        elif upstream_path == '/models':
            upstream_path = '/v1/models'
        target = upstream_path + (f"?{parsed.query}" if parsed.query else "")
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
        tracked = self.command == 'POST' and upstream_path == '/v1/chat/completions'
        if tracked:
            self.server.metrics_begin()
        retry_deadline = time.monotonic() + self.server.overload_retry_seconds
        retry_count = 0
        while True:
            try:
                upstream = http.client.HTTPConnection(
                    "127.0.0.1", self.server.upstream_port, timeout=3600
                )
                upstream.request(self.command, target, body=body, headers=headers)
                response = upstream.getresponse()
            except OSError as error:
                if tracked:
                    self.server.metrics_end()
                self._send_json(
                    502,
                    {"error": {"message": f"upstream unavailable: {error}", "type": "upstream_error"}},
                )
                return
            if response.status == 503:
                # DeepSeek admission rejects new requests immediately while all
                # slots are occupied (submit rc=-3 -> server_is_overloaded).
                # Retry only that explicit overload response inside a bounded window.
                err_body = response.read()
                content_type = response.getheader("Content-Type", "application/json")
                try:
                    upstream.close()
                except OSError:
                    pass
                overloaded = (b"server_is_overloaded" in err_body or
                              b"Engine busy or admission rejected" in err_body or
                              b"overloaded" in err_body.lower())
                now = time.monotonic()
                if overloaded and now < retry_deadline:
                    retry_count += 1
                    if retry_count == 1 or retry_count % 20 == 0:
                        self.log_message("upstream overloaded; queueing request retry=%d remaining=%.1fs",
                                         retry_count, retry_deadline - now)
                    time.sleep(min(self.server.overload_retry_interval, max(0.0, retry_deadline - now)))
                    continue
                self.send_response(503, response.reason)
                self.send_header("Content-Type", content_type)
                self.send_header("Content-Length", str(len(err_body)))
                self.send_header("Connection", "close")
                self.end_headers()
                self.wfile.write(err_body)
                try:
                    self.wfile.flush()
                except OSError:
                    pass
                if tracked:
                    self.server.metrics_end()
                return
            break
        self.send_response(response.status, response.reason)
        content_length = response.getheader("Content-Length")
        capture_usage = False
        if tracked and response.status == 200 and content_length is not None:
            try:
                capture_usage = int(content_length) <= 16 * 1024 * 1024
            except ValueError:
                capture_usage = False
        captured = bytearray()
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
                if capture_usage:
                    captured.extend(chunk)
                self.wfile.write(chunk)
        else:
            self.send_header("Transfer-Encoding", "chunked")
            self.end_headers()
            read = getattr(response, "read1", response.read)
            while True:
                chunk = read(65536)
                if not chunk:
                    break
                if capture_usage:
                    captured.extend(chunk)
                self.wfile.write(f"{len(chunk):X}\r\n".encode("ascii") + chunk + b"\r\n")
                self.wfile.flush()
            self.wfile.write(b"0\r\n\r\n")
            self.wfile.flush()
        if tracked:
            prompt_tokens = 0
            generation_tokens = 0
            if capture_usage:
                try:
                    usage = json.loads(bytes(captured).decode('utf-8')).get('usage') or {}
                    prompt_tokens = int(usage.get('prompt_tokens') or 0)
                    generation_tokens = int(usage.get('completion_tokens') or 0)
                except Exception:
                    pass
            self.server.metrics_end(prompt_tokens, generation_tokens)
        try:
            upstream.close()
        except OSError:
            pass

    do_GET = _proxy
    do_POST = _proxy
    do_PUT = _proxy
    do_DELETE = _proxy
    do_OPTIONS = _proxy


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--listen", default="0.0.0.0:8888")
    parser.add_argument("--upstream", default="127.0.0.1:8199")
    parser.add_argument("--api-key", required=True)
    parser.add_argument("--overload-retry-seconds", type=float, default=300.0)
    parser.add_argument("--overload-retry-interval", type=float, default=0.5)
    parser.add_argument("--pid-file", default="")
    args = parser.parse_args(argv)

    host, _, port = args.listen.rpartition(":")
    upstream_host, _, upstream_port = args.upstream.rpartition(":")
    server = GatewayServer(
        (host or "0.0.0.0", int(port)),
        Handler,
        int(upstream_port),
        args.api_key,
        overload_retry_seconds=args.overload_retry_seconds,
        overload_retry_interval=args.overload_retry_interval,
    )

    if args.pid_file:
        with open(args.pid_file, "w", encoding="utf-8") as handle:
            handle.write(str(os.getpid()))

    def shutdown(_signum, _frame):
        threading.Thread(target=server.shutdown, daemon=True).start()

    signal.signal(signal.SIGINT, shutdown)
    signal.signal(signal.SIGTERM, shutdown)
    sys.stderr.write(
        "pcio gateway listening on %s -> upstream %s:%s\n"
        % (args.listen, upstream_host, upstream_port)
    )
    server.serve_forever()
    server.server_close()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
