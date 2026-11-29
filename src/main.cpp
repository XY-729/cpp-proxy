#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#include <cstddef>
#include <cerrno>
#include <string>
#include <sstream>
#include "unique_fd.hpp"
#include "net.hpp"
#include "deepseek.hpp"
#include <vector>
#include <cstdio>
#include <iostream>
#include <sys/time.h>
#include <atomic>
#include <system_error>
#include <thread>
#include <charconv>
#include <cstdint>
#include <functional>
#include <string_view>
#include <pthread.h>
#include <signal.h>
#include <cstdlib>
#include <cstring>
#include <chrono>
#include <algorithm>
#include <utility>
#include <poll.h>

struct ProxyConfig
{
    std::uint16_t listen_port = 8080;//默认监听端口
    unsigned worker_count = 4;//默认工作线程数
    std::vector<Backend> backends{//默认后端服务器列表
        {"127.0.0.1", 9000},
        {"127.0.0.1", 9001}
    };
};

bool parse_number(std::string_view text, unsigned min_value,
                  unsigned max_value, unsigned& value)
{
    //std::string_view 提供一段文本的位置和长度。
    //text.data() 指向第一个字符，
    //end指向最后一个字符后面的位置。
    //from_chars() 在这个范围里读数字，把结果写进 value。
    const char* end = text.data() + text.size();
    const auto result = std::from_chars(text.data(), end, value);
    //from_chars() 允许只读数字开头那一段,遇到字母就停
    return result.ec == std::errc{} && result.ptr == end
        && value >= min_value && value <= max_value;
}

bool parse_config(int argc, char* argv[], ProxyConfig& config)
{
    if (argc == 1) {//只输入了 ./build/cpp_proxy，没有参数，使用默认配置
        return true;
    }

    unsigned port = 0;
    if (argc < 4
        || !parse_number(argv[1], 1, 65535, port)
        || !parse_number(argv[2], 1, 64, config.worker_count)) {
        return false;
    }

    config.listen_port = static_cast<std::uint16_t>(port);
    config.backends.clear();

    for (int i = 3; i < argc; ++i) {
        unsigned backend_port = 0;
        if (!parse_number(argv[i], 1, 65535, backend_port)
            || backend_port == config.listen_port) {
            return false;
        }

        config.backends.push_back(
            {"127.0.0.1", static_cast<std::uint16_t>(backend_port)});
    }

    return true;
}

std::atomic<std::size_t> next_ticket{0};
std::atomic<bool> stopping{false};

struct ProxyMetrics
{
    std::atomic<std::uint64_t> connections{0};
    std::atomic<std::uint64_t> active_connections{0};
    std::atomic<std::uint64_t> header_timeouts{0};
    std::atomic<std::uint64_t> backend_attempts{0};
    std::atomic<std::uint64_t> proxy_bad_gateways{0};
};

ProxyMetrics metrics;

class ConnectionActivity
{
public:
    explicit ConnectionActivity(ProxyMetrics& stats) : stats_(stats)
    {
        stats_.connections.fetch_add(1, std::memory_order_relaxed);
        stats_.active_connections.fetch_add(1, std::memory_order_relaxed);
    }

    ~ConnectionActivity()
    {
        stats_.active_connections.fetch_sub(1, std::memory_order_relaxed);
    }

    ConnectionActivity(const ConnectionActivity&) = delete;
    ConnectionActivity& operator=(const ConnectionActivity&) = delete;

private:
    ProxyMetrics& stats_;
};

std::string render_metrics(const ProxyMetrics& stats, const DeepSeek& deepseek)
{
    std::ostringstream out;

    const auto write = [&out](const char* name, const char* type,
                              const std::atomic<std::uint64_t>& value) {
        out << "# TYPE " << name << ' ' << type << '\n'
            << name << ' ' << value.load(std::memory_order_relaxed) << '\n';
    };

    write("cpp_proxy_connections_total", "counter", stats.connections);
    write("cpp_proxy_active_connections", "gauge", stats.active_connections);
    write("cpp_proxy_header_timeouts_total", "counter", stats.header_timeouts);
    write("cpp_proxy_backend_attempts_total", "counter", stats.backend_attempts);
    write("cpp_proxy_proxy_502_total", "counter", stats.proxy_bad_gateways);
    deepseek.write_metrics(out);
    return out.str();
}

