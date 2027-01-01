"""Run proxy_harness against a verified TLS origin with separate HTTP and HTTPS traps."""

import base64
import hashlib
import http.client
import http.server
import json
import os
import socket
import ssl
import subprocess
import sys
import tempfile
import threading
import time
from contextlib import ExitStack
from pathlib import Path
from urllib.parse import parse_qs, unquote, urlsplit

SECRET = "proxy-test-canary"
DATA = b"0123456789"
PROGRAMME = bytes(range(251)) * 65536
programme_sent = threading.Event()
first_chunk_read = threading.Event()
buffer_lost = threading.Event()
TOKEN = "buffer_canary-12" * 2
ETAG = '"revision-1"'
GROWN_ETAG = '"revision-2"'
manifests = {}
viewers = {}
stopped = []
conditional = []
ranges = []
hits = []
direct_http = threading.Event()
redirect_https = threading.Event()
errors = []


def plugin_payload(**fields):
    # A reflected credential is visible only after JSON decoding.
    escaped = f"\\u{ord(SECRET[0]):04x}" + SECRET[1:]
    return json.dumps(fields).replace(SECRET, escaped).encode()


class Upstream(http.server.BaseHTTPRequestHandler):
    standard = False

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

    def manifest(self, channel):
        manifests[channel] = manifests.get(channel, 0) + 1
        result = {
            "status": "ok",
            "http_port": http_trap.server_port,
            "segment_route_prefix": f"/{channel}/" if channel != "escape" else "/../api/",
            "segments": [
                {
                    "filename": f"seg_{seq:05d}.ts" if channel != "unsafe" else "../../api/private",
                    "sequence": seq,
                    "duration_ms": 2000,
                    "byte_size": len(DATA),
                }
                for seq in range(3 if manifests[channel] == 1 else 6)
            ],
        }
        if channel != "fallback":
            result["manifest_route_name"] = "manifest.json"
        return result

    def plugin(self, body):
        self.check(self.command == "POST" and self.headers.get("Authorization") == "Bearer jwt", "plugin login")
        request = json.loads(body)
        action, params = request["action"], request["params"]
        channel = params["channel_uuid"]
        result = {"status": "ok"}
        if action == "stop_buffer" and channel == "escaped-stop":
            return self.reply(200, plugin_payload(success=True, result={"status": "error", "message": SECRET}))
        if action == "start_buffer" and channel in ("escaped-error", "escaped-message"):
            # Both the old 200 envelope and Dispatcharr 0.34's 500 can carry decoded errors.
            outer = channel == "escaped-error"
            result = {"status": "error", "retryable": True, "message": SECRET}
            return self.reply(500 if outer else 200, plugin_payload(success=not outer, result=result, error=SECRET))
        if action == "start_buffer":
            viewers[channel] = params["viewer_id"]
            self.check(len(viewers[channel]) == 16, "missing viewer")
            result.update(http_port=http_trap.server_port, playlist_route=f"/{channel}/live.m3u8", access_token=TOKEN)
            if channel == "test":
                # A successful start logs the plugin message. The log checks below must still pass.
                result["message"] = f"started with {SECRET}"
            if channel != "fallback":
                result.update(segment_route_prefix=f"/{channel}/", manifest_route_name="manifest.json")
        else:
            self.check(params["viewer_id"] == viewers[channel] and params["access_token"] == TOKEN, "plugin tokens")
            if action == "get_live_manifest":
                if channel == "gone":
                    self.check(buffer_lost.is_set(), "premature buffer loss")
                    result = {"status": "error", "fatal": True, "message": f"buffer replaced {SECRET}"}
                else:
                    self.check(channel in ("fallback", "redirect", "denied"), "unexpected action fallback")
                    result = self.manifest(channel)
            elif action == "stop_buffer":
                stopped.append(channel)
            else:
                self.check(action == "heartbeat", "unexpected action")
        return self.reply(200, plugin_payload(success=True, result=result))

    def do_GET(self):
        if self.server is http_trap:
            direct_http.set()
            return self.reply(403)
        if self.server is https_trap:
            redirect_https.set()
            return self.reply(403)
        body = self.rfile.read(int(self.headers.get("Content-Length", 0)))
        secret = self.headers.get("X-Dispatcharr-Proxy")
        if secret == "rejected-test-value":
            return self.reply(403, secret.encode())
        expected = None if self.standard else [SECRET]
        self.check(self.headers.get_all("X-Dispatcharr-Proxy") == expected, "wrong or duplicate proxy credential")
        path = urlsplit(self.path).path
        hits.append(path)
        redirect = f"https://127.0.0.1:{https_trap.server_port}/blocked"
        if path == "/api/plugins/plugins/timeshift_buffer/run/":
            return self.plugin(body)
        if path == "/api/plugins/plugins/recording_edl/run/":
            self.check(self.command == "POST" and self.headers.get("Authorization") == "Bearer jwt", "EDL login")
            self.check(json.loads(body) == {"action": "get_edl", "params": {"recording_id": 1}}, "EDL request")
            return self.reply(200, plugin_payload(success=True, result={"status": "error", "message": SECRET}))
        if path.startswith("/timeshift/"):
            _, _, channel, name = path.split("/")
            self.check("Authorization" not in self.headers and "X-API-Key" not in self.headers, "buffer API auth")
            query = parse_qs(urlsplit(self.path).query)
            self.check(query == {"token": [TOKEN], "viewer_id": [viewers[channel]]}, "buffer tokens")
            if channel == "redirect":
                return self.reply(302, Location=redirect)
            if channel == "denied":
                return self.reply(403)
            if channel == "gone":
                # The first segment disappears. The manifest route now fails too, so the action confirms the loss.
                if name.startswith("seg_"):
                    buffer_lost.set()
                if buffer_lost.is_set():
                    self.check(name != "live.m3u8", "probed the playlist of a lost buffer")
                    return self.reply(403)
            if name == "manifest.json":
                if self.headers.get("If-None-Match") == GROWN_ETAG:
                    conditional.append(channel)
                    return self.reply(304, ETag=GROWN_ETAG)
                body = json.dumps(self.manifest(channel)).encode()
                return self.reply(200, body, ETag=ETAG if manifests[channel] == 1 else GROWN_ETAG)
            if name == "live.m3u8":
                self.check(self.command == "HEAD", "playlist probe")
                return self.reply(200)
            ranges.append((channel, name, self.headers.get("Range")))
        else:
            self.check(TOKEN not in self.path, "buffer token outside mount")
        if path == "/api/core/version/":
            return self.reply(200, b'{"version":"test"}')
        if path == "/api/accounts/token/":
            username = json.loads(body)["username"]
            token = username if username in ("xc", "broken", "no-xc") else "jwt"
            return self.reply(200, json.dumps({"access": token, "refresh": "refresh"}).encode())
        if path == "/api/accounts/users/me/":
            bearer = self.headers.get("Authorization")
            if bearer == "Bearer broken":
                return self.reply(503, b"xc-secret")
            if bearer == "Bearer no-xc":
                return self.reply(200, b'{"username":"none","custom_properties":{}}')
            if bearer == "Bearer xc" or (self.standard and bearer == "Bearer jwt"):
                return self.reply(200, b'{"username":"xc@host","custom_properties":{"xc_password":"xc-secret@123"}}')
            self.check(bearer == "Bearer jwt", "guide profile requires login")
            return self.reply(200, b'{"username":"test","custom_properties":{}}')
        if self.standard and path in ("/get.php", "/player_api.php", "/xmltv.php"):
            query = parse_qs(urlsplit(self.path).query)
            if query.get("username") == ["player"]:
                self.check("Authorization" not in self.headers and "X-API-Key" not in self.headers, "mixed accounts")
                if query.get("password") != ["player-only"]:
                    return self.reply(401)
                return self.reply(200, b"player")
        if path.startswith("/live/"):
            self.check(self.standard and not urlsplit(self.path).query, "unexpected XC live query")
            self.check("Authorization" not in self.headers and "X-API-Key" not in self.headers, "XC live headers")
            if unquote(path) == "/live/xc@host/xc-secret@123/11.ts":
                return self.reply(302, Location="/api/core/version/")
            self.check(unquote(path) == "/live/xc@host/xc-secret@123/10.ts", "wrong XC live path")
            return self.reply(200, DATA, Content_Type="video/mp2t")
        if path in ("/xmltv.php", "/player_api.php"):
            self.check("Authorization" not in self.headers and "X-API-Key" not in self.headers, "unexpected XC headers")
            query = parse_qs(urlsplit(self.path).query)
            self.check(query.pop("username", None) == ["xc@host"], "wrong XC account")
            self.check(query.pop("password", None) == ["xc-secret@123"], "wrong XC password")
            if path == "/player_api.php":
                self.check(query == {"action": ["get_live_streams"]}, "unexpected XC mapping query")
                return self.reply(200, b'[{"stream_id":10,"epg_channel_id":"6"}]')
            days = query.pop("prev_days", ["0"])[0]
            self.check(query == {"tvg_id_source": ["channel_number"]}, "unexpected guide query")
            if days in ("1", "2"):
                return self.reply(401 if days == "1" else 403, self.path.encode())
            if days in ("4", "5"):
                return self.reply(302, Location=redirect if days == "4" else "/guide")
            self.check(days in ("0", "3"), "catch-up window")
            return self.reply(200, b"<tv/>")
        if path in ("/api/channels/channels/", "/api/catchup/sessions/"):
            self.check(self.headers.get("Authorization") == "Bearer jwt", "missing bearer")
            if path.endswith("sessions/") and self.standard:
                return self.reply(200, b'{"playback_url":"/proxy/catchup/face?session_id=archive"}')
            if path.endswith("sessions/"):
                return self.reply(200, b'{"playback_url":"/proxy/catchup/test?session_id=archive"}')
            return self.reply(200, b'[{"id":1,"name":"Test","uuid":"test"}]')
        if path == "/ws/":
            self.check(self.headers.get("Sec-WebSocket-Version") == "13", "missing WS version")
            self.check(urlsplit(self.path).query == "token=jwt", "missing WS token")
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
            return self.reply(
                302, b"discard", Location="/proxy/ts/stream/test", Connection="Content-Type, Content-Length"
            )
        if path.endswith("/cache/"):
            return self.reply(200, b"image", Content_Type="image/png")
        if path.startswith("/api/channels/recordings/"):
            self.check(self.headers.get("X-API-Key") == "test-dvr", "lost recording API key")
        else:
            self.check("Authorization" not in self.headers and "X-API-Key" not in self.headers, "player header copied")
        if path == "/proxy/ts/stream/recover":
            # Send a complete first chunk, then truncate the upstream response on the first GET.
            # The player must have read the media before the origin disconnects.
            self.protocol_version = "HTTP/1.1"
            self.send_response(200)
            self.send_header("Transfer-Encoding", "chunked")
            self.send_header("Connection", "close")
            self.end_headers()
            self.wfile.write(f"{len(DATA):x}\r\n".encode() + DATA + b"\r\n")
            if hits.count(path) == 1:
                self.check(first_chunk_read.wait(5), "player did not receive the first chunk")
            else:
                self.wfile.write(b"0\r\n\r\n")
            return
        if path.startswith("/proxy/catchup/"):
            self.check(self.path.endswith("session_id=archive"), "lost catch-up session")
            if self.command == "GET" and "Range" not in self.headers:
                self.connection.setsockopt(socket.SOL_SOCKET, socket.SO_SNDBUF, 32768)
                self.reply(200, PROGRAMME, Content_Type="video/mp2t")
                programme_sent.set()
                return
        if path == "/proxy/ts/stream/test" and self.headers.get("Range") == "bytes=2-5":
            # The first Connection line removes a previous field and a later one.
            # An option beyond the normal metadata length limit still applies.
            self.send_response(206)
            self.send_header("Accept-Ranges", "bytes")
            self.send_header("Connection", "close, aCcEpT-RaNgEs,\tContent-Type")
            self.send_header("Content-Type", "video/mp2t")
            self.send_header("Content-Length", "4")
            self.send_header("cOnNeCtIoN", "x-ignored," * 30 + " CONTENT-LENGTH")
            self.send_header("Content-Range", "bytes 2-5/10")
            self.end_headers()
            if self.command != "HEAD":
                self.wfile.write(DATA[2:6])
            return
        if path == "/proxy/ts/stream/test" and self.headers.get("Range") == "bytes=11-":
            return self.reply(
                416, b"outside range", Content_Range="bytes */10", Connection="Content-Range, Content-Length"
            )
        if "Range" in self.headers:
            first, last = self.headers["Range"].split("=")[1].split("-")
            start, end = int(first), min(int(last or 9), 9)
            if start > 9:
                return self.reply(416, b"outside range", Content_Range="bytes */10")
            return self.reply(
                206, DATA[start : end + 1], Content_Range=f"bytes {start}-{end}/10", Accept_Ranges="bytes"
            )
        return self.reply(200, DATA, Content_Type="video/mp2t", Private=SECRET)

    do_HEAD = do_POST = do_GET


