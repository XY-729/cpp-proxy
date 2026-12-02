#pragma once

#include <atomic>
#include <cstddef>
#include <memory>

#include "admin.hpp"
#include "auth.hpp"
#include "config.hpp"
#include "key_pool.hpp"
#include "metrics.hpp"
#include "storage.hpp"

namespace cpp_proxy {

struct GatewayContext {
    const ProxyConfig& config;
    Metrics& metrics;
    KeyPool& key_pool;
    AuthManager& auth;
    Storage* storage = nullptr;  // nullable when persistence is disabled
    AdminRouter& admin;
    std::atomic<std::size_t>& next_backend_ticket;
    std::atomic<bool>& stopping;
};

class Reactor {
public:
    Reactor(unsigned worker_id, GatewayContext& ctx);
    ~Reactor();
    Reactor(const Reactor&) = delete;
    Reactor& operator=(const Reactor&) = delete;

    bool init();
    void run();
    void notify_stop();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace cpp_proxy