bool proxy_to_backend(int client_fd,
                      const Backend& backend_config,
                      const std::string& method,
                      const std::string& backend_target,
                      bool& response_started,
                      std::string_view request_body = {})
{
    response_started = false;

    UniqueFd backend(connect_to_backend(backend_config));
    const int backend_fd = backend.get();

    if (backend_fd == -1) {
        return false;
    }
    const timeval read_timeout{2, 0};

    if (::setsockopt(backend_fd, SOL_SOCKET, SO_RCVTIMEO,
                    &read_timeout, sizeof(read_timeout)) == -1) {
        std::perror("setsockopt SO_RCVTIMEO");
        return false;
    }//设置 socket 读取超时为 2 秒
    std::cout << "Forwarding to "
          << backend_config.host << ':'
          << backend_config.port
          << backend_target << std::endl;

    std::string backend_request =
        method + " " + backend_target + " HTTP/1.1\r\n";

    backend_request += "Host: ";
    backend_request += backend_config.host;
    backend_request += ":";
    backend_request += std::to_string(backend_config.port);
    backend_request += "\r\n";
    if (!request_body.empty()) {
        backend_request += "Content-Type: application/json\r\n";
        backend_request += "Content-Length: ";
        backend_request += std::to_string(request_body.size());
        backend_request += "\r\n";
    }
    backend_request += "Connection: close\r\n";
    backend_request += "\r\n";
    backend_request += request_body;

    if (!send_all(backend_fd,
                  backend_request.data(),
                  backend_request.size())) {
        return false;
    }

    char buffer[4096]{};

    while (true) {
        const ssize_t received =
            ::recv(backend_fd, buffer, sizeof(buffer), 0);

        if (received == -1) {
            if (errno == EINTR) {
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                std::cerr << "Backend read timed out\n";
                return false;
            }//后端超时
            std::perror("recv backend");
            return false;
        }

        if (received == 0) {
            return response_started;
        }

        response_started = true;

        if (!send_all(client_fd,
                      buffer,
                      static_cast<std::size_t>(received))) {
            return false;
        }
    }
}

void serve_clients(int listen_fd, const std::vector<Backend>& backends,
                   const DeepSeek& deepseek);

int main(int argc, char* argv[])
{
    ProxyConfig config;
    if (!parse_config(argc, argv, config)) {
        std::cerr << "Usage: " << argv[0]
                  << " <listen-port> <workers> <backend-port> [backend-port...]\n"
                  << "Ports: 1-65535; workers: 1-64. "
                  << "Backend ports must differ from the listen port.\n";
        return 1;
    }

    DeepSeek deepseek;
    if (!deepseek.configure()) {
        return 1;
    }

    // 1. 创建 IPv4 TCP socket
    UniqueFd listener(::socket(AF_INET, SOCK_STREAM, 0));
    const int listen_fd = listener.get();

    if (listen_fd == -1) {
        std::perror("socket");
        return 1;
    }

    // 2. 准备本地地址
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(config.listen_port);
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

    // 3. 把地址绑定到 socket
    if (::bind(listen_fd,
               reinterpret_cast<const sockaddr*>(&address),
               sizeof(address)) == -1) {
        std::perror("bind");
        return 1;
    }

    // 4. 进入监听状态
    if (::listen(listen_fd, 128) == -1) {
        std::perror("listen");
        return 1;
    }

    std::cout << "Listening on 127.0.0.1:" << config.listen_port
              << " (chat: " << (deepseek.enabled() ? "deepseek" : "mock") << ")\n";

    sigset_t stop_signals;
    ::sigemptyset(&stop_signals);
    ::sigaddset(&stop_signals, SIGINT);//ctrl+C
    ::sigaddset(&stop_signals, SIGTERM);//kill pid

    const int mask_error = ::pthread_sigmask(SIG_BLOCK, &stop_signals, nullptr);
    //修改当前线程的信号掩码，加入刚才加入的SIGINT和SIGTERM信号，阻止这些信号被当前线程处理
    if (mask_error != 0) {
        std::cerr << "pthread_sigmask: " << std::strerror(mask_error) << '\n';
        return 1;
    }
    std::vector<std::thread> workers;
    workers.reserve(config.worker_count);

    for (unsigned i = 0; i < config.worker_count; ++i) {
        try {
            workers.emplace_back(serve_clients, listen_fd,
                                std::cref(config.backends), std::cref(deepseek));
        } catch (const std::system_error& error) {
            std::cerr << "Could not start worker: " << error.what() << '\n';
            break;
        }
    }

    if (workers.empty()) {
    return 1;
    }

    int signal_number = 0;//记录收到哪个信号
    const int wait_error = ::sigwait(&stop_signals, &signal_number);//阻塞等待 SIGINT 或 SIGTERM 信号
    if (wait_error != 0) {
        std::cerr << "sigwait: " << std::strerror(wait_error) << '\n';
    }

    stopping.store(true);
    if (::shutdown(listen_fd, SHUT_RDWR) == -1) {
        std::perror("shutdown listener");
        std::exit(1);
    }

    std::cout << "Stopping: finishing current requests" << std::endl;

    for (auto& worker : workers) {
        worker.join();
    }

    std::cout << "Proxy stopped" << std::endl;
    return wait_error == 0 ? 0 : 1;
}

