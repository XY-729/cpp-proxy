#include "http.hpp"

#include <algorithm>
#include <charconv>

namespace cpp_proxy {
namespace {

std::string_view trim_ows(std::string_view value) {
    const auto first = value.find_first_not_of(" \t");
    if (first == std::string_view::npos) {
        return {};
    }
    return value.substr(first, value.find_last_not_of(" \t") - first + 1);
}

std::string ascii_lower(std::string_view text) {
    std::string lower(text);
    for (char& c : lower) {
        if (c >= 'A' && c <= 'Z') {
            c = static_cast<char>(c + ('a' - 'A'));
        }
    }
    return lower;
}

bool contains_token_ci(std::string_view header_val, std::string_view needle) {
    std::size_t pos = 0;
    while (pos < header_val.size()) {
        auto comma = header_val.find(',', pos);
        if (comma == std::string_view::npos) {
            comma = header_val.size();
        }
        const auto token = trim_ows(header_val.substr(pos, comma - pos));
        if (ascii_lower(token) == needle) {
            return true;
        }
        pos = comma + 1;
    }
    return false;
}

}  // namespace

HttpRequestParser::HttpRequestParser(std::size_t max_header_bytes, std::size_t max_body_bytes)
    : max_header_bytes_(max_header_bytes), max_body_bytes_(max_body_bytes) {}

void HttpRequestParser::reset() {
    state_ = State::reading_headers;
    buffer_.clear();
    current_chunk_remaining_ = 0;
    req_ = HttpRequest{};
    error_status_ = 0;
    error_reason_.clear();
}

std::string HttpRequestParser::take_leftover() {
    std::string out = std::move(buffer_);
    buffer_.clear();
    return out;
}

void HttpRequestParser::fail(int status, std::string reason) {
    state_ = State::failed;
    error_status_ = status;
    error_reason_ = std::move(reason);
}

ParseStatus HttpRequestParser::feed(std::string_view data, bool& send_100_continue) {
    send_100_continue = false;
    if (state_ == State::done) {
        return ParseStatus::complete;
    }
    if (state_ == State::failed) {
        return ParseStatus::error;
    }

    if (!data.empty()) {
        buffer_.append(data.data(), data.size());
    }

    if (state_ == State::reading_headers) {
        const auto end = buffer_.find("\r\n\r\n");
        if (end == std::string::npos) {
            if (buffer_.size() >= max_header_bytes_) {
                fail(431, "Request Header Fields Too Large");
                return ParseStatus::error;
            }
            return ParseStatus::need_headers;
        }
        if (end + 4 > max_header_bytes_) {
            fail(431, "Request Header Fields Too Large");
            return ParseStatus::error;
        }
        if (!parse_headers(end, send_100_continue)) {
            return ParseStatus::error;
        }
        buffer_.erase(0, end + 4);
    }

    advance_body();

    if (state_ == State::done) {
        return ParseStatus::complete;
    }
    if (state_ == State::failed) {
        return ParseStatus::error;
    }
    return ParseStatus::need_body;
}

bool HttpRequestParser::parse_headers(std::size_t header_end, bool& send_100_continue) {
    constexpr std::string_view kFieldChars =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789!#$%&'*+-.^_\x60|~";

    const std::string_view headers_view(buffer_.data(), header_end);
    const auto first_crlf = headers_view.find("\r\n");
    const std::string_view req_line =
        first_crlf == std::string_view::npos ? headers_view : headers_view.substr(0, first_crlf);

    const auto sp1 = req_line.find(' ');
    if (sp1 == std::string_view::npos || sp1 == 0) {
        fail(400, "bad request");
        return false;
    }
    const auto sp2 = req_line.find(' ', sp1 + 1);
    if (sp2 == std::string_view::npos || sp2 == sp1 + 1) {
        fail(400, "bad request");
        return false;
    }
    if (req_line.find(' ', sp2 + 1) != std::string_view::npos) {
        fail(400, "bad request");
        return false;
    }

    req_.method = std::string(req_line.substr(0, sp1));
    req_.target = std::string(req_line.substr(sp1 + 1, sp2 - sp1 - 1));
    req_.version = std::string(req_line.substr(sp2 + 1));

    if (req_.target.empty() || req_.target[0] != '/') {
        fail(400, "bad request");
        return false;
    }
    if (req_.version != "HTTP/1.1") {
        fail(505, "only HTTP/1.1 is supported");
        return false;
    }

    const auto qpos = req_.target.find('?');
    if (qpos == std::string::npos) {
        req_.path = req_.target;
        req_.query.clear();
    } else {
        req_.path = req_.target.substr(0, qpos);
        req_.query = req_.target.substr(qpos + 1);
    }

    req_.keep_alive = true;  // HTTP/1.1 default
    bool has_content_type = false;

    if (first_crlf != std::string_view::npos) {
        std::size_t cursor = first_crlf + 2;
        while (cursor < headers_view.size()) {
            auto next = headers_view.find("\r\n", cursor);
            if (next == std::string_view::npos) {
                next = headers_view.size();
            }
            const auto line = headers_view.substr(cursor, next - cursor);
            const auto colon = line.find(':');
            const auto name = colon == std::string_view::npos ? std::string_view{} : line.substr(0, colon);
            if (colon == std::string_view::npos || name.empty() ||
                name.find_first_not_of(kFieldChars) != std::string_view::npos) {
                fail(400, "bad header");
                return false;
            }
            const auto field = ascii_lower(name);
            const auto value = trim_ows(line.substr(colon + 1));

            if (field == "transfer-encoding") {
                if (req_.is_chunked || req_.has_content_length) {
                    fail(400, "conflicting transfer-encoding");
                    return false;
                }
                if (ascii_lower(value) != "chunked") {
                    fail(400, "unsupported transfer-encoding");
                    return false;
                }
                req_.is_chunked = true;
            } else if (field == "content-length") {
                if (req_.has_content_length || req_.is_chunked || value.empty()) {
                    fail(400, "invalid content-length");
                    return false;
                }
                std::size_t parsed_len = 0;
                const char* last = value.data() + value.size();
                const auto res = std::from_chars(value.data(), last, parsed_len);
                if (res.ptr != last || res.ec == std::errc::invalid_argument) {
                    fail(400, "invalid content-length");
                    return false;
                }
                if (res.ec == std::errc::result_out_of_range || parsed_len > max_body_bytes_) {
                    fail(413, "Content Too Large");
                    return false;
                }
                req_.has_content_length = true;
                req_.content_length = parsed_len;
            } else if (field == "content-type") {
                if (has_content_type) {
                    fail(400, "duplicate content-type");
                    return false;
                }
                has_content_type = true;
                req_.content_type = ascii_lower(trim_ows(value.substr(0, value.find(';'))));
            } else if (field == "expect") {
                if (ascii_lower(value) == "100-continue") {
                    req_.expect_continue = true;
                    send_100_continue = true;
                } else {
                    fail(417, "Expectation Failed");
                    return false;
                }
            } else if (field == "authorization") {
                req_.authorization = std::string(value);
            } else if (field == "connection") {
                if (contains_token_ci(value, "close")) {
                    req_.keep_alive = false;
                } else if (contains_token_ci(value, "keep-alive")) {
                    req_.keep_alive = true;
                }
            }

            if (next == headers_view.size()) {
                break;
            }
            cursor = next + 2;
        }
    }

    if (req_.is_chunked) {
        state_ = State::reading_chunk_size;
    } else if (req_.has_content_length && req_.content_length > 0) {
        req_.body.reserve(std::min<std::size_t>(req_.content_length, 64 * 1024));
        state_ = State::reading_fixed_body;
    } else {
        state_ = State::done;
    }
    return true;
}

void HttpRequestParser::advance_body() {
    while (state_ != State::done && state_ != State::failed) {
        if (state_ == State::reading_fixed_body) {
            const std::size_t need = req_.content_length - req_.body.size();
            const std::size_t take = std::min(need, buffer_.size());
            if (take > 0) {
                req_.body.append(buffer_.data(), take);
                buffer_.erase(0, take);
            }
            if (req_.body.size() == req_.content_length) {
                state_ = State::done;
            }
            return;
        }

        if (state_ == State::reading_chunk_size) {
            const auto crlf = buffer_.find("\r\n");
            if (crlf == std::string::npos) {
                if (buffer_.size() > 128) {
                    fail(400, "invalid chunk size line");
                }
                return;
            }
            std::string_view line(buffer_.data(), crlf);
            const auto semi = line.find(';');
            if (semi != std::string_view::npos) {
                line = line.substr(0, semi);
            }
            line = trim_ows(line);
            if (line.empty()) {
                fail(400, "empty chunk size");
                return;
            }
            std::size_t chunk_size = 0;
            const char* last = line.data() + line.size();
            const auto res = std::from_chars(line.data(), last, chunk_size, 16);
            if (res.ptr != last || res.ec != std::errc{}) {
                fail(400, "invalid chunk size");
                return;
            }
            buffer_.erase(0, crlf + 2);
            if (chunk_size == 0) {
                state_ = State::reading_trailers;
                continue;
            }
            if (chunk_size > max_body_bytes_ || req_.body.size() > max_body_bytes_ - chunk_size) {
                fail(413, "Content Too Large");
                return;
            }
            current_chunk_remaining_ = chunk_size;
            state_ = State::reading_chunk_data;
            continue;
        }

        if (state_ == State::reading_chunk_data) {
            const std::size_t take = std::min(current_chunk_remaining_, buffer_.size());
            if (take == 0) {
                return;
            }
            req_.body.append(buffer_.data(), take);
            buffer_.erase(0, take);
            current_chunk_remaining_ -= take;
            if (current_chunk_remaining_ == 0) {
                state_ = State::reading_chunk_crlf;
                continue;
            }
            return;
        }

        if (state_ == State::reading_chunk_crlf) {
            if (buffer_.size() < 2) {
                return;
            }
            if (buffer_[0] != '\r' || buffer_[1] != '\n') {
                fail(400, "missing chunk CRLF");
                return;
            }
            buffer_.erase(0, 2);
            state_ = State::reading_chunk_size;
            continue;
        }

        if (state_ == State::reading_trailers) {
            if (buffer_.size() >= 2 && buffer_[0] == '\r' && buffer_[1] == '\n') {
                buffer_.erase(0, 2);
                state_ = State::done;
                return;
            }
            const auto end = buffer_.find("\r\n\r\n");
            if (end == std::string::npos) {
                if (buffer_.size() > max_header_bytes_) {
                    fail(400, "trailers too large");
                }
                return;
            }
            buffer_.erase(0, end + 4);
            state_ = State::done;
            return;
        }
    }
}

std::string reason_phrase(int status) {
    switch (status) {
        case 100: return "Continue";
        case 200: return "OK";
        case 201: return "Created";
        case 204: return "No Content";
        case 205: return "Reset Content";
        case 302: return "Found";
        case 304: return "Not Modified";
        case 400: return "Bad Request";
        case 401: return "Unauthorized";
        case 402: return "Payment Required";
        case 403: return "Forbidden";
        case 404: return "Not Found";
        case 405: return "Method Not Allowed";
        case 408: return "Request Timeout";
        case 411: return "Length Required";
        case 413: return "Content Too Large";
        case 415: return "Unsupported Media Type";
        case 417: return "Expectation Failed";
        case 429: return "Too Many Requests";
        case 431: return "Request Header Fields Too Large";
        case 500: return "Internal Server Error";
        case 502: return "Bad Gateway";
        case 503: return "Service Unavailable";
        case 504: return "Gateway Timeout";
        case 505: return "HTTP Version Not Supported";
        default: return "OK";
    }
}

std::string cors_headers(std::string_view allow_origin) {
    if (allow_origin.empty()) {
        return {};
    }
    std::string out;
    out += "Access-Control-Allow-Origin: ";
    out += allow_origin;
    out += "\r\nAccess-Control-Allow-Methods: GET, POST, PATCH, DELETE, OPTIONS, HEAD\r\n";
    out += "Access-Control-Allow-Headers: Authorization, Content-Type\r\n";
    return out;
}

std::string build_http_response(int status, std::string_view content_type, std::string_view body,
                                bool keep_alive, std::string_view extra_headers, bool head_only) {
    std::string out;
    out.reserve(256 + (head_only ? 0 : body.size()));
    out += "HTTP/1.1 ";
    out += std::to_string(status);
    out += ' ';
    out += reason_phrase(status);
    out += "\r\n";
    if (!content_type.empty() && status != 204 && status != 304) {
        out += "Content-Type: ";
        out += content_type;
        out += "\r\n";
    }
    if (status != 204 && status != 304) {
        out += "Content-Length: ";
        out += std::to_string(body.size());
        out += "\r\n";
    }
    if (!extra_headers.empty()) {
        out += extra_headers;
    }
    out += keep_alive ? "Connection: keep-alive\r\n\r\n" : "Connection: close\r\n\r\n";
    if (!head_only && status != 204 && status != 304) {
        out += body;
    }
    return out;
}

}  // namespace cpp_proxy
