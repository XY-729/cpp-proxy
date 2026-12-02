#pragma once

#include <string_view>

#include <nlohmann/json.hpp>

namespace cpp_proxy {

enum class LogLevel {
    debug = 0,
    info = 1,
    warn = 2,
    error = 3,
};

class Logger {
public:
    static void set_level(LogLevel level) noexcept;
    static LogLevel level() noexcept;
    static void init_from_env() noexcept;
    static void log(LogLevel level, std::string_view event,
                    const nlohmann::json& fields = nlohmann::json::object());
};

}  // namespace cpp_proxy
