#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

#include "unique_fd.hpp"

struct Backend
{
    std::string host;//地址
    std::uint16_t port;//端口
};

bool send_all(int fd, const char* data, std::size_t size);

UniqueFd connect_to_backend(const Backend& config);