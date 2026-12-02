#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

namespace cpp_proxy {

struct UpstreamKeyConfig {
    std::string id;
    std::string name;
    std::string base_url;
    std::string api_key;
    int weight = 1;
    int max_concurrency = 32;
    bool enabled = true;
};

struct UpstreamKeyStatus {
    std::string id;
    std::string name;
    std::string base_url;
    std::string masked_key;
    int weight = 1;
    int max_concurrency = 32;
    bool enabled = true;
    bool cooling_down = false;
    std::int64_t cooldown_remaining_ms = 0;
    int in_flight = 0;
    std::uint64_t total_requests = 0;
    std::uint64_t total_errors = 0;
    std::uint64_t total_429s = 0;
    std::string last_error;
};

namespace detail {
struct KeyPoolEntry;
}

class KeyPool;

class KeyLease {
public:
    std::string key_id;
    std::string base_url;
    std::string api_key;

    KeyLease() = default;
    ~KeyLease();
    KeyLease(const KeyLease&) = delete;
    KeyLease& operator=(const KeyLease&) = delete;
    KeyLease(KeyLease&& other) noexcept;
    KeyLease& operator=(KeyLease&& other) noexcept;

    explicit operator bool() const noexcept;
    void release() noexcept;

private:
    friend class KeyPool;

    KeyLease(KeyPool* pool, const std::shared_ptr<detail::KeyPoolEntry>& entry);

    KeyPool* pool_ = nullptr;
    std::weak_ptr<detail::KeyPoolEntry> entry_;
};

class KeyPool {
public:
    KeyPool() = default;
    KeyPool(const KeyPool&) = delete;
    KeyPool& operator=(const KeyPool&) = delete;

    void load(std::vector<UpstreamKeyConfig> keys);
    bool upsert_key(const UpstreamKeyConfig& cfg);
    bool remove_key(const std::string& id);
    bool set_enabled(const std::string& id, bool enabled);
    std::size_t size() const;

    std::optional<KeyLease> acquire(std::string_view affinity_key,
                                    const std::vector<std::string>& excluded_ids = {});
    void report_success(const std::string& id);
    void report_failure(const std::string& id, int http_status, std::string_view reason,
                        int retry_after_seconds = 0);

    std::vector<UpstreamKeyStatus> snapshot() const;
    nlohmann::json to_json() const;
    static std::string mask_api_key(std::string_view key);

private:
    using Entries = std::vector<std::shared_ptr<detail::KeyPoolEntry>>;

    // Call with the pool mutex held.
    Entries::iterator find_key(const std::string& id);

    std::shared_ptr<std::mutex> mutex_ = std::make_shared<std::mutex>();
    Entries entries_;
    std::size_t cursor_ = 0;
};

}  // namespace cpp_proxy
