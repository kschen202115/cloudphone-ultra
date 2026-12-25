#!/usr/bin/env python3
"""Minimal zero-dependency HTTPS reverse proxy for cloudphone_agent.

Listens on 0.0.0.0:8443 with TLS (/etc/cloudphone/tls.crt + tls.key) and
forwards HTTP requests to 127.0.0.1:8080 so browsers connecting via a public
IP get a Secure Context (window.isSecureContext === true) with WebGPU enabled.
"""

import http.client
import http.server
import os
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


class ThreadedTCPServer(socketserver.ThreadingMixIn, socketserver.TCPServer):
    allow_reuse_address = True
    daemon_threads = True


def main():
    if not (os.path.isfile(CERT_FILE) and os.path.isfile(KEY_FILE)):
        sys.stderr.write(f"Missing TLS cert/key: {CERT_FILE}, {KEY_FILE}\n")
        sys.exit(1)
    ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    ctx.load_cert_chain(certfile=CERT_FILE, keyfile=KEY_FILE)
    with ThreadedTCPServer((LISTEN_HOST, LISTEN_PORT), ProxyHandler) as httpd:
        httpd.socket = ctx.wrap_socket(httpd.socket, server_side=True)
        sys.stdout.write(
            f"cloudphone-https listening on https://{LISTEN_HOST}:{LISTEN_PORT} -> "
            f"http://{BACKEND_HOST}:{BACKEND_PORT}\n"
        )
        sys.stdout.flush()
        httpd.serve_forever()


if __name__ == "__main__":
    main()
