#include "storage.hpp"

#include <algorithm>
#include <cstdio>
#include <memory>
#include <system_error>
#include <utility>

namespace cpp_proxy {
namespace {

using nlohmann::json;

constexpr std::size_t max_pending_entries = 16384;
constexpr std::size_t batch_threshold = 64;
constexpr auto batch_interval = std::chrono::milliseconds(500);

class Statement {
public:
    Statement(sqlite3* db, const char* sql) {
        sqlite3_stmt* stmt = nullptr;
        result_ = sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr);
        stmt_.reset(stmt);
    }

    template <typename... Values>
    int bind(const Values&... values) {
        if (result_ != SQLITE_OK) return result_;
        int index = 0;
        int result = SQLITE_OK;
        if ((((result = bind_value(++index, values)) == SQLITE_OK) && ...)) return SQLITE_OK;
        return result;
    }

    template <typename... Values>
    int run(const Values&... values) {
        const int result = bind(values...);
        if (result != SQLITE_OK) return result;
        const int step_result = step();
        return step_result == SQLITE_DONE ? SQLITE_OK : step_result;
    }

    int step() { return sqlite3_step(stmt_.get()); }
    void reset() { sqlite3_reset(stmt_.get()); }
    int integer(int column) const { return sqlite3_column_int(stmt_.get(), column); }
    std::int64_t integer64(int column) const {
        return sqlite3_column_int64(stmt_.get(), column);
    }
    double real(int column) const { return sqlite3_column_double(stmt_.get(), column); }

    std::string text(int column) const {
        const auto* value = sqlite3_column_text(stmt_.get(), column);
        if (!value) return {};
        const auto size = sqlite3_column_bytes(stmt_.get(), column);
        return std::string(reinterpret_cast<const char*>(value), static_cast<std::size_t>(size));
    }

private:
    int bind_value(int index, const std::string& value) {
        return sqlite3_bind_text64(stmt_.get(), index, value.c_str(), value.size(),
                                   SQLITE_TRANSIENT, SQLITE_UTF8);
    }

    int bind_value(int index, int value) {
        return sqlite3_bind_int(stmt_.get(), index, value);
    }

    int bind_value(int index, std::int64_t value) {
        return sqlite3_bind_int64(stmt_.get(), index, value);
    }

    std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> stmt_{nullptr, sqlite3_finalize};
    int result_;
};

int execute(sqlite3* db, const char* sql) {
    Statement stmt(db, sql);
    int result = stmt.bind();
    if (result != SQLITE_OK) return result;
    do {
        result = stmt.step();
    } while (result == SQLITE_ROW);
    return result == SQLITE_DONE ? SQLITE_OK : result;
}

class Transaction {
public:
    Transaction(sqlite3* db, const char* begin_sql) : db_(db), result_(execute(db, begin_sql)) {}

    ~Transaction() {
        if (result_ == SQLITE_OK && !sqlite3_get_autocommit(db_)) {
            execute(db_, "ROLLBACK;");
        }
    }

    Transaction(const Transaction&) = delete;
    Transaction& operator=(const Transaction&) = delete;