def request(url, method="GET", *, expected_headers=None, **headers):
    parsed = urlsplit(url)
    conn = http.client.HTTPConnection(parsed.hostname, parsed.port, timeout=8)
    try:
        conn.request(method, parsed.path, headers=headers)
        resp = conn.getresponse()
        data = resp.read()
        assert SECRET not in str(resp.headers) and SECRET.encode() not in data
        assert not resp.getheader("Location")
        for name, expected in (expected_headers or {}).items():
            assert resp.getheader(name) == expected, (name, resp.getheader(name))
        if resp.status == 416:
            assert resp.getheader("Content-Length") == ("13" if method == "HEAD" else "0")
        return resp.status, data, resp.getheader("Content-Range")
    finally:
        conn.close()


def check_interrupted_stream(url):
    parsed = urlsplit(url)
    conn = http.client.HTTPConnection(parsed.hostname, parsed.port, timeout=8)
    try:
        conn.request("GET", parsed.path)
        response = conn.getresponse()
        assert response.status == 200 and response.getheader("Content-Length") is None
        assert response.read(len(DATA)) == DATA
        first_chunk_read.set()
        try:
            response.read(1)
        except ConnectionResetError:
            pass
        else:
            raise AssertionError("interrupted live response appeared to finish normally")
    finally:
        conn.close()
    # A new GET to the same relay URL should stream normally when service returns.
    assert request(url, expected_headers={"Content-Length": None})[:2] == (200, DATA)
    print("Verified a mid-stream reset and successful playback on the next GET.")


