#pragma once

#include <cstdint>
#include <string>

#include "unique_fd.hpp"

namespace cpp_proxy {

bool set_nonblocking(int fd);
bool set_tcp_nodelay(int fd);
int get_socket_error(int fd);

UniqueFd create_listen_socket(const std::string& host, std::uint16_t port, bool reuse_port);
UniqueFd start_nonblocking_connect(const std::string& host, std::uint16_t port,
                                   bool& connected_immediately);

}  // namespace cpp_proxy
