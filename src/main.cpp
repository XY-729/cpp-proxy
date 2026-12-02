#include <curl/curl.h>
#include <pthread.h>
#include <signal.h>

#include <atomic>
#include <cstring>
#include <iostream>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "admin.hpp"
#include "auth.hpp"
#include "config.hpp"
#include "key_pool.hpp"
#include "logger.hpp"
#include "metrics.hpp"
#include "reactor.hpp"
#include "storage.hpp"

int main(int argc, char* argv[]) {
    using namespace cpp_proxy;

    Logger::init_from_env();

    ProxyConfig config;
    std::string config_error;
    if (!load_config(argc, argv, config, config_error)) {
        std::cerr << config_error << '\n'
                  << "Usage: " << argv[0]
                  << " [--config <file>] [<listen-port> <workers> <backend-port> [backend-port...]]\n";
        return 1;
    }

    if (config.deepseek_enabled) {
        const CURLcode curl_rc = curl_global_init(CURL_GLOBAL_DEFAULT);
        if (curl_rc != CURLE_OK) {
            std::cerr << "Could not initialize libcurl: " << curl_easy_strerror(curl_rc) << '\n';
            return 1;
        }
    }
    struct CurlGuard {
        bool active = false;
        ~CurlGuard() {
            if (active) {
                curl_global_cleanup();
            }
        }
    } curl_guard{config.deepseek_enabled};

    Storage storage;
    Storage* storage_ptr = nullptr;
    if (!config.db_path.empty()) {
        if (!storage.open(config.db_path)) {
            std::cerr << "Could not open SQLite database: " << config.db_path << '\n';
            return 1;
        }
        storage_ptr = &storage;
    }

    KeyPool key_pool;
    std::vector<UpstreamKeyConfig> keys = config.upstream_keys;
    if (storage_ptr != nullptr) {
        const auto db_keys = storage_ptr->load_keys();
        for (const auto& sk : db_keys) {
            UpstreamKeyConfig uk;
            uk.id = sk.id;
            uk.name = sk.name;
            uk.base_url = sk.base_url;
            uk.api_key = sk.api_key;
            uk.weight = sk.weight;
            uk.max_concurrency = sk.max_concurrency;
            uk.enabled = sk.enabled;
            keys.push_back(std::move(uk));
        }
    }
    key_pool.load(std::move(keys));

    AuthManager auth;
    auth.configure(config.require_auth, config.admin_token);
    std::vector<UserRecord> users = config.initial_users;
    if (storage_ptr != nullptr) {
        const auto db_users = storage_ptr->load_users();
        for (const auto& su : db_users) {
            UserRecord u;
            u.id = su.id;
            u.name = su.name;
            u.key_hash = su.key_hash;
            u.key_prefix = su.key_prefix;
            u.enabled = su.enabled;
            u.max_concurrency = su.max_concurrency;
            u.rpm_limit = su.rpm_limit;
            u.token_quota = su.token_quota;
            u.tokens_used = su.tokens_used;
            u.allowed_models = su.allowed_models;
            users.push_back(std::move(u));
        }
    }
    auth.load_users(std::move(users));

    Metrics metrics;
    AdminRouter admin(key_pool, auth, storage_ptr, &metrics);
    std::atomic<std::size_t> next_backend_ticket{0};
    std::atomic<bool> stopping{false};

    GatewayContext ctx{
        config, metrics, key_pool, auth, storage_ptr, admin, next_backend_ticket, stopping};

    // Block SIGINT/SIGTERM before creating reactor threads so sigwait handles shutdown cleanly.
    sigset_t stop_signals;
    ::sigemptyset(&stop_signals);
    ::sigaddset(&stop_signals, SIGINT);
    ::sigaddset(&stop_signals, SIGTERM);
    const int mask_error = ::pthread_sigmask(SIG_BLOCK, &stop_signals, nullptr);
    if (mask_error != 0) {
        std::cerr << "pthread_sigmask: " << std::strerror(mask_error) << '\n';
        return 1;
    }

    std::vector<std::unique_ptr<Reactor>> reactors;
    reactors.reserve(config.worker_count);
    for (unsigned i = 0; i < config.worker_count; ++i) {
        auto reactor = std::make_unique<Reactor>(i, ctx);
        if (!reactor->init()) {
            std::cerr << "Failed to initialize reactor " << i << '\n';
            return 1;
        }
        reactors.push_back(std::move(reactor));
    }

    std::vector<std::thread> threads;
    threads.reserve(reactors.size());
    for (auto& reactor : reactors) {
        threads.emplace_back([r = reactor.get()]() { r->run(); });
    }

    Logger::log(LogLevel::info, "server_started",
                {{"host", config.listen_host},
                 {"port", config.listen_port},
                 {"workers", config.worker_count},
                 {"chat_mode", config.deepseek_enabled ? "deepseek" : "mock"},
                 {"keys", key_pool.size()},
                 {"require_auth", config.require_auth}});

    std::cout << "Listening on " << config.listen_host << ':' << config.listen_port
              << " (chat: " << (config.deepseek_enabled ? "deepseek" : "mock")
              << ", workers: " << config.worker_count << ")\n"
              << std::flush;

    int signal_number = 0;
    const int wait_error = ::sigwait(&stop_signals, &signal_number);
    if (wait_error != 0) {
        std::cerr << "sigwait: " << std::strerror(wait_error) << '\n';
    }

    stopping.store(true, std::memory_order_release);
    for (auto& reactor : reactors) {
        reactor->notify_stop();
    }

    Logger::log(LogLevel::info, "server_stopping", {{"signal", signal_number}});

    for (auto& t : threads) {
        if (t.joinable()) {
            t.join();
        }
    }

    if (storage_ptr != nullptr) {
        storage_ptr->close();
    }

    Logger::log(LogLevel::info, "server_stopped");
    return wait_error == 0 ? 0 : 1;
}
