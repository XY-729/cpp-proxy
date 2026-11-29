"""Build and verify the proxy on Linux using Python's standard library and OpenSSL."""

import http.client
import json
import os
import select
import socket
import ssl
import struct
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
ADD_PATH = "/proxy/api/add?a=7&b=5"
CHAT_PATH = "/v1/chat/completions"


def require(condition, message):
    if not condition:
        raise RuntimeError(message)


def choose_ports(count):
    # Hold the sockets together so the kernel gives us distinct ports.
    with ExitStack() as stack:
        sockets = [stack.enter_context(socket.socket()) for _ in range(count)]
        for sock in sockets:
            sock.bind(("127.0.0.1", 0))
        return [sock.getsockname()[1] for sock in sockets]


def stop_process(process):
    if process.poll() is not None:
        return
    process.terminate()
    try:
        process.wait(timeout=5)
    except subprocess.TimeoutExpired:
        process.kill()
        process.wait(timeout=3)


def request(port, path, method="GET", timeout=5, *, body=None, headers=None):
    conn = http.client.HTTPConnection("127.0.0.1", port, timeout=timeout)
    try:
        conn.request(method, path, body=body, headers=headers or {})
        with conn.getresponse() as response:
            return response.status, response.read()
    finally:
        conn.close()


def wait_ready(process, port, path):
    deadline = time.monotonic() + 5
    while time.monotonic() < deadline:
        require(process.poll() is None, f"Process on port {port} exited at startup")
        try:
            status, _ = request(port, path, timeout=0.5)
        except (ConnectionRefusedError, socket.timeout):
            time.sleep(0.03)
            continue
        require(status == 200, f"Readiness check on port {port} returned {status}")
        return
    raise RuntimeError(f"Process on port {port} did not become ready")


def start(stack, log_dir, name, command, port, probe, env=None):
    log_path = log_dir / f"{name}.log"
    with log_path.open("w", encoding="utf-8") as log:
        process = subprocess.Popen(
            command, cwd=ROOT, stdin=subprocess.DEVNULL,
            stdout=log, stderr=subprocess.STDOUT, env=env,
        )
    stack.callback(stop_process, process)
    wait_ready(process, port, probe)
    return process


def start_backend(stack, logs, name, port, directory, delay=0):
    return start(
        stack, logs, name,
        [sys.executable, str(ROOT / "demo_backend.py"), str(port),
         str(ROOT / directory), "--delay", str(delay)],
        port, "/index.html",
    )


def start_proxy(stack, logs, name, port, *backend_ports, workers=4, build_dir=BUILD, env=None):
    if env is None:
        env = dict(os.environ, CPP_PROXY_CHAT_MODE="mock")
    return start(
        stack, logs, name,
        [str(build_dir / "cpp_proxy"), str(port), str(workers), *map(str, backend_ports)],
        port, "/health", env=env,
    )


def metrics(port):
    status, body = request(port, "/metrics")
    require(status == 200, f"/metrics returned HTTP {status}")
    lines = (line for line in body.decode().splitlines() if not line.startswith("#"))
    return {name: float(value) for name, value in (line.split() for line in lines)}


def expect_sum(status, body, backend):
    require(status == 200, f"API returned HTTP {status}: {body!r}")
    result = json.loads(body)
    require(result == {"sum": 12, "backend": backend}, f"Unexpected API result: {result}")


def chat_payload(message, stream=False):
    return json.dumps({
        "model": "deepseek-flash",
        "messages": [{"role": "user", "content": message}],
        "stream": stream,
    }, ensure_ascii=False).encode("utf-8")


def check_chat(front):
    payload = chat_payload("你好")
    route = CHAT_PATH

    # Split the body so the proxy must continue reading after the headers.
    with socket.create_connection(("127.0.0.1", front), timeout=5) as conn:
        headers = (
            f"POST {route} HTTP/1.1\r\n"
            f"Host: 127.0.0.1:{front}\r\n"
            "Content-Type: application/json; charset=utf-8\r\n"
            f"Content-Length: {len(payload)}\r\n\r\n"
        ).encode("ascii")
        conn.sendall(headers + payload[:10])
        time.sleep(0.05)
        conn.sendall(payload[10:])
        with http.client.HTTPResponse(conn) as response:
            response.begin()
            require(response.status == 200, f"Chat returned HTTP {response.status}")
            result = json.loads(response.read())
    require(result["object"] == "chat.completion" and
            result["choices"][0]["message"]["content"] == "Mock: 你好",
            f"Unexpected chat result: {result}")
    require(request(front, route)[0] == 405, "Chat route must require POST")
    require(request(front, route, "POST", body=payload)[0] == 415,
            "Chat should require application/json")
    print("PASS  Chat POST forwards a split UTF-8 JSON body and enforces method and media type")
    return payload


