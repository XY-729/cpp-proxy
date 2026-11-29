"""Compare proxy worker counts with the same local HTTP workload."""

import json
import math
import statistics
import subprocess
import sys
import tempfile
import time
from concurrent.futures import ThreadPoolExecutor
from contextlib import ExitStack
from pathlib import Path

from verify import (
    ADD_PATH, BUILD, build_proxy, choose_ports, metrics, print_logs, request,
    require, start_backend, start_proxy,
)


BENCH_BUILD = BUILD / "benchmark"
REQUESTS = 40
ROUNDS = 3
CLIENT_COUNTS = (1, 8)
WORKER_COUNTS = (1, 4)
BACKEND_DELAY = 0.05


def timed_batch(port, clients, backends):
    before = metrics(port)

    def measure(_):
        started = time.perf_counter()
        status, body = request(port, ADD_PATH)
        elapsed_ms = (time.perf_counter() - started) * 1000
        require(status == 200, f"Benchmark request returned HTTP {status}: {body!r}")
        result = json.loads(body)
        require(result["sum"] == 12 and result["backend"] in backends,
                f"Unexpected API result: {result}")
        return elapsed_ms

    with ThreadPoolExecutor(max_workers=clients) as executor:
        started = time.perf_counter()
        latency = sorted(executor.map(measure, range(REQUESTS)))
        elapsed = time.perf_counter() - started

    after = metrics(port)
    require(after["cpp_proxy_backend_attempts_total"]
            - before["cpp_proxy_backend_attempts_total"] == REQUESTS,
            "A benchmark batch used retries or bypassed a backend")
    require(after["cpp_proxy_proxy_502_total"] == before["cpp_proxy_proxy_502_total"],
            "A benchmark batch generated 502 responses")
    p95_index = math.ceil(0.95 * len(latency)) - 1
    return REQUESTS / elapsed, statistics.median(latency), latency[p95_index]


def run_benchmark(stack, logs):
    a, b, one, four = choose_ports(4)
    backends = (a, b)
    start_backend(stack, logs, "backend-a", a, "backend", delay=BACKEND_DELAY)
    start_backend(stack, logs, "backend-b", b, "backend-b", delay=BACKEND_DELAY)
    front_ports = dict(zip(WORKER_COUNTS, (one, four)))
    for workers, port in front_ports.items():
        start_proxy(stack, logs, f"proxy-{workers}", port, *backends,
                    workers=workers, build_dir=BENCH_BUILD)
        for _ in backends:
            require(request(port, ADD_PATH)[0] == 200, "API warmup failed")

    print(f"Loopback TCP | {REQUESTS} GETs per batch | {ROUNDS} rounds "
          f"| {BACKEND_DELAY * 1000:.0f} ms delay per backend request", flush=True)
    print("Clients  Workers   Requests/s     p50 ms     p95 ms", flush=True)
    for clients in CLIENT_COUNTS:
        samples = {workers: [] for workers in WORKER_COUNTS}
        for round_index in range(ROUNDS):
            order = WORKER_COUNTS if round_index % 2 == 0 else WORKER_COUNTS[::-1]
            for workers in order:
                row = timed_batch(front_ports[workers], clients, backends)
                samples[workers].append(row)
        for workers in WORKER_COUNTS:
            throughput, p50, p95 = map(statistics.median, zip(*samples[workers]))
            print(f"{clients:7d} {workers:8d} {throughput:12.2f} {p50:10.2f} {p95:10.2f}",
                  flush=True)


def main():
    build_proxy(BENCH_BUILD, "Release")
    with tempfile.TemporaryDirectory(prefix="cpp-proxy-benchmark-") as temp:
        logs = Path(temp)
        try:
            with ExitStack() as stack:
                run_benchmark(stack, logs)
        except Exception:
            print_logs(logs)
            raise


if __name__ == "__main__":
    try:
        main()
    except (RuntimeError, OSError, subprocess.SubprocessError, ValueError, KeyError) as exc:
        sys.exit(f"FAIL  {exc}")
