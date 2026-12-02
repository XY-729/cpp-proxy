#include "auth.hpp"

#include "crypto.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <deque>
#include <limits>
#include <map>
#include <mutex>
#include <unordered_map>
#include <utility>

namespace cpp_proxy {

struct detail::AuthUserState {
    // A lease can release this counter after its user or manager has been removed.
    std::atomic<std::size_t> in_flight{0};
    std::deque<std::chrono::steady_clock::time_point> requests;
};

namespace {

std::string_view bearer_token(std::string_view header)
{
    constexpr std::string_view prefix = "bearer ";
    const auto first = header.find_first_not_of(" \t");
    if (first == std::string_view::npos) {
        return {};
    }
    header.remove_prefix(first);
    if (header.size() < prefix.size()) {
        return {};
    }
    for (std::size_t i = 0; i < prefix.size(); ++i) {
        char ch = header[i];
        if (ch >= 'A' && ch <= 'Z') {
            ch = static_cast<char>(ch - 'A' + 'a');
        }
        if (ch != prefix[i]) {
            return {};
        }
    }

    header.remove_prefix(prefix.size());
    const auto token_start = header.find_first_not_of(" \t");
    if (token_start == std::string_view::npos) {
        return {};
    }
    const auto token_end = header.find_last_not_of(" \t");
    const auto token = header.substr(token_start, token_end - token_start + 1);
    if (token.find_first_of(" \t\r\n") != std::string_view::npos) {
        return {};
    }
    return token;
}

struct UserEntry {
    UserRecord record;
    std::shared_ptr<detail::AuthUserState> live;
};

struct UserStore {
    bool upsert(UserRecord user, std::shared_ptr<detail::AuthUserState> live = {})
    {
        if (user.id.empty() || user.key_hash.empty()) {
            return false;
        }
        const auto existing = by_id.find(user.id);
        const auto key_owner = by_hash.find(user.key_hash);
        if (key_owner != by_hash.end()
            && (existing == by_id.end() || key_owner->second != &existing->second)) {
            return false;
        }

        if (existing != by_id.end()) {
            auto& entry = existing->second;
            if (user.key_hash != entry.record.key_hash) {
                by_hash.emplace(user.key_hash, &entry);
                by_hash.erase(entry.record.key_hash);
            }
            entry.record = std::move(user);
            return true;
        }

        if (!live) {
            live = std::make_shared<detail::AuthUserState>();
        }
        const auto id = user.id;
        const auto inserted = by_id.emplace(id, UserEntry{std::move(user), std::move(live)}).first;
        try {
            by_hash.emplace(inserted->second.record.key_hash, &inserted->second);
        } catch (...) {
            by_id.erase(inserted);
            throw;
        }
        return true;
    }

