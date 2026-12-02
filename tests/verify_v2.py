"""Comprehensive v2 integration & high-concurrency verification suite for cpp-proxy."""

import concurrent.futures
import http.client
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
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
BUILD = ROOT / "build"


def require(condition, message):
    if not condition:
        raise RuntimeError(message)


def choose_port():
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        return sock.getsockname()[1]


def stop_process(proc):
    if proc.poll() is not None:
        return
    proc.terminate()
    try:
        proc.wait(timeout=5)
    except subprocess.TimeoutExpired:
        proc.kill()
        proc.wait(timeout=3)


def http_req(port, path, method="GET", body=None, headers=None, timeout=10):
    conn = http.client.HTTPConnection("127.0.0.1", port, timeout=timeout)
    try:
        conn.request(method, path, body=body, headers=headers or {})
        with conn.getresponse() as resp:
            return resp.status, dict(resp.getheaders()), resp.read()
    finally:
        conn.close()


def wait_ready(proc, port):
    deadline = time.monotonic() + 5
    while time.monotonic() < deadline:
        require(proc.poll() is None, f"cpp_proxy exited early with code {proc.poll()}")
        try:
            status, _, _ = http_req(port, "/health", timeout=0.5)
            if status == 200:
                return
        except OSError:
            time.sleep(0.03)
    raise RuntimeError(f"cpp_proxy on port {port} did not become ready")


def make_self_signed_cert(log_dir):
    cert = log_dir / "deepseek_v2.pem"
    key = log_dir / "deepseek_v2.key"
    subprocess.run(
        [
            "openssl", "req", "-new", "-x509", "-nodes",
            "-newkey", "rsa:2048", "-days", "1",
            "-subj", "/CN=api.deepseek.com",
            "-addext", "subjectAltName=DNS:api.deepseek.com",
            "-keyout", str(key), "-out", str(cert),
        ],
        check=True,
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
    )
    return cert, key


class MockDeepSeekUpstream:
    """Configurable HTTPS tunnel + fake DeepSeek server supporting multi-key & concurrency tests."""

    def __init__(self, cert, key):
        self.tls = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        self.tls.load_cert_chain(cert, key)
        self.lock = threading.Lock()
        self.key_hits = {}
        self.key_behaviors = {}  # api_key -> status int or "slow_sse"
        self.saw_include_usage = False
        self.slow_release = threading.Event()
        self.slow_started = threading.Event()
        self.server = None
        self.thread = None

    def start(self, stack):
        outer = self

        class FakeHandler(BaseHTTPRequestHandler):
            def do_POST(self):
                auth = self.headers.get("Authorization", "")
                api_key = auth[7:] if auth.startswith("Bearer ") else ""
                length = int(self.headers.get("Content-Length", "0"))
                raw = self.rfile.read(length)
                payload = json.loads(raw)

                with outer.lock:
                    outer.key_hits[api_key] = outer.key_hits.get(api_key, 0) + 1
                    behavior = outer.key_behaviors.get(api_key, 200)
                    stream_opts = payload.get("stream_options") or {}
                    if payload.get("stream") and stream_opts.get("include_usage") is True:
                        outer.saw_include_usage = True

                msg = payload["messages"][0]["content"]
                if msg == "hold-stream":
                    outer.slow_started.set()
                    outer.slow_release.wait(10)

                if isinstance(behavior, int) and behavior != 200:
                    err = json.dumps({"error": {"message": f"upstream {behavior}"}}).encode()
                    self.send_response(behavior)
                    self.send_header("Content-Type", "application/json")
                    self.send_header("Retry-After", "2")
                    self.send_header("Content-Length", str(len(err)))
                    self.end_headers()
                    self.wfile.write(err)
                    return

                if payload.get("stream"):
                    chunk1 = (
                        'data: {"id":"cmpl-1","choices":[{"delta":{"content":"hi"}}]}\n\n'
                    ).encode()
                    chunk2 = (
                        'data: {"id":"cmpl-1","choices":[],'
                        '"usage":{"prompt_tokens":100,"completion_tokens":20,'
                        '"prompt_cache_hit_tokens":80,"prompt_cache_miss_tokens":20,'
                        '"total_tokens":120}}\n\n'
                        "data: [DONE]\n\n"
                    ).encode()
                    self.send_response(200)
                    self.send_header("Content-Type", "text/event-stream; charset=utf-8")
                    self.send_header("Content-Length", str(len(chunk1) + len(chunk2)))
                    self.end_headers()
                    self.wfile.write(chunk1)
                    self.wfile.flush()
                    if msg.startswith("stress-"):
                        time.sleep(0.35)
                    self.wfile.write(chunk2)
                    self.wfile.flush()
                else:
                    resp = {
                        "id": "cmpl-json",
                        "object": "chat.completion",
                        "used_key": api_key,
                        "len": len(msg),
                        "usage": {
                            "prompt_tokens": 50,
                            "completion_tokens": 10,
                            "prompt_cache_hit_tokens": 30,
                            "prompt_cache_miss_tokens": 20,
                            "total_tokens": 60,
                        },
                    }
                    body = json.dumps(resp).encode()
                    self.send_response(200)
                    self.send_header("Content-Type", "application/json")
                    self.send_header("Content-Length", str(len(body)))
                    self.end_headers()
                    self.wfile.write(body)

            def log_message(self, *_args):
                pass

        class TunnelHandler(BaseHTTPRequestHandler):
            def do_CONNECT(self):
                self.send_response_only(200, "Connection Established")
                self.end_headers()
                try:
                    with outer.tls.wrap_socket(self.connection, server_side=True) as conn:
                        FakeHandler(conn, self.client_address, self.server)
                except (ssl.SSLError, OSError):
                    pass

            def log_message(self, *_args):
                pass

        self.server = stack.enter_context(ThreadingHTTPServer(("127.0.0.1", 0), TunnelHandler))
        self.thread = threading.Thread(target=self.server.serve_forever, daemon=True)
        self.thread.start()
        stack.callback(self.server.shutdown)
        stack.callback(self.slow_release.set)
        return self.server.server_port