    int result() const { return result_; }
    int commit() { return execute(db_, "COMMIT;"); }

private:
    sqlite3* db_;
    int result_;
};

bool initialize(sqlite3* db, bool in_memory) {
    // Apply the timeout before changing journal mode so startup handles a busy database.
    if (execute(db, "PRAGMA busy_timeout=5000;") != SQLITE_OK) return false;
    {
        Statement journal_mode(db, "PRAGMA journal_mode=WAL;");
        if (journal_mode.bind() != SQLITE_OK || journal_mode.step() != SQLITE_ROW) return false;
        const auto mode = journal_mode.text(0);
        if (mode != (in_memory ? "memory" : "wal") || journal_mode.step() != SQLITE_DONE) {
            return false;
        }
    }
    if (execute(db, "PRAGMA synchronous=NORMAL;") != SQLITE_OK) return false;

    constexpr const char* schema[] = {
        R"sql(
            CREATE TABLE IF NOT EXISTS upstream_keys (
                id TEXT PRIMARY KEY NOT NULL,
                name TEXT NOT NULL,
                base_url TEXT NOT NULL,
                api_key TEXT NOT NULL,
                weight INTEGER NOT NULL,
                max_concurrency INTEGER NOT NULL,
                enabled INTEGER NOT NULL,
                created_at INTEGER NOT NULL,
                updated_at INTEGER NOT NULL
            );
        )sql",
        R"sql(
            CREATE TABLE IF NOT EXISTS users (
                id TEXT PRIMARY KEY NOT NULL,
                name TEXT NOT NULL,
                key_hash TEXT NOT NULL,
                key_prefix TEXT NOT NULL,
                enabled INTEGER NOT NULL,
                max_concurrency INTEGER NOT NULL,
                rpm_limit INTEGER NOT NULL,
                token_quota INTEGER NOT NULL,
                tokens_used INTEGER NOT NULL,
                allowed_models TEXT NOT NULL,
                created_at INTEGER NOT NULL,
                updated_at INTEGER NOT NULL
            );
        )sql",
        R"sql(
            CREATE TABLE IF NOT EXISTS usage_logs (
                id INTEGER PRIMARY KEY,
                ts INTEGER NOT NULL,
                request_id TEXT NOT NULL,
                user_id TEXT NOT NULL,
                key_id TEXT NOT NULL,
                model TEXT NOT NULL,
                outcome TEXT NOT NULL,
                stream INTEGER NOT NULL,
                status INTEGER NOT NULL,
                prompt_tokens INTEGER NOT NULL,
                completion_tokens INTEGER NOT NULL,
                cache_hit_tokens INTEGER NOT NULL,
                cache_miss_tokens INTEGER NOT NULL,
                total_tokens INTEGER NOT NULL,
                ttft_ms INTEGER NOT NULL,
                duration_ms INTEGER NOT NULL
            );
        )sql",
        "CREATE INDEX IF NOT EXISTS usage_logs_ts_idx ON usage_logs (ts DESC);",
        "CREATE INDEX IF NOT EXISTS usage_logs_user_ts_idx ON usage_logs (user_id, ts DESC);",
        "CREATE INDEX IF NOT EXISTS usage_logs_key_ts_idx ON usage_logs (key_id, ts DESC);",
    };

    Transaction schema_update(db, "BEGIN IMMEDIATE;");
    if (schema_update.result() != SQLITE_OK) return false;
    for (const char* sql : schema) {
        if (execute(db, sql) != SQLITE_OK) return false;
    }
    return schema_update.commit() == SQLITE_OK;
}

json stats_row(const Statement& stmt) {
    return {
        {"requests", stmt.integer64(0)},
        {"prompt_tokens", stmt.integer64(1)},
        {"completion_tokens", stmt.integer64(2)},
        {"cache_hit_tokens", stmt.integer64(3)},
        {"cache_miss_tokens", stmt.integer64(4)},
        {"total_tokens", stmt.integer64(5)},
        {"avg_ttft_ms", stmt.real(6)},
        {"avg_duration_ms", stmt.real(7)},
    };
}

}  // namespace

Storage::~Storage() {
    close();
}

bool Storage::open(const std::string& db_path) {
    std::lock_guard<std::mutex> lifecycle_lock(lifecycle_mutex_);
    if (writer_thread_.joinable()) return false;

    sqlite3* handle = nullptr;
    const int result = sqlite3_open_v2(db_path.c_str(), &handle,
                                      SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE |
                                          SQLITE_OPEN_FULLMUTEX,
                                      nullptr);
    std::unique_ptr<sqlite3, decltype(&sqlite3_close)> connection(handle, sqlite3_close);
    if (result != SQLITE_OK || !initialize(handle, db_path == ":memory:")) return false;

    std::lock_guard<std::mutex> db_lock(db_mutex_);
    std::lock_guard<std::mutex> queue_lock(queue_mutex_);
    try {
        writer_thread_ = std::thread(&Storage::writer_loop, this);
    } catch (const std::system_error&) {
        return false;
    }
    db_ = connection.release();
    accepting_ = true;
    return true;
}

void Storage::close() {
    std::lock_guard<std::mutex> lifecycle_lock(lifecycle_mutex_);
    if (!writer_thread_.joinable()) return;
    {
        std::lock_guard<std::mutex> lock(queue_mutex_);
        accepting_ = false;
    }
    work_cv_.notify_one();
    writer_thread_.join();

    std::lock_guard<std::mutex> lock(db_mutex_);
    sqlite3_close(db_);
    db_ = nullptr;
}

bool Storage::is_open() const {
    std::lock_guard<std::mutex> lock(queue_mutex_);
    return accepting_;
}

