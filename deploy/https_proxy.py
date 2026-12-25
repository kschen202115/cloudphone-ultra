#!/usr/bin/env python3
"""Minimal zero-dependency HTTPS reverse proxy for cloudphone_agent.

Listens on 0.0.0.0:8080 with per-connection threaded TLS handshake so slow or
aborted browser probes never block accept(), and automatically 302-redirects
accidental plain HTTP requests (http://<ip>:8080) to https://<ip>:8080 so
browsers always get a Secure Context (window.isSecureContext === true) for WebGPU.
"""

import http.client
import http.server
import os
import socket
import socketserver
import ssl
import sys


BACKEND_HOST = os.environ.get("CLOUDPHONE_BACKEND_HOST", "127.0.0.1")
BACKEND_PORT = int(os.environ.get("CLOUDPHONE_BACKEND_PORT", "8081"))
LISTEN_HOST = os.environ.get("CLOUDPHONE_HTTPS_HOST", "0.0.0.0")
LISTEN_PORT = int(os.environ.get("CLOUDPHONE_HTTPS_PORT", "8080"))
CERT_FILE = os.environ.get("CLOUDPHONE_TLS_CERT", "/etc/cloudphone/tls.crt")
KEY_FILE = os.environ.get("CLOUDPHONE_TLS_KEY", "/etc/cloudphone/tls.key")


class ProxyHandler(http.server.BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, fmt, *args):
        pass

    def _forward(self):
        length = int(self.headers.get("Content-Length", "0") or "0")
        body = self.rfile.read(length) if length > 0 else None
        fwd_headers = {}
        for k, v in self.headers.items():
            lk = k.lower()
            if lk in ("host", "connection", "keep-alive", "transfer-encoding"):
                continue
            fwd_headers[k] = v
        fwd_headers["Connection"] = "close"

        conn = http.client.HTTPConnection(BACKEND_HOST, BACKEND_PORT, timeout=15)
        try:
            conn.request(self.command, self.path, body=body, headers=fwd_headers)
            resp = conn.getresponse()
            data = resp.read()
            self.send_response(resp.status, resp.reason)
            for k, v in resp.getheaders():
                lk = k.lower()
                if lk in ("transfer-encoding", "connection", "content-length"):
                    continue
                self.send_header(k, v)
            self.send_header("Content-Length", str(len(data)))
            self.send_header("Connection", "close")
            self.end_headers()
            if data:
                self.wfile.write(data)
        except Exception as exc:
            msg = f"proxy error: {exc}\n".encode("utf-8")
            self.send_response(502, "Bad Gateway")
            self.send_header("Content-Type", "text/plain")
            self.send_header("Content-Length", str(len(msg)))
            self.send_header("Connection", "close")
            self.end_headers()
            self.wfile.write(msg)
        finally:
            conn.close()

    do_GET = _forward
    do_POST = _forward
    do_OPTIONS = _forward
    do_HEAD = _forward


class ThreadedHttpsProxyServer(socketserver.ThreadingMixIn, socketserver.TCPServer):
    allow_reuse_address = True
    daemon_threads = True
    ssl_ctx = None

    def process_request_thread(self, request, client_address):
        try:
            request.settimeout(10.0)
            first = request.recv(1, socket.MSG_PEEK)
            if not first:
                self.shutdown_request(request)
                return
            # 0x16 = TLS Handshake record (ClientHello)
            if first[0] == 0x16:
                tls_sock = self.ssl_ctx.wrap_socket(request, server_side=True)
                self.finish_request(tls_sock, client_address)
                self.shutdown_request(tls_sock)
                return

            # Plain HTTP request on HTTPS port -> 302 redirect to https://
            raw = request.recv(4096).decode("latin1", errors="ignore")
            host = ""
            path = "/"
            lines = raw.split("\r\n")
            if lines and " " in lines[0]:
                parts = lines[0].split(" ")
                if len(parts) >= 2 and parts[1].startswith("/"):
                    path = parts[1]
            for line in lines[1:]:
                if line.lower().startswith("host:"):
                    host = line.split(":", 1)[1].strip()
                    break
            if not host:
                host = f"{request.getsockname()[0]}:{LISTEN_PORT}"
            loc = f"https://{host}{path}"
            body = f"Redirecting to {loc}\n".encode("utf-8")
            resp = (
                f"HTTP/1.1 302 Found\r\n"
                f"Location: {loc}\r\n"
                f"Content-Type: text/plain\r\n"
                f"Content-Length: {len(body)}\r\n"
                f"Connection: close\r\n\r\n"
            ).encode("latin1") + body
            request.sendall(resp)
            self.shutdown_request(request)
        except Exception:
            self.shutdown_request(request)


def main():
    if not (os.path.isfile(CERT_FILE) and os.path.isfile(KEY_FILE)):
        sys.stderr.write(f"Missing TLS cert/key: {CERT_FILE}, {KEY_FILE}\n")
        sys.exit(1)
    ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    ctx.load_cert_chain(certfile=CERT_FILE, keyfile=KEY_FILE)
    ThreadedHttpsProxyServer.ssl_ctx = ctx
    with ThreadedHttpsProxyServer((LISTEN_HOST, LISTEN_PORT), ProxyHandler) as httpd:
        sys.stdout.write(
            f"cloudphone-https listening on https://{LISTEN_HOST}:{LISTEN_PORT} -> "
            f"http://{BACKEND_HOST}:{BACKEND_PORT}\n"
        )
        sys.stdout.flush()
        httpd.serve_forever()


if __name__ == "__main__":
    main()