def start_gateway(stack, log_dir, name, cfg_dict, cert, tunnel_port):
    cfg_path = log_dir / f"{name}.json"
    cfg_path.write_text(json.dumps(cfg_dict, indent=2), encoding="utf-8")
    log_path = log_dir / f"{name}.log"
    tunnel = f"http://127.0.0.1:{tunnel_port}"
    env = dict(
        os.environ,
        CURL_CA_BUNDLE=str(cert),
        https_proxy=tunnel,
        HTTPS_PROXY=tunnel,
        no_proxy="",
        NO_PROXY="",
    )
    with log_path.open("w", encoding="utf-8") as log:
        proc = subprocess.Popen(
            [str(BUILD / "cpp_proxy"), "--config", str(cfg_path)],
            cwd=ROOT,
            stdin=subprocess.DEVNULL,
            stdout=log,
            stderr=subprocess.STDOUT,
            env=env,
        )
    stack.callback(stop_process, proc)
    wait_ready(proc, cfg_dict["listen_port"])
    return proc


def chat_json(msg, model="deepseek-chat", stream=False):
    return json.dumps(
        {"model": model, "messages": [{"role": "user", "content": msg}], "stream": stream}
    ).encode()


def run_suite(stack, logs):
    cert, key = make_self_signed_cert(logs)
    upstream = MockDeepSeekUpstream(cert, key)
    tunnel_port = upstream.start(stack)

    port = choose_port()
    db_path = str(logs / "gateway.db")
    admin_token = "super-secret-admin-token"

    # Key 1 returns 429 initially to prove pre-first-byte failover onto Key 2.
    upstream.key_behaviors["sk-upstream-flaky"] = 429
    upstream.key_behaviors["sk-upstream-good"] = 200

    cfg = {
        "listen_host": "127.0.0.1",
        "listen_port": port,
        "worker_count": 2,
        "chat_mode": "deepseek",
        "require_auth": True,
        "admin_token": admin_token,
        "db_path": db_path,
        "max_body_bytes": 512 * 1024,
        "max_upstream_retries": 2,
        "inject_stream_usage": True,
        "cors_allow_origin": "*",
        "models": ["deepseek-chat", "deepseek-reasoner"],
        "upstream_keys": [
            {
                "id": "k-flaky",
                "name": "Flaky Key",
                "base_url": "https://api.deepseek.com/chat/completions",
                "api_key": "sk-upstream-flaky",
                "weight": 1,
                "max_concurrency": 32,
                "enabled": True,
            },
            {
                "id": "k-good",
                "name": "Good Key",
                "base_url": "https://api.deepseek.com/chat/completions",
                "api_key": "sk-upstream-good",
                "weight": 1,
                "max_concurrency": 64,
                "enabled": True,
            },
        ],
    }

    start_gateway(stack, logs, "gateway-v2", cfg, cert, tunnel_port)

    # 1. Models & CORS
    st, hdrs, body = http_req(port, "/v1/models")
    require(st == 200, f"/v1/models returned {st}")
    require(hdrs.get("Access-Control-Allow-Origin") == "*", "Missing CORS header")
    models = [m["id"] for m in json.loads(body)["data"]]
    require(models == ["deepseek-chat", "deepseek-reasoner"], f"Unexpected models: {models}")

    st, hdrs, _ = http_req(port, "/v1/chat/completions", method="OPTIONS")
    require(st == 204 and hdrs.get("Access-Control-Allow-Origin") == "*", "OPTIONS CORS failed")

    # 1b. Static Dashboard UI routes & path traversal protection
    st, hdrs, _ = http_req(port, "/ui")
    require(st == 302 and hdrs.get("Location") == "/ui/", f"/ui redirect failed: {st} {hdrs}")
    st, hdrs, ui_html = http_req(port, "/ui/")
    require(st == 200 and b'<div id="root">' in ui_html, f"/ui/ failed: {st}")
    st, _, _ = http_req(port, "/ui/../../etc/passwd")
    require(st in (400, 403), f"Path traversal should be blocked, got {st}")
    print("PASS  /v1/models, CORS OPTIONS, and /ui static dashboard serving")

    # 2. Admin Auth & User CRUD
    st, _, _ = http_req(port, "/admin/users")
    require(st == 401, f"Expected 401 for unauthenticated /admin/users, got {st}")

    admin_hdrs = {
        "Authorization": f"Bearer {admin_token}",
        "Content-Type": "application/json",
    }
    st, _, body = http_req(
        port,
        "/admin/users",
        method="POST",
        headers=admin_hdrs,
        body=json.dumps({
            "id": "alice",
            "name": "Alice",
            "max_concurrency": 1,
            "rpm_limit": 100,
            "token_quota": 300,
            "allowed_models": ["deepseek-chat"],
        }).encode(),
    )
    require(st == 201, f"POST /admin/users failed: {st} {body}")
    alice_resp = json.loads(body)
    alice_key = alice_resp["api_key"]
    require(alice_key.startswith("sk-proxy-"), f"Bad virtual key format: {alice_key}")

    # Create Bob with high concurrency for stress test
    st, _, body = http_req(
        port,
        "/admin/users",
        method="POST",
        headers=admin_hdrs,
        body=json.dumps({
            "id": "bob",
            "name": "Bob",
            "max_concurrency": 64,
            "rpm_limit": 200,
            "token_quota": 0,
        }).encode(),
    )
    require(st == 201, f"POST /admin/users bob failed: {st}")
    bob_key = json.loads(body)["api_key"]
    print("PASS  Admin auth and dynamic virtual key creation")

    # 3. User auth enforcement & model whitelist
    st, _, _ = http_req(
        port, "/v1/chat/completions", method="POST",
        headers={"Content-Type": "application/json"},
        body=chat_json("no auth"),
    )
    require(st == 401, f"Expected 401 without user key, got {st}")

    st, _, _ = http_req(
        port, "/v1/chat/completions", method="POST",
        headers={"Content-Type": "application/json", "Authorization": f"Bearer {alice_key}"},
        body=chat_json("wrong model", model="deepseek-reasoner"),
    )
    require(st == 403, f"Expected 403 for disallowed model, got {st}")
    print("PASS  Virtual key auth and model whitelist enforcement")

    # 4. Pre-first-byte failover (flaky 429 -> good 200) + Large body (>64 KiB) + Expect: 100-continue
    big_msg = "A" * (90 * 1024)
    big_payload = chat_json(big_msg)
    with socket.create_connection(("127.0.0.1", port), timeout=5) as sock:
        req_hdrs = (
            "POST /v1/chat/completions HTTP/1.1\r\n"
            f"Host: 127.0.0.1:{port}\r\n"
            "Content-Type: application/json\r\n"
            f"Authorization: Bearer {alice_key}\r\n"
            "Expect: 100-continue\r\n"
            f"Content-Length: {len(big_payload)}\r\n\r\n"
        ).encode()
        sock.sendall(req_hdrs)
        prelim = sock.recv(64)
        require(b"100 Continue" in prelim, f"Expected 100 Continue, got {prelim!r}")
        sock.sendall(big_payload)
        with http.client.HTTPResponse(sock) as resp:
            resp.begin()
            data = json.loads(resp.read())
            require(resp.status == 200 and data["len"] == len(big_msg), f"Big payload failed: {resp.status} {data}")
            require(data["used_key"] == "sk-upstream-good", f"Expected failover to good key, got {data}")
    print("PASS  Expect: 100-continue, >64 KiB body, and pre-first-byte 429 failover")

    # 5. Transfer-Encoding: chunked POST body + SSE stream_options.include_usage injection
    sse_payload = chat_json("stream me", stream=True)
    with socket.create_connection(("127.0.0.1", port), timeout=5) as sock:
        chunked_req = (
            "POST /chat/completions HTTP/1.1\r\n"
            f"Host: 127.0.0.1:{port}\r\n"
            "Content-Type: application/json\r\n"
            f"Authorization: Bearer {alice_key}\r\n"
            "Transfer-Encoding: chunked\r\n\r\n"
            f"{len(sse_payload):x}\r\n"
        ).encode() + sse_payload + b"\r\n0\r\n\r\n"
        sock.sendall(chunked_req)
        with http.client.HTTPResponse(sock) as resp:
            resp.begin()
            sse_body = resp.read()
            require(resp.status == 200, f"Chunked SSE failed: {resp.status}")
            require(resp.getheader("Cache-Control") == "no-cache", "Missing SSE Cache-Control")
            require(b"data: [DONE]" in sse_body, f"Missing [DONE] in SSE: {sse_body!r}")
    require(upstream.saw_include_usage, "Proxy did not inject stream_options.include_usage")
    print("PASS  Chunked POST body, SSE headers, and include_usage injection")

    # 6. Per-user concurrency limit (Alice max_concurrency=1)
    def hold_alice():
        return http_req(
            port, "/v1/chat/completions", method="POST",
            headers={"Content-Type": "application/json", "Authorization": f"Bearer {alice_key}"},
            body=chat_json("hold-stream"),
            timeout=10,
        )

    holder = threading.Thread(target=hold_alice)
    holder.start()
    require(upstream.slow_started.wait(3), "Slow request never reached upstream")
    st, _, _ = http_req(
        port, "/v1/chat/completions", method="POST",
        headers={"Content-Type": "application/json", "Authorization": f"Bearer {alice_key}"},
        body=chat_json("second concurrent"),
    )
    require(st == 429, f"Expected 429 on concurrency limit, got {st}")
    upstream.slow_release.set()
    holder.join(timeout=5)
    print("PASS  Per-user max_concurrency enforcement (429)")

    # 7. Token quota exhaustion (Alice quota=300; 60 + 120 + 60 = 240, one more 120 -> 360 >= 300)
    st, _, _ = http_req(
        port, "/v1/chat/completions", method="POST",
        headers={"Content-Type": "application/json", "Authorization": f"Bearer {alice_key}"},
        body=chat_json("push over quota", stream=True),
    )
    require(st == 200, f"Expected 200 before quota exceeded, got {st}")
    st, _, _ = http_req(
        port, "/v1/chat/completions", method="POST",
        headers={"Content-Type": "application/json", "Authorization": f"Bearer {alice_key}"},
        body=chat_json("after quota"),
    )
    require(st == 403, f"Expected 403 after token quota exceeded, got {st}")
    print("PASS  Per-user token quota enforcement (403)")

    # 8. Admin stats, logs, key masking, and key rotation
    st, _, body = http_req(port, "/admin/stats", headers=admin_hdrs)
    require(st == 200, f"/admin/stats failed: {st}")
    stats = json.loads(body)
    require(stats["totals"]["requests"] >= 4, f"Unexpected stats totals: {stats}")
    require(stats["totals"]["cache_hit_tokens"] >= 190, f"Missing cache hit tokens: {stats}")

    st, _, body = http_req(port, "/admin/realtime", headers=admin_hdrs)
    require(st == 200, f"/admin/realtime failed: {st}")
    rt = json.loads(body)
    require("metrics" in rt and "keys" in rt and "users" in rt, f"Incomplete /admin/realtime: {rt}")
    require(rt["metrics"]["tokens"]["cache_hit"] >= 190, f"Missing realtime cache_hit tokens: {rt}")

    st, _, body = http_req(port, "/admin/logs?limit=10&user_id=alice", headers=admin_hdrs)
    require(st == 200, f"/admin/logs failed: {st}")
    logs_resp = json.loads(body)["logs"]
    require(len(logs_resp) >= 4, f"Expected >=4 SQLite logs for alice, got {len(logs_resp)}")

    st, _, body = http_req(port, "/admin/keys", headers=admin_hdrs)
    require(st == 200 and "sk-upstream-good" not in body.decode(), "Full API key leaked in /admin/keys!")

    # Rotate Bob's virtual key
    st, _, body = http_req(
        port, "/admin/users/bob", method="PATCH", headers=admin_hdrs,
        body=json.dumps({"rotate_key": True}).encode(),
    )
    require(st == 200, f"Key rotation failed: {st} {body}")
    bob_new_key = json.loads(body)["api_key"]
    require(bob_new_key != bob_key, "Rotated key did not change")
    st, _, _ = http_req(
        port, "/v1/chat/completions", method="POST",
        headers={"Content-Type": "application/json", "Authorization": f"Bearer {bob_key}"},
        body=chat_json("old key"),
    )
    require(st == 401, f"Old rotated key should fail with 401, got {st}")
    print("PASS  SQLite async stats/logs, key masking, and virtual key rotation")

    # 8b. Runtime /admin/keys CRUD & sticky Prompt-Cache affinity routing across multiple healthy keys
    st, _, body = http_req(
        port, "/admin/keys", method="POST", headers=admin_hdrs,
        body=json.dumps({
            "id": "k-sticky-2",
            "name": "Sticky Key 2",
            "base_url": "https://api.deepseek.com/chat/completions",
            "api_key": "sk-upstream-sticky-2",
            "weight": 1,
            "max_concurrency": 64,
            "enabled": True,
        }).encode(),
    )
    require(st == 201, f"POST /admin/keys failed: {st} {body}")
    st, _, _ = http_req(
        port, "/admin/keys/k-flaky", method="DELETE", headers=admin_hdrs,
    )
    require(st == 200, f"DELETE /admin/keys/k-flaky failed: {st}")

    # Repeated sequential requests from Bob should stick to the SAME healthy key (Prompt Cache affinity)
    used_keys = set()
    for i in range(5):
        st, _, body = http_req(
            port, "/v1/chat/completions", method="POST",
            headers={"Content-Type": "application/json", "Authorization": f"Bearer {bob_new_key}"},
            body=chat_json(f"sticky-{i}"),
        )
        require(st == 200, f"Sticky request {i} failed: {st}")
        used_keys.add(json.loads(body)["used_key"])
    require(len(used_keys) == 1, f"Expected sticky routing to 1 key for Bob, got {used_keys}")

    # Disable k-sticky-2 via PATCH and verify cleanup
    st, _, _ = http_req(
        port, "/admin/keys/k-sticky-2", method="PATCH", headers=admin_hdrs,
        body=json.dumps({"enabled": False}).encode(),
    )
    require(st == 200, f"PATCH /admin/keys/k-sticky-2 failed: {st}")
    print("PASS  Runtime /admin/keys CRUD (POST/PATCH/DELETE) and sticky Prompt-Cache routing")

    # 9. High-concurrency SSE stress test: 30 simultaneous 350ms SSE streams on ONLY 2 workers!
    # A blocking 2-thread proxy would take >= 15 * 0.35s = 5.25s; async epoll+curl_multi finishes < 2.0s!
    t0 = time.monotonic()

    def run_sse(i):
        st_, _, b_ = http_req(
            port, "/v1/chat/completions", method="POST",
            headers={"Content-Type": "application/json", "Authorization": f"Bearer {bob_new_key}"},
            body=chat_json(f"stress-{i}", stream=True),
            timeout=10,
        )
        require(st_ == 200 and b"data: [DONE]" in b_, f"Stress SSE {i} failed: {st_}")
        return st_

    with concurrent.futures.ThreadPoolExecutor(max_workers=30) as pool:
        futs = [pool.submit(run_sse, i) for i in range(30)]
        time.sleep(0.1)
        # Verify /health stays responsive while 30 SSE streams are active on 2 workers
        h0 = time.monotonic()
        hst, _, _ = http_req(port, "/health", timeout=2)
        h_ms = (time.monotonic() - h0) * 1000
        require(hst == 200 and h_ms < 250, f"/health blocked during SSE load: {hst} ({h_ms:.1f}ms)")
        for f in futs:
            f.result()

    elapsed = time.monotonic() - t0
    require(elapsed < 2.5, f"30 concurrent SSE streams took too long ({elapsed:.2f}s) — not truly async!")
    print(f"PASS  High-concurrency SSE: 30 simultaneous streams on 2 workers completed in {elapsed:.2f}s (/health {h_ms:.1f}ms)")


def main():
    with tempfile.TemporaryDirectory(prefix="cpp-proxy-v2-") as tmp:
        logs = Path(tmp)
        try:
            with ExitStack() as stack:
                run_suite(stack, logs)
        except Exception:
            for log in sorted(logs.glob("*.log")):
                print(f"\n=== {log.name} ===", file=sys.stderr)
                print("\n".join(log.read_text(encoding="utf-8", errors="replace").splitlines()[-40:]), file=sys.stderr)
            raise
    print("PASS  All v2 gateway verification tests passed")


if __name__ == "__main__":
    try:
        main()
    except Exception as exc:
        sys.exit(f"FAIL  {exc}")
