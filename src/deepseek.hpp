#pragma once

#include <array>
#include <cstdint>
#include <mutex>
#include <ostream>
#include <string>
#include <string_view>

enum class ChatRelay
{
    handled,
    bad_gateway,
    timeout
};

class DeepSeek
{
public:
    DeepSeek() = default;
    ~DeepSeek();
    DeepSeek(const DeepSeek&) = delete;
    DeepSeek& operator=(const DeepSeek&) = delete;

    bool configure();
    bool enabled() const { return enabled_; }
    ChatRelay relay(int client_fd, std::string_view body) const;
    void write_metrics(std::ostream& out) const;

private:
    enum class Outcome {
        success, upstream_4xx, upstream_5xx, upstream_other,
        gateway_error, timeout, interrupted, downstream_error, count
    };

    struct Timing
    {
        std::uint64_t samples = 0;
        std::uint64_t total_us = 0;

        void observe(std::uint64_t duration_us)
        {
            ++samples;
            total_us += duration_us;
        }
    };

    mutable std::mutex metrics_lock_;
    mutable std::array<std::uint64_t, static_cast<std::size_t>(Outcome::count)> outcomes_{};
    mutable std::uint64_t in_flight_ = 0;
    mutable Timing duration_;
    mutable Timing first_byte_;
    bool enabled_ = false;
    std::string api_key_;
    std::string ca_bundle_;
};
