#include "key_pool.hpp"

#include <algorithm>
#include <chrono>
#include <limits>
#include <utility>

namespace cpp_proxy {

namespace detail {

struct KeyPoolEntry {
    KeyPoolEntry(UpstreamKeyConfig config, const std::shared_ptr<std::mutex>& pool_mutex)
        : cfg(std::move(config)), mutex(pool_mutex) {}

    UpstreamKeyConfig cfg;
    // A release that overlaps pool destruction can still lock this mutex.
    const std::shared_ptr<std::mutex> mutex;
    std::chrono::steady_clock::time_point cooldown_until =
        std::chrono::steady_clock::time_point::min();
    int consecutive_failures = 0;
    int in_flight = 0;
    std::uint64_t total_requests = 0;
    std::uint64_t total_errors = 0;
    std::uint64_t total_429s = 0;
    std::string last_error;
};

}  // namespace detail

namespace {

using Clock = std::chrono::steady_clock;

bool valid_config(const UpstreamKeyConfig& cfg) {
    return !cfg.id.empty() && cfg.weight >= 1 && cfg.max_concurrency >= 1;
}

std::uint64_t affinity_hash(std::string_view affinity_key, std::string_view id) {
    constexpr std::uint64_t fnv_prime = 1099511628211ULL;
    std::uint64_t hash = 14695981039346656037ULL;
    for (unsigned char byte : affinity_key) {
        hash = (hash ^ byte) * fnv_prime;
    }
    hash = (hash ^ static_cast<unsigned char>('#')) * fnv_prime;
    for (unsigned char byte : id) {
        hash = (hash ^ byte) * fnv_prime;
    }
    return hash;
}

std::string redact_key(std::string_view reason, std::string_view key) {
    std::string error(reason);
    if (key.empty()) {
        return error;
    }

    constexpr std::string_view replacement = "[redacted]";
    std::size_t pos = 0;
    while ((pos = error.find(key, pos)) != std::string::npos) {
        error.replace(pos, key.size(), replacement);
        pos += replacement.size();
    }
    return error;
}

}  // namespace

KeyLease::KeyLease(KeyPool* pool, const std::shared_ptr<detail::KeyPoolEntry>& entry)
    : key_id(entry->cfg.id),
      base_url(entry->cfg.base_url),
      api_key(entry->cfg.api_key),
      pool_(pool),
      entry_(entry) {}

KeyLease::~KeyLease() {
    release();
}

KeyLease::KeyLease(KeyLease&& other) noexcept
    : key_id(std::move(other.key_id)),
      base_url(std::move(other.base_url)),
      api_key(std::move(other.api_key)),
      pool_(std::exchange(other.pool_, nullptr)),
      entry_(std::move(other.entry_)) {}

KeyLease& KeyLease::operator=(KeyLease&& other) noexcept {
    if (this != &other) {
        release();
        key_id = std::move(other.key_id);
        base_url = std::move(other.base_url);
        api_key = std::move(other.api_key);
        pool_ = std::exchange(other.pool_, nullptr);
        entry_ = std::move(other.entry_);
    }
    return *this;
}

KeyLease::operator bool() const noexcept {
    return pool_ != nullptr;
}

void KeyLease::release() noexcept {
    if (auto entry = entry_.lock()) {
        const std::lock_guard<std::mutex> lock(*entry->mutex);
        --entry->in_flight;
    }
    entry_.reset();
    pool_ = nullptr;
}

KeyPool::Entries::iterator KeyPool::find_key(const std::string& id) {
    return std::find_if(entries_.begin(), entries_.end(),
                        [&id](const auto& entry) { return entry->cfg.id == id; });
}

void KeyPool::load(std::vector<UpstreamKeyConfig> keys) {
    Entries replacement;
    replacement.reserve(keys.size());
    for (auto& cfg : keys) {
        if (!valid_config(cfg)) {
            continue;
        }

        const auto duplicate = std::find_if(
            replacement.begin(), replacement.end(),
            [&cfg](const auto& entry) { return entry->cfg.id == cfg.id; });
        if (duplicate == replacement.end()) {
            replacement.push_back(std::make_shared<detail::KeyPoolEntry>(std::move(cfg), mutex_));
        } else {
            (*duplicate)->cfg = std::move(cfg);
        }
    }

    const std::lock_guard<std::mutex> lock(*mutex_);
    for (auto& entry : replacement) {
        const auto existing = find_key(entry->cfg.id);
        if (existing != entries_.end()) {
            (*existing)->cfg = std::move(entry->cfg);
            entry = *existing;
        }
    }
    entries_.swap(replacement);
    cursor_ = 0;
}

bool KeyPool::upsert_key(const UpstreamKeyConfig& cfg) {
    if (!valid_config(cfg)) {
        return false;
    }

    UpstreamKeyConfig replacement = cfg;
    const std::lock_guard<std::mutex> lock(*mutex_);
    const auto existing = find_key(cfg.id);
    if (existing == entries_.end()) {
        entries_.push_back(
            std::make_shared<detail::KeyPoolEntry>(std::move(replacement), mutex_));
    } else {
        (*existing)->cfg = std::move(replacement);
    }
    return true;
}

bool KeyPool::remove_key(const std::string& id) {
    const std::lock_guard<std::mutex> lock(*mutex_);
    const auto existing = find_key(id);
    if (existing == entries_.end()) {
        return false;
    }

    const auto index = static_cast<std::size_t>(existing - entries_.begin());
    entries_.erase(existing);
    if (index < cursor_) {
        --cursor_;
    }
    if (cursor_ == entries_.size()) {
        cursor_ = 0;
    }
    return true;
}

bool KeyPool::set_enabled(const std::string& id, bool enabled) {
    const std::lock_guard<std::mutex> lock(*mutex_);
    const auto existing = find_key(id);
    if (existing == entries_.end()) {
        return false;
    }
    (*existing)->cfg.enabled = enabled;
    return true;
}

std::size_t KeyPool::size() const {
    const std::lock_guard<std::mutex> lock(*mutex_);
    return entries_.size();
}

std::optional<KeyLease> KeyPool::acquire(std::string_view affinity_key,
                                         const std::vector<std::string>& excluded_ids) {
    const std::lock_guard<std::mutex> lock(*mutex_);
    const auto now = Clock::now();
    const auto count = entries_.size();
    auto least_loaded = count;
    auto preferred = count;
    double lowest_load = 0.0;
    std::uint64_t preferred_hash = 0;

    for (std::size_t offset = 0; offset < count; ++offset) {
        const auto index = (cursor_ + offset) % count;
        const auto& entry = *entries_[index];
        const auto& cfg = entry.cfg;
        if (!cfg.enabled || now < entry.cooldown_until ||
            entry.in_flight >= cfg.max_concurrency ||
            std::find(excluded_ids.begin(), excluded_ids.end(), cfg.id) != excluded_ids.end()) {
            continue;
        }

        const auto load = static_cast<double>(entry.in_flight) / cfg.weight;
        if (least_loaded == count || load < lowest_load ||
            (load == lowest_load && entry.in_flight < entries_[least_loaded]->in_flight)) {
            least_loaded = index;
            lowest_load = load;
        }

        if (!affinity_key.empty()) {
            const auto hash = affinity_hash(affinity_key, cfg.id);
            if (preferred == count || hash > preferred_hash ||
                (hash == preferred_hash && cfg.id < entries_[preferred]->cfg.id)) {
                preferred = index;
                preferred_hash = hash;
            }
        }
    }

    if (least_loaded == count) {
        return std::nullopt;
    }

    auto selected = least_loaded;
    if (preferred != count) {
        const auto& entry = *entries_[preferred];
        const auto utilization = static_cast<double>(entry.in_flight) / entry.cfg.max_concurrency;
        if (utilization < 0.85) {
            selected = preferred;
        }
    }

    auto& entry = entries_[selected];
    KeyLease lease(this, entry);
    ++entry->in_flight;
    ++entry->total_requests;
    cursor_ = (selected + 1) % count;
    return lease;
}

void KeyPool::report_success(const std::string& id) {
    const std::lock_guard<std::mutex> lock(*mutex_);
    const auto existing = find_key(id);
    if (existing != entries_.end()) {
        (*existing)->consecutive_failures = 0;
        (*existing)->last_error.clear();
    }
}

void KeyPool::report_failure(const std::string& id, int http_status, std::string_view reason,
                             int retry_after_seconds) {
    const std::lock_guard<std::mutex> lock(*mutex_);
    const auto existing = find_key(id);
    if (existing == entries_.end()) {
        return;
    }

    auto& entry = **existing;
    entry.last_error = redact_key(reason, entry.cfg.api_key);
    ++entry.total_errors;
    if (entry.consecutive_failures < std::numeric_limits<int>::max()) {
        ++entry.consecutive_failures;
    }

    int cooldown_seconds = 0;
    if (http_status == 429) {
        ++entry.total_429s;
        cooldown_seconds = retry_after_seconds > 0
            ? retry_after_seconds
            : std::min(60, 2 << std::min(entry.consecutive_failures, 4));
    } else if (http_status == 401 || http_status == 402) {
        cooldown_seconds = 600;
    } else if ((http_status >= 500 || http_status == 0) && entry.consecutive_failures >= 2) {
        cooldown_seconds = 2 * std::min(15, entry.consecutive_failures);
    }

    if (cooldown_seconds > 0) {
        const auto until = Clock::now() + std::chrono::seconds(cooldown_seconds);
        entry.cooldown_until = std::max(entry.cooldown_until, until);
    }
}

std::vector<UpstreamKeyStatus> KeyPool::snapshot() const {
    const std::lock_guard<std::mutex> lock(*mutex_);
    const auto now = Clock::now();
    std::vector<UpstreamKeyStatus> statuses;
    statuses.reserve(entries_.size());
    for (const auto& entry : entries_) {
        const auto& cfg = entry->cfg;
        const bool cooling_down = now < entry->cooldown_until;
        const auto remaining_ms = cooling_down
            ? std::chrono::ceil<std::chrono::milliseconds>(entry->cooldown_until - now).count()
            : 0;

        statuses.push_back({cfg.id, cfg.name, cfg.base_url, mask_api_key(cfg.api_key),
                            cfg.weight, cfg.max_concurrency, cfg.enabled, cooling_down,
                            remaining_ms, entry->in_flight, entry->total_requests,
                            entry->total_errors, entry->total_429s, entry->last_error});
    }
    return statuses;
}

nlohmann::json KeyPool::to_json() const {
    auto result = nlohmann::json::array();
    for (const auto& status : snapshot()) {
        result.push_back({
            {"id", status.id},
            {"name", status.name},
            {"base_url", status.base_url},
            {"masked_key", status.masked_key},
            {"weight", status.weight},
            {"max_concurrency", status.max_concurrency},
            {"enabled", status.enabled},
            {"cooling_down", status.cooling_down},
            {"cooldown_remaining_ms", status.cooldown_remaining_ms},
            {"in_flight", status.in_flight},
            {"total_requests", status.total_requests},
            {"total_errors", status.total_errors},
            {"total_429s", status.total_429s},
            {"last_error", status.last_error},
        });
    }
    return result;
}

std::string KeyPool::mask_api_key(std::string_view key) {
    if (key.empty()) {
        return {};
    }
    if (key.size() <= 7) {
        return "****";
    }

    std::string masked = key.substr(0, 3) == "sk-" ? "sk-****" : "****";
    masked.append(key.substr(key.size() - 4));
    return masked;
}

}  // namespace cpp_proxy
