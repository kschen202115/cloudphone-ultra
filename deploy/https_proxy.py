#!/usr/bin/env python3
"""Minimal zero-dependency HTTPS + WebSocket reverse proxy for cloudphone_agent.

Listens on 0.0.0.0:8080 with per-connection threaded TLS handshake:
  - Plain HTTP requests -> 302 redirect to https://<host><path>
  - HTTPS WebSocket upgrades (/ws/...) -> bidirectional raw TCP/TLS tunnel
    to 127.0.0.1:8081 (full line-rate throughput for WebGPU/WebGL2 graphics!)
  - Normal HTTPS HTTP requests -> forwarded to 127.0.0.1:8081
"""

import os
import select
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


def relay_bidirectional(client_sock, backend_sock):
    """Full-duplex raw TCP <-> TLS relay (handles both HTTP and WebSocket upgrades)."""
    client_sock.settimeout(None)
    backend_sock.settimeout(None)
    sockets = [client_sock, backend_sock]
    try:
        while True:
            rlist, _, xlist = select.select(sockets, [], sockets, 60.0)
            if xlist or not rlist:
                break
            for s in rlist:
                data = s.recv(65536)
                if not data:
                    return
                dst = backend_sock if s is client_sock else client_sock
                dst.sendall(data)
    except Exception:
        pass


class ThreadedHttpsProxyServer(socketserver.ThreadingMixIn, socketserver.TCPServer):
    allow_reuse_address = True
    daemon_threads = True
    ssl_ctx = None

    def process_request_thread(self, request, client_address):
        backend = None
        tls_sock = None
        try:
            request.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
            request.settimeout(10.0)
            first = request.recv(1, socket.MSG_PEEK)
            if not first:
                return

            # 0x16 = TLS ClientHello -> wrap TLS and tunnel directly to backend
            if first[0] == 0x16:
                tls_sock = self.ssl_ctx.wrap_socket(request, server_side=True)
                backend = socket.create_connection((BACKEND_HOST, BACKEND_PORT), timeout=10.0)
                backend.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
                relay_bidirectional(tls_sock, backend)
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
        except Exception:
            pass
        finally:
            if backend:
                try:
                    backend.close()
                except Exception:
                    pass
            if tls_sock:
                try:
                    tls_sock.close()
                except Exception:
                    pass
            try:
                request.close()
            except Exception:
                pass


def main():
    if not (os.path.isfile(CERT_FILE) and os.path.isfile(KEY_FILE)):
        sys.stderr.write(f"Missing TLS cert/key: {CERT_FILE}, {KEY_FILE}\n")
        sys.exit(1)
    ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    ctx.load_cert_chain(certfile=CERT_FILE, keyfile=KEY_FILE)
    ThreadedHttpsProxyServer.ssl_ctx = ctx
    with ThreadedHttpsProxyServer((LISTEN_HOST, LISTEN_PORT), socketserver.BaseRequestHandler) as httpd:
        sys.stdout.write(
            f"cloudphone-https (HTTP+WS TLS tunnel) listening on https://{LISTEN_HOST}:{LISTEN_PORT} -> "
            f"http://{BACKEND_HOST}:{BACKEND_PORT}\n"
        )
        sys.stdout.flush()
        httpd.serve_forever()


if __name__ == "__main__":
    main()
