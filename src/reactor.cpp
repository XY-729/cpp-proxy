#include "reactor.hpp"

#include "crypto.hpp"
#include "http.hpp"
#include "logger.hpp"
#include "net.hpp"
#include "usage.hpp"

#include <curl/curl.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/timerfd.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace cpp_proxy {
namespace {

using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;
using Json = nlohmann::json;

constexpr std::size_t kHighWater = 256 * 1024;
constexpr std::size_t kLowWater = 64 * 1024;
constexpr auto kIdleTimeout = 30s;
constexpr std::string_view kPlain = "text/plain; charset=utf-8";
constexpr std::string_view kJson = "application/json";

bool would_block() { return errno == EAGAIN || errno == EWOULDBLOCK; }

void drain_counter(int fd) {
    std::uint64_t value;
    while (::read(fd, &value, sizeof(value)) < 0 && errno == EINTR) {
    }
}

std::string_view media_type(std::string_view value) {
    value = value.substr(0, value.find(';'));
    const auto end = value.find_last_not_of(" \t");
    return end == std::string_view::npos ? std::string_view{} : value.substr(0, end + 1);
}

bool equals_ci(std::string_view lhs, std::string_view rhs) {
    return lhs.size() == rhs.size() &&
           std::equal(lhs.begin(), lhs.end(), rhs.begin(), [](char a, char b) {
               if (a >= 'A' && a <= 'Z') {
                   a = static_cast<char>(a + ('a' - 'A'));
               }
               return a == b;
           });
}

int retry_after_seconds(std::string_view value) {
    const auto start = value.find_first_not_of(" \t\r\n");
    if (start == std::string_view::npos) {
        return 0;
    }
    const auto end = value.find_last_not_of(" \t\r\n");
    value = value.substr(start, end - start + 1);
    int seconds = 0;
    const auto result = std::from_chars(value.data(), value.data() + value.size(), seconds);
    if (result.ec == std::errc{} && result.ptr == value.data() + value.size()) {
        return std::max(0, seconds);
    }
    const auto date = curl_getdate(std::string(value).c_str(), nullptr);
    if (date == -1) {
        return 0;
    }
    const double delta = std::difftime(date, std::time(nullptr));
    return static_cast<int>(std::clamp(delta, 0.0,
                                      static_cast<double>(std::numeric_limits<int>::max())));
}

bool retryable_status(long status) {
    return status == 429 || status == 401 || status == 402 || status >= 500;
}

UpstreamOutcome http_outcome(int status) {
    switch (status / 100) {
        case 2: return UpstreamOutcome::success;
        case 4: return UpstreamOutcome::upstream_4xx;
        case 5: return UpstreamOutcome::upstream_5xx;
        default: return UpstreamOutcome::upstream_other;
    }
}

const char* outcome_name(UpstreamOutcome outcome) {
    switch (outcome) {
        case UpstreamOutcome::success: return "success";
        case UpstreamOutcome::upstream_4xx: return "upstream_4xx";
        case UpstreamOutcome::upstream_5xx: return "upstream_5xx";
        case UpstreamOutcome::upstream_other: return "upstream_other";
        case UpstreamOutcome::gateway_error: return "gateway_error";
        case UpstreamOutcome::timeout: return "timeout";
        case UpstreamOutcome::interrupted: return "interrupted";
        case UpstreamOutcome::downstream_error: return "downstream_error";
        case UpstreamOutcome::count: break;
    }
    return "unknown";
}

}  // namespace

struct Reactor::Impl {
    enum class State { reading_headers, reading_body, backend, upstream, responding };
    enum class BackendRoute { proxy, mock_chat, check };
    enum class BackendState { connecting, sending, reading };

    struct ClientConn {
        ClientConn(Impl& reactor, UniqueFd socket, Metrics& metrics, const ProxyConfig& config)
            : reactor(reactor), fd(std::move(socket)), metrics(metrics),
              parser(config.max_header_bytes, config.max_body_bytes),
              deadline(Clock::now() + std::chrono::milliseconds(config.header_timeout_ms)) {
            metrics.connections_total.fetch_add(1, std::memory_order_relaxed);
            metrics.active_connections.fetch_add(1, std::memory_order_relaxed);
        }

        ~ClientConn() {
            if (in_flight_counted) {
                metrics.deepseek_in_flight.fetch_sub(1, std::memory_order_relaxed);
            }
            metrics.active_connections.fetch_sub(1, std::memory_order_relaxed);
        }

        bool reading_request() const {
            return state == State::reading_headers || state == State::reading_body;
        }

        std::size_t pending_write() const { return write_buf.size() - write_offset; }
        bool upstream_has_body() const {
            return upstream_status != 204 && upstream_status != 205 && upstream_status != 304;
        }

        Impl& reactor;
        UniqueFd fd;
        Metrics& metrics;
        HttpRequestParser parser;
        State state = State::reading_headers;
        Clock::time_point deadline;
        Clock::time_point write_deadline;
        bool idle_keepalive = false;
        bool request_bytes_seen = false;
        bool keep_alive = false;
        bool client_read_eof = false;
        std::string request_prefix;
        std::string write_buf;
        std::size_t write_offset = 0;
        std::uint32_t interest = EPOLLIN | EPOLLRDHUP;

        UniqueFd backend_fd;
        BackendRoute backend_route = BackendRoute::proxy;
        BackendState backend_state = BackendState::connecting;
        std::size_t next_backend = 0;
        std::size_t backends_remaining = 0;
        std::string backend_target;
        std::string backend_request;
        std::size_t backend_write_offset = 0;
        bool backend_response_started = false;
        bool backend_paused = false;

        CURL* curl_easy = nullptr;
        curl_slist* curl_headers = nullptr;
        std::optional<UserLease> user_lease;
        std::optional<KeyLease> key_lease;
        std::optional<KeyLease> pending_retry_lease;
        std::vector<std::string> tried_key_ids;
        std::string user_id;
        std::string request_id;
        std::string model;
        std::string upstream_body;
        std::string json_capture;
        SseUsageExtractor sse_usage;
        Clock::time_point upstream_started_at;
        std::optional<Clock::time_point> first_byte_at;
        int upstream_attempts = 0;
        int upstream_status = 0;
        int retry_after_s = 0;
        int pending_retry_status = 0;
        bool final_headers_seen = false;
        bool retry_requested = false;
        bool upstream_response_started = false;
        bool upstream_paused = false;
        bool downstream_error = false;
        bool in_flight_counted = false;
        bool requested_stream = false;
        bool response_sse = false;
        bool response_json = false;
    };

    Impl(unsigned worker_id, GatewayContext& ctx)
        : worker_id(worker_id), ctx(ctx), config(ctx.config),
          cors(cors_headers(config.cors_allow_origin)),
          backend_timeout(config.backend_read_timeout_ms) {}

    ~Impl() {
        for (auto& entry : clients) {
            cleanup_easy(*entry.second);
        }
        if (multi != nullptr) {
            curl_multi_cleanup(multi);
        }
    }

