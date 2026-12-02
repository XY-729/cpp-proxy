#include "metrics.hpp"

#include <iomanip>
#include <sstream>

namespace cpp_proxy {

constexpr std::array<double, Metrics::kBucketCount> Metrics::kLatencyBucketsSec;

Metrics::Metrics() {
    for (auto& c : deepseek_outcomes) {
        c.store(0, std::memory_order_relaxed);
    }
    for (auto& b : duration_buckets) {
        b.store(0, std::memory_order_relaxed);
    }
    for (auto& b : ttft_buckets) {
        b.store(0, std::memory_order_relaxed);
    }
}

void Metrics::observe_deepseek(UpstreamOutcome outcome, std::uint64_t duration_us,
                               std::optional<std::uint64_t> first_byte_us) {
    const auto idx = static_cast<std::size_t>(outcome);
    if (idx < deepseek_outcomes.size()) {
        deepseek_outcomes[idx].fetch_add(1, std::memory_order_relaxed);
    }

    deepseek_duration_count.fetch_add(1, std::memory_order_relaxed);
    deepseek_duration_us_sum.fetch_add(duration_us, std::memory_order_relaxed);

    const double dur_sec = static_cast<double>(duration_us) / 1'000'000.0;
    for (std::size_t i = 0; i < kBucketCount; ++i) {
        if (dur_sec <= kLatencyBucketsSec[i]) {
            duration_buckets[i].fetch_add(1, std::memory_order_relaxed);
        }
    }
    duration_buckets[kBucketCount].fetch_add(1, std::memory_order_relaxed);

    if (first_byte_us.has_value()) {
        deepseek_first_byte_count.fetch_add(1, std::memory_order_relaxed);
        deepseek_first_byte_us_sum.fetch_add(*first_byte_us, std::memory_order_relaxed);

        const double ttft_sec = static_cast<double>(*first_byte_us) / 1'000'000.0;
        for (std::size_t i = 0; i < kBucketCount; ++i) {
            if (ttft_sec <= kLatencyBucketsSec[i]) {
                ttft_buckets[i].fetch_add(1, std::memory_order_relaxed);
            }
        }
        ttft_buckets[kBucketCount].fetch_add(1, std::memory_order_relaxed);
    }
}

void Metrics::observe_tokens(std::int64_t prompt, std::int64_t completion, std::int64_t cache_hit) {
    if (prompt > 0) {
        tokens_prompt_total.fetch_add(static_cast<std::uint64_t>(prompt), std::memory_order_relaxed);
    }
    if (completion > 0) {
        tokens_completion_total.fetch_add(static_cast<std::uint64_t>(completion),
                                          std::memory_order_relaxed);
    }
    if (cache_hit > 0) {
        tokens_cache_hit_total.fetch_add(static_cast<std::uint64_t>(cache_hit),
                                         std::memory_order_relaxed);
    }
}

std::string Metrics::render_prometheus(bool deepseek_enabled) const {
    std::ostringstream out;

    const auto write_metric = [&out](const char* name, const char* type,
                                     const std::atomic<std::uint64_t>& value) {
        out << "# TYPE " << name << ' ' << type << '\n'
            << name << ' ' << value.load(std::memory_order_relaxed) << '\n';
    };

    write_metric("cpp_proxy_connections_total", "counter", connections_total);
    write_metric("cpp_proxy_active_connections", "gauge", active_connections);
    write_metric("cpp_proxy_header_timeouts_total", "counter", header_timeouts_total);
    write_metric("cpp_proxy_backend_attempts_total", "counter", backend_attempts_total);
    write_metric("cpp_proxy_proxy_502_total", "counter", proxy_bad_gateways_total);

    if (deepseek_enabled) {
        static constexpr std::array<const char*,
                                    static_cast<std::size_t>(UpstreamOutcome::count)>
            kOutcomeLabels{"success",       "upstream_4xx", "upstream_5xx",
                           "upstream_other","gateway_error","timeout",
                           "interrupted",   "downstream_error"};

        write_metric("cpp_proxy_deepseek_in_flight", "gauge", deepseek_in_flight);
        out << "# TYPE cpp_proxy_deepseek_requests_total counter\n";
        for (std::size_t i = 0; i < kOutcomeLabels.size(); ++i) {
            out << "cpp_proxy_deepseek_requests_total{outcome=\"" << kOutcomeLabels[i] << "\"} "
                << deepseek_outcomes[i].load(std::memory_order_relaxed) << '\n';
        }

        out << "# TYPE cpp_proxy_deepseek_duration_seconds summary\n"
            << "cpp_proxy_deepseek_duration_seconds_count "
            << deepseek_duration_count.load(std::memory_order_relaxed) << '\n'
            << "cpp_proxy_deepseek_duration_seconds_sum " << std::fixed << std::setprecision(6)
            << (static_cast<double>(deepseek_duration_us_sum.load(std::memory_order_relaxed)) /
                1'000'000.0)
            << '\n';

        out << "# TYPE cpp_proxy_deepseek_first_body_byte_seconds summary\n"
            << "cpp_proxy_deepseek_first_body_byte_seconds_count "
            << deepseek_first_byte_count.load(std::memory_order_relaxed) << '\n'
            << "cpp_proxy_deepseek_first_body_byte_seconds_sum " << std::fixed
            << std::setprecision(6)
            << (static_cast<double>(deepseek_first_byte_us_sum.load(std::memory_order_relaxed)) /
                1'000'000.0)
            << '\n';

        write_metric("cpp_proxy_deepseek_retries_total", "counter", deepseek_retries_total);
        write_metric("cpp_proxy_auth_rejected_total", "counter", auth_rejected_total);
        write_metric("cpp_proxy_rate_limited_total", "counter", rate_limited_total);
        write_metric("cpp_proxy_tokens_prompt_total", "counter", tokens_prompt_total);
        write_metric("cpp_proxy_tokens_completion_total", "counter", tokens_completion_total);
        write_metric("cpp_proxy_tokens_cache_hit_total", "counter", tokens_cache_hit_total);

        static constexpr std::array<const char*, kBucketCount> kBucketLabels{
            "0.1", "0.25", "0.5", "1", "2.5", "5", "10", "30", "60", "180"};
        out << "# TYPE cpp_proxy_deepseek_ttft_seconds histogram\n";
        for (std::size_t i = 0; i < kBucketCount; ++i) {
            out << "cpp_proxy_deepseek_ttft_seconds_bucket{le=\"" << kBucketLabels[i] << "\"} "
                << ttft_buckets[i].load(std::memory_order_relaxed) << '\n';
        }
        out << "cpp_proxy_deepseek_ttft_seconds_bucket{le=\"+Inf\"} "
            << ttft_buckets[kBucketCount].load(std::memory_order_relaxed) << '\n';
    }

    return out.str();
}

nlohmann::json Metrics::to_json() const {
    static constexpr std::array<const char*,
                                static_cast<std::size_t>(UpstreamOutcome::count)>
        kOutcomeLabels{"success",       "upstream_4xx", "upstream_5xx",
                       "upstream_other","gateway_error","timeout",
                       "interrupted",   "downstream_error"};
    static constexpr std::array<const char*, kBucketCount> kBucketLabels{
        "0.1", "0.25", "0.5", "1", "2.5", "5", "10", "30", "60", "180"};

    nlohmann::json outcomes = nlohmann::json::object();
    for (std::size_t i = 0; i < kOutcomeLabels.size(); ++i) {
        outcomes[kOutcomeLabels[i]] = deepseek_outcomes[i].load(std::memory_order_relaxed);
    }

    const auto dur_count = deepseek_duration_count.load(std::memory_order_relaxed);
    const auto dur_us = deepseek_duration_us_sum.load(std::memory_order_relaxed);
    const auto ttft_count = deepseek_first_byte_count.load(std::memory_order_relaxed);
    const auto ttft_us = deepseek_first_byte_us_sum.load(std::memory_order_relaxed);

    nlohmann::json ttft_arr = nlohmann::json::array();
    std::uint64_t prev = 0;
    for (std::size_t i = 0; i < kBucketCount; ++i) {
        const auto cum = ttft_buckets[i].load(std::memory_order_relaxed);
        const auto delta = cum >= prev ? (cum - prev) : 0;
        prev = cum;
        ttft_arr.push_back({{"le", kBucketLabels[i]}, {"cumulative", cum}, {"count", delta}});
    }
    const auto inf_cum = ttft_buckets[kBucketCount].load(std::memory_order_relaxed);
    ttft_arr.push_back(
        {{"le", "+Inf"}, {"cumulative", inf_cum}, {"count", inf_cum >= prev ? (inf_cum - prev) : 0}});

    return {
        {"connections_total", connections_total.load(std::memory_order_relaxed)},
        {"active_connections", active_connections.load(std::memory_order_relaxed)},
        {"header_timeouts_total", header_timeouts_total.load(std::memory_order_relaxed)},
        {"deepseek_in_flight", deepseek_in_flight.load(std::memory_order_relaxed)},
        {"deepseek_retries_total", deepseek_retries_total.load(std::memory_order_relaxed)},
        {"auth_rejected_total", auth_rejected_total.load(std::memory_order_relaxed)},
        {"rate_limited_total", rate_limited_total.load(std::memory_order_relaxed)},
        {"tokens",
         {{"prompt", tokens_prompt_total.load(std::memory_order_relaxed)},
          {"completion", tokens_completion_total.load(std::memory_order_relaxed)},
          {"cache_hit", tokens_cache_hit_total.load(std::memory_order_relaxed)}}},
        {"outcomes", std::move(outcomes)},
        {"duration",
         {{"count", dur_count},
          {"avg_ms", dur_count > 0 ? (static_cast<double>(dur_us) / 1000.0 /
                                      static_cast<double>(dur_count))
                                   : 0.0}}},
        {"ttft",
         {{"count", ttft_count},
          {"avg_ms", ttft_count > 0 ? (static_cast<double>(ttft_us) / 1000.0 /
                                       static_cast<double>(ttft_count))
                                    : 0.0},
          {"buckets", std::move(ttft_arr)}}},
    };
}

}  // namespace cpp_proxy