    std::map<std::string, UserEntry> by_id;
    std::unordered_map<std::string, UserEntry*> by_hash;
};

} // namespace

struct AuthManager::State {
    std::mutex mutex;
    bool require_auth = false;
    std::string admin_token;
    UserStore users;
};

UserLease::UserLease(std::string id, std::string name,
                     std::shared_ptr<detail::AuthUserState> state) noexcept
    : user_id(std::move(id)), user_name(std::move(name)), state_(std::move(state))
{
}

UserLease::UserLease(UserLease&& other) noexcept = default;

UserLease& UserLease::operator=(UserLease&& other) noexcept
{
    if (this != &other) {
        release();
        user_id = std::move(other.user_id);
        user_name = std::move(other.user_name);
        state_ = std::move(other.state_);
    }
    return *this;
}

UserLease::~UserLease()
{
    release();
}

void UserLease::release() noexcept
{
    if (state_) {
        state_->in_flight.fetch_sub(1, std::memory_order_relaxed);
        state_.reset();
    }
}

int AuthDecision::http_status() const
{
    switch (error) {
    case AuthError::ok:
        return 200;
    case AuthError::unauthorized:
        return 401;
    case AuthError::disabled:
    case AuthError::model_forbidden:
    case AuthError::quota_exceeded:
        return 403;
    case AuthError::rate_limited:
    case AuthError::concurrency_limited:
        return 429;
    }
    return 500;
}

AuthManager::AuthManager() : state_(std::make_unique<State>()) {}
AuthManager::~AuthManager() = default;

void AuthManager::configure(bool require_auth, std::string admin_token)
{
    const std::lock_guard<std::mutex> lock(state_->mutex);
    state_->require_auth = require_auth;
    state_->admin_token = std::move(admin_token);
}

bool AuthManager::auth_required() const
{
    const std::lock_guard<std::mutex> lock(state_->mutex);
    return state_->require_auth;
}

bool AuthManager::verify_admin_token(std::string_view authorization_header) const
{
    const auto token = bearer_token(authorization_header);
    const std::lock_guard<std::mutex> lock(state_->mutex);
    return !token.empty() && constant_time_equals(token, state_->admin_token);
}

void AuthManager::load_users(std::vector<UserRecord> users)
{
    UserStore replacement;
    const std::lock_guard<std::mutex> lock(state_->mutex);
    for (auto& user : users) {
        const auto old = state_->users.by_id.find(user.id);
        auto live = old == state_->users.by_id.end() ? nullptr : old->second.live;
        replacement.upsert(std::move(user), std::move(live));
    }
    // Map nodes keep their addresses through swap, preserving the hash index.
    state_->users.by_id.swap(replacement.by_id);
    state_->users.by_hash.swap(replacement.by_hash);
}

bool AuthManager::upsert_user(const UserRecord& user)
{
    const std::lock_guard<std::mutex> lock(state_->mutex);
    return state_->users.upsert(user);
}

bool AuthManager::remove_user(const std::string& user_id)
{
    const std::lock_guard<std::mutex> lock(state_->mutex);
    auto& users = state_->users;
    const auto entry = users.by_id.find(user_id);
    if (entry == users.by_id.end()) {
        return false;
    }
    users.by_hash.erase(entry->second.record.key_hash);
    users.by_id.erase(entry);
    return true;
}

AuthDecision AuthManager::authorize(std::string_view authorization_header, std::string_view model)
{
    const std::lock_guard<std::mutex> lock(state_->mutex);
    if (!state_->require_auth) {
        return {};
    }

    const auto token = bearer_token(authorization_header);
    if (token.empty()) {
        return {AuthError::unauthorized, std::nullopt, "Bearer token required"};
    }
    const auto match = state_->users.by_hash.find(sha256_hex(token));
    if (match == state_->users.by_hash.end()) {
        return {AuthError::unauthorized, std::nullopt, "Invalid bearer token"};
    }

    const auto& entry = *match->second;
    const auto& user = entry.record;
    auto& live = *entry.live;
    if (!user.enabled) {
        return {AuthError::disabled, std::nullopt, "User is disabled"};
    }
    if (!model.empty() && !user.allowed_models.empty()
        && std::find(user.allowed_models.begin(), user.allowed_models.end(), model)
               == user.allowed_models.end()) {
        return {AuthError::model_forbidden, std::nullopt, "Model is forbidden"};
    }
    if (user.token_quota > 0 && user.tokens_used >= user.token_quota) {
        return {AuthError::quota_exceeded, std::nullopt, "Token quota exceeded"};
    }

    const auto now = std::chrono::steady_clock::now();
    const auto cutoff = now - std::chrono::seconds(60);
    while (!live.requests.empty() && live.requests.front() <= cutoff) {
        live.requests.pop_front();
    }
    if (user.rpm_limit > 0 && live.requests.size() >= static_cast<std::size_t>(user.rpm_limit)) {
        return {AuthError::rate_limited, std::nullopt, "Requests per minute limit exceeded"};
    }
    if (user.max_concurrency > 0
        && live.in_flight.load(std::memory_order_relaxed)
               >= static_cast<std::size_t>(user.max_concurrency)) {
        return {AuthError::concurrency_limited, std::nullopt, "Concurrency limit exceeded"};
    }

    // Copy the identity before changing the live counters.
    auto user_id = user.id;
    auto user_name = user.name;
    live.requests.push_back(now);
    live.in_flight.fetch_add(1, std::memory_order_relaxed);
    return {AuthError::ok, UserLease(std::move(user_id), std::move(user_name), entry.live), {}};
}

void AuthManager::record_tokens(const std::string& user_id, std::int64_t total_tokens)
{
    if (total_tokens <= 0) {
        return;
    }

    const std::lock_guard<std::mutex> lock(state_->mutex);
    const auto entry = state_->users.by_id.find(user_id);
    if (entry != state_->users.by_id.end()) {
        auto& used = entry->second.record.tokens_used;
        const auto max = std::numeric_limits<std::int64_t>::max();
        used = used > max - total_tokens ? max : used + total_tokens;
    }
}

std::vector<UserRecord> AuthManager::list_users() const
{
    const std::lock_guard<std::mutex> lock(state_->mutex);
    std::vector<UserRecord> users;
    users.reserve(state_->users.by_id.size());
    for (const auto& item : state_->users.by_id) {
        users.push_back(item.second.record);
    }
    return users;
}

nlohmann::json AuthManager::users_to_json() const
{
    const std::lock_guard<std::mutex> lock(state_->mutex);
    auto result = nlohmann::json::array();
    for (const auto& item : state_->users.by_id) {
        const auto& entry = item.second;
        const auto& user = entry.record;
        result.push_back({
            {"id", user.id},
            {"name", user.name},
            {"key_prefix", user.key_prefix},
            {"enabled", user.enabled},
            {"max_concurrency", user.max_concurrency},
            {"rpm_limit", user.rpm_limit},
            {"token_quota", user.token_quota},
            {"tokens_used", user.tokens_used},
            {"allowed_models", user.allowed_models},
            {"in_flight", entry.live->in_flight.load(std::memory_order_relaxed)}
        });
    }
    return result;
}

} // namespace cpp_proxy
