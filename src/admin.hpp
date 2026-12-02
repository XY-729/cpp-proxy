#pragma once

#include <mutex>
#include <string>
#include <string_view>

namespace cpp_proxy {

class AuthManager;
class KeyPool;
class Metrics;
class Storage;

struct AdminHttpResponse {
    int status = 200;
    std::string status_text = "OK";
    std::string content_type = "application/json; charset=utf-8";
    std::string body;
};

class AdminRouter {
public:
    AdminRouter(KeyPool& key_pool, AuthManager& auth, Storage* storage,
                const Metrics* metrics = nullptr);

    // Handles /admin and /admin/... targets, including optional query strings.
    AdminHttpResponse handle(std::string_view method,
                             std::string_view target,
                             std::string_view authorization_header,
                             std::string_view body);

private:
    KeyPool& key_pool_;
    AuthManager& auth_;
    Storage* storage_; // Nullable when SQLite persistence is disabled.
    const Metrics* metrics_; // Nullable in unit tests.
    std::mutex mutex_; // Serializes admin read-modify-write operations.
};

} // namespace cpp_proxy
