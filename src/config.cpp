#include "config.hpp"

#include "crypto.hpp"

#include <charconv>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string_view>

#include <nlohmann/json.hpp>

namespace cpp_proxy {
namespace {

bool parse_number(std::string_view text, unsigned min_value, unsigned max_value, unsigned& value) {
    const char* end = text.data() + text.size();
    const auto res = std::from_chars(text.data(), end, value);
    return res.ec == std::errc{} && res.ptr == end && value >= min_value && value <= max_value;
}

bool parse_bool_env(const char* env_val, bool& out) {
    if (env_val == nullptr || *env_val == '\0') {
        return false;
    }
    if (std::strcmp(env_val, "1") == 0 || std::strcmp(env_val, "true") == 0 ||
        std::strcmp(env_val, "TRUE") == 0 || std::strcmp(env_val, "yes") == 0) {
        out = true;
        return true;
    }
    if (std::strcmp(env_val, "0") == 0 || std::strcmp(env_val, "false") == 0 ||
        std::strcmp(env_val, "FALSE") == 0 || std::strcmp(env_val, "no") == 0) {
        out = false;
        return true;
    }
    return false;
}

bool load_json_config(const std::string& path, ProxyConfig& out, bool& explicit_chat_mode,
                      std::string& error) {
    std::ifstream file(path);
    if (!file.is_open()) {
        error = "Could not open config file: " + path;
        return false;
    }
    std::ostringstream ss;
    ss << file.rdbuf();
    const auto doc = nlohmann::json::parse(ss.str(), nullptr, false);
    if (doc.is_discarded() || !doc.is_object()) {
        error = "Invalid JSON in config file: " + path;
        return false;
    }

    if (doc.contains("listen_host") && doc["listen_host"].is_string()) {
        out.listen_host = doc["listen_host"].get<std::string>();
    }
    if (doc.contains("listen_port") && doc["listen_port"].is_number_integer()) {
        const int p = doc["listen_port"].get<int>();
        if (p < 1 || p > 65535) {
            error = "listen_port out of range (1-65535)";
            return false;
        }
        out.listen_port = static_cast<std::uint16_t>(p);
    }
    if (doc.contains("worker_count") && doc["worker_count"].is_number_integer()) {
        const int w = doc["worker_count"].get<int>();
        if (w < 1 || w > 64) {
            error = "worker_count out of range (1-64)";
            return false;
        }
        out.worker_count = static_cast<unsigned>(w);
    }
    if (doc.contains("chat_mode") && doc["chat_mode"].is_string()) {
        const auto mode = doc["chat_mode"].get<std::string>();
        if (mode == "deepseek") {
            out.deepseek_enabled = true;
            explicit_chat_mode = true;
        } else if (mode == "mock") {
            out.deepseek_enabled = false;
            explicit_chat_mode = true;
        } else {
            error = "chat_mode must be mock or deepseek";
            return false;
        }
    }
    if (doc.contains("upstream_url") && doc["upstream_url"].is_string()) {
        out.upstream_url = doc["upstream_url"].get<std::string>();
    }
    if (doc.contains("ca_bundle") && doc["ca_bundle"].is_string()) {
        out.ca_bundle = doc["ca_bundle"].get<std::string>();
    }
    if (doc.contains("require_auth") && doc["require_auth"].is_boolean()) {
        out.require_auth = doc["require_auth"].get<bool>();
    }
    if (doc.contains("admin_token") && doc["admin_token"].is_string()) {
        out.admin_token = doc["admin_token"].get<std::string>();
    }
    if (doc.contains("db_path") && doc["db_path"].is_string()) {
        out.db_path = doc["db_path"].get<std::string>();
    }
    if (doc.contains("max_body_bytes") && doc["max_body_bytes"].is_number_unsigned()) {
        out.max_body_bytes = doc["max_body_bytes"].get<std::size_t>();
    }
    if (doc.contains("header_timeout_ms") && doc["header_timeout_ms"].is_number_integer()) {
        out.header_timeout_ms = doc["header_timeout_ms"].get<int>();
    }
    if (doc.contains("body_timeout_ms") && doc["body_timeout_ms"].is_number_integer()) {
        out.body_timeout_ms = doc["body_timeout_ms"].get<int>();
    }
    if (doc.contains("backend_read_timeout_ms") &&
        doc["backend_read_timeout_ms"].is_number_integer()) {
        out.backend_read_timeout_ms = doc["backend_read_timeout_ms"].get<int>();
    }
    if (doc.contains("upstream_connect_timeout_ms") &&
        doc["upstream_connect_timeout_ms"].is_number_integer()) {
        out.upstream_connect_timeout_ms = doc["upstream_connect_timeout_ms"].get<int>();
    }
    if (doc.contains("upstream_idle_timeout_s") &&
        doc["upstream_idle_timeout_s"].is_number_integer()) {
        out.upstream_idle_timeout_s = doc["upstream_idle_timeout_s"].get<int>();
    }
    if (doc.contains("upstream_total_timeout_s") &&
        doc["upstream_total_timeout_s"].is_number_integer()) {
        out.upstream_total_timeout_s = doc["upstream_total_timeout_s"].get<int>();
    }
    if (doc.contains("max_upstream_retries") && doc["max_upstream_retries"].is_number_integer()) {
        out.max_upstream_retries = doc["max_upstream_retries"].get<int>();
    }
    if (doc.contains("inject_stream_usage") && doc["inject_stream_usage"].is_boolean()) {
        out.inject_stream_usage = doc["inject_stream_usage"].get<bool>();
    }
    if (doc.contains("cors_allow_origin") && doc["cors_allow_origin"].is_string()) {
        out.cors_allow_origin = doc["cors_allow_origin"].get<std::string>();
    }
    if (doc.contains("ui_dir") && doc["ui_dir"].is_string()) {
        out.ui_dir = doc["ui_dir"].get<std::string>();
    }
    if (doc.contains("models") && doc["models"].is_array()) {
        out.models.clear();
        for (const auto& m : doc["models"]) {
            if (m.is_string() && !m.get<std::string>().empty()) {
                out.models.push_back(m.get<std::string>());
            }
        }
    }
    if (doc.contains("backends") && doc["backends"].is_array()) {
        out.backends.clear();
        for (const auto& b : doc["backends"]) {
            if (!b.is_object() || !b.contains("port") || !b["port"].is_number_integer()) {
                continue;
            }
            const int p = b["port"].get<int>();
            if (p < 1 || p > 65535) {
                continue;
            }
            Backend be;
            be.host = (b.contains("host") && b["host"].is_string())
                          ? b["host"].get<std::string>()
                          : "127.0.0.1";
            be.port = static_cast<std::uint16_t>(p);
            out.backends.push_back(std::move(be));
        }
    }
    if (doc.contains("upstream_keys") && doc["upstream_keys"].is_array()) {
        std::size_t idx = 0;
        for (const auto& k : doc["upstream_keys"]) {
            if (!k.is_object() || !k.contains("api_key") || !k["api_key"].is_string()) {
                continue;
            }
            UpstreamKeyConfig cfg;
            cfg.api_key = k["api_key"].get<std::string>();
            if (!is_valid_api_key_chars(cfg.api_key)) {
                error = "Invalid characters in upstream_keys api_key";
                return false;
            }
            cfg.id = (k.contains("id") && k["id"].is_string() && !k["id"].get<std::string>().empty())
                         ? k["id"].get<std::string>()
                         : ("key-" + std::to_string(++idx));
            cfg.name = (k.contains("name") && k["name"].is_string())
                           ? k["name"].get<std::string>()
                           : cfg.id;
            cfg.base_url = (k.contains("base_url") && k["base_url"].is_string() &&
                            !k["base_url"].get<std::string>().empty())
                               ? k["base_url"].get<std::string>()
                               : out.upstream_url;
            if (k.contains("weight") && k["weight"].is_number_integer()) {
                cfg.weight = std::max(1, k["weight"].get<int>());
            }
            if (k.contains("max_concurrency") && k["max_concurrency"].is_number_integer()) {
                cfg.max_concurrency = std::max(1, k["max_concurrency"].get<int>());
            }
            if (k.contains("enabled") && k["enabled"].is_boolean()) {
                cfg.enabled = k["enabled"].get<bool>();
            }
            out.upstream_keys.push_back(std::move(cfg));
        }
    }
    if (doc.contains("users") && doc["users"].is_array()) {
        std::size_t idx = 0;
        for (const auto& u : doc["users"]) {
            if (!u.is_object()) {
                continue;
            }
            UserRecord rec;
            rec.id = (u.contains("id") && u["id"].is_string() && !u["id"].get<std::string>().empty())
                         ? u["id"].get<std::string>()
                         : ("user-" + std::to_string(++idx));
            rec.name = (u.contains("name") && u["name"].is_string())
                           ? u["name"].get<std::string>()
                           : rec.id;
            if (u.contains("api_key") && u["api_key"].is_string() &&
                !u["api_key"].get<std::string>().empty()) {
                const auto plain = u["api_key"].get<std::string>();
                rec.key_hash = sha256_hex(plain);
                rec.key_prefix = plain.substr(0, std::min<std::size_t>(14, plain.size()));
            } else if (u.contains("key_hash") && u["key_hash"].is_string()) {
                rec.key_hash = u["key_hash"].get<std::string>();
                rec.key_prefix = (u.contains("key_prefix") && u["key_prefix"].is_string())
                                     ? u["key_prefix"].get<std::string>()
                                     : "";
            } else {
                continue;
            }
            if (u.contains("enabled") && u["enabled"].is_boolean()) {
                rec.enabled = u["enabled"].get<bool>();
            }
            if (u.contains("max_concurrency") && u["max_concurrency"].is_number_integer()) {
                rec.max_concurrency = u["max_concurrency"].get<int>();
            }
            if (u.contains("rpm_limit") && u["rpm_limit"].is_number_integer()) {
                rec.rpm_limit = u["rpm_limit"].get<int>();
            }
            if (u.contains("token_quota") && u["token_quota"].is_number_integer()) {
                rec.token_quota = u["token_quota"].get<std::int64_t>();
            }
            if (u.contains("tokens_used") && u["tokens_used"].is_number_integer()) {
                rec.tokens_used = u["tokens_used"].get<std::int64_t>();
            }
            if (u.contains("allowed_models") && u["allowed_models"].is_array()) {
                for (const auto& m : u["allowed_models"]) {
                    if (m.is_string()) {
                        rec.allowed_models.push_back(m.get<std::string>());
                    }
                }
            }
            out.initial_users.push_back(std::move(rec));
        }
    }

    return true;
}

}  // namespace

bool is_valid_api_key_chars(std::string_view key) {
    constexpr std::string_view kKeyChars =
        "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-._~+/=";
    return !key.empty() && key.find_first_not_of(kKeyChars) == std::string_view::npos;
}

bool load_config(int argc, char* argv[], ProxyConfig& out, std::string& error) {
    std::string config_path;
    if (const char* env_cfg = std::getenv("CPP_PROXY_CONFIG")) {
        config_path = env_cfg;
    }

    std::vector<std::string_view> positional;
    for (int i = 1; i < argc; ++i) {
        const std::string_view arg(argv[i]);
        if (arg == "--config" || arg == "-c") {
            if (i + 1 >= argc) {
                error = "--config requires a file path";
                return false;
            }
            config_path = argv[++i];
        } else {
            positional.push_back(arg);
        }
    }

    bool explicit_chat_mode = false;
    if (!config_path.empty()) {
        if (!load_json_config(config_path, out, explicit_chat_mode, error)) {
            return false;
        }
    }

    if (!positional.empty()) {
        unsigned port = 0;
        if (positional.size() < 3 || !parse_number(positional[0], 1, 65535, port) ||
            !parse_number(positional[1], 1, 64, out.worker_count)) {
            error = "Invalid CLI arguments";
            return false;
        }
        out.listen_port = static_cast<std::uint16_t>(port);
        out.backends.clear();
        for (std::size_t i = 2; i < positional.size(); ++i) {
            unsigned backend_port = 0;
            if (!parse_number(positional[i], 1, 65535, backend_port) ||
                backend_port == out.listen_port) {
                error = "Invalid backend port";
                return false;
            }
            out.backends.push_back({"127.0.0.1", static_cast<std::uint16_t>(backend_port)});
        }
    }

    if (const char* url = std::getenv("CPP_PROXY_UPSTREAM_URL")) {
        if (*url != '\0') {
            out.upstream_url = url;
        }
    }
    if (const char* ca = std::getenv("CURL_CA_BUNDLE")) {
        out.ca_bundle = ca;
    }
    if (const char* admin = std::getenv("CPP_PROXY_ADMIN_TOKEN")) {
        if (*admin != '\0') {
            out.admin_token = admin;
        }
    }
    if (const char* db = std::getenv("CPP_PROXY_DB_PATH")) {
        if (*db != '\0') {
            out.db_path = db;
        }
    }
    if (const char* ui = std::getenv("CPP_PROXY_UI_DIR")) {
        out.ui_dir = ui;
    }
    parse_bool_env(std::getenv("CPP_PROXY_REQUIRE_AUTH"), out.require_auth);

    const char* mode_env = std::getenv("CPP_PROXY_CHAT_MODE");
    if (mode_env != nullptr && *mode_env != '\0') {
        if (std::strcmp(mode_env, "deepseek") == 0) {
            out.deepseek_enabled = true;
            explicit_chat_mode = true;
        } else if (std::strcmp(mode_env, "mock") == 0) {
            out.deepseek_enabled = false;
            explicit_chat_mode = true;
        } else {
            error = "CPP_PROXY_CHAT_MODE must be mock or deepseek";
            return false;
        }
    } else if (!explicit_chat_mode && !out.upstream_keys.empty()) {
        out.deepseek_enabled = true;
    }

    if (out.deepseek_enabled) {
        if (const char* key_env = std::getenv("DEEPSEEK_API_KEY")) {
            if (*key_env != '\0') {
                if (!is_valid_api_key_chars(key_env)) {
                    error = "DeepSeek mode requires a valid DEEPSEEK_API_KEY";
                    return false;
                }
                if (out.upstream_keys.empty()) {
                    UpstreamKeyConfig def;
                    def.id = "default";
                    def.name = "default";
                    def.base_url = out.upstream_url;
                    def.api_key = key_env;
                    def.weight = 1;
                    def.max_concurrency = 64;
                    def.enabled = true;
                    out.upstream_keys.push_back(std::move(def));
                }
            }
        }
        if (out.upstream_keys.empty() && out.db_path.empty()) {
            error = "DeepSeek mode requires a valid DEEPSEEK_API_KEY";
            return false;
        }
    }

    return true;
}

}  // namespace cpp_proxy
