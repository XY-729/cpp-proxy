#include "logger.hpp"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <mutex>
#include <string>

namespace cpp_proxy {
namespace {

std::atomic<int> g_log_level{static_cast<int>(LogLevel::info)};
std::mutex g_log_mutex;

const char* level_name(LogLevel level) noexcept {
    switch (level) {
        case LogLevel::debug: return "debug";
        case LogLevel::info: return "info";
        case LogLevel::warn: return "warn";
        case LogLevel::error: return "error";
    }
    return "info";
}

std::string iso_timestamp_utc() {
    using namespace std::chrono;
    const auto now = system_clock::now();
    const auto secs = time_point_cast<seconds>(now);
    const auto ms = duration_cast<milliseconds>(now - secs).count();
    const std::time_t t = system_clock::to_time_t(secs);
    std::tm tm_utc{};
    ::gmtime_r(&t, &tm_utc);
    char buf[32];
    const int n = std::snprintf(
        buf, sizeof(buf), "%04d-%02d-%02dT%02d:%02d:%02d.%03lldZ",
        tm_utc.tm_year + 1900, tm_utc.tm_mon + 1, tm_utc.tm_mday,
        tm_utc.tm_hour, tm_utc.tm_min, tm_utc.tm_sec,
        static_cast<long long>(ms));
    return n > 0 ? std::string(buf, static_cast<std::size_t>(n)) : std::string();
}

}  // namespace

void Logger::set_level(LogLevel level) noexcept {
    g_log_level.store(static_cast<int>(level), std::memory_order_relaxed);
}

LogLevel Logger::level() noexcept {
    return static_cast<LogLevel>(g_log_level.load(std::memory_order_relaxed));
}

void Logger::init_from_env() noexcept {
    const char* env = std::getenv("CPP_PROXY_LOG_LEVEL");
    if (env == nullptr || *env == '\0') {
        return;
    }
    if (std::strcmp(env, "debug") == 0 || std::strcmp(env, "DEBUG") == 0) {
        set_level(LogLevel::debug);
    } else if (std::strcmp(env, "info") == 0 || std::strcmp(env, "INFO") == 0) {
        set_level(LogLevel::info);
    } else if (std::strcmp(env, "warn") == 0 || std::strcmp(env, "WARN") == 0) {
        set_level(LogLevel::warn);
    } else if (std::strcmp(env, "error") == 0 || std::strcmp(env, "ERROR") == 0) {
        set_level(LogLevel::error);
    }
}

void Logger::log(LogLevel lvl, std::string_view event, const nlohmann::json& fields) {
    if (static_cast<int>(lvl) < g_log_level.load(std::memory_order_relaxed)) {
        return;
    }
    nlohmann::json entry = fields.is_object() ? fields : nlohmann::json::object();
    entry["ts"] = iso_timestamp_utc();
    entry["level"] = level_name(lvl);
    entry["event"] = std::string(event);

    std::string line = entry.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
    line.push_back('\n');

    std::lock_guard<std::mutex> lock(g_log_mutex);
    std::fwrite(line.data(), 1, line.size(), stderr);
}

}  // namespace cpp_proxy
