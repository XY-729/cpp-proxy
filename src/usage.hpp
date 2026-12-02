#pragma once

#include <cstdint>
#include <string>
#include <string_view>

namespace cpp_proxy {

struct TokenUsage {
    std::int64_t prompt_tokens = 0;
    std::int64_t completion_tokens = 0;
    std::int64_t cache_hit_tokens = 0;
    std::int64_t cache_miss_tokens = 0;
    std::int64_t total_tokens = 0;
    bool present = false;
};

struct ChatBodyInfo {
    std::string model;
    bool is_stream = false;
    bool valid_json = false;
    std::string rewritten_body;
};

ChatBodyInfo inspect_and_prepare_chat_body(std::string_view body, bool inject_include_usage = true);
TokenUsage extract_usage_from_json(std::string_view json_body);

class SseUsageExtractor {
public:
    void feed(std::string_view chunk);
    void finish();
    const TokenUsage& usage() const { return usage_; }

private:
    void process_line(std::string_view line);

    std::string pending_line_;
    TokenUsage usage_;
};

} // namespace cpp_proxy