def pause_open_get(url):
    """Keep the original GET open without draining it past the normal 15-second send deadline."""
    parsed = urlsplit(url)
    conn = http.client.HTTPConnection(parsed.hostname, parsed.port, timeout=12)
    try:
        conn.sock = socket.socket()
        conn.sock.settimeout(12)
        conn.sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 32768)
        conn.sock.connect((parsed.hostname, parsed.port))
        conn.request("GET", parsed.path)
        response = conn.getresponse()
        assert response.status == 200 and response.read(188) == PROGRAMME[:188]
        # The fake upstream must still be backpressured. No reconnect, retry or seeking.
        assert not programme_sent.wait(17), "programme fit in buffers, pause test was inconclusive"
        assert response.read() == PROGRAMME[188:]
        assert programme_sent.wait(2)
        print("Verified byte-exact catch-up resume after 17 seconds of backpressure on one GET.")
    finally:
        conn.close()


def check_traps():
    assert not direct_http.is_set(), "client contacted the plugin's HTTP port directly"
    assert not redirect_https.is_set(), "client followed a redirect to another HTTPS origin"


def check_restored_artwork(env, cache, logo, unseen, live, archive):
    # The original client exited. Kodi has only these URLs, and the old programme has left the feed.
    saved = cache.read_text()
    for private in (
        SECRET,
        TOKEN,
        "logo-query-canary",
        "session_id",
        urlsplit(live).path[1:],
        urlsplit(archive).path[1:],
    ):
        assert private not in saved
    assert "/api/channels/logos/8/cache/" not in hits
    with subprocess.Popen(
        [sys.argv[1], str(origin.server_port), str(cache), "restore"],
        env=env,
        text=True,
        stdin=subprocess.PIPE,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
    ) as proc:
        try:
            assert proc.stdout.readline().strip() == "restored"
            assert request(unseen)[:2] == (200, b"image")
            assert hits[-1] == "/api/channels/logos/8/cache/"
            assert request(logo)[:2] == (200, b"image")
            assert request(live)[0] == 404 and request(archive)[0] == 404
            output, log = proc.communicate("refresh\n", timeout=10)
            assert SECRET not in log and TOKEN not in log and "runtime error:" not in log
            assert proc.returncode == 0 and output.strip() == unseen
        finally:
            if proc.poll() is None:
                proc.kill()
                proc.wait()
    print("Verified first image fetch after process restart, stable logo URLs and expired playback links.")


