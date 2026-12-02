#include "admin.hpp"

#include "auth.hpp"
#include "crypto.hpp"
#include "key_pool.hpp"
#include "metrics.hpp"
#include "storage.hpp"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <functional>
#include <limits>
#include <map>
#include <optional>
#include <system_error>
#include <utility>
#include <vector>

namespace cpp_proxy {
namespace {

using json = nlohmann::json;
using Query = std::map<std::string, std::string, std::less<>>;
constexpr char default_base_url[] = "https://api.deepseek.com/chat/completions";

AdminHttpResponse reply(int status, const char* status_text, const json& body)
{
    AdminHttpResponse response;
    response.status = status;
    response.status_text = status_text;
    response.body = body.dump(-1, ' ', false, json::error_handler_t::replace);
    return response;
}

AdminHttpResponse error(int status, const char* status_text, const char* message)
{
    return reply(status, status_text, {{"error", {{"message", message}}}});
}

AdminHttpResponse bad_request(const char* message)
{
    return error(400, "Bad Request", message);
}

AdminHttpResponse not_found()
{
    return error(404, "Not Found", "not found");
}

AdminHttpResponse method_not_allowed()
{
    return error(405, "Method Not Allowed", "method not allowed");
}

AdminHttpResponse storage_error()
{
    return error(500, "Internal Server Error", "could not update storage");
}

int hex_digit(char ch)
{
    if (ch >= '0' && ch <= '9') return ch - '0';
    if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
    if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
    return -1;
}

std::optional<std::string> url_decode(std::string_view value)
{
    std::string decoded;
    decoded.reserve(value.size());
    for (std::size_t pos = 0; pos < value.size(); ++pos) {
        char ch = value[pos];
        if (ch == '%') {
            if (value.size() - pos < 3) return std::nullopt;
            const int high = hex_digit(value[pos + 1]);
            const int low = hex_digit(value[pos + 2]);
            if (high < 0 || low < 0) return std::nullopt;
            ch = static_cast<char>(high * 16 + low);
            pos += 2;
        } else if (ch == '+') {
            ch = ' ';
        }
        if (static_cast<unsigned char>(ch) < 0x20 || ch == '\x7f') return std::nullopt;
        decoded += ch;
    }
    return decoded;
}

std::optional<Query> parse_query(std::string_view query)
{
    Query result;
    while (!query.empty()) {
        const auto end = query.find('&');
        const auto pair = query.substr(0, end);
        const auto equals = pair.find('=');
        auto name = url_decode(pair.substr(0, equals));
        auto value = url_decode(equals == pair.npos ? std::string_view{} : pair.substr(equals + 1));
        if (!name || !value) return std::nullopt;
        result.emplace(std::move(*name), std::move(*value));
        if (end == query.npos) break;
        query.remove_prefix(end + 1);
    }
    return result;
}

bool query_integer(const Query& query, std::string_view name, std::int64_t& number)
{
    const auto field = query.find(name);
    if (field == query.end()) return true;
    const auto& value = field->second;
    const auto end = value.data() + value.size();
    const auto parsed = std::from_chars(value.data(), end, number);
    return parsed.ec == std::errc{} && parsed.ptr == end;
}

std::string query_string(const Query& query, std::string_view name)
{
    const auto field = query.find(name);
    return field == query.end() ? std::string{} : field->second;
}

bool has_control(std::string_view value)
{
    return std::any_of(value.begin(), value.end(),
                       [](unsigned char ch) { return ch < 0x20 || ch == 0x7f; });
}

bool read_string(const json& body, const char* name, std::string& value)
{
    const auto field = body.find(name);
    if (field == body.end()) return true;
    const auto* data = field->get_ptr<const std::string*>();
    if (!data || has_control(*data)) return false;
    value = *data;
    return true;
}

bool read_bool(const json& body, const char* name, bool& value)
{
    const auto field = body.find(name);
    if (field == body.end()) return true;
    const auto* data = field->get_ptr<const json::boolean_t*>();
    if (!data) return false;
    value = *data;
    return true;
}

template<class Integer>
bool read_integer(const json& body, const char* name, Integer& value, Integer minimum)
{
    const auto field = body.find(name);
    if (field == body.end()) return true;
    constexpr auto maximum = std::numeric_limits<Integer>::max();
    if (const auto* number = field->get_ptr<const json::number_unsigned_t*>()) {
        if (*number < static_cast<std::uint64_t>(minimum)
            || *number > static_cast<std::uint64_t>(maximum)) return false;
        value = static_cast<Integer>(*number);
        return true;
    }
    const auto* number = field->get_ptr<const json::number_integer_t*>();
    if (!number || *number < minimum || *number > maximum) return false;
    value = static_cast<Integer>(*number);
    return true;
}

bool read_models(const json& body, std::vector<std::string>& models)
{
    const auto field = body.find("allowed_models");
    if (field == body.end()) return true;
    if (!field->is_array()) return false;
    models.clear();
    for (const auto& model : *field) {
        const auto* value = model.get_ptr<const std::string*>();
        if (!value) return false;
        models.push_back(*value);
    }
    return true;
}

bool read_id(const json& body, std::string& id)
{
    if (!body.contains("id")) {
        id = generate_request_id();
        return true;
    }
    return read_string(body, "id", id) && !id.empty();
}

std::int64_t unix_now()
{
    return std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
}

template<class Record>
auto find_by_id(const std::vector<Record>& records, const std::string& id)
{
    return std::find_if(records.begin(), records.end(),
                        [&id](const Record& record) { return record.id == id; });
}

AdminHttpResponse deleted(const std::string& id)
{
    return reply(200, "OK", {{"deleted", true}, {"id", id}});
}

AdminHttpResponse key_reply(int status, const char* status_text, const UpstreamKeyConfig& key,
                            const std::string& masked)
{
    return reply(status, status_text, {
        {"id", key.id}, {"name", key.name}, {"base_url", key.base_url},
        {"masked_key", masked}, {"weight", key.weight},
        {"max_concurrency", key.max_concurrency}, {"enabled", key.enabled},
    });
}

AdminHttpResponse handle_keys(KeyPool& pool, Storage* storage, std::string_view method,
                              std::string id, std::string_view body)
{
    const bool create = id.empty();
    if (create && method == "GET") return reply(200, "OK", {{"keys", pool.to_json()}});
    if (create ? method != "POST" : method != "PATCH" && method != "DELETE") {
        return method_not_allowed();
    }

    json fields;
    if (method != "DELETE") {
        fields = json::parse(body, nullptr, false);
        if (!fields.is_object()) return bad_request("expected a JSON object");
        if (create && !read_id(fields, id)) return bad_request("invalid id");
    }

    const auto stored_keys = storage ? storage->load_keys() : std::vector<StoredKey>{};
    const auto stored = find_by_id(stored_keys, id);
    const bool persisted = stored != stored_keys.end();
    const auto live_keys = create || persisted ? std::vector<UpstreamKeyStatus>{} : pool.snapshot();
    const auto live = find_by_id(live_keys, id);
    if (!create && !persisted && live == live_keys.end()) return not_found();
    if (method == "DELETE") {
        if (storage && !storage->delete_key(id)) return storage_error();
        pool.remove_key(id);
        return deleted(id);
    }

    UpstreamKeyConfig key;
    key.id = id;
    key.base_url = default_base_url;
    if (!create && persisted) {
        key = {id, stored->name, stored->base_url, stored->api_key, stored->weight,
               stored->max_concurrency, stored->enabled};
    } else if (!create) {
        key = {id, live->name, live->base_url, {}, live->weight, live->max_concurrency, live->enabled};
    }

    std::string secret;
    if (!read_string(fields, "name", key.name)
        || !read_string(fields, "base_url", key.base_url)
        || (fields.contains("base_url") && key.base_url.empty())
        || !read_string(fields, "api_key", secret)
        || !read_integer(fields, "weight", key.weight, 1)
        || !read_integer(fields, "max_concurrency", key.max_concurrency, 1)
        || !read_bool(fields, "enabled", key.enabled)) {
        return bad_request("invalid key fields");
    }
    if (!secret.empty()) key.api_key = std::move(secret);

    if (create && key.api_key.empty()) return bad_request("api_key is required");
    if (!create && !persisted && key.api_key.empty()) {
        if (fields.contains("name") || fields.contains("base_url") || fields.contains("weight")
            || fields.contains("max_concurrency")) {
            return bad_request("api_key is required to update these fields");
        }
        if (fields.contains("enabled") && !pool.set_enabled(id, key.enabled)) return not_found();
        return key_reply(200, "OK", key, live->masked_key);
    }

    if (key.weight < 1 || key.max_concurrency < 1) return bad_request("invalid key fields");
    if (storage) {
        const auto now = unix_now();
        if (!storage->upsert_key({id, key.name, key.base_url, key.api_key, key.weight,
                                  key.max_concurrency, key.enabled,
                                  persisted ? stored->created_at : now, now})) {
            return storage_error();
        }
    }
    if (!pool.upsert_key(key)) return bad_request("invalid key fields");
    return key_reply(create ? 201 : 200, create ? "Created" : "OK", key,
                     KeyPool::mask_api_key(key.api_key));
}

bool prefix_is_secret(const UserRecord& user)
{
    return !user.key_prefix.empty() && sha256_hex(user.key_prefix) == user.key_hash;
}

json list_users(AuthManager& auth)
{
    auto users = auth.users_to_json();
    // A custom key of at most 14 bytes can be identical to its stored prefix.
    const auto records = auth.list_users();
    for (const auto& record : records) {
        if (!prefix_is_secret(record)) continue;
        auto row = std::find_if(users.begin(), users.end(), [&record](const json& user) {
            return user["id"] == record.id && user["key_prefix"] == record.key_prefix;
        });
        if (row != users.end()) (*row)["key_prefix"] = "****";
    }
    return users;
}

AdminHttpResponse user_reply(bool create, const UserRecord& user, const std::string& plain_key)
{
    json result = {
        {"id", user.id}, {"name", user.name}, {"enabled", user.enabled},
        {"key_prefix", plain_key.empty() && prefix_is_secret(user) ? "****" : user.key_prefix},
        {"max_concurrency", user.max_concurrency}, {"rpm_limit", user.rpm_limit},
        {"token_quota", user.token_quota}, {"tokens_used", user.tokens_used},
        {"allowed_models", user.allowed_models},
    };
    if (!plain_key.empty()) result["api_key"] = plain_key;
    return reply(create ? 201 : 200, create ? "Created" : "OK", result);
}

AdminHttpResponse handle_users(AuthManager& auth, Storage* storage, std::string_view method,
                               std::string id, std::string_view body)
{
    const bool create = id.empty();
    if (create && method == "GET") return reply(200, "OK", {{"users", list_users(auth)}});
    if (create ? method != "POST" : method != "PATCH" && method != "DELETE") {
        return method_not_allowed();
    }

    json fields;
    if (method != "DELETE") {
        fields = json::parse(body, nullptr, false);
        if (!fields.is_object()) return bad_request("expected a JSON object");
        if (create && !read_id(fields, id)) return bad_request("invalid id");
    }

    const auto live_users = auth.list_users();
    const auto live = find_by_id(live_users, id);
    if (storage && method != "DELETE") storage->flush();
    const auto stored_users = storage ? storage->load_users() : std::vector<StoredUser>{};
    const auto stored = find_by_id(stored_users, id);
    const bool persisted = stored != stored_users.end();
    if (!create && live == live_users.end() && !persisted) return not_found();
    if (method == "DELETE") {
        if (storage && !storage->delete_user(id)) return storage_error();
        auth.remove_user(id);
        return deleted(id);
    }

    UserRecord user;
    user.id = id;
    if (!create && live != live_users.end()) {
        user = *live;
    } else if (!create) {
        user = {id, stored->name, stored->key_hash, stored->key_prefix, stored->enabled,
                stored->max_concurrency, stored->rpm_limit, stored->token_quota,
                stored->tokens_used, stored->allowed_models};
    } else if (live != live_users.end()) {
        user.tokens_used = live->tokens_used;
    } else if (persisted) {
        user.tokens_used = stored->tokens_used;
    }

    bool rotate = false;
    if (!read_string(fields, "name", user.name)
        || ((create || fields.contains("name")) && user.name.empty())
        || !read_bool(fields, "enabled", user.enabled)
        || !read_integer(fields, "max_concurrency", user.max_concurrency, 0)
        || !read_integer(fields, "rpm_limit", user.rpm_limit, 0)
        || !read_integer(fields, "token_quota", user.token_quota, std::int64_t{0})
        || !read_models(fields, user.allowed_models)
        || (!create && !read_bool(fields, "rotate_key", rotate))) {
        return bad_request("invalid user fields");
    }

    std::string plain_key;
    if (create && fields.contains("api_key")) {
        if (!read_string(fields, "api_key", plain_key)
            || plain_key.empty() || plain_key.find(' ') != plain_key.npos) {
            return bad_request("invalid api_key");
        }
    } else if (create || rotate) {
        plain_key = generate_virtual_key();
    }
    if (!plain_key.empty()) {
        user.key_hash = sha256_hex(plain_key);
        user.key_prefix = plain_key.substr(0, 14);
    }

    const auto duplicate_key = [&user](const auto& other) {
        return other.id != user.id && other.key_hash == user.key_hash;
    };
    if (user.key_hash.empty()
        || std::any_of(live_users.begin(), live_users.end(), duplicate_key)
        || std::any_of(stored_users.begin(), stored_users.end(), duplicate_key)) {
        return bad_request("invalid or duplicate virtual key");
    }

    if (storage) {
        const auto now = unix_now();
        const auto tokens_used = persisted ? stored->tokens_used : user.tokens_used;
        if (!storage->upsert_user({id, user.name, user.key_hash, user.key_prefix, user.enabled,
                                   user.max_concurrency, user.rpm_limit, user.token_quota,
                                   tokens_used, user.allowed_models,
                                   persisted ? stored->created_at : now, now})) {
            return storage_error();
        }
    }
    if (!auth.upsert_user(user)) return bad_request("invalid or duplicate virtual key");
    return user_reply(create, user, plain_key);
}

AdminHttpResponse handle_dashboard(KeyPool& pool, Storage* storage, std::string_view route,
                                   std::string_view method, std::string_view query_string_view)
{
    if (method != "GET") return method_not_allowed();
    const auto query = parse_query(query_string_view);
    if (!query) return bad_request("invalid query encoding");

    if (route == "stats") {
        std::int64_t since = 0;
        if (!query_integer(*query, "since", since)) return bad_request("invalid since");
        json stats = {{"totals", json::object()}, {"storage_enabled", false}};
        if (storage) {
            storage->flush();
            stats = storage->query_stats(since);
        }
        stats["keys_summary"] = pool.to_json();
        return reply(200, "OK", stats);
    }

    std::int64_t limit = 50;
    std::int64_t offset = 0;
    if (!query_integer(*query, "limit", limit) || !query_integer(*query, "offset", offset)) {
        return bad_request("invalid limit or offset");
    }
    if (!storage) {
        return reply(200, "OK", {{"logs", json::array()}, {"storage_enabled", false}});
    }
    storage->flush();
    return reply(200, "OK", {{"logs", storage->query_logs(
        static_cast<int>(std::clamp(limit, std::int64_t{1}, std::int64_t{500})),
        static_cast<int>(std::clamp(offset, std::int64_t{0},
                                    std::int64_t{std::numeric_limits<int>::max()})),
        query_string(*query, "user_id"), query_string(*query, "key_id"))}});
}

} // namespace

AdminRouter::AdminRouter(KeyPool& key_pool, AuthManager& auth, Storage* storage,
                         const Metrics* metrics)
    : key_pool_(key_pool), auth_(auth), storage_(storage), metrics_(metrics)
{
}

AdminHttpResponse AdminRouter::handle(std::string_view method, std::string_view target,
                                      std::string_view authorization_header, std::string_view body)
{
    constexpr std::string_view prefix = "/admin/";
    const auto query_at = target.find('?');
    const auto path = target.substr(0, query_at);
    if (path != "/admin" && path.substr(0, prefix.size()) != prefix) return not_found();
    if (!auth_.verify_admin_token(authorization_header)) {
        return error(401, "Unauthorized", "invalid admin token");
    }
    if (path == "/admin") return not_found();

    const auto route = path.substr(prefix.size());
    const auto slash = route.find('/');
    const auto query = query_at == target.npos ? std::string_view{} : target.substr(query_at + 1);

    try {
        const auto resource = url_decode(route.substr(0, slash));
        if (!resource) return bad_request("invalid path encoding");
        if (slash == route.npos && *resource == "realtime") {
            if (method != "GET") return method_not_allowed();
            const auto now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::system_clock::now().time_since_epoch()).count();
            return reply(200, "OK", {
                {"ts_ms", now_ms},
                {"storage_enabled", storage_ != nullptr && storage_->is_open()},
                {"metrics", metrics_ ? metrics_->to_json() : json::object()},
                {"keys", key_pool_.to_json()},
                {"users", auth_.users_to_json()},
            });
        }
        if (slash == route.npos && (*resource == "stats" || *resource == "logs")) {
            auto* storage = storage_ && storage_->is_open() ? storage_ : nullptr;
            return handle_dashboard(key_pool_, storage, *resource, method, query);
        }
        if (*resource != "keys" && *resource != "users") return not_found();
        std::string id;
        if (slash != route.npos) {
            const auto segment = route.substr(slash + 1);
            if (segment.empty() || segment.find('/') != segment.npos) return not_found();
            auto decoded = url_decode(segment);
            if (!decoded) return bad_request("invalid id encoding");
            id = std::move(*decoded);
        }

        const std::lock_guard<std::mutex> lock(mutex_);
        auto* storage = storage_ && storage_->is_open() ? storage_ : nullptr;
        if (*resource == "keys") {
            return handle_keys(key_pool_, storage, method, std::move(id), body);
        }
        return handle_users(auth_, storage, method, std::move(id), body);
    } catch (const json::exception&) {
        return bad_request("invalid JSON");
    }
}

} // namespace cpp_proxy