def check_forwarding(stack, logs):
    front, a, b = choose_ports(3)
    backend_a = start_backend(stack, logs, "backend-a", a, "backend")
    backend_b = start_backend(stack, logs, "backend-b", b, "backend-b")
    proxy = start_proxy(stack, logs, "proxy", front, a, b)

    for backend in (a, b):
        expect_sum(*request(front, ADD_PATH), backend)
    print("PASS  GET forwarded query parameters and alternated between two backends")

    payload = check_chat(front)
    stop_process(backend_a)
    chat_status, _ = request(front, CHAT_PATH, "POST", body=payload,
                             headers={"Content-Type": "application/json"})
    require(chat_status == 502, "Chat should not replay a POST to another backend")
    print("PASS  Chat POST does not retry on another backend")
    expect_sum(*request(front, ADD_PATH), b)
    require(request(front, ADD_PATH, "HEAD") == (200, b""), "HEAD must have no body")
    print("PASS  Requests work after backend A stops, including HEAD")

    stop_process(backend_b)
    require(request(front, ADD_PATH)[0] == 502, "Expected 502 with both backends stopped")
    require(request(front, "/health") == (200, b"ok\n"), "Proxy health check failed")

    with socket.create_connection(("127.0.0.1", front), timeout=5) as conn:
        conn.sendall(b"GET /health HTTP/1.1\r\nHost: localhost\r\n")
        with http.client.HTTPResponse(conn) as response:
            response.begin()
            require(response.status == 408, f"Expected 408, got {response.status}")

    counters = metrics(front)
    expected = {
        "cpp_proxy_backend_attempts_total": 7,
        "cpp_proxy_proxy_502_total": 1,
        "cpp_proxy_header_timeouts_total": 1,
    }
    for name, value in expected.items():
        require(counters.get(name) == value, f"{name}: expected {value}, got {counters.get(name)}")
    print("PASS  Both backends stopped: 502, /health still works, metrics reflect 502 and 408")
    stop_process(proxy)
    require(proxy.returncode == 0, f"Idle shutdown exited with {proxy.returncode}")


