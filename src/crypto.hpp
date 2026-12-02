#pragma once

#include <string>
#include <string_view>

namespace cpp_proxy {

std::string sha256_hex(std::string_view data);
bool constant_time_equals(std::string_view a, std::string_view b);
std::string generate_virtual_key(std::string_view prefix = "sk-proxy-");
std::string generate_request_id();

} // namespace cpp_proxy
