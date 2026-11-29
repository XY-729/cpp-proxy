#include "net.hpp"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>

#include <cerrno>
#include <cstdio>
#include <iostream>

bool send_all(int fd, const char* data, std::size_t size)
{
    std::size_t total_sent = 0;

    while (total_sent < size) {
        const ssize_t sent = ::send(
            fd,
            data + total_sent,
            size - total_sent,
            MSG_NOSIGNAL
        );

        if (sent == -1) {
            if (errno == EINTR) {
                continue;
            }

            std::perror("send");
            return false;
        }

        if (sent == 0) {
            std::cerr << "send made no progress\n";
            return false;
        }

        total_sent += static_cast<std::size_t>(sent);
    }

    return true;
}
UniqueFd connect_to_backend(const Backend& config)
{
    UniqueFd backend(::socket(AF_INET, SOCK_STREAM, 0));

    if (backend.get() == -1) {
        std::perror("socket backend");
        return UniqueFd{};
    }

    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(config.port);

    if (::inet_pton(//将点分十进制的IPv4地址转换为网络字节序的二进制形式
            AF_INET,
            config.host.c_str(),
            &address.sin_addr) != 1) {
        std::cerr << "Cannot parse backend IPv4 address: "
                  << config.host << '\n';
        return UniqueFd{};
    }

    if (::connect(
            backend.get(),
            reinterpret_cast<const sockaddr*>(&address),
            sizeof(address)) == -1) {
        std::perror("connect backend");
        return UniqueFd{};
    }

    return backend;
}