void Storage::enqueue_usage_log(UsageLogEntry entry) {
    bool wake_writer;
    {
        std::lock_guard<std::mutex> lock(queue_mutex_);
        if (!accepting_) return;
        if (submitted_ - completed_ >= max_pending_entries) {
            ++dropped_;
            return;
        }
        queue_.push_back(std::move(entry));
        ++submitted_;
        if (queue_.size() == 1) {
            flush_deadline_ = std::chrono::steady_clock::now() + batch_interval;
        }
        wake_writer = queue_.size() == 1 || queue_.size() == batch_threshold;
    }
    if (wake_writer) work_cv_.notify_one();
}

void Storage::flush() {
    std::unique_lock<std::mutex> lock(queue_mutex_);
    const auto target = submitted_;
    if (completed_ >= target) return;
    flush_target_ = std::max(flush_target_, target);
    work_cv_.notify_one();
    flushed_cv_.wait(lock, [this, target] { return completed_ >= target; });
}

void Storage::writer_loop() {
    std::deque<UsageLogEntry> batch;
    for (;;) {
        {
            std::unique_lock<std::mutex> lock(queue_mutex_);
            work_cv_.wait(lock, [this] { return !accepting_ || !queue_.empty(); });
            if (queue_.empty()) return;
            work_cv_.wait_until(lock, flush_deadline_, [this] {
                return !accepting_ || queue_.size() >= batch_threshold ||
                       flush_target_ > completed_;
            });
            batch.swap(queue_);
        }

        int result = write_batch(batch);
        for (int retry = 0; retry < 2 && (result == SQLITE_BUSY || result == SQLITE_LOCKED); ++retry) {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            result = write_batch(batch);
        }
        const auto size = batch.size();
        if (result != SQLITE_OK) {
            std::fprintf(stderr, "storage: discarded %zu usage entries after SQLite write failure: %s\n",
                         size, sqlite3_errstr(result));
        }
        batch.clear();
        std::size_t dropped;
        {
            std::lock_guard<std::mutex> lock(queue_mutex_);
            completed_ += size;
            dropped = std::exchange(dropped_, 0);
        }
        flushed_cv_.notify_all();
        if (dropped != 0) {
            std::fprintf(stderr, "storage: usage queue full, dropped %zu new entries\n", dropped);
        }
    }
}

int Storage::write_batch(const std::deque<UsageLogEntry>& batch) {
    std::lock_guard<std::mutex> lock(db_mutex_);
    Transaction transaction(db_, "BEGIN IMMEDIATE;");
    if (transaction.result() != SQLITE_OK) return transaction.result();

    Statement insert(db_, R"sql(
        INSERT INTO usage_logs (
            ts, request_id, user_id, key_id, model, outcome, stream, status,
            prompt_tokens, completion_tokens, cache_hit_tokens, cache_miss_tokens,
            total_tokens, ttft_ms, duration_ms
        ) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?);
    )sql");
    Statement update(db_, "UPDATE users SET tokens_used = tokens_used + ? WHERE id = ?;");

    for (const auto& entry : batch) {
        int result = insert.run(entry.ts, entry.request_id, entry.user_id, entry.key_id,
                                entry.model, entry.outcome, entry.stream, entry.status,
                                entry.prompt_tokens, entry.completion_tokens,
                                entry.cache_hit_tokens, entry.cache_miss_tokens, entry.total_tokens,
                                entry.ttft_ms, entry.duration_ms);
        if (result != SQLITE_OK) return result;
        insert.reset();

        result = update.run(entry.total_tokens, entry.user_id);
        if (result != SQLITE_OK) return result;
        update.reset();
    }
    return transaction.commit();
}

std::vector<StoredKey> Storage::load_keys() {
    std::lock_guard<std::mutex> lock(db_mutex_);
    if (!db_) return {};

    Statement stmt(db_, R"sql(
        SELECT id, name, base_url, api_key, weight, max_concurrency, enabled, created_at, updated_at
        FROM upstream_keys ORDER BY id;
    )sql");
    if (stmt.bind() != SQLITE_OK) return {};

    std::vector<StoredKey> keys;
    int result;
    while ((result = stmt.step()) == SQLITE_ROW) {
        keys.push_back({stmt.text(0), stmt.text(1), stmt.text(2), stmt.text(3),
                        stmt.integer(4), stmt.integer(5), stmt.integer(6) != 0,
                        stmt.integer64(7), stmt.integer64(8)});
    }
    if (result != SQLITE_DONE) return {};
    return keys;
}

