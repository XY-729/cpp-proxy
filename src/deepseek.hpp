#pragma once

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

private:
    bool enabled_ = false;
    std::string api_key_;
    std::string ca_bundle_;
};
