#pragma once

#include <cstddef>
#include <string>
#include <string_view>

namespace cpp_proxy {

struct HttpRequest {
    std::string method;
    std::string target;
    std::string path;
    std::string query;
    std::string version;
    std::string content_type;
    std::string authorization;
    bool keep_alive = false;
    bool expect_continue = false;
    bool is_chunked = false;
    bool has_content_length = false;
    std::size_t content_length = 0;
    std::string body;
};

enum class ParseStatus {
    need_headers,
    need_body,
    complete,
    error,
};

class HttpRequestParser {
public:
    explicit HttpRequestParser(std::size_t max_header_bytes = 8192,
                               std::size_t max_body_bytes = 4 * 1024 * 1024);

    ParseStatus feed(std::string_view data, bool& send_100_continue);

    const HttpRequest& request() const noexcept { return req_; }
    HttpRequest& mutable_request() noexcept { return req_; }
    int error_status() const noexcept { return error_status_; }
    const std::string& error_reason() const noexcept { return error_reason_; }
    std::string take_leftover();
    void reset();

private:
    enum class State {
        reading_headers,
        reading_fixed_body,
        reading_chunk_size,
        reading_chunk_data,
        reading_chunk_crlf,
        reading_trailers,
        done,
        failed,
    };

    bool parse_headers(std::size_t header_end, bool& send_100_continue);
    void fail(int status, std::string reason);
    void advance_body();

    std::size_t max_header_bytes_;
    std::size_t max_body_bytes_;
    State state_ = State::reading_headers;
    std::string buffer_;
    std::size_t current_chunk_remaining_ = 0;
    HttpRequest req_;
    int error_status_ = 0;
    std::string error_reason_;
};

std::string reason_phrase(int status);
std::string cors_headers(std::string_view allow_origin);
std::string build_http_response(int status, std::string_view content_type, std::string_view body,
                                bool keep_alive = false, std::string_view extra_headers = {},
                                bool head_only = false);

}  // namespace cpp_proxy
