#include "usage.hpp"

#include <limits>
#include <optional>

#include <nlohmann/json.hpp>

namespace cpp_proxy {
namespace {

using Json = nlohmann::json;

Json parse_json(std::string_view body)
{
    // The parser treats a raw NUL as end of input, so reject it explicitly.
    if (body.find('\0') != std::string_view::npos) {
        return Json(Json::value_t::discarded);
    }
    return Json::parse(body, nullptr, false);
}

std::optional<std::int64_t> token_count(const Json& object, const char* name)
{
    const auto field = object.find(name);
    if (field == object.end()) {
        return std::nullopt;
    }

    if (const auto* count = field->get_ptr<const Json::number_unsigned_t*>()) {
        if (*count <= static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
            return static_cast<std::int64_t>(*count);
        }
    } else if (const auto* signed_count = field->get_ptr<const Json::number_integer_t*>()) {
        if (*signed_count >= 0) {
            return *signed_count;
        }
    }
    return std::nullopt;
}

} // namespace

ChatBodyInfo inspect_and_prepare_chat_body(std::string_view body, bool inject_include_usage)
{
    ChatBodyInfo result;
    auto json = parse_json(body);
    result.valid_json = !json.is_discarded();
    if (!json.is_object()) {
        return result;
    }

    const auto model = json.find("model");
    if (model != json.end() && model->is_string()) {
        result.model = model->get<std::string>();
    }
    const auto stream = json.find("stream");
    result.is_stream = stream != json.end() && stream->is_boolean() && stream->get<bool>();
    if (!inject_include_usage || !result.is_stream) {
        return result;
    }

    auto& options = json["stream_options"];
    if (!options.is_object()) {
        options = Json::object();
    }
    const auto include_usage = options.find("include_usage");
    if (include_usage == options.end() || !include_usage->is_boolean()
        || !include_usage->get<bool>()) {
        options["include_usage"] = true;
        result.rewritten_body = json.dump();
    }
    return result;
}

TokenUsage extract_usage_from_json(std::string_view json_body)
{
    const auto json = parse_json(json_body);
    const auto usage = json.find("usage");
    if (usage == json.end() || !usage->is_object()) {
        return {};
    }

    TokenUsage result;
    result.present = true;
    result.prompt_tokens = token_count(*usage, "prompt_tokens").value_or(0);
    result.completion_tokens = token_count(*usage, "completion_tokens").value_or(0);
    result.total_tokens = token_count(*usage, "total_tokens").value_or(0);
    result.cache_miss_tokens = token_count(*usage, "prompt_cache_miss_tokens").value_or(0);

    auto cache_hit = token_count(*usage, "prompt_cache_hit_tokens");
    if (!cache_hit) {
        const auto details = usage->find("prompt_tokens_details");
        if (details != usage->end() && details->is_object()) {
            cache_hit = token_count(*details, "cached_tokens");
        }
    }
    result.cache_hit_tokens = cache_hit.value_or(0);
    return result;
}

void SseUsageExtractor::feed(std::string_view chunk)
{
    while (!chunk.empty()) {
        const auto newline = chunk.find('\n');
        if (newline == std::string_view::npos) {
            pending_line_.append(chunk);
            return;
        }

        const auto line = chunk.substr(0, newline);
        if (pending_line_.empty()) {
            process_line(line);
        } else {
            pending_line_.append(line);
            process_line(pending_line_);
            pending_line_.clear();
        }
        chunk.remove_prefix(newline + 1);
    }
}

void SseUsageExtractor::finish()
{
    if (!pending_line_.empty()) {
        process_line(pending_line_);
        pending_line_.clear();
    }
}

void SseUsageExtractor::process_line(std::string_view line)
{
    if (!line.empty() && line.back() == '\r') {
        line.remove_suffix(1);
    }
    constexpr std::string_view prefix = "data:";
    if (line.substr(0, prefix.size()) != prefix) {
        return;
    }

    line.remove_prefix(prefix.size());
    // Ordinary deltas and [DONE] do not need to be parsed.
    if (line.find("\"usage\"") == std::string_view::npos) {
        return;
    }
    const auto parsed = extract_usage_from_json(line);
    if (parsed.present) {
        usage_ = parsed;
    }
}

} // namespace cpp_proxy
