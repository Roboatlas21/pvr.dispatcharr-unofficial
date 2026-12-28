"""Run proxy_harness against a verified TLS origin and a second forbidden port."""

import base64
import hashlib
import http.client
import http.server
import os
import ssl
import subprocess
import sys
import tempfile
import threading
from pathlib import Path
from urllib.parse import urlsplit

SECRET = "proxy-test-canary"
DATA = b"0123456789"
hits = []
blocked = []
errors = []


class Upstream(http.server.BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def reply(self, status, body=b"", **headers):
        self.send_response(status)
        self.send_header("Content-Length", str(len(body)))
        for key, value in headers.items():
            self.send_header(key.replace("_", "-"), value)
        self.end_headers()
        if self.command != "HEAD" and body:
            self.wfile.write(body)

    def check(self, ok, why):
        if not ok:
            errors.append(why)

    def do_GET(self):
        if self.server is forbidden:
            blocked.append(self.path)
            return self.reply(403)
        self.rfile.read(int(self.headers.get("Content-Length", 0)))
        secret = self.headers.get("X-Dispatcharr-Proxy")
        if secret == "rejected-test-value":
            return self.reply(403, secret.encode())
        self.check(self.headers.get_all("X-Dispatcharr-Proxy") == [SECRET], "missing or duplicate proxy credential")
        path = urlsplit(self.path).path
        hits.append(path)
        redirect = f"https://127.0.0.1:{forbidden.server_port}/blocked"
        if path == "/api/core/version/":
            return self.reply(200, b'{"version":"test"}')
        if path == "/api/accounts/token/":
            return self.reply(200, b'{"access":"jwt","refresh":"refresh"}')
        if path in ("/api/channels/channels/", "/api/catchup/sessions/"):
            self.check(self.headers.get("Authorization") == "Bearer jwt", "missing bearer")
            if path.endswith("sessions/"):
                return self.reply(200, b'{"playback_url":"/proxy/catchup/test?session_id=archive"}')
            return self.reply(200, b'[{"id":1,"name":"Test","uuid":"test"}]')
        if path == "/ws/":
            key = self.headers["Sec-WebSocket-Key"] + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11"
            accept = base64.b64encode(hashlib.sha1(key.encode()).digest()).decode()
            self.protocol_version = "HTTP/1.1"
            return self.reply(101, Upgrade="websocket", Connection="Upgrade", Sec_WebSocket_Accept=accept)
        if path == "/ws/refused":
            return self.reply(403, Reflected=SECRET)
        if path == "/output/epg":
            return self.reply(302, b"discard", Location=redirect if "prev_days=2" in self.path else "/guide")
        if path == "/guide":
            return self.reply(200, b"<tv/>")
        if path.endswith("/redirect"):
            return self.reply(200) if self.command == "HEAD" else self.reply(302, Location=redirect)
        if path.endswith("/hop"):
            return self.reply(302, b"discard", Location="/proxy/ts/stream/test")
        if path.endswith("/cache/"):
            return self.reply(200, b"image", Content_Type="image/png")
        if path.startswith("/api/channels/recordings/"):
            self.check(self.headers.get("X-API-Key") == "test-dvr", "lost recording API key")
        else:
            self.check("Authorization" not in self.headers and "X-API-Key" not in self.headers, "player header copied")
        if path.startswith("/proxy/catchup/"):
            self.check(self.path.endswith("session_id=archive"), "lost catch-up session")
        if "Range" in self.headers:
            first, last = self.headers["Range"].split("=")[1].split("-")
            start, end = int(first), min(int(last or 9), 9)
            if start > 9:
                return self.reply(416, Content_Range="bytes */10")
            return self.reply(
                206, DATA[start : end + 1], Content_Range=f"bytes {start}-{end}/10", Accept_Ranges="bytes"
            )
        return self.reply(200, DATA, Content_Type="video/mp2t", Private=SECRET)

    do_HEAD = do_POST = do_GET


def request(url, method="GET", **headers):
    parsed = urlsplit(url)
    conn = http.client.HTTPConnection(parsed.hostname, parsed.port, timeout=8)
    try:
        conn.request(method, parsed.path, headers=headers)
        resp = conn.getresponse()
        data = resp.read()
        assert SECRET not in str(resp.headers) and SECRET.encode() not in data
        assert not resp.getheader("Location")
        return resp.status, data, resp.getheader("Content-Range")
    finally:
        conn.close()


def run():
    env = dict(os.environ, PROXY_TEST_CERT=str(cert), GLUE_LOG="1")
    with subprocess.Popen(
        [sys.argv[1], str(origin.server_port)],
        env=env,
        text=True,
        stdin=subprocess.PIPE,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
    ) as proc:
        try:
            urls = [proc.stdout.readline().strip() for _ in range(5)]
            assert all(urls), "helper exited before registration"
            live, archive, redirect, logo, hop = urls
            assert "archive" not in archive
            assert request(live, Authorization="unused")[:2] == (200, DATA)
            assert request(archive, Range="bytes=3-6") == (206, b"3456", "bytes 3-6/10")
            assert request(archive, Range="bytes=11-") == (416, b"", "bytes */10")
            assert request(redirect, "HEAD")[0] == 200
            assert request(redirect)[0] == 502
            assert request(hop)[:2] == (200, DATA)
            assert request(logo)[:2] == (200, b"image")
            assert request(live, "POST")[0] == 404
            assert request(live, Host="other.example")[0] == 404
            assert request(live + "0")[0] == 404
            proc.stdin.write("stop\n")
            proc.stdin.flush()
            proc.wait(10)
        finally:
            if proc.poll() is None:
                proc.kill()
                proc.wait()
            log = proc.stderr.read()
            assert SECRET not in log and "rejected-test-value" not in log
            print(log)
        assert proc.returncode == 0
    assert not blocked and not errors, (blocked, errors)
    assert hits.count("/output/epg") == 2
    assert hits.count("/api/channels/recordings/1/file/") >= 2
    print(f"Verified {len(hits)} protected requests. No requests reached the other origin.")


with tempfile.TemporaryDirectory() as tmp:
    cert, key = Path(tmp) / "proxy.pem", Path(tmp) / "key.pem"
    subprocess.run(
        [
            "openssl",
            "req",
            "-x509",
            "-newkey",
            "rsa:2048",
            "-nodes",
            "-days",
            "1",
            "-subj",
            "/CN=localhost",
            "-addext",
            "subjectAltName=IP:127.0.0.1",
            "-keyout",
            str(key),
            "-out",
            str(cert),
        ],
        check=True,
        stderr=subprocess.DEVNULL,
    )
    context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    context.load_cert_chain(cert, key)
    forbidden, origin = [http.server.ThreadingHTTPServer(("127.0.0.1", 0), Upstream) for _ in range(2)]
    for server in (forbidden, origin):
        server.socket = context.wrap_socket(server.socket, server_side=True)
        threading.Thread(target=server.serve_forever, daemon=True).start()
    run()
