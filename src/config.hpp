#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "auth.hpp"
#include "key_pool.hpp"

namespace cpp_proxy {

struct Backend {
    std::string host;
    std::uint16_t port = 0;
};

struct ProxyConfig {
    std::string listen_host = "127.0.0.1";
    std::uint16_t listen_port = 8080;
    unsigned worker_count = 4;
    std::vector<Backend> backends{{"127.0.0.1", 9000}, {"127.0.0.1", 9001}};

    bool deepseek_enabled = false;
    std::string upstream_url = "https://api.deepseek.com/chat/completions";
    std::string ca_bundle;
    std::vector<UpstreamKeyConfig> upstream_keys;

    bool require_auth = false;
    std::string admin_token;
    std::vector<UserRecord> initial_users;
    std::string db_path;

    std::size_t max_header_bytes = 8192;
    std::size_t max_body_bytes = 4 * 1024 * 1024;
    int header_timeout_ms = 3000;
    int body_timeout_ms = 15000;
    int backend_read_timeout_ms = 2000;
    int upstream_connect_timeout_ms = 5000;
    int upstream_idle_timeout_s = 60;
    int upstream_total_timeout_s = 300;
    int max_upstream_retries = 2;
    bool inject_stream_usage = true;

    std::string cors_allow_origin = "*";
    std::string ui_dir = "web/dist";
    std::vector<std::string> models{"deepseek-chat", "deepseek-reasoner"};
};

bool is_valid_api_key_chars(std::string_view key);
bool load_config(int argc, char* argv[], ProxyConfig& out, std::string& error);

}  // namespace cpp_proxy
