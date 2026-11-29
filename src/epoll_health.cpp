#include "unique_fd.hpp"

#include <arpa/inet.h>
#include <sys/epoll.h>
#include <sys/socket.h>

#include <array>
#include <cerrno>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <iostream>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <utility>

namespace {

constexpr std::size_t max_header_size = 8192;
constexpr std::string_view health_reply =
    "HTTP/1.1 200 OK\r\n"
    "Content-Type: text/plain\r\n"
    "Content-Length: 3\r\n"
    "Connection: close\r\n\r\n"
    "ok\n";
constexpr std::string_view not_found_reply =
    "HTTP/1.1 404 Not Found\r\n"
    "Content-Length: 0\r\n"
    "Connection: close\r\n\r\n";

struct Client
{
    explicit Client(UniqueFd fd) : socket(std::move(fd)) {}

    UniqueFd socket;
    std::string request;
    std::string_view response;
    std::size_t sent = 0;
};

bool parse_port(std::string_view text, unsigned& port)
{
    const char* end = text.data() + text.size();
    const auto result = std::from_chars(text.data(), end, port);
    return result.ec == std::errc{} && result.ptr == end
        && port >= 1 && port <= 65535;
}

bool watch(int epoll_fd, int operation, int fd, std::uint32_t interests)
{
    epoll_event event{};
    event.events = interests;
    event.data.fd = fd;

    if (::epoll_ctl(epoll_fd, operation, fd, &event) == -1) {
        std::perror("epoll_ctl");
        return false;
    }
    return true;
}

bool retryable(int error)
{
    return error == EINTR || error == EAGAIN || error == EWOULDBLOCK;
}

// Return true when the event loop should keep the connection.
bool read_request(int epoll_fd, Client& client)
{
    const int fd = client.socket.get();
    char buffer[1024];
    const ssize_t count = ::recv(fd, buffer, sizeof(buffer), 0);
    if (count < 0) {
        return retryable(errno);
    }
    if (count == 0) {
        return false;
    }

    client.request.append(buffer, static_cast<std::size_t>(count));
    if (client.request.size() > max_header_size) {
        return false;
    }
    if (client.request.find("\r\n\r\n") == std::string::npos) {
        return true;
    }

    const std::string_view request_line =
        std::string_view(client.request).substr(0, client.request.find("\r\n"));
    client.response = request_line == "GET /health HTTP/1.1"
        ? health_reply : not_found_reply;
    return watch(epoll_fd, EPOLL_CTL_MOD, fd, EPOLLOUT);
}

bool write_response(Client& client)
{
    const ssize_t count = ::send(
        client.socket.get(), client.response.data() + client.sent,
        client.response.size() - client.sent, MSG_NOSIGNAL);
    if (count < 0) {
        return retryable(errno);
    }
    if (count == 0) {
        return false;
    }

    client.sent += static_cast<std::size_t>(count);
    return client.sent < client.response.size();
}

} // namespace

int main(int argc, char* argv[])
{
    unsigned port = 8085;
    if (argc > 2 || (argc == 2 && !parse_port(argv[1], port))) {
        std::cerr << "Usage: " << argv[0] << " [port from 1 to 65535]\n";
        return 1;
    }

    UniqueFd listener(::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0));
    const int listen_fd = listener.get();
    if (listen_fd == -1) {
        std::perror("socket");
        return 1;
    }

    const int reuse_address = 1;
    if (::setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR,
                     &reuse_address, sizeof(reuse_address)) == -1) {
        std::perror("setsockopt SO_REUSEADDR");
        return 1;
    }

    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(static_cast<std::uint16_t>(port));
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (::bind(listen_fd, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == -1) {
        std::perror("bind");
        return 1;
    }
    if (::listen(listen_fd, 128) == -1) {
        std::perror("listen");
        return 1;
    }

    UniqueFd epoll(::epoll_create1(EPOLL_CLOEXEC));
    const int epoll_fd = epoll.get();
    if (epoll_fd == -1) {
        std::perror("epoll_create1");
        return 1;
    }
    if (!watch(epoll_fd, EPOLL_CTL_ADD, listen_fd, EPOLLIN)) {
        return 1;
    }

    std::cout << "epoll_health listening on 127.0.0.1:" << port << std::endl;

    std::unordered_map<int, Client> clients;
    std::array<epoll_event, 32> events{};
    while (true) {
        const int ready = ::epoll_wait(epoll_fd, events.data(),
                                       static_cast<int>(events.size()), -1);
        if (ready == -1) {
            if (errno == EINTR) {
                continue;
            }
            std::perror("epoll_wait");
            return 1;
        }

        for (int i = 0; i < ready; ++i) {
            const epoll_event& event = events[static_cast<std::size_t>(i)];
            const int fd = event.data.fd;
            if (fd == listen_fd) {
                UniqueFd client(::accept4(listen_fd, nullptr, nullptr,
                                          SOCK_NONBLOCK | SOCK_CLOEXEC));
                const int client_fd = client.get();
                if (client_fd == -1) {
                    if (!retryable(errno) && errno != ECONNABORTED) {
                        std::perror("accept4");
                        return 1;
                    }
                    continue;
                }
                if (watch(epoll_fd, EPOLL_CTL_ADD, client_fd, EPOLLIN)) {
                    clients.try_emplace(client_fd, std::move(client));
                }
                continue;
            }

            const auto found = clients.find(fd);
            if (found == clients.end()) {
                continue;
            }

            Client& client = found->second;
            bool keep = (event.events & (EPOLLERR | EPOLLHUP)) == 0;
            if (keep && client.response.empty() && (event.events & EPOLLIN)) {
                keep = read_request(epoll_fd, client);
            } else if (keep && !client.response.empty() && (event.events & EPOLLOUT)) {
                keep = write_response(client);
            }

            if (!keep) {
                clients.erase(found);
            }
        }
    }
}
