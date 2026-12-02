# cpp-proxy v2 Architecture Specification

## Goals
Transform `cpp-proxy` into a high-concurrency, multi-user, multi-API-key DeepSeek reverse proxy backend (Linux C++17), while preserving 100% backward compatibility with existing CLI flags, environment variables, Prometheus metrics, and `tests/verify.py`.

## Design Principles
1. **Zero blocking on the hot path**: Multi-reactor (`SO_REUSEPORT`, one `epoll` + `timerfd` + `eventfd` + `CURLM` per worker thread). Never block a reactor thread on network I/O, disk I/O, or DB writes.
2. **HTTP/2 & connection reuse**: Use `libcurl` multi_socket API (`curl_multi_socket_action`) with `CURL_HTTP_VERSION_2TLS` (gracefully falls back to HTTP/1.1 for mock/TLS tunnels without ALPN h2).
3. **DeepSeek Prompt Cache affinity**: Route each user's requests to a preferred sticky key via consistent hashing when healthy and under concurrency limit; spill over to least-in-flight healthy keys when busy or cooling down.
4. **Safe pre-first-byte failover**: Retry on another healthy key ONLY when `!response_started` (0 bytes written to client) upon 429, 401, 402, 5xx, or upstream connect/timeout failure. Never retry after sending bytes to client.
5. **Client backpressure & fast cancellation**: Non-blocking per-connection send buffer with `EPOLLOUT` + `CURL_WRITEFUNC_PAUSE`/`CURLPAUSE_CONT` high/low watermarks. Abort upstream immediately on `EPOLLERR | EPOLLHUP`, while preserving write half-close (`SHUT_WR` -> `EPOLLRDHUP` alone must NOT abort).
6. **Clean separation of Data Plane & Control Plane**:
   - Data Plane: `/v1/chat/completions`, `/chat/completions`, `/v1/models`, plus legacy `/proxy/...`, `/health`, `/backend-check`, `/metrics`.
   - Control Plane: `/admin/keys`, `/admin/users`, `/admin/stats`, `/admin/logs` (JSON REST API, Admin Bearer Token auth, CORS support).

## Module Layout (`src/`)
- `unique_fd.hpp` — RAII file descriptor wrapper
- `net.hpp` / `net.cpp` — Socket utilities (`set_nonblocking`, `create_reuseport_listener`, non-blocking `connect`)
- `config.hpp` / `config.cpp` — Unified config loader (CLI args + env vars + JSON `--config` / `CPP_PROXY_CONFIG`)
- `http.hpp` / `http.cpp` — Incremental HTTP/1.1 request parser (Content-Length, Transfer-Encoding: chunked, Expect: 100-continue, Keep-Alive, CORS) + response serializer
- `metrics.hpp` / `metrics.cpp` — Lock-free/sharded Prometheus metrics (all legacy names preserved + new per-key, per-user, retry, latency bucket metrics)
- `logger.hpp` / `logger.cpp` — Thread-safe structured logger with request IDs (no `std::endl` lock contention on hot path)
- `crypto.hpp` / `crypto.cpp` — Self-contained SHA-256 + CSPRNG token generator
- `key_pool.hpp` / `key_pool.cpp` — Upstream API Key pool, sticky + least-in-flight scheduler, health/cooldown state machine
- `auth.hpp` / `auth.cpp` — Multi-user virtual key auth (SHA-256), per-user concurrency/RPM/model whitelist/token quota, Admin auth
- `usage.hpp` / `usage.cpp` — Non-streaming JSON + incremental SSE `usage` parser (prompt, completion, cache hit/miss tokens) + `stream_options.include_usage` injector
- `storage.hpp` / `storage.cpp` — SQLite WAL persistence + async background batch writer
- `admin.hpp` / `admin.cpp` — Control plane JSON REST API handlers
- `reactor.hpp` / `reactor.cpp` — Multi-reactor epoll + timerfd + eventfd + `curl_multi_socket_action` engine
- `main.cpp` — Process bootstrap, signal handling (`sigwait` -> `eventfd` graceful drain)

## Milestones
- **M1**: Multi-Reactor `epoll` + `curl_multi_socket_action`, incremental HTTP/1.1 parser (`Expect: 100-continue`, chunked request body, configurable max body default 4 MiB, `SO_REUSEADDR`/`SO_REUSEPORT`, HTTP/2 TLS, split connect/idle/total timeouts, `/v1/models`, CORS, non-blocking `/proxy/...`, structured logging, lock-free metrics).
- **M2**: `config` JSON file + `KeyPool` (multi-key/multi-upstream, weights, max concurrency, sticky + least-in-flight scheduling, pre-first-byte retry & 429/401/402/5xx cooldown circuit breaker).
- **M3**: `crypto` + `auth` (virtual keys, concurrency/RPM/model/quota limits) + `usage` (JSON + SSE token extraction & `include_usage` injection) + `storage` (SQLite WAL + async batch writer).
- **M4**: `admin` REST API (`/admin/keys`, `/admin/users`, `/admin/stats`, `/admin/logs`), runtime hot-reload, enhanced Prometheus metrics, full integration & high-concurrency SSE tests.
