#pragma once

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>
#include <sqlite3.h>

namespace cpp_proxy {

struct StoredKey {
    std::string id, name, base_url, api_key;
    int weight = 1;
    int max_concurrency = 32;
    bool enabled = true;
    std::int64_t created_at = 0;
    std::int64_t updated_at = 0;
};

struct StoredUser {
    std::string id, name, key_hash, key_prefix;
    bool enabled = true;
    int max_concurrency = 8;
    int rpm_limit = 60;
    std::int64_t token_quota = 0;
    std::int64_t tokens_used = 0;
    std::vector<std::string> allowed_models;
    std::int64_t created_at = 0;
    std::int64_t updated_at = 0;
};

struct UsageLogEntry {
    std::int64_t ts = 0;
    std::string request_id, user_id, key_id, model, outcome;
    bool stream = false;
    int status = 0;
    std::int64_t prompt_tokens = 0, completion_tokens = 0, cache_hit_tokens = 0,
                 cache_miss_tokens = 0, total_tokens = 0, ttft_ms = 0, duration_ms = 0;
};

class Storage {
public:
    Storage() = default;
    ~Storage();
    Storage(const Storage&) = delete;
    Storage& operator=(const Storage&) = delete;

    bool open(const std::string& db_path);
    void close();
    bool is_open() const;

    void enqueue_usage_log(UsageLogEntry entry);
    // Wait for the writer to process entries accepted before this call.
    void flush();

    std::vector<StoredKey> load_keys();
    bool upsert_key(const StoredKey& key);
    bool delete_key(const std::string& id);
    std::vector<StoredUser> load_users();
    bool upsert_user(const StoredUser& user);
    bool delete_user(const std::string& id);

    nlohmann::json query_stats(std::int64_t since_ts = 0);
    nlohmann::json query_logs(int limit = 50, int offset = 0,
                              const std::string& user_id = {}, const std::string& key_id = {});

private:
    void writer_loop();
    int write_batch(const std::deque<UsageLogEntry>& batch);

    std::mutex lifecycle_mutex_;
    std::mutex db_mutex_;
    sqlite3* db_ = nullptr;
    std::thread writer_thread_;

    // Producers only take the queue lock. SQLite and diagnostics run outside it.
    mutable std::mutex queue_mutex_;
    std::condition_variable work_cv_;
    std::condition_variable flushed_cv_;
    std::deque<UsageLogEntry> queue_;
    std::chrono::steady_clock::time_point flush_deadline_;
    bool accepting_ = false;
    std::size_t dropped_ = 0;
    std::uint64_t submitted_ = 0;
    std::uint64_t completed_ = 0;
    std::uint64_t flush_target_ = 0;
};

}  // namespace cpp_proxy