def check_deepseek_https(stack, logs):
    cert = logs / "deepseek.pem"
    key = logs / "deepseek.key"
    subprocess.run(
        ["openssl", "req", "-new", "-x509", "-nodes", "-newkey", "rsa:2048", "-days", "1",
         "-subj", "/CN=api.deepseek.com", "-addext", "subjectAltName=DNS:api.deepseek.com",
         "-keyout", str(key), "-out", str(cert)],
        check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
    )
    tls = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    tls.load_cert_chain(cert, key)
    finish_stream = threading.Event()
    cancel_started = threading.Event()
    release_cancel = threading.Event()
    first_event = b'data: {"choices":[{"delta":{"content":"hello"}}]}\n\n'
    last_event = b"data: [DONE]\n\n"

    class FakeDeepSeek(BaseHTTPRequestHandler):
        def do_POST(self):
            if self.path != "/chat/completions" or (
                self.headers.get("Authorization") != "Bearer local-test-key"
            ):
                self.send_error(401)
                return

            payload = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
            message = payload["messages"][0]["content"]
            if message == "wait for cancellation":
                cancel_started.set()
                release_cancel.wait(10)
                return
            if payload["stream"]:
                self.send_response(200)
                self.send_header("Content-Type", "text/event-stream; charset=utf-8")
                self.send_header("Content-Length", str(len(first_event) + len(last_event)))
                self.end_headers()
                self.wfile.write(first_event)
                self.wfile.flush()
                if finish_stream.wait(4):
                    self.wfile.write(last_event)
            else:
                body = json.dumps({"message": message}).encode()
                self.send_response(429 if message == "rate limited" else 200)
                self.send_header("Content-Type", "application/json")
                length = len(body) + (1 if message == "truncated" else 0)
                self.send_header("Content-Length", str(length))
                self.end_headers()
                self.wfile.write(body)

        def log_message(self, *_args):
            pass

    class LocalTunnel(BaseHTTPRequestHandler):
        def do_CONNECT(self):
            if self.path != "api.deepseek.com:443":
                self.send_error(400)
                return
            self.send_response_only(200, "Connection Established")
            self.end_headers()
            try:
                with tls.wrap_socket(self.connection, server_side=True) as connection:
                    FakeDeepSeek(connection, self.client_address, self.server)
            except ssl.SSLError:
                # The untrusted-certificate test intentionally stops at the TLS handshake.
                pass

        def log_message(self, *_args):
            pass

    listener = stack.enter_context(ThreadingHTTPServer(("127.0.0.1", 0), LocalTunnel))
    thread = threading.Thread(target=listener.serve_forever, daemon=True)
    thread.start()
    stack.callback(listener.shutdown)
    stack.callback(finish_stream.set)
    stack.callback(release_cancel.set)

    front, untrusted, unused_backend = choose_ports(3)
    tunnel = f"http://127.0.0.1:{listener.server_port}"
    env = dict(os.environ, CPP_PROXY_CHAT_MODE="deepseek", DEEPSEEK_API_KEY="local-test-key",
               https_proxy=tunnel, HTTPS_PROXY=tunnel, no_proxy="", NO_PROXY="")
    env.pop("CURL_CA_BUNDLE", None)
    start_proxy(stack, logs, "deepseek-untrusted", untrusted, unused_backend, env=env)
    headers = {"Content-Type": "application/json", "Authorization": "Bearer client-value"}
    status, _ = request(untrusted, CHAT_PATH, "POST", body=chat_payload("hello"), headers=headers)
    require(status == 502, "The gateway must reject an untrusted upstream certificate")

    trusted_env = dict(env, CURL_CA_BUNDLE=str(cert))
    start_proxy(stack, logs, "deepseek-tls", front, unused_backend, env=trusted_env)
    for message, expected in [("你好", 200), ("rate limited", 429)]:
        status, body = request(front, CHAT_PATH, "POST", body=chat_payload(message), headers=headers)
        require(status == expected and json.loads(body) == {"message": message},
                f"Unexpected HTTPS response: {status} {body!r}")
    print("PASS  HTTPS validates the upstream certificate, uses the gateway key and preserves 429")

    client = http.client.HTTPConnection("127.0.0.1", front, timeout=3)
    stack.callback(client.close)
    client.request("POST", CHAT_PATH, body=chat_payload("hello", stream=True), headers=headers)
    with client.getresponse() as response:
        require(response.status == 200 and response.getheader("Content-Type") == "text/event-stream",
                "Expected a successful SSE response")
        require(response.read(len(first_event)) == first_event, "First SSE event was not streamed")
        finish_stream.set()
        require(response.read() == last_event, "Expected the final SSE event")
    print("PASS  An SSE event reaches the client before the upstream finishes")

    try:
        request(front, CHAT_PATH, "POST", body=chat_payload("truncated"), headers=headers)
    except http.client.IncompleteRead:
        pass
    else:
        raise RuntimeError("A truncated upstream response must remain incomplete")
    print("PASS  A broken upstream response ends without a success terminator")

    # A write-half close still permits the client to receive a response.
    payload = chat_payload("half closed")
    with socket.create_connection(("127.0.0.1", front), timeout=3) as sock:
        sock.sendall(
            f"POST {CHAT_PATH} HTTP/1.1\r\nHost: localhost\r\n"
            f"Content-Type: application/json\r\nContent-Length: {len(payload)}\r\n\r\n"
            .encode() + payload
        )
        sock.shutdown(socket.SHUT_WR)
        with http.client.HTTPResponse(sock) as response:
            response.begin()
            require(response.status == 200 and json.loads(response.read()) == {"message": "half closed"},
                    "A downstream half-close should still get the upstream response")

    conn = http.client.HTTPConnection("127.0.0.1", front, timeout=3)
    try:
        conn.request("POST", CHAT_PATH, body=chat_payload("wait for cancellation"), headers=headers)
        require(cancel_started.wait(3), "The cancellation fixture did not receive the request")
        require(metrics(front)["cpp_proxy_deepseek_in_flight"] == 1, "Expected one active DeepSeek request")
        # Use an abortive close so TCP reports a reset while the upstream is idle.
        conn.sock.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack("ii", 1, 0))
    finally:
        conn.close()

    expected = {
        'cpp_proxy_deepseek_requests_total{outcome="success"}': 3,
        'cpp_proxy_deepseek_requests_total{outcome="upstream_4xx"}': 1,
        'cpp_proxy_deepseek_requests_total{outcome="interrupted"}': 1,
        'cpp_proxy_deepseek_requests_total{outcome="downstream_error"}': 1,
        "cpp_proxy_deepseek_in_flight": 0,
        "cpp_proxy_deepseek_duration_seconds_count": 6,
        "cpp_proxy_deepseek_first_body_byte_seconds_count": 5,
    }
    deadline = time.monotonic() + 5
    while True:
        samples = metrics(front)
        if all(samples.get(name) == value for name, value in expected.items()):
            break
        require(time.monotonic() < deadline, f"Unexpected metrics after cancellation: {samples}")
        time.sleep(0.05)
    require(samples["cpp_proxy_deepseek_duration_seconds_sum"] >=
            samples["cpp_proxy_deepseek_first_body_byte_seconds_sum"] > 0, "Invalid duration metrics")
    print("PASS  Half-close permits replies; TCP reset cancels an idle request and updates metrics")


