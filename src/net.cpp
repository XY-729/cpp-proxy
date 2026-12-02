#include "net.hpp"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>

#include <cerrno>
#include <cstdio>

namespace cpp_proxy {

bool set_nonblocking(int fd) {
    const int flags = ::fcntl(fd, F_GETFL, 0);
    if (flags == -1) {
        return false;
    }
    return ::fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0;
}

bool set_tcp_nodelay(int fd) {
    const int one = 1;
    return ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one)) == 0;
}

int get_socket_error(int fd) {
    int err = 0;
    socklen_t len = sizeof(err);
    if (::getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &len) == -1) {
        return errno != 0 ? errno : EIO;
    }
    return err;
}

UniqueFd create_listen_socket(const std::string& host, std::uint16_t port, bool reuse_port) {
    UniqueFd fd(::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0));
    if (fd.get() == -1) {
        std::perror("socket");
        return UniqueFd{};
    }

    const int one = 1;
    if (::setsockopt(fd.get(), SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one)) == -1) {
        std::perror("setsockopt SO_REUSEADDR");
        return UniqueFd{};
    }
#ifdef SO_REUSEPORT
    if (reuse_port) {
        if (::setsockopt(fd.get(), SOL_SOCKET, SO_REUSEPORT, &one, sizeof(one)) == -1) {
            std::perror("setsockopt SO_REUSEPORT");
            return UniqueFd{};
        }
    }
#else
    (void)reuse_port;
#endif

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    if (host.empty() || host == "0.0.0.0") {
        addr.sin_addr.s_addr = htonl(INADDR_ANY);
    } else if (::inet_pton(AF_INET, host.c_str(), &addr.sin_addr) != 1) {
        std::fprintf(stderr, "Invalid listen IPv4 address: %s\n", host.c_str());
        return UniqueFd{};
    }

    if (::bind(fd.get(), reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) == -1) {
        std::perror("bind");
        return UniqueFd{};
    }
    if (::listen(fd.get(), SOMAXCONN) == -1) {
        std::perror("listen");
        return UniqueFd{};
    }
    return fd;
}

UniqueFd start_nonblocking_connect(const std::string& host, std::uint16_t port,
                                   bool& connected_immediately) {
    connected_immediately = false;
    UniqueFd fd(::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0));
    if (fd.get() == -1) {
        return UniqueFd{};
    }

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    if (::inet_pton(AF_INET, host.c_str(), &addr.sin_addr) != 1) {
        return UniqueFd{};
    }

    const int rc = ::connect(fd.get(), reinterpret_cast<const sockaddr*>(&addr), sizeof(addr));
    if (rc == 0) {
        connected_immediately = true;
        return fd;
    }
    if (errno == EINPROGRESS) {
        return fd;
    }
    return UniqueFd{};
}

}  // namespace cpp_proxy
