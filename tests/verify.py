"""Build and verify the proxy on Linux with only Python's standard library."""

import http.client
import json
import select
import socket
import subprocess
import sys
import tempfile
import time
from contextlib import ExitStack
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
BUILD = ROOT / "build"
ADD_PATH = "/proxy/api/add?a=7&b=5"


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


def request(port, path, method="GET", timeout=5):
    conn = http.client.HTTPConnection("127.0.0.1", port, timeout=timeout)
    try:
        conn.request(method, path)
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


def start(stack, log_dir, name, command, port, probe):
    log_path = log_dir / f"{name}.log"
    with log_path.open("w", encoding="utf-8") as log:
        process = subprocess.Popen(
            command, cwd=ROOT, stdin=subprocess.DEVNULL,
            stdout=log, stderr=subprocess.STDOUT,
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


def start_proxy(stack, logs, name, port, *backend_ports):
    return start(
        stack, logs, name,
        [str(BUILD / "cpp_proxy"), str(port), "4", *map(str, backend_ports)],
        port, "/health",
    )


def metrics(port):
    status, body = request(port, "/metrics")
    require(status == 200, f"/metrics returned HTTP {status}")
    lines = (line for line in body.decode().splitlines() if not line.startswith("#"))
    return {name: int(value) for name, value in (line.split() for line in lines)}


def expect_sum(status, body, backend):
    require(status == 200, f"API returned HTTP {status}: {body!r}")
    result = json.loads(body)
    require(result == {"sum": 12, "backend": backend}, f"Unexpected API result: {result}")


def check_forwarding(stack, logs):
    front, a, b = choose_ports(3)
    backend_a = start_backend(stack, logs, "backend-a", a, "backend")
    backend_b = start_backend(stack, logs, "backend-b", b, "backend-b")
    proxy = start_proxy(stack, logs, "proxy", front, a, b)

    for backend in (a, b):
        expect_sum(*request(front, ADD_PATH), backend)
    print("PASS  GET forwarded query parameters and alternated between two backends")

    stop_process(backend_a)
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


def main():
    subprocess.run(
        ["cmake", "-S", str(ROOT), "-B", str(BUILD), "-DCMAKE_BUILD_TYPE=Debug"],
        check=True,
    )
    subprocess.run(["cmake", "--build", str(BUILD), "--parallel", "2"], check=True)
    with tempfile.TemporaryDirectory(prefix="cpp-proxy-verify-") as temp:
        logs = Path(temp)
        try:
            with ExitStack() as stack:
                check_forwarding(stack, logs)
                check_graceful_shutdown(stack, logs)
        except Exception:
            for log in sorted(logs.glob("*.log")):
                print(f"\n{log.name}\n" + "\n".join(
                    log.read_text(encoding="utf-8", errors="replace").splitlines()[-20:]
                ), file=sys.stderr)
            raise
    print("PASS  Integration verification complete")


if __name__ == "__main__":
    try:
        main()
    except (RuntimeError, OSError, subprocess.SubprocessError, ValueError, KeyError) as exc:
        sys.exit(f"FAIL  {exc}")
