#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>

#include <nlohmann/json.hpp>

namespace cpp_proxy {

enum class UpstreamOutcome : std::size_t {
    success = 0,
    upstream_4xx,
    upstream_5xx,
    upstream_other,
    gateway_error,
    timeout,
    interrupted,
    downstream_error,
    count
};

class Metrics {
public:
    static constexpr std::size_t kBucketCount = 10;
    static constexpr std::array<double, kBucketCount> kLatencyBucketsSec{
        0.1, 0.25, 0.5, 1.0, 2.5, 5.0, 10.0, 30.0, 60.0, 180.0};

    std::atomic<std::uint64_t> connections_total{0};
    std::atomic<std::uint64_t> active_connections{0};
    std::atomic<std::uint64_t> header_timeouts_total{0};
    std::atomic<std::uint64_t> backend_attempts_total{0};
    std::atomic<std::uint64_t> proxy_bad_gateways_total{0};

    std::atomic<std::uint64_t> deepseek_in_flight{0};
    std::atomic<std::uint64_t> deepseek_retries_total{0};
    std::atomic<std::uint64_t> auth_rejected_total{0};
    std::atomic<std::uint64_t> rate_limited_total{0};

    std::atomic<std::uint64_t> tokens_prompt_total{0};
    std::atomic<std::uint64_t> tokens_completion_total{0};
    std::atomic<std::uint64_t> tokens_cache_hit_total{0};

    std::array<std::atomic<std::uint64_t>, static_cast<std::size_t>(UpstreamOutcome::count)>
        deepseek_outcomes{};

    std::atomic<std::uint64_t> deepseek_duration_count{0};
    std::atomic<std::uint64_t> deepseek_duration_us_sum{0};
    std::atomic<std::uint64_t> deepseek_first_byte_count{0};
    std::atomic<std::uint64_t> deepseek_first_byte_us_sum{0};

    std::array<std::atomic<std::uint64_t>, kBucketCount + 1> duration_buckets{};
    std::array<std::atomic<std::uint64_t>, kBucketCount + 1> ttft_buckets{};

    Metrics();

    void observe_deepseek(UpstreamOutcome outcome, std::uint64_t duration_us,
                          std::optional<std::uint64_t> first_byte_us);
    void observe_tokens(std::int64_t prompt, std::int64_t completion, std::int64_t cache_hit);

    std::string render_prometheus(bool deepseek_enabled) const;
    nlohmann::json to_json() const;
};

}  // namespace cpp_proxy
