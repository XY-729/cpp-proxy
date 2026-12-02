#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

namespace cpp_proxy {

struct UserRecord {
    std::string id;
    std::string name;
    std::string key_hash;
    std::string key_prefix; // Display prefix of the virtual key.
    bool enabled = true;
    int max_concurrency = 8;
    int rpm_limit = 60;
    std::int64_t token_quota = 0;
    std::int64_t tokens_used = 0;
    std::vector<std::string> allowed_models;
};

enum class AuthError {
    ok,
    unauthorized,
    disabled,
    model_forbidden,
    quota_exceeded,
    rate_limited,
    concurrency_limited
};

namespace detail {
struct AuthUserState;
}

class UserLease {
public:
    ~UserLease();
    UserLease(UserLease&& other) noexcept;
    UserLease& operator=(UserLease&& other) noexcept;
    UserLease(const UserLease&) = delete;
    UserLease& operator=(const UserLease&) = delete;

    std::string user_id;
    std::string user_name;

private:
    friend class AuthManager;

    UserLease(std::string user_id, std::string user_name,
              std::shared_ptr<detail::AuthUserState> state) noexcept;
    void release() noexcept;

    std::shared_ptr<detail::AuthUserState> state_;
};

struct AuthDecision {
    AuthError error = AuthError::ok;
    std::optional<UserLease> lease;
    std::string message;

    int http_status() const;
};

class AuthManager {
public:
    AuthManager();
    ~AuthManager();
    AuthManager(const AuthManager&) = delete;
    AuthManager& operator=(const AuthManager&) = delete;

    void configure(bool require_auth, std::string admin_token);
    bool auth_required() const;
    bool verify_admin_token(std::string_view authorization_header) const;

    void load_users(std::vector<UserRecord> users);
    bool upsert_user(const UserRecord& user);
    bool remove_user(const std::string& user_id);
    AuthDecision authorize(std::string_view authorization_header, std::string_view model);
    void record_tokens(const std::string& user_id, std::int64_t total_tokens);
    std::vector<UserRecord> list_users() const;
    nlohmann::json users_to_json() const;

private:
    struct State;
    std::unique_ptr<State> state_;
};

} // namespace cpp_proxy