def run():
    env = dict(os.environ, PROXY_TEST_CERT=str(cert), GLUE_LOG="1")
    cache = Path(tmp) / "artwork.txt"
    with (
        tempfile.TemporaryFile(mode="w+") as captured,
        subprocess.Popen(
            [sys.argv[1], str(origin.server_port), str(cache)],
            env=env,
            text=True,
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=captured,
        ) as proc,
    ):
        try:
            urls = [proc.stdout.readline().strip() for _ in range(7)]
            assert all(urls), "helper exited before registration"
            live, redirect, hop, recover, archive, logo, unseen = urls
            check_interrupted_stream(recover)
            assert "archive" not in archive
            assert request(live, Authorization="unused")[:2] == (200, DATA)
            # A nominated Range must not reach the TLS server. The relay still adds its own proxy credential.
            assert request(live, Range="bytes=3-6", Connection="keep-alive, rAnGe, X-Dispatcharr-Proxy")[:2] == (
                200,
                DATA,
            )
            hidden = {"Accept-Ranges": None, "Content-Type": None, "Content-Length": None, "Connection": "close"}
            for method in ("GET", "HEAD"):
                result = request(live, method, Range="bytes=2-5", expected_headers=hidden)
                assert result == (206, b"2345" if method == "GET" else b"", "bytes 2-5/10")
            assert request(live, Range="bytes=11-") == (416, b"", None)
            pause_open_get(archive)
            assert request(archive, Range="bytes=3-6") == (206, b"3456", "bytes 3-6/10")
            assert request(archive, Range="bytes=11-") == (416, b"", "bytes */10")
            assert request(archive, "HEAD", Range="bytes=11-") == (416, b"", "bytes */10")
            assert request(redirect, "HEAD")[0] == 200
            assert request(redirect)[0] == 502
            # Options on a redirect apply to that response alone.
            assert request(hop, expected_headers={"Content-Type": "video/mp2t", "Content-Length": "10"})[:2] == (
                200,
                DATA,
            )
            print("Verified Connection filtering on requests, GET, HEAD, 416 and redirects.")
            assert request(logo)[:2] == (200, b"image")
            assert request(live, "POST")[0] == 404
            assert request(live, Host="other.example")[0] == 404
            assert request(live + "0")[0] == 404
            proc.stdin.write("pause\n")
            proc.stdin.flush()
            assert proc.stdout.readline().strip() == "paused"
            assert request(live)[0] == 404
            assert request(archive, Range="bytes=1-3") == (206, b"123", "bytes 1-3/10")
            assert request(logo)[:2] == (200, b"image")
            proc.stdin.write("switch\n")
            proc.stdin.flush()
            assert proc.stdout.readline().strip() == "switched"
            assert request(archive)[0] == 404
            proc.stdin.write("stop\n")
            proc.stdin.flush()
            proc.wait(10)
        finally:
            if proc.poll() is None:
                proc.kill()
                proc.wait()
            captured.seek(0)
            log = captured.read()
            assert SECRET not in log and TOKEN not in log and "rejected-test-value" not in log
            assert "xc-secret" not in log
            print(log)
            assert "runtime error:" not in log, "UBSan reported undefined behavior in the proxy harness"
        assert proc.returncode == 0
    check_restored_artwork(env, cache, logo, unseen, live, archive)
    check_traps()
    assert not errors, errors
    assert stopped == ["test", "fallback", "gone", "redirect", "denied", "escape", "unsafe"]
    assert buffer_lost.is_set()
    print("Verified live route reuse, expiry, catch-up release and the 256-route limit.")
    print("Verified listener retry delay and a single restart notice for a lost buffer without a playlist probe.")
    assert "test" in conditional
    for channel in ("test", "fallback", "redirect", "denied"):
        assert f"/timeshift/{channel}/live.m3u8" in hits
    assert ranges == [
        (channel, filename, header)
        for channel in ("test", "fallback")
        for filename, header in (("seg_00002.ts", "bytes=2-5"), ("seg_00000.ts", "bytes=4-7"))
    ]
    assert hits.count("/output/epg") == 2
    assert hits.count("/guide") == 1
    assert hits.count("/xmltv.php") == 6 and hits.count("/player_api.php") == 1
    print("Verified authenticated XMLTV, mapping, no redirects or fallback on denial, and native compatibility.")
    assert hits.count("/api/channels/recordings/1/file/") >= 2
    print(f"Verified {len(hits)} protected requests. No direct HTTP requests or cross-origin HTTPS redirects followed.")