bool Storage::upsert_key(const StoredKey& key) {
    std::lock_guard<std::mutex> lock(db_mutex_);
    if (!db_) return false;

    Statement stmt(db_, R"sql(
        INSERT INTO upstream_keys (
            id, name, base_url, api_key, weight, max_concurrency, enabled, created_at, updated_at
        ) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?)
        ON CONFLICT(id) DO UPDATE SET
            name = excluded.name, base_url = excluded.base_url, api_key = excluded.api_key,
            weight = excluded.weight, max_concurrency = excluded.max_concurrency,
            enabled = excluded.enabled, created_at = excluded.created_at, updated_at = excluded.updated_at;
    )sql");
    return stmt.run(key.id, key.name, key.base_url, key.api_key, key.weight,
                    key.max_concurrency, key.enabled, key.created_at, key.updated_at) == SQLITE_OK;
}

bool Storage::delete_key(const std::string& id) {
    std::lock_guard<std::mutex> lock(db_mutex_);
    if (!db_) return false;
    Statement stmt(db_, "DELETE FROM upstream_keys WHERE id = ?;");
    return stmt.run(id) == SQLITE_OK;
}

std::vector<StoredUser> Storage::load_users() {
    std::lock_guard<std::mutex> lock(db_mutex_);
    if (!db_) return {};

    Statement stmt(db_, R"sql(
        SELECT id, name, key_hash, key_prefix, enabled, max_concurrency, rpm_limit,
               token_quota, tokens_used, allowed_models, created_at, updated_at
        FROM users ORDER BY id;
    )sql");
    if (stmt.bind() != SQLITE_OK) return {};

    std::vector<StoredUser> users;
    int result;
    while ((result = stmt.step()) == SQLITE_ROW) {
        auto models = json::parse(stmt.text(9), nullptr, false);
        if (!models.is_array() || !std::all_of(models.begin(), models.end(), [](const auto& model) {
                return model.is_string();
            })) {
            std::fputs("storage: skipped a user with an invalid allowed_models value\n", stderr);
            continue;
        }
        users.push_back({stmt.text(0), stmt.text(1), stmt.text(2), stmt.text(3),
                         stmt.integer(4) != 0, stmt.integer(5), stmt.integer(6),
                         stmt.integer64(7), stmt.integer64(8),
                         models.get<std::vector<std::string>>(), stmt.integer64(10),
                         stmt.integer64(11)});
    }
    if (result != SQLITE_DONE) return {};
    return users;
}

bool Storage::upsert_user(const StoredUser& user) {
    std::string models;
    try {
        models = json(user.allowed_models).dump();
    } catch (const json::type_error&) {
        return false;
    }

    std::lock_guard<std::mutex> lock(db_mutex_);
    if (!db_) return false;

    Statement stmt(db_, R"sql(
        INSERT INTO users (
            id, name, key_hash, key_prefix, enabled, max_concurrency, rpm_limit,
            token_quota, tokens_used, allowed_models, created_at, updated_at
        ) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)
        ON CONFLICT(id) DO UPDATE SET
            name = excluded.name, key_hash = excluded.key_hash, key_prefix = excluded.key_prefix,
            enabled = excluded.enabled, max_concurrency = excluded.max_concurrency,
            rpm_limit = excluded.rpm_limit, token_quota = excluded.token_quota,
            tokens_used = excluded.tokens_used, allowed_models = excluded.allowed_models,
            created_at = excluded.created_at, updated_at = excluded.updated_at;
    )sql");
    return stmt.run(user.id, user.name, user.key_hash, user.key_prefix, user.enabled,
                    user.max_concurrency, user.rpm_limit, user.token_quota, user.tokens_used,
                    models, user.created_at, user.updated_at) == SQLITE_OK;
}

bool Storage::delete_user(const std::string& id) {
    std::lock_guard<std::mutex> lock(db_mutex_);
    if (!db_) return false;
    Statement stmt(db_, "DELETE FROM users WHERE id = ?;");
    return stmt.run(id) == SQLITE_OK;
}