    bool init() {
        epoll_fd = UniqueFd(::epoll_create1(EPOLL_CLOEXEC));
        listen_fd = create_listen_socket(config.listen_host, config.listen_port, true);
        wakeup_fd = UniqueFd(::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC));
        curl_timer_fd = UniqueFd(::timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC));
        tick_timer_fd = UniqueFd(::timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC));

        if (epoll_fd.get() < 0 ||
            !watch(listen_fd.get(), EPOLL_CTL_ADD, EPOLLIN) ||
            !watch(wakeup_fd.get(), EPOLL_CTL_ADD, EPOLLIN) ||
            !watch(curl_timer_fd.get(), EPOLL_CTL_ADD, EPOLLIN) ||
            !watch(tick_timer_fd.get(), EPOLL_CTL_ADD, EPOLLIN)) {
            return false;
        }

        itimerspec tick{};
        tick.it_value.tv_nsec = 100'000'000;
        tick.it_interval = tick.it_value;
        if (::timerfd_settime(tick_timer_fd.get(), 0, &tick, nullptr) < 0) {
            return false;
        }

        if (config.deepseek_enabled) {
            multi = curl_multi_init();
            return multi != nullptr &&
                   curl_multi_setopt(multi, CURLMOPT_SOCKETFUNCTION, &socket_callback) == CURLM_OK &&
                   curl_multi_setopt(multi, CURLMOPT_SOCKETDATA, this) == CURLM_OK &&
                   curl_multi_setopt(multi, CURLMOPT_TIMERFUNCTION, &timer_callback) == CURLM_OK &&
                   curl_multi_setopt(multi, CURLMOPT_TIMERDATA, this) == CURLM_OK;
        }
        return true;
    }

    bool watch(int fd, int op, std::uint32_t events) {
        const auto it = registrations.find(fd);
        // The registration identity prevents a queued event from hitting a reused fd.
        const auto id = op == EPOLL_CTL_MOD && it != registrations.end()
            ? it->second
            : (static_cast<std::uint64_t>(++generation) << 32) | static_cast<std::uint32_t>(fd);
        epoll_event ev{};
        ev.events = events;
        ev.data.u64 = id;
        if (::epoll_ctl(epoll_fd.get(), op, fd, &ev) < 0) {
            return false;
        }
        registrations[fd] = id;
        return true;
    }

    void unwatch(int fd) {
        registrations.erase(fd);
        if (::epoll_ctl(epoll_fd.get(), EPOLL_CTL_DEL, fd, nullptr) < 0 &&
            errno != EBADF && errno != ENOENT) {
            Logger::log(LogLevel::warn, "epoll_remove_failed", {{"worker_id", worker_id}, {"fd", fd}});
        }
    }

    bool stopping() const {
        return listener_closed || ctx.stopping.load(std::memory_order_acquire);
    }

    void notify_stop() {
        if (wakeup_fd.get() < 0) {
            return;
        }
        const std::uint64_t one = 1;
        while (::write(wakeup_fd.get(), &one, sizeof(one)) < 0 && errno == EINTR) {
        }
    }

    void begin_shutdown() {
        if (listener_closed) {
            return;
        }
        listener_closed = true;
        unwatch(listen_fd.get());
        listen_fd = UniqueFd{};
        for (auto it = clients.begin(); it != clients.end();) {
            const ClientConn& conn = *it->second;
            const int fd = (it++)->first;
            if (conn.state == State::reading_headers && !conn.request_bytes_seen) {
                close_client(fd);
            }
        }
    }

    void accept_clients() {
        while (!stopping()) {
            UniqueFd socket(::accept4(listen_fd.get(), nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC));
            const int fd = socket.get();
            if (fd < 0) {
                if (errno == EINTR || errno == ECONNABORTED) {
                    continue;
                }
                return;
            }
            set_tcp_nodelay(fd);
            auto conn = std::make_unique<ClientConn>(*this, std::move(socket), ctx.metrics, config);
            if (watch(fd, EPOLL_CTL_ADD, conn->interest)) {
                clients.emplace(fd, std::move(conn));
            }
        }
    }

    bool update_client_interest(ClientConn& conn) {
        std::uint32_t interest = conn.pending_write() != 0 ? static_cast<std::uint32_t>(EPOLLOUT) : 0U;
        const bool relaying = conn.state == State::upstream ||
                              (conn.state == State::backend && conn.backend_route != BackendRoute::check);
        if (!conn.client_read_eof && (conn.reading_request() || relaying)) {
            interest |= EPOLLIN | EPOLLRDHUP;
        }
        if (interest == conn.interest) {
            return true;
        }
        if (!watch(conn.fd.get(), EPOLL_CTL_MOD, interest)) {
            return false;
        }
        conn.interest = interest;
        return true;
    }

    void append_write(ClientConn& conn, std::string_view data) {
        if (conn.pending_write() == 0) {
            conn.write_deadline = Clock::now() + kIdleTimeout;
        } else if (conn.write_offset >= kLowWater) {
            conn.write_buf.erase(0, conn.write_offset);
            conn.write_offset = 0;
        }
        conn.write_buf.append(data);
    }

    bool flush_client_write(ClientConn& conn) {
        while (conn.pending_write() != 0) {
            const auto n = ::send(conn.fd.get(), conn.write_buf.data() + conn.write_offset,
                                  conn.pending_write(), MSG_NOSIGNAL);
            if (n > 0) {
                conn.write_offset += static_cast<std::size_t>(n);
                conn.write_deadline = Clock::now() + kIdleTimeout;
            } else if (n < 0 && errno == EINTR) {
                continue;
            } else if (n < 0 && would_block()) {
                break;
            } else {
                return false;
            }
        }
        if (conn.pending_write() == 0) {
            conn.write_buf.clear();
            conn.write_offset = 0;
        }
        return update_client_interest(conn);
    }

    void close_client(int fd) {
        const auto it = clients.find(fd);
        if (it == clients.end()) {
            return;
        }
        ClientConn& conn = *it->second;
        if (conn.in_flight_counted) {
            finish_upstream(conn, UpstreamOutcome::downstream_error, conn.upstream_status);
        }
        cleanup_easy(conn);
        close_backend(conn);
        unwatch(fd);
        clients.erase(it);
    }

    bool reply(ClientConn& conn, int status, std::string_view type, std::string_view body,
               std::string_view extra = {}) {
        conn.keep_alive = conn.keep_alive && !conn.client_read_eof && !stopping();
        append_write(conn, build_http_response(status, type, body, conn.keep_alive,
                                                cors + std::string(extra),
                                                conn.parser.request().method == "HEAD"));
        conn.state = State::responding;
        return update_client_interest(conn);
    }

    bool json_error(ClientConn& conn, int status, std::string_view message) {
        const Json body = {{"error", {{"message", message}}}};
        return reply(conn, status, kJson, body.dump());
    }

    bool response_drained(ClientConn& conn) {
        if (!conn.keep_alive || conn.client_read_eof || stopping()) {
            return false;
        }
        auto leftover = conn.parser.take_leftover();
        conn.parser.reset();
        conn.request_prefix.clear();
        conn.state = State::reading_headers;
        conn.keep_alive = false;
        conn.request_bytes_seen = false;
        conn.idle_keepalive = true;
        conn.deadline = Clock::now() + kIdleTimeout;
        return (leftover.empty() || feed_request(conn, leftover)) && update_client_interest(conn);
    }

    // Normalize the asterisk form for the shared parser, which accepts origin-form targets.
    ParseStatus parse_request(ClientConn& conn, std::string_view data, bool& send_continue) {
        constexpr std::string_view asterisk_line = "OPTIONS * ";
        if (conn.state != State::reading_headers ||
            (conn.request_bytes_seen && conn.request_prefix.empty())) {
            return conn.parser.feed(data, send_continue);
        }
        const auto take = std::min(data.size(), asterisk_line.size() - conn.request_prefix.size());
        conn.request_prefix.append(data.substr(0, take));
        const auto prefix = std::string_view(conn.request_prefix);
        if (asterisk_line.substr(0, prefix.size()) == prefix) {
            if (prefix.size() < asterisk_line.size()) {
                return ParseStatus::need_headers;
            }
            conn.request_prefix[8] = '/';
        }
        conn.request_prefix.append(data.substr(take));
        const auto result = conn.parser.feed(conn.request_prefix, send_continue);
        conn.request_prefix.clear();
        return result;
    }

    bool feed_request(ClientConn& conn, std::string_view data) {
        if (conn.idle_keepalive) {
            conn.idle_keepalive = false;
            conn.deadline = Clock::now() + std::chrono::milliseconds(config.header_timeout_ms);
        }
        bool send_continue = false;
        const auto status = parse_request(conn, data, send_continue);
        conn.request_bytes_seen = true;
        if (status == ParseStatus::error) {
            return reply(conn, conn.parser.error_status(), kPlain, conn.parser.error_reason() + "\n");
        }
        if (send_continue) {
            append_write(conn, "HTTP/1.1 100 Continue\r\n\r\n");
            if (!flush_client_write(conn)) {
                return false;
            }
        }
        if (status == ParseStatus::need_body && conn.state == State::reading_headers) {
            conn.state = State::reading_body;
            conn.deadline = Clock::now() + std::chrono::milliseconds(config.body_timeout_ms);
        }
        if (status == ParseStatus::complete) {
            return route(conn);
        }
        return true;
    }

    bool read_request(ClientConn& conn) {
        std::array<char, 16384> buf;
        while (conn.reading_request()) {
            const auto n = ::recv(conn.fd.get(), buf.data(), buf.size(), 0);
            if (n > 0) {
                if (!feed_request(conn, {buf.data(), static_cast<std::size_t>(n)})) {
                    return false;
                }
            } else if (n == 0) {
                conn.client_read_eof = true;
                return conn.request_bytes_seen &&
                       reply(conn, 400, kPlain, "invalid or incomplete request\n");
            } else if (errno != EINTR) {
                return would_block();
            }
        }
        return true;
    }

    bool read_relay_client(ClientConn& conn) {
        char discard[4096];
        const auto n = ::recv(conn.fd.get(), discard, sizeof(discard), MSG_DONTWAIT);
        if (n == 0) {
            conn.client_read_eof = true;
            return update_client_interest(conn);
        }
        return n > 0 || would_block() || errno == EINTR;
    }

    bool route(ClientConn& conn) {
        const auto& req = conn.parser.request();
        conn.keep_alive = req.keep_alive;
        if (std::any_of(req.target.begin(), req.target.end(), [](unsigned char ch) {
                return ch < 0x21 || ch == 0x7f;
            })) {
            conn.keep_alive = false;
            return reply(conn, 400, kPlain, "bad request\n");
        }
        if (req.method == "OPTIONS") {
            return reply(conn, 204, {}, {});
        }
        if (req.path == "/admin" || req.path.compare(0, 7, "/admin/") == 0) {
            const auto resp = ctx.admin.handle(req.method, req.target, req.authorization, req.body);
            return reply(conn, resp.status, resp.content_type, resp.body);
        }
        if (req.path == "/v1/chat/completions" || req.path == "/chat/completions") {
            return route_chat(conn, req);
        }
        if (req.method != "GET" && req.method != "HEAD") {
            return reply(conn, 405, kPlain, "use GET or HEAD\n", "Allow: GET, HEAD\r\n");
        }
        if (req.path == "/v1/models") {
            Json models = Json::array();
            for (const auto& model : config.models) {
                models.push_back({{"id", model}, {"object", "model"}, {"owned_by", "deepseek"}});
            }
            const Json body = {{"object", "list"}, {"data", std::move(models)}};
            return reply(conn, 200, kJson, body.dump());
        }
        if (req.path == "/ui") {
            return reply(conn, 302, kPlain, "", "Location: /ui/\r\n");
        }
        if (req.path.compare(0, 4, "/ui/") == 0) {
            return serve_ui_static(conn, req.path.substr(4));
        }
        if (req.path == "/") {
            return reply(conn, 200, kPlain, "hello from cpp-proxy\n");
        }
        if (req.path == "/health") {
            return reply(conn, 200, kPlain, "ok\n");
        }
        if (req.path == "/metrics") {
            return reply(conn, 200, "text/plain; version=0.0.4; charset=utf-8",
                         ctx.metrics.render_prometheus(config.deepseek_enabled));
        }
        if (req.path == "/backend-check") {
            return start_backend(conn, BackendRoute::check, {});
        }
        if (req.path == "/proxy" || req.path.compare(0, 7, "/proxy/") == 0) {
            std::string target = req.target.substr(6);
            if (target.empty() || target.front() == '?') {
                target.insert(target.begin(), '/');
            }
            return start_backend(conn, BackendRoute::proxy, std::move(target));
        }
        return reply(conn, 404, kPlain, "not found\n");
    }

    bool serve_ui_static(ClientConn& conn, std::string_view rel_path) {
        if (config.ui_dir.empty()) {
            return reply(conn, 404, kPlain, "dashboard ui disabled\n");
        }
        std::string rel = rel_path.empty() ? "index.html" : std::string(rel_path);
        if (rel.find("..") != std::string::npos || rel.find('\\') != std::string::npos ||
            rel.find('\0') != std::string::npos) {
            return reply(conn, 400, kPlain, "invalid path\n");
        }
        std::error_code ec;
        const std::filesystem::path root = std::filesystem::weakly_canonical(config.ui_dir, ec);
        if (ec || !std::filesystem::is_directory(root, ec)) {
            return reply(conn, 404, kPlain, "dashboard ui not built (missing ui_dir)\n");
        }
        std::filesystem::path target = std::filesystem::weakly_canonical(root / rel, ec);
        const std::string root_str = root.string();
        const std::string target_str = target.string();
        const bool inside_root =
            target_str == root_str ||
            (target_str.size() > root_str.size() &&
             target_str.compare(0, root_str.size(), root_str) == 0 &&
             target_str[root_str.size()] == '/');
        if (ec || !inside_root) {
            return reply(conn, 403, kPlain, "forbidden\n");
        }
        if (!std::filesystem::is_regular_file(target, ec)) {
            // SPA fallback for client-side routes without file extensions
            if (rel.find('.') == std::string::npos) {
                target = root / "index.html";
            }
            if (!std::filesystem::is_regular_file(target, ec)) {
                return reply(conn, 404, kPlain, "not found\n");
            }
        }
        const auto fsize = std::filesystem::file_size(target, ec);
        if (ec || fsize > 8 * 1024 * 1024) {
            return reply(conn, 404, kPlain, "file unavailable\n");
        }
        std::ifstream in(target, std::ios::binary);
        if (!in.is_open()) {
            return reply(conn, 404, kPlain, "not found\n");
        }
        std::string content(static_cast<std::size_t>(fsize), '\0');
        if (fsize > 0 && !in.read(content.data(), static_cast<std::streamsize>(fsize))) {
            return reply(conn, 500, kPlain, "read error\n");
        }
        const std::string ext = target.extension().string();
        std::string_view mime = "application/octet-stream";
        if (ext == ".html") mime = "text/html; charset=utf-8";
        else if (ext == ".js" || ext == ".mjs") mime = "application/javascript; charset=utf-8";
        else if (ext == ".css") mime = "text/css; charset=utf-8";
        else if (ext == ".svg") mime = "image/svg+xml";
        else if (ext == ".json") mime = "application/json; charset=utf-8";
        else if (ext == ".png") mime = "image/png";
        else if (ext == ".ico") mime = "image/x-icon";
        else if (ext == ".woff2") mime = "font/woff2";
        const std::string extra =
            ext == ".html" ? "Cache-Control: no-cache\r\n" : "Cache-Control: public, max-age=3600\r\n";
        return reply(conn, 200, mime, content, extra);
    }

    bool route_chat(ClientConn& conn, const HttpRequest& req) {
        if (req.method != "POST") {
            return reply(conn, 405, kPlain, "use POST\n", "Allow: POST\r\n");
        }
        if (!req.has_content_length && !req.is_chunked) {
            return reply(conn, 411, kPlain, "content length required\n");
        }
        if (req.body.empty()) {
            return reply(conn, 400, kPlain, "invalid or incomplete chat request\n");
        }
        if (req.content_type != kJson) {
            return reply(conn, 415, kPlain, "use application/json\n");
        }
        auto body = inspect_and_prepare_chat_body(req.body, config.inject_stream_usage &&
                                                           config.deepseek_enabled);
        if (!config.deepseek_enabled) {
            return start_backend(conn, BackendRoute::mock_chat, "/chat/completions");
        }
        auto decision = ctx.auth.authorize(req.authorization, body.model);
        if (decision.error != AuthError::ok) {
            ctx.metrics.auth_rejected_total.fetch_add(1, std::memory_order_relaxed);
            const int status = decision.http_status();
            if (status == 429) {
                ctx.metrics.rate_limited_total.fetch_add(1, std::memory_order_relaxed);
            }
            return json_error(conn, status, decision.message);
        }
        conn.user_lease = std::move(decision.lease);
        conn.user_id = conn.user_lease ? conn.user_lease->user_id : std::string{};
        conn.key_lease = ctx.key_pool.acquire(conn.user_id, conn.tried_key_ids);
        if (!conn.key_lease) {
            conn.user_lease.reset();
            return json_error(conn, 503, "No healthy upstream API keys available");
        }

        conn.upstream_body = body.rewritten_body.empty() ? std::move(conn.parser.mutable_request().body)
                                                         : std::move(body.rewritten_body);
        conn.model = std::move(body.model);
        conn.requested_stream = body.is_stream;
        conn.request_id = generate_request_id();
        conn.upstream_started_at = Clock::now();
        conn.keep_alive = false;
        conn.state = State::upstream;
        conn.in_flight_counted = true;
        ctx.metrics.deepseek_in_flight.fetch_add(1, std::memory_order_relaxed);
        return start_deepseek_attempt(conn) || gateway_error(conn, false);
    }

    bool start_backend(ClientConn& conn, BackendRoute route, std::string target) {
        conn.backend_route = route;
        conn.backend_target = std::move(target);
        conn.backend_response_started = false;
        conn.next_backend = 0;
        conn.backends_remaining = std::min<std::size_t>(1, config.backends.size());
        if (route == BackendRoute::proxy) {
            const auto ticket = ctx.next_backend_ticket.fetch_add(1, std::memory_order_relaxed);
            conn.backends_remaining = config.backends.size();
            if (conn.backends_remaining != 0) {
                conn.next_backend = ticket % conn.backends_remaining;
            }
        }
        if (route != BackendRoute::check) {
            conn.keep_alive = false;
        }
        return try_backends(conn);
    }

    bool try_backends(ClientConn& conn) {
        while (conn.backends_remaining != 0) {
            const auto& backend = config.backends[conn.next_backend];
            conn.next_backend = (conn.next_backend + 1) % config.backends.size();
            --conn.backends_remaining;
            if (conn.backend_route == BackendRoute::proxy) {
                ctx.metrics.backend_attempts_total.fetch_add(1, std::memory_order_relaxed);
            }

            bool connected = false;
            conn.backend_fd = start_nonblocking_connect(backend.host, backend.port, connected);
            if (conn.backend_fd.get() < 0) {
                continue;
            }
            if (connected && conn.backend_route == BackendRoute::check) {
                return backend_check_reply(conn, true);
            }

            if (conn.backend_route != BackendRoute::check) {
                const auto& req = conn.parser.request();
                conn.backend_request = req.method + " " + conn.backend_target + " HTTP/1.1\r\n";
                conn.backend_request += "Host: " + backend.host + ":" +
                                        std::to_string(backend.port) + "\r\n";
                if (conn.backend_route == BackendRoute::mock_chat) {
                    conn.backend_request += "Content-Type: application/json\r\nContent-Length: " +
                                            std::to_string(req.body.size()) + "\r\n";
                }
                conn.backend_request += "Connection: close\r\n\r\n";
            }

            conn.backend_write_offset = 0;
            conn.backend_state = connected ? BackendState::sending : BackendState::connecting;
            conn.deadline = Clock::now() + backend_timeout;
            const int fd = conn.backend_fd.get();
            if (watch(fd, EPOLL_CTL_ADD, EPOLLOUT | EPOLLRDHUP)) {
                backend_to_client.emplace(fd, conn.fd.get());
                conn.state = State::backend;
                return update_client_interest(conn);
            }
            conn.backend_fd = UniqueFd{};
        }

        if (conn.backend_route == BackendRoute::check) {
            return backend_check_reply(conn, false);
        }
        if (conn.backend_route == BackendRoute::proxy) {
            ctx.metrics.proxy_bad_gateways_total.fetch_add(1, std::memory_order_relaxed);
        }
        return reply(conn, 502, kPlain, "bad gateway\n");
    }

    void close_backend(ClientConn& conn) {
        const int fd = conn.backend_fd.get();
        if (fd >= 0) {
            backend_to_client.erase(fd);
            if (!conn.backend_paused && registrations.count(fd) != 0) {
                unwatch(fd);
            }
            conn.backend_fd = UniqueFd{};
        }
        conn.backend_paused = false;
    }

    bool backend_check_reply(ClientConn& conn, bool connected) {
        close_backend(conn);
        return connected ? reply(conn, 200, kPlain, "backend TCP connection succeeded\n")
                         : reply(conn, 502, kPlain, "cannot connect to backend\n");
    }

    bool backend_finished(ClientConn& conn) {
        close_backend(conn);
        if (!conn.backend_response_started) {
            return try_backends(conn);
        }
        conn.state = State::responding;
        return conn.pending_write() != 0 && update_client_interest(conn);
    }

    bool send_backend_request(ClientConn& conn) {
        const int fd = conn.backend_fd.get();
        const auto& body = conn.parser.request().body;
        const std::size_t header_size = conn.backend_request.size();
        const std::size_t total = header_size +
            (conn.backend_route == BackendRoute::mock_chat ? body.size() : 0);
        while (conn.backend_write_offset < total) {
            const auto offset = conn.backend_write_offset;
            const auto bytes = offset < header_size
                ? std::string_view(conn.backend_request).substr(offset)
                : std::string_view(body).substr(offset - header_size);
            const auto n = ::send(fd, bytes.data(), bytes.size(), MSG_NOSIGNAL);
            if (n > 0) {
                conn.backend_write_offset += static_cast<std::size_t>(n);
                conn.deadline = Clock::now() + backend_timeout;
            } else if (n < 0 && errno == EINTR) {
                continue;
            } else if (n < 0 && would_block()) {
                return true;
            } else {
                return backend_finished(conn);
            }
        }
        conn.backend_request.clear();
        conn.backend_state = BackendState::reading;
        if (!watch(fd, EPOLL_CTL_MOD, EPOLLIN | EPOLLRDHUP)) {
            return backend_finished(conn);
        }
        return true;
    }

    bool handle_backend(ClientConn& conn, std::uint32_t events) {
        const int fd = conn.backend_fd.get();
        if (conn.backend_state == BackendState::connecting) {
            const auto error = get_socket_error(fd);
            if (conn.backend_route == BackendRoute::check) {
                return backend_check_reply(conn, error == 0 && (events & EPOLLOUT));
            }
            if (error != 0) {
                return backend_finished(conn);
            }
            conn.backend_state = BackendState::sending;
        }
        if (conn.backend_state == BackendState::sending) {
            if ((events & EPOLLOUT) == 0) {
                return backend_finished(conn);
            }
            return send_backend_request(conn);
        }

        std::array<char, 16384> buf;
        for (std::size_t budget = kHighWater; budget != 0;) {
            const auto n = ::recv(fd, buf.data(), std::min(buf.size(), budget), 0);
            if (n > 0) {
                const auto size = static_cast<std::size_t>(n);
                budget -= size;
                conn.backend_response_started = true;
                conn.deadline = Clock::now() + backend_timeout;
                append_write(conn, {buf.data(), size});
                if (!flush_client_write(conn)) {
                    return false;
                }
                if (conn.pending_write() >= kHighWater) {
                    unwatch(fd);
                    conn.backend_paused = true;
                    break;
                }
            } else if (n == 0) {
                return backend_finished(conn);
            } else if (errno != EINTR) {
                if (!would_block() || (events & (EPOLLERR | EPOLLHUP | EPOLLRDHUP))) {
                    return backend_finished(conn);
                }
                break;
            }
        }
        return true;
    }

    static int socket_callback(CURL*, curl_socket_t socket, int what, void* userp, void*) {
        auto& self = *static_cast<Impl*>(userp);
        const int fd = socket;
        if (what == CURL_POLL_REMOVE || what == CURL_POLL_NONE) {
            if (self.curl_fds.erase(fd) != 0) {
                self.unwatch(fd);
            }
            return 0;
        }

        std::uint32_t events = 0;
        if (what == CURL_POLL_IN || what == CURL_POLL_INOUT) {
            events |= EPOLLIN;
        }
        if (what == CURL_POLL_OUT || what == CURL_POLL_INOUT) {
            events |= EPOLLOUT;
        }
        const bool registered = self.curl_fds.count(fd) != 0;
        const bool ok = registered
            ? self.watch(fd, EPOLL_CTL_MOD, events) ||
                  (errno == ENOENT && self.watch(fd, EPOLL_CTL_ADD, events))
            : self.watch(fd, EPOLL_CTL_ADD, events) ||
                  (errno == EEXIST && self.watch(fd, EPOLL_CTL_MOD, events));
        if (!ok) {
            return -1;
        }
        self.curl_fds.insert(fd);
        return 0;
    }

    static int timer_callback(CURLM*, long timeout_ms, void* userp) {
        auto& self = *static_cast<Impl*>(userp);
        itimerspec timer{};
        if (timeout_ms == 0) {
            timer.it_value.tv_nsec = 1;
        } else if (timeout_ms > 0) {
            timer.it_value.tv_sec = timeout_ms / 1000;
            timer.it_value.tv_nsec = (timeout_ms % 1000) * 1'000'000L;
        }
        return ::timerfd_settime(self.curl_timer_fd.get(), 0, &timer, nullptr);
    }

    bool can_retry(const ClientConn& conn) const {
        return conn.upstream_attempts <= config.max_upstream_retries && ctx.key_pool.size() > 1;
    }

    // libcurl calls these synchronously on the reactor thread. Client destruction is
    // deferred until curl reports completion or the surrounding event handler returns.
    static std::size_t header_callback(char* data, std::size_t size, std::size_t count, void* userp) {
        auto& conn = *static_cast<ClientConn*>(userp);
        auto& self = conn.reactor;
        const std::string_view line(data, size * count);
        if (conn.final_headers_seen) {
            return line.size();
        }
        if (line == "\r\n") {
            long status = 0;
            curl_easy_getinfo(conn.curl_easy, CURLINFO_RESPONSE_CODE, &status);
            if (status >= 200) {
                conn.final_headers_seen = true;
                conn.upstream_status = static_cast<int>(status);
                if (retryable_status(status) && self.can_retry(conn)) {
                    conn.pending_retry_lease = self.ctx.key_pool.acquire(conn.user_id,
                                                                         conn.tried_key_ids);
                    if (conn.pending_retry_lease) {
                        conn.pending_retry_status = static_cast<int>(status);
                        conn.retry_requested = true;
                        return 0;
                    }
                }
            }
        } else if (line.substr(0, 5) == "HTTP/") {
            conn.retry_after_s = 0;
        } else {
            const auto colon = line.find(':');
            if (colon != std::string_view::npos && equals_ci(line.substr(0, colon), "retry-after")) {
                conn.retry_after_s = retry_after_seconds(line.substr(colon + 1));
            }
        }
        return line.size();
    }

    bool begin_upstream_response(ClientConn& conn) {
        long status = 0;
        if (curl_easy_getinfo(conn.curl_easy, CURLINFO_RESPONSE_CODE, &status) != CURLE_OK ||
            status < 200 || status > 599) {
            return false;
        }

        char* upstream_type = nullptr;
        curl_easy_getinfo(conn.curl_easy, CURLINFO_CONTENT_TYPE, &upstream_type);
        const auto type = upstream_type != nullptr ? media_type(upstream_type) : std::string_view{};
        conn.response_sse = equals_ci(type, "text/event-stream");
        conn.response_json = equals_ci(type, kJson);
        conn.upstream_status = static_cast<int>(status);
        conn.upstream_response_started = true;
        std::string headers = "HTTP/1.1 " + std::to_string(status) + " " +
                              reason_phrase(conn.upstream_status) + "\r\nContent-Type: ";
        if (conn.response_sse) {
            headers += "text/event-stream\r\nCache-Control: no-cache\r\nX-Accel-Buffering: no\r\n";
        } else {
            headers += conn.response_json ? "application/json\r\n" : "application/octet-stream\r\n";
        }
        if (conn.upstream_has_body()) {
            headers += "Transfer-Encoding: chunked\r\n";
        } else if (status == 205) {
            headers += "Content-Length: 0\r\n";
        }
        headers += cors;
        headers += "Connection: close\r\n\r\n";
        append_write(conn, headers);
        return true;
    }

    static std::size_t write_callback(char* data, std::size_t size, std::size_t count, void* userp) {
        auto& conn = *static_cast<ClientConn*>(userp);
        auto& self = conn.reactor;
        const std::size_t length = size * count;
        if (length == 0) {
            return 0;
        }
        if (conn.upstream_response_started && conn.pending_write() >= kHighWater) {
            conn.upstream_paused = true;
            return CURL_WRITEFUNC_PAUSE;
        }
        if (!conn.first_byte_at) {
            conn.first_byte_at = Clock::now();
            if (!self.begin_upstream_response(conn)) {
                return 0;
            }
        }
        if (!conn.upstream_has_body()) {
            return length;
        }

        if (conn.response_sse) {
            conn.sse_usage.feed({data, length});
        } else if (conn.response_json) {
            conn.json_capture.append(data, std::min(length, kHighWater - conn.json_capture.size()));
        }
        char chunk_header[2 * sizeof(std::size_t) + 3];
        const auto header_length = std::snprintf(chunk_header, sizeof(chunk_header), "%zx\r\n", length);
        self.append_write(conn, {chunk_header, static_cast<std::size_t>(header_length)});
        self.append_write(conn, {data, length});
        self.append_write(conn, "\r\n");
        if (!self.flush_client_write(conn)) {
            conn.downstream_error = true;
            return 0;
        }
        return length;
    }

    bool start_deepseek_attempt(ClientConn& conn) {
        ++conn.upstream_attempts;
        conn.tried_key_ids.push_back(conn.key_lease->key_id);
        conn.retry_requested = false;
        conn.final_headers_seen = false;
        conn.pending_retry_status = 0;
        conn.retry_after_s = 0;
        conn.upstream_status = 0;
        conn.first_byte_at.reset();
        conn.curl_easy = curl_easy_init();
        if (conn.curl_easy == nullptr) {
            return false;
        }
        const auto add_header = [&conn](const char* value) {
            auto* headers = curl_slist_append(conn.curl_headers, value);
            if (headers == nullptr) {
                return false;
            }
            conn.curl_headers = headers;
            return true;
        };
        const auto authorization = "Authorization: Bearer " + conn.key_lease->api_key;
        const auto set = [&conn](CURLoption option, auto value) {
            return curl_easy_setopt(conn.curl_easy, option, value) == CURLE_OK;
        };
        const auto version = curl_easy_setopt(conn.curl_easy, CURLOPT_HTTP_VERSION,
                                              static_cast<long>(CURL_HTTP_VERSION_2TLS));
        if (!add_header("Content-Type: application/json") || !add_header(authorization.c_str()) ||
            !add_header("Expect:") ||
            (version != CURLE_OK &&
             (version != CURLE_UNSUPPORTED_PROTOCOL ||
              !set(CURLOPT_HTTP_VERSION, static_cast<long>(CURL_HTTP_VERSION_1_1)))) ||
            !set(CURLOPT_URL, conn.key_lease->base_url.c_str()) ||
            !set(CURLOPT_FOLLOWLOCATION, 0L) ||
            !set(CURLOPT_SSL_VERIFYPEER, 1L) || !set(CURLOPT_SSL_VERIFYHOST, 2L) ||
            (!config.ca_bundle.empty() && !set(CURLOPT_CAINFO, config.ca_bundle.c_str())) ||
            !set(CURLOPT_HTTPHEADER, conn.curl_headers) ||
            !set(CURLOPT_POSTFIELDS, conn.upstream_body.data()) ||
            !set(CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(conn.upstream_body.size())) ||
            !set(CURLOPT_ACCEPT_ENCODING, "") || !set(CURLOPT_NOSIGNAL, 1L) ||
            !set(CURLOPT_CONNECTTIMEOUT_MS, static_cast<long>(config.upstream_connect_timeout_ms)) ||
            !set(CURLOPT_LOW_SPEED_LIMIT, 1L) ||
            !set(CURLOPT_LOW_SPEED_TIME, static_cast<long>(config.upstream_idle_timeout_s)) ||
            !set(CURLOPT_TIMEOUT, static_cast<long>(config.upstream_total_timeout_s)) ||
            !set(CURLOPT_SUPPRESS_CONNECT_HEADERS, 1L) ||
            !set(CURLOPT_HEADERFUNCTION, &header_callback) || !set(CURLOPT_HEADERDATA, &conn) ||
            !set(CURLOPT_WRITEFUNCTION, &write_callback) || !set(CURLOPT_WRITEDATA, &conn) ||
            curl_multi_add_handle(multi, conn.curl_easy) != CURLM_OK) {
            cleanup_easy(conn);
            return false;
        }
        easy_to_client.emplace(conn.curl_easy, conn.fd.get());
        return update_client_interest(conn);
    }

    void cleanup_easy(ClientConn& conn) {
        if (conn.curl_easy != nullptr) {
            CURL* easy = conn.curl_easy;
            if (easy_to_client.erase(easy) != 0) {
                curl_multi_remove_handle(multi, easy);
            }
            curl_easy_cleanup(easy);
            conn.curl_easy = nullptr;
        }
        curl_slist_free_all(conn.curl_headers);
        conn.curl_headers = nullptr;
        conn.upstream_paused = false;
    }

    void finish_upstream(ClientConn& conn, UpstreamOutcome outcome, int status) {
        const auto elapsed = [&conn](Clock::time_point at) {
            return std::chrono::duration_cast<std::chrono::microseconds>(at - conn.upstream_started_at)
                .count();
        };
        const auto duration_us = elapsed(Clock::now());
        const auto first_byte_us = conn.first_byte_at
            ? std::optional<std::uint64_t>(elapsed(*conn.first_byte_at)) : std::nullopt;
        ctx.metrics.observe_deepseek(outcome, static_cast<std::uint64_t>(duration_us), first_byte_us);

        TokenUsage tokens;
        if (conn.response_sse) {
            conn.sse_usage.finish();
            tokens = conn.sse_usage.usage();
        } else if (conn.response_json) {
            tokens = extract_usage_from_json(conn.json_capture);
        }
        ctx.metrics.observe_tokens(tokens.prompt_tokens, tokens.completion_tokens, tokens.cache_hit_tokens);
        ctx.auth.record_tokens(conn.user_id, tokens.total_tokens);

        UsageLogEntry log;
        log.ts = std::chrono::duration_cast<std::chrono::seconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
        log.request_id = conn.request_id;
        log.user_id = conn.user_id;
        log.key_id = conn.key_lease ? conn.key_lease->key_id : std::string{};
        log.model = conn.model;
        log.outcome = outcome_name(outcome);
        log.stream = conn.requested_stream || conn.response_sse;
        log.status = status;
        log.prompt_tokens = tokens.prompt_tokens;
        log.completion_tokens = tokens.completion_tokens;
        log.cache_hit_tokens = tokens.cache_hit_tokens;
        log.cache_miss_tokens = tokens.cache_miss_tokens;
        log.total_tokens = tokens.total_tokens;
        log.ttft_ms = static_cast<std::int64_t>(first_byte_us.value_or(0) / 1000);
        log.duration_ms = duration_us / 1000;

        conn.user_lease.reset();
        conn.key_lease.reset();
        conn.pending_retry_lease.reset();
        conn.in_flight_counted = false;
        ctx.metrics.deepseek_in_flight.fetch_sub(1, std::memory_order_relaxed);
        Logger::log(LogLevel::info, "chat_request",
                    {{"request_id", log.request_id}, {"user_id", log.user_id}, {"key_id", log.key_id},
                     {"model", log.model}, {"status", log.status}, {"outcome", log.outcome},
                     {"ttft_ms", log.ttft_ms}, {"duration_ms", log.duration_ms},
                     {"total_tokens", log.total_tokens}});
        if (ctx.storage != nullptr && ctx.storage->is_open()) {
            ctx.storage->enqueue_usage_log(std::move(log));
        }
    }

    bool gateway_error(ClientConn& conn, bool timeout) {
        cleanup_easy(conn);
        const int status = timeout ? 504 : 502;
        finish_upstream(conn, timeout ? UpstreamOutcome::timeout : UpstreamOutcome::gateway_error, status);
        return json_error(conn, status, timeout ? "Upstream request timed out" : "Upstream request failed");
    }

    bool retry_upstream(ClientConn& conn) {
        cleanup_easy(conn);
        ctx.metrics.deepseek_retries_total.fetch_add(1, std::memory_order_relaxed);
        conn.key_lease = std::move(conn.pending_retry_lease);
        conn.pending_retry_lease.reset();
        return start_deepseek_attempt(conn) || gateway_error(conn, false);
    }

    bool complete_upstream(ClientConn& conn, CURLcode result) {
        if (conn.downstream_error) {
            return false;
        }

        if (conn.retry_requested && !conn.upstream_response_started) {
            ctx.key_pool.report_failure(conn.key_lease->key_id, conn.pending_retry_status,
                                        "upstream_retry", conn.retry_after_s);
            return retry_upstream(conn);
        }

        const bool timeout = result == CURLE_OPERATION_TIMEDOUT;
        if (result != CURLE_OK) {
            if (ctx.key_pool.size() > 1) {
                ctx.key_pool.report_failure(conn.key_lease->key_id, 0, curl_easy_strerror(result));
            }
            if (!conn.upstream_response_started) {
                if (can_retry(conn)) {
                    conn.pending_retry_lease = ctx.key_pool.acquire(conn.user_id, conn.tried_key_ids);
                    if (conn.pending_retry_lease) {
                        return retry_upstream(conn);
                    }
                }
                return gateway_error(conn, timeout);
            }
        } else {
            if (!conn.upstream_response_started && !begin_upstream_response(conn)) {
                return gateway_error(conn, false);
            }
            if (http_outcome(conn.upstream_status) == UpstreamOutcome::success) {
                ctx.key_pool.report_success(conn.key_lease->key_id);
            } else if (conn.upstream_status >= 400 && ctx.key_pool.size() > 1) {
                ctx.key_pool.report_failure(conn.key_lease->key_id, conn.upstream_status,
                                            "upstream_http_error", conn.retry_after_s);
            }
            if (conn.upstream_has_body()) {
                append_write(conn, "0\r\n\r\n");
            }
        }

        const auto outcome = result == CURLE_OK ? http_outcome(conn.upstream_status)
            : (timeout ? UpstreamOutcome::timeout : UpstreamOutcome::interrupted);
        cleanup_easy(conn);
        finish_upstream(conn, outcome, conn.upstream_status);
        conn.state = State::responding;
        return conn.pending_write() != 0 && update_client_interest(conn);
    }

    void drain_curl_messages() {
        int remaining = 0;
        while (auto* message = curl_multi_info_read(multi, &remaining)) {
            if (message->msg != CURLMSG_DONE) {
                continue;
            }
            const auto easy = easy_to_client.find(message->easy_handle);
            if (easy == easy_to_client.end()) {
                continue;
            }
            const int fd = easy->second;
            if (!complete_upstream(*clients.at(fd), message->data.result)) {
                close_client(fd);
            }
        }
    }

    void drive_curl(curl_socket_t socket, int mask) {
        int running = 0;
        const auto result = curl_multi_socket_action(multi, socket, mask, &running);
        drain_curl_messages();
        if (result != CURLM_OK && result != CURLM_BAD_SOCKET) {
            Logger::log(LogLevel::error, "curl_multi_socket_failed",
                        {{"worker_id", worker_id}, {"error", curl_multi_strerror(result)}});
            for (auto it = clients.begin(); it != clients.end();) {
                ClientConn& conn = *it->second;
                const int fd = (it++)->first;
                if (!conn.in_flight_counted) {
                    continue;
                }
                if (conn.upstream_response_started) {
                    cleanup_easy(conn);
                    finish_upstream(conn, UpstreamOutcome::interrupted, conn.upstream_status);
                    conn.state = State::responding;
                    if (conn.pending_write() == 0 || !update_client_interest(conn)) {
                        close_client(fd);
                    }
                } else if (!gateway_error(conn, false)) {
                    close_client(fd);
                }
            }
        }
    }

    enum class ClientAction { keep, close, kick_curl };

    ClientAction handle_client(ClientConn& conn, std::uint32_t events) {
        if (events & (EPOLLERR | EPOLLHUP)) {
            return ClientAction::close;
        }
        if (events & (EPOLLIN | EPOLLRDHUP)) {
            if (conn.reading_request() && !read_request(conn)) {
                return ClientAction::close;
            }
            const bool relaying = conn.state == State::upstream ||
                (conn.state == State::backend && conn.backend_route != BackendRoute::check);
            if (relaying && !conn.client_read_eof && !read_relay_client(conn)) {
                return ClientAction::close;
            }
        }
        if ((events & EPOLLOUT) == 0) {
            return ClientAction::keep;
        }
        if (!flush_client_write(conn)) {
            return ClientAction::close;
        }
        if (conn.state == State::responding && conn.pending_write() == 0) {
            return response_drained(conn) ? ClientAction::keep : ClientAction::close;
        }
        if (conn.pending_write() >= kLowWater) {
            return ClientAction::keep;
        }
        if (conn.backend_paused) {
            const int fd = conn.backend_fd.get();
            if (!watch(fd, EPOLL_CTL_ADD, EPOLLIN | EPOLLRDHUP)) {
                return backend_finished(conn) ? ClientAction::keep : ClientAction::close;
            }
            conn.backend_paused = false;
            conn.deadline = Clock::now() + backend_timeout;
        }
        if (conn.upstream_paused) {
            conn.upstream_paused = false;
            const auto result = curl_easy_pause(conn.curl_easy, CURLPAUSE_CONT);
            if (result != CURLE_OK) {
                return complete_upstream(conn, result) ? ClientAction::keep : ClientAction::close;
            }
            return ClientAction::kick_curl;
        }
        return ClientAction::keep;
    }

    void check_deadlines() {
        const auto now = Clock::now();
        for (auto it = clients.begin(); it != clients.end();) {
            ClientConn& conn = *it->second;
            const int fd = (it++)->first;
            if (conn.pending_write() != 0 && now >= conn.write_deadline) {
                close_client(fd);
                continue;
            }
            if (now < conn.deadline) {
                continue;
            }

            bool keep = true;
            switch (conn.state) {
                case State::reading_headers:
                    if (conn.idle_keepalive) {
                        keep = false;
                    } else {
                        ctx.metrics.header_timeouts_total.fetch_add(1, std::memory_order_relaxed);
                        conn.keep_alive = false;
                        keep = reply(conn, 408, {}, {});
                    }
                    break;
                case State::reading_body:
                    conn.keep_alive = false;
                    keep = reply(conn, 408, kPlain, "invalid or incomplete chat request\n");
                    break;
                case State::backend:
                    if (!conn.backend_paused) {
                        keep = backend_finished(conn);
                    }
                    break;
                case State::upstream:
                case State::responding:
                    break;
            }
            if (!keep) {
                close_client(fd);
            }
        }
    }

    void dispatch(int fd, std::uint32_t events) {
        if (fd == listen_fd.get()) {
            accept_clients();
        } else if (fd == wakeup_fd.get()) {
            drain_counter(fd);
            begin_shutdown();
        } else if (fd == tick_timer_fd.get()) {
            drain_counter(fd);
            check_deadlines();
        } else if (fd == curl_timer_fd.get()) {
            drain_counter(fd);
            if (multi != nullptr) {
                drive_curl(CURL_SOCKET_TIMEOUT, 0);
            }
        } else if (curl_fds.count(fd) != 0) {
            int mask = 0;
            if (events & EPOLLIN) {
                mask |= CURL_CSELECT_IN;
            }
            if (events & EPOLLOUT) {
                mask |= CURL_CSELECT_OUT;
            }
            if (events & (EPOLLERR | EPOLLHUP)) {
                mask |= CURL_CSELECT_ERR;
            }
            drive_curl(fd, mask);
        } else if (const auto backend = backend_to_client.find(fd); backend != backend_to_client.end()) {
            const int client_fd = backend->second;
            if (!handle_backend(*clients.at(client_fd), events)) {
                close_client(client_fd);
            }
        } else if (const auto client = clients.find(fd); client != clients.end()) {
            const auto action = handle_client(*client->second, events);
            if (action == ClientAction::close) {
                close_client(fd);
            } else if (action == ClientAction::kick_curl) {
                drive_curl(CURL_SOCKET_TIMEOUT, 0);
            }
        }
    }

    void run() {
        std::array<epoll_event, 128> events{};
        for (;;) {
            if (stopping()) {
                begin_shutdown();
                if (clients.empty()) {
                    return;
                }
            }
            const int count = ::epoll_wait(epoll_fd.get(), events.data(),
                                           static_cast<int>(events.size()), -1);
            if (count < 0) {
                if (errno == EINTR) {
                    continue;
                }
                Logger::log(LogLevel::error, "epoll_wait_failed", {{"worker_id", worker_id}});
                begin_shutdown();
                while (!clients.empty()) {
                    close_client(clients.begin()->first);
                }
                return;
            }

            for (int i = 0; i < count; ++i) {
                if (stopping()) {
                    begin_shutdown();
                }
                const auto& event = events[static_cast<std::size_t>(i)];
                const auto id = event.data.u64;
                const int fd = static_cast<int>(static_cast<std::uint32_t>(id));
                const auto registration = registrations.find(fd);
                if (registration != registrations.end() && registration->second == id) {
                    dispatch(fd, event.events);
                }
            }
        }
    }

    unsigned worker_id;
    GatewayContext& ctx;
    const ProxyConfig& config;
    const std::string cors;
    const std::chrono::milliseconds backend_timeout;
    UniqueFd epoll_fd;
    UniqueFd listen_fd;
    UniqueFd wakeup_fd;
    UniqueFd curl_timer_fd;
    UniqueFd tick_timer_fd;
    CURLM* multi = nullptr;
    std::unordered_set<int> curl_fds;
    std::unordered_map<int, std::unique_ptr<ClientConn>> clients;
    std::unordered_map<int, int> backend_to_client;
    std::unordered_map<CURL*, int> easy_to_client;
    std::unordered_map<int, std::uint64_t> registrations;
    std::uint32_t generation = 0;
    bool listener_closed = false;
};

Reactor::Reactor(unsigned worker_id, GatewayContext& ctx)
    : impl_(std::make_unique<Impl>(worker_id, ctx)) {}

Reactor::~Reactor() = default;

bool Reactor::init() { return impl_->init(); }
void Reactor::run() { impl_->run(); }
void Reactor::notify_stop() { impl_->notify_stop(); }

}  // namespace cpp_proxy