def check_standard(binary):
    # Drive the real addon through the two shipped nginx includes. Both upstreams
    # exist only in this test, and the private buffer only accepts its own token.
    class Api(Upstream):
        standard = True

    class Buffer(Api):
        def do_GET(self):
            if parse_qs(urlsplit(self.path).query).get("token") != [TOKEN]:
                return self.reply(403)
            self.path = "/timeshift" + self.path
            return super().do_GET()

        do_HEAD = do_GET

    docs = Path(__file__).resolve().parents[2] / "docs"
    http_config = (docs / "nginx-standard-http.conf.example").read_text()
    server_config = (docs / "nginx-standard-server.conf.example").read_text()
    before = len(hits)
    with ExitStack() as stack:
        for cls, target in ((Api, "dispatcharr:9191"), (Buffer, "dispatcharr:9192")):
            upstream = stack.enter_context(http.server.ThreadingHTTPServer(("127.0.0.1", 0), cls))
            threading.Thread(target=upstream.serve_forever, daemon=True).start()
            stack.callback(upstream.shutdown)
            server_config = server_config.replace(target, f"127.0.0.1:{upstream.server_port}")
        with socket.socket() as probe:
            probe.bind(("127.0.0.1", 0))
            port = probe.getsockname()[1]
        config = Path(tmp) / "standard.conf"
        config.write_text(f"""
            daemon off;
            master_process off;
            pid {tmp}/standard.pid;
            events {{}}
            http {{
              access_log {tmp}/standard.log;
              client_body_temp_path {tmp}/body;
              proxy_temp_path {tmp}/proxy;
              fastcgi_temp_path {tmp}/fastcgi;
              scgi_temp_path {tmp}/scgi;
              uwsgi_temp_path {tmp}/uwsgi;
              {http_config}
              server {{
                listen 127.0.0.1:{port} ssl;
                ssl_certificate {cert};
                ssl_certificate_key {key};
                {server_config}
              }}
            }}
        """)
        server = stack.enter_context(subprocess.Popen([binary, "-e", "stderr", "-p", tmp, "-c", str(config)]))
        stack.callback(server.terminate)
        for _ in range(100):
            assert server.poll() is None, "nginx failed to start"
            try:
                with socket.create_connection(("127.0.0.1", port), timeout=1):
                    break
            except ConnectionRefusedError:
                time.sleep(0.03)
        tls = ssl.create_default_context(cafile=str(cert))
        for path in (
            "/",
            "/output/epg",
            "/proxy/ts/stream/test",
            "/proxy/stats/",
            "/api/accounts/users/me/",
            "/api/channels/recordings/1/file/",
            "/ws/",
            "/api/plugins/plugins/timeshift_buffer/run/",
            "/proxy/catchup/face",
            "/timeshift/abcd/manifest.json",
            "/timeshift/abcd/other",
            "/timeshift/abcd/manifest.json?token=" + "z" * 32,
        ):
            conn = http.client.HTTPSConnection("127.0.0.1", port, timeout=4, context=tls)
            try:
                conn.request("GET", path)
                res = conn.getresponse()
                res.read()
                assert res.status == 403, (path, res.status)
            finally:
                conn.close()
        assert len(hits) == before
        # Simulate a separate Xtream player on the same host before the Kodi login.
        for path in ("/get.php", "/player_api.php", "/xmltv.php"):
            for password, status in (("wrong", 401), ("player-only", 200)):
                conn = http.client.HTTPSConnection("127.0.0.1", port, timeout=4, context=tls)
                try:
                    conn.request("GET", f"{path}?username=player&password={password}")
                    res = conn.getresponse()
                    assert res.status == status and res.read() == (b"player" if status == 200 else b"")
                finally:
                    conn.close()
        proc = stack.enter_context(
            subprocess.Popen(
                [sys.argv[1], str(port), "-", "standard"],
                env=dict(os.environ, PROXY_TEST_CERT=str(cert), GLUE_LOG="1"),
                text=True,
                stdin=subprocess.PIPE,
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
            )
        )
        try:
            urls = [proc.stdout.readline().strip() for _ in range(4)]
            assert all(u.startswith("http://127.0.0.1:") and "xc-secret" not in u for u in urls), "standard relay"
            live, redirect, archive, logo = urls
            assert request(live)[:2] == (200, DATA)
            assert request(live, "HEAD")[0] == 200
            assert request(redirect)[0] == 502
            assert request(archive, Range="bytes=2-5")[:2] == (206, b"2345")
            assert request(logo)[:2] == (200, b"image")
        finally:
            _, log = proc.communicate("stop\n" if proc.poll() is None else None, timeout=10)
            assert "xc-secret" not in log and SECRET not in log and TOKEN not in log
            print(log)
            assert "runtime error:" not in log and proc.returncode == 0
    assert stopped[-1] == "abcd"
    assert "/timeshift/abcd/seg_00002.ts" in hits[before:]
    assert hits[before:].count("/xmltv.php") == 3 and "/output/epg" not in hits[before:]
    assert not any(path.startswith("/proxy/ts/") for path in hits[before:])
    assert sum(path.endswith("/10.ts") for path in hits[before:]) >= 3  # Warm-up, GET and HEAD
    assert not (Path(tmp) / "standard.log").read_text()
    assert not errors, errors
    check_traps()
    print("Verified remote login without a header through nginx, Xtream, DVR, catch-up, WSS and private timeshift.")