enum class HeaderRead
{
    complete,
    timeout,
    failed
};

using RequestClock = std::chrono::steady_clock;

ssize_t recv_before(int fd, char* buffer, std::size_t size,
                    RequestClock::time_point deadline)
{
    while (true) {
        const auto now = RequestClock::now();
        if (now >= deadline) {
            errno = ETIMEDOUT;
            return -1;
        }

        const auto remaining = std::chrono::ceil<std::chrono::milliseconds>(
            deadline - now);
        pollfd event{fd, POLLIN, 0};
        const int ready = ::poll(&event, 1, static_cast<int>(remaining.count()));
        if (ready == -1) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        if (ready == 0 || RequestClock::now() >= deadline) {
            errno = ETIMEDOUT;
            return -1;
        }

        const ssize_t count = ::recv(fd, buffer, size, MSG_DONTWAIT);
        if (count == -1 &&
            (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) {
            continue;
        }
        return count;
    }
}

HeaderRead read_request_headers(int client_fd, std::string& request)
{
    constexpr std::size_t max_headers = 8192;
    const auto deadline = RequestClock::now() + std::chrono::seconds(3);
    char buffer[1024];

    while (true) {
        const ssize_t count = recv_before(client_fd, buffer, sizeof(buffer), deadline);
        if (count == -1) {
            return errno == ETIMEDOUT ? HeaderRead::timeout : HeaderRead::failed;
        }
        if (count == 0) {
            return HeaderRead::failed;
        }

        request.append(buffer, static_cast<std::size_t>(count));
        const auto end = request.find("\r\n\r\n");
        if (end != std::string::npos) {
            return end + 4 <= max_headers ? HeaderRead::complete : HeaderRead::failed;
        }
        if (request.size() >= max_headers) {
            return HeaderRead::failed;
        }
    }
}

std::string_view trim_ows(std::string_view value)
{
    const auto first = value.find_first_not_of(" \t");
    if (first == std::string_view::npos) {
        return {};
    }
    return value.substr(first, value.find_last_not_of(" \t") - first + 1);
}

std::string ascii_lower(std::string_view text)
{
    std::string lower(text);
    for (char& c : lower) {
        if (c >= 'A' && c <= 'Z') {
            c = static_cast<char>(c + ('a' - 'A'));
        }
    }
    return lower;
}

struct ChatRequest
{
    std::string body;
    std::string error_status;
};

ChatRequest read_chat_request(int client_fd, std::string_view request)
{
    constexpr std::size_t max_body = 64 * 1024;
    constexpr std::string_view field_chars =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789!#$%&'*+-.^_\x60|~";
    const auto end = request.find("\r\n\r\n");
    std::size_t cursor = request.find("\r\n") + 2;
    std::size_t body_size = 0;
    bool has_length = false;
    std::string_view content_type;
    bool has_content_type = false;

    while (cursor < end) {
        const auto next = request.find("\r\n", cursor);
        const auto line = request.substr(cursor, next - cursor);
        const auto colon = line.find(':');
        const auto name = line.substr(0, colon);
        if (colon == std::string_view::npos || name.empty() ||
            name.find_first_not_of(field_chars) != std::string_view::npos) {
            return {{}, "400 Bad Request"};
        }
        const auto field = ascii_lower(name);
        const auto value = trim_ows(line.substr(colon + 1));
        if (field == "transfer-encoding") {
            return {{}, "400 Bad Request"};
        }
        if (field == "expect") {
            return {{}, "417 Expectation Failed"};
        }
        if (field == "content-length") {
            if (has_length || value.empty()) {
                return {{}, "400 Bad Request"};
            }
            const char* last = value.data() + value.size();
            const auto parsed = std::from_chars(value.data(), last, body_size);
            if (parsed.ptr != last || parsed.ec == std::errc::invalid_argument) {
                return {{}, "400 Bad Request"};
            }
            if (parsed.ec == std::errc::result_out_of_range || body_size > max_body) {
                return {{}, "413 Content Too Large"};
            }
            has_length = true;
        } else if (field == "content-type") {
            if (has_content_type) {
                return {{}, "400 Bad Request"};
            }
            has_content_type = true;
            content_type = trim_ows(value.substr(0, value.find(';')));
        }
        cursor = next + 2;
    }

    if (!has_length) {
        return {{}, "411 Length Required"};
    }
    if (body_size == 0) {
        return {{}, "400 Bad Request"};
    }
    if (ascii_lower(content_type) != "application/json") {
        return {{}, "415 Unsupported Media Type"};
    }

    std::string body(request.substr(end + 4));
    if (body.size() > body_size) {
        return {{}, "400 Bad Request"};
    }

    // Bytes received together with the headers are already in body.
    const auto deadline = RequestClock::now() + std::chrono::seconds(3);
    char buffer[4096];
    while (body.size() < body_size) {
        const auto size = std::min(sizeof(buffer), body_size - body.size());
        const ssize_t count = recv_before(client_fd, buffer, size, deadline);
        if (count < 0) {
            return {{}, errno == ETIMEDOUT ? "408 Request Timeout" : "400 Bad Request"};
        }
        if (count == 0) {
            return {{}, "400 Bad Request"};
        }
        body.append(buffer, static_cast<std::size_t>(count));
    }
    return {std::move(body), {}};
}
void serve_clients(int listen_fd, const std::vector<Backend>& backends,
                   const DeepSeek& deepseek)
{
    while (!stopping.load()) {
        std::cout << "Waiting for a client..." << std::endl;

        UniqueFd client(::accept(listen_fd, nullptr, nullptr));

        if (stopping.load()) {
            return;
        } // 停止监听后，accept 返回，线程根据 stopping 退出。

        const int client_fd = client.get();

        if (client_fd == -1) {
            if (errno == EINTR) {
                continue;
            }
            std::perror("accept");
            return;
        }
        ConnectionActivity activity(metrics);

        std::string request;
        const HeaderRead result = read_request_headers(client_fd, request);

        if (result == HeaderRead::timeout) {
            metrics.header_timeouts.fetch_add(1, std::memory_order_relaxed);
            constexpr std::string_view reply =
                "HTTP/1.1 408 Request Timeout\r\n"
                "Content-Length: 0\r\n"
                "Connection: close\r\n"
                "\r\n";
            send_all(client_fd, reply.data(), reply.size());
            continue;
        }

        if (result == HeaderRead::complete) {
            // 取出请求的第一行，不包含行末的 \r\n
            const std::size_t line_end = request.find("\r\n");
            const std::string request_line = request.substr(0, line_end);

            std::istringstream line(request_line);

            std::string method;
            std::string target;
            std::string version;
            std::string extra;

            const bool parsed =
                static_cast<bool>(line >> method >> target >> version);

            std::string status;//返回给客户端的内容
            std::string body;
            std::string extra_headers;
            std::string_view content_type = "text/plain; charset=utf-8";

            if (!parsed || (line >> extra) || target.empty() || target[0] != '/') {
                status = "400 Bad Request";
                body = "bad request\n";
            } else if (version != "HTTP/1.1") {
                status = "505 HTTP Version Not Supported";
                body = "only HTTP/1.1 is supported\n";
            } else if (target == "/v1/chat/completions") {
                if (method != "POST") {
                    status = "405 Method Not Allowed";
                    body = "use POST\n";
                    extra_headers = "Allow: POST\r\n";
                } else {
                    const ChatRequest chat = read_chat_request(client_fd, request);
                    if (!chat.error_status.empty()) {
                        status = chat.error_status;
                        body = "invalid or incomplete chat request\n";
                    } else if (deepseek.enabled()) {
                        const auto result = deepseek.relay(client_fd, chat.body);
                        if (result == ChatRelay::handled) {
                            continue;
                        }
                        const bool timed_out = result == ChatRelay::timeout;
                        status = timed_out ? "504 Gateway Timeout" : "502 Bad Gateway";
                        body = timed_out
                            ? R"({"error":{"message":"DeepSeek upstream timed out"}})"
                            : R"({"error":{"message":"DeepSeek upstream unavailable"}})";
                        content_type = "application/json";
                    } else {
                        bool response_started = false;
                        // Chat operations are sent once rather than replayed on failure.
                        const bool ok = proxy_to_backend(
                            client_fd, backends.front(), "POST", "/chat/completions",
                            response_started, chat.body);
                        if (ok || response_started) {
                            continue;
                        }
                        status = "502 Bad Gateway";
                        body = "chat backend unavailable\n";
                    }
                }
            } else if (method != "GET" && method != "HEAD") {
                status = "405 Method Not Allowed";
                body = "method not allowed\n";
                extra_headers = "Allow: GET, HEAD\r\n";
            } else {
                // 暂时将查询参数从路径中分离
                const std::string path = target.substr(0, target.find('?'));

                if (path == "/") {
                    status = "200 OK";
                    body = "hello from cpp-proxy\n";
                } else if (path == "/metrics") {
                    status = "200 OK";
                    body = render_metrics(metrics, deepseek);
                    content_type = "text/plain; version=0.0.4; charset=utf-8";
                } else if (path == "/health") {
                    status = "200 OK";
                    body = "ok\n";
                } else if (path == "/proxy" || path.find("/proxy/") == 0) {
                    // 删除前面的 /proxy，长度为 6
                    std::string backend_target = target.substr(6);

                    // /proxy 对应 /，/proxy?x=1 对应 /?x=1
                    if (backend_target.empty() || backend_target[0] == '?') {
                        backend_target = "/" + backend_target;
                    }

                    // 本次请求从哪台后端开始尝试，fetch_add 返回原来的值然后加一，原子操作
                    const std::size_t ticket =
                        next_ticket.fetch_add(1, std::memory_order_relaxed);

                    const std::size_t first_backend = ticket % backends.size();//取模得到后端号
                    //注意这里的next_ticket是单调增的无符号整数，超出最大值会回绕到0，无需取模写回
                    bool ok = false;
                    bool response_started = false;

                    // 每台后端最多尝试一次
                    for (std::size_t attempt = 0;
                        attempt < backends.size();
                        ++attempt) {
                        const std::size_t index =
                            (first_backend + attempt) % backends.size();

                        const Backend& selected_backend = backends[index];

                        std::cout << "Attempt "
                                << attempt + 1 << '/' << backends.size()
                                << ": " << selected_backend.host
                                << ':' << selected_backend.port
                                << std::endl;
                        metrics.backend_attempts.fetch_add(1, std::memory_order_relaxed);
                        ok = proxy_to_backend(
                            client_fd,
                            selected_backend,
                            method,
                            backend_target,
                            response_started
                        );

                        if (ok || response_started) {
                            break;
                        }
                    }

                    if (ok || response_started) {
                        continue;
                    }
                    metrics.proxy_bad_gateways.fetch_add(1, std::memory_order_relaxed);
                    status = "502 Bad Gateway";
                    body = "bad gateway\n";
                } else if (path == "/backend-check") {
                    UniqueFd backend(connect_to_backend(backends.front()));

                    if (backend.get() == -1) {
                        status = "502 Bad Gateway";
                        body = "cannot connect to backend\n";
                    } else {
                        status = "200 OK";
                        body = "backend TCP connection succeeded\n";
                    }
                } else {
                    status = "404 Not Found";
                    body = "not found\n";
                }
            }

            std::string response = "HTTP/1.1 ";
            response += status;
            response += "\r\n";
            response += "Content-Type: ";
            response += content_type;
            response += "\r\n";
            response += "Content-Length: ";
            response += std::to_string(body.size());
            response += "\r\n";
            response += extra_headers;
            response += "Connection: close\r\n";
            response += "\r\n";

            // HEAD 返回响应头，但不发送正文
            if (method != "HEAD") {
                response += body;
            }

            if (!send_all(client_fd, response.data(), response.size())) {
                std::cerr << "Failed to send response\n";
            }
        }
    }
}