json Storage::query_stats(std::int64_t since_ts) {
    const json empty = {
        {"totals", {
            {"requests", 0}, {"prompt_tokens", 0}, {"completion_tokens", 0},
            {"cache_hit_tokens", 0}, {"cache_miss_tokens", 0}, {"total_tokens", 0},
            {"avg_ttft_ms", 0.0}, {"avg_duration_ms", 0.0},
        }},
        {"by_user", json::array()}, {"by_key", json::array()}, {"by_model", json::array()},
    };
    std::lock_guard<std::mutex> lock(db_mutex_);
    if (!db_) return empty;

    Transaction snapshot(db_, "BEGIN;");
    if (snapshot.result() != SQLITE_OK) return empty;
    json stats = empty;
    {
        Statement totals(db_, R"sql(
            SELECT COUNT(*), COALESCE(SUM(prompt_tokens), 0), COALESCE(SUM(completion_tokens), 0),
                   COALESCE(SUM(cache_hit_tokens), 0), COALESCE(SUM(cache_miss_tokens), 0),
                   COALESCE(SUM(total_tokens), 0), COALESCE(AVG(ttft_ms), 0),
                   COALESCE(AVG(duration_ms), 0)
            FROM usage_logs WHERE ts >= ?;
        )sql");
        if (totals.bind(since_ts) != SQLITE_OK || totals.step() != SQLITE_ROW) return empty;
        stats["totals"] = stats_row(totals);
    }

    constexpr const char* dimensions[][2] = {
        {"by_user", "user_id"}, {"by_key", "key_id"}, {"by_model", "model"},
    };
    Statement group(db_, R"sql(
        SELECT COUNT(*), SUM(prompt_tokens), SUM(completion_tokens), SUM(cache_hit_tokens),
               SUM(cache_miss_tokens), SUM(total_tokens), AVG(ttft_ms), AVG(duration_ms),
               CASE ?2 WHEN 'user_id' THEN user_id WHEN 'key_id' THEN key_id ELSE model END AS bucket
        FROM usage_logs WHERE ts >= ?1
        GROUP BY bucket ORDER BY COUNT(*) DESC, bucket;
    )sql");
    for (const auto& dimension : dimensions) {
        if (group.bind(since_ts, std::string(dimension[1])) != SQLITE_OK) return empty;
        auto& rows = stats[dimension[0]];
        int result;
        while ((result = group.step()) == SQLITE_ROW) {
            auto row = stats_row(group);
            row[dimension[1]] = group.text(8);
            rows.push_back(std::move(row));
        }
        if (result != SQLITE_DONE) return empty;
        group.reset();
    }
    if (snapshot.commit() != SQLITE_OK) return empty;
    return stats;
}

json Storage::query_logs(int limit, int offset, const std::string& user_id,
                         const std::string& key_id) {
    std::lock_guard<std::mutex> lock(db_mutex_);
    if (!db_) return json::array();

    Statement stmt(db_, R"sql(
        SELECT id, ts, request_id, user_id, key_id, model, outcome, stream, status,
               prompt_tokens, completion_tokens, cache_hit_tokens, cache_miss_tokens,
               total_tokens, ttft_ms, duration_ms
        FROM usage_logs
        WHERE (?1 = '' OR user_id = ?1) AND (?2 = '' OR key_id = ?2)
        ORDER BY id DESC LIMIT ?3 OFFSET ?4;
    )sql");
    if (stmt.bind(user_id, key_id, std::clamp(limit, 1, 500), std::max(offset, 0)) != SQLITE_OK) {
        return json::array();
    }

    auto logs = json::array();
    int result;
    while ((result = stmt.step()) == SQLITE_ROW) {
        logs.push_back({
            {"id", stmt.integer64(0)}, {"ts", stmt.integer64(1)}, {"request_id", stmt.text(2)},
            {"user_id", stmt.text(3)}, {"key_id", stmt.text(4)}, {"model", stmt.text(5)},
            {"outcome", stmt.text(6)}, {"stream", stmt.integer(7) != 0}, {"status", stmt.integer(8)},
            {"prompt_tokens", stmt.integer64(9)}, {"completion_tokens", stmt.integer64(10)},
            {"cache_hit_tokens", stmt.integer64(11)}, {"cache_miss_tokens", stmt.integer64(12)},
            {"total_tokens", stmt.integer64(13)}, {"ttft_ms", stmt.integer64(14)},
            {"duration_ms", stmt.integer64(15)},
        });
    }
    if (result != SQLITE_DONE) return json::array();
    return logs;
}

}  // namespace cpp_proxy