def check_nginx(binary):
    # Exercise the shipped location with a real HTTPS listener and a private HTTP backend.
    seen = []

    class Buffer(Upstream):
        def do_GET(self):
            seen.append((self.path, self.headers))
            return self.reply(206, b"2345", Content_Range="bytes 2-5/10", ETag=ETAG)

        do_HEAD = do_GET

    context = ssl.create_default_context(cafile=str(cert))
    with http.server.ThreadingHTTPServer(("127.0.0.1", 0), Buffer) as backend:
        threading.Thread(target=backend.serve_forever, daemon=True).start()
        with socket.socket() as probe:
            probe.bind(("127.0.0.1", 0))
            port = probe.getsockname()[1]
        location = (Path(__file__).resolve().parents[2] / "docs/nginx-timeshift.conf.example").read_text()
        location = location.replace("dispatcharr:9192", f"127.0.0.1:{backend.server_port}")
        config = Path(tmp) / "nginx.conf"
        config.write_text(f"""
            daemon off;
            master_process off;
            pid {tmp}/nginx.pid;
            events {{}}
            http {{
              access_log {tmp}/access.log;
              client_body_temp_path {tmp}/body;
              proxy_temp_path {tmp}/proxy;
              fastcgi_temp_path {tmp}/fastcgi;
              scgi_temp_path {tmp}/scgi;
              uwsgi_temp_path {tmp}/uwsgi;
              server {{
                listen 127.0.0.1:{port} ssl;
                ssl_certificate {cert};
                ssl_certificate_key {key};
                set $dispatcharr_proxy_secret "{SECRET}";
                {location}
              }}
            }}
        """)
        target = f"/test/seg_00002.ts?token={TOKEN}&viewer_id=abc"
        with subprocess.Popen([binary, "-e", "stderr", "-p", tmp, "-c", str(config)]) as server:
            try:
                for _ in range(100):
                    assert server.poll() is None, "nginx failed to start"
                    try:
                        with socket.create_connection(("127.0.0.1", port), timeout=1):
                            break
                    except ConnectionRefusedError:
                        time.sleep(0.03)
                for supplied, expected in ((None, 403), (SECRET.upper(), 403), (SECRET, 206)):
                    headers = {"Range": "bytes=2-5", "If-None-Match": ETAG, "Authorization": "Bearer dummy"}
                    if supplied:
                        headers["X-Dispatcharr-Proxy"] = supplied
                    conn = http.client.HTTPSConnection("127.0.0.1", port, timeout=4, context=context)
                    try:
                        conn.request("GET", "/timeshift" + target, headers=headers)
                        res = conn.getresponse()
                        data = res.read()
                        assert res.status == expected
                        if expected == 206:
                            assert data == b"2345" and res.getheader("Content-Range") == "bytes 2-5/10"
                            assert res.getheader("ETag") == ETAG and "no-store" in res.getheader("Cache-Control")
                    finally:
                        conn.close()
            finally:
                server.terminate()
        backend.shutdown()
    assert len(seen) == 1
    path, headers = seen[0]
    assert path == target and headers["Range"] == "bytes=2-5" and headers["If-None-Match"] == ETAG
    assert "Authorization" not in headers and "X-Dispatcharr-Proxy" not in headers
    assert TOKEN not in (Path(tmp) / "access.log").read_text()
    print("Verified nginx timeshift mount, access checks, query, headers, ranges and cache policy.")


def serve(stack, tls=None):
    server = stack.enter_context(http.server.ThreadingHTTPServer(("127.0.0.1", 0), Upstream))
    if tls is not None:
        server.socket = tls.wrap_socket(server.socket, server_side=True)
    threading.Thread(target=server.serve_forever, daemon=True).start()
    stack.callback(server.shutdown)
    return server


with tempfile.TemporaryDirectory() as tmp, ExitStack() as servers:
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
    # The plugin advertises plain HTTP. A TLS-only trap would reject a direct request before do_GET.
    http_trap = serve(servers)
    https_trap = serve(servers, context)
    origin = serve(servers, context)
    if len(sys.argv) > 2:
        check_nginx(sys.argv[2])
    run()
    if len(sys.argv) > 2:
        check_standard(sys.argv[2])