def check_graceful_shutdown(stack, logs):
    front, backend = choose_ports(2)
    start_backend(stack, logs, "backend-slow", backend, "backend", delay=1.2)
    proxy = start_proxy(stack, logs, "proxy-drain", front, backend)
    conn = http.client.HTTPConnection("127.0.0.1", front, timeout=5)
    try:
        conn.request("GET", ADD_PATH)
        deadline = time.monotonic() + 2
        while metrics(front)["cpp_proxy_backend_attempts_total"] == 0:
            require(time.monotonic() < deadline, "Slow request did not reach forwarding")
            time.sleep(0.03)

        readable, _, _ = select.select([conn.sock], [], [], 0)
        require(not readable, "Slow request already had a response before SIGTERM")
        proxy.terminate()  # SIGTERM on Linux
        deadline = time.monotonic() + 2
        while True:
            try:
                with socket.create_connection(("127.0.0.1", front), timeout=0.2):
                    pass
            except ConnectionRefusedError:
                break
            require(time.monotonic() < deadline, "Proxy still accepts connections after SIGTERM")
            time.sleep(0.03)

        with conn.getresponse() as response:
            expect_sum(response.status, response.read(), backend)
        require(proxy.wait(timeout=4) == 0, "Proxy failed to exit cleanly after the in-flight request")
    finally:
        conn.close()
    print("PASS  SIGTERM stops new connections and lets the in-flight request finish")


def build_proxy(build_dir, build_type):
    subprocess.run(
        ["cmake", "-S", str(ROOT), "-B", str(build_dir), f"-DCMAKE_BUILD_TYPE={build_type}"],
        check=True,
    )
    subprocess.run(["cmake", "--build", str(build_dir), "--parallel", "2"], check=True)


def print_logs(logs):
    for log in sorted(logs.glob("*.log")):
        print(f"\n{log.name}\n" + "\n".join(
            log.read_text(encoding="utf-8", errors="replace").splitlines()[-20:]
        ), file=sys.stderr)


def main():
    build_proxy(BUILD, "Debug")
    with tempfile.TemporaryDirectory(prefix="cpp-proxy-verify-") as temp:
        logs = Path(temp)
        try:
            with ExitStack() as stack:
                check_forwarding(stack, logs)
                check_graceful_shutdown(stack, logs)
                check_deepseek_https(stack, logs)
        except Exception:
            print_logs(logs)
            raise
    print("PASS  Integration verification complete")


if __name__ == "__main__":
    try:
        main()
    except (RuntimeError, OSError, subprocess.SubprocessError, ValueError, KeyError) as exc:
        sys.exit(f"FAIL  {exc}")
