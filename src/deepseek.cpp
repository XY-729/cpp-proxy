#include "deepseek.hpp"
#include "net.hpp"

#include <curl/curl.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/time.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <memory>
#include <optional>

namespace {

using Clock = std::chrono::steady_clock;

struct ClientResponse
{
    CURL* transfer;
    int fd;
    long status = 0;
    bool started = false;
    bool downstream_error = false;
    std::optional<Clock::time_point> first_byte{};

    bool write(const char* data, std::size_t size)
    {
        if (send_all(fd, data, size)) {
            return true;
        }
        downstream_error = true;
        return false;
    }

    bool has_body() const
    {
        return status != 204 && status != 205 && status != 304;
    }

    bool begin()
    {
        if (curl_easy_getinfo(transfer, CURLINFO_RESPONSE_CODE, &status) != CURLE_OK ||
            status < 200 || status > 599) {
            return false;
        }

        char* upstream_type = nullptr;
        curl_easy_getinfo(transfer, CURLINFO_CONTENT_TYPE, &upstream_type);
        const auto is_type = [upstream_type](std::string_view type) {
            if (upstream_type == nullptr) {
                return false;
            }
            const std::string_view value(upstream_type);
            return value.substr(0, type.size()) == type &&
                   (value.size() == type.size() || value[type.size()] == ';');
        };

        const char* type = "application/octet-stream";
        if (is_type("text/event-stream")) {
            type = "text/event-stream";
        } else if (is_type("application/json")) {
            type = "application/json";
        }
        const char* framing = "";
        if (has_body()) {
            framing = "Transfer-Encoding: chunked\r\n";
        } else if (status == 205) {
            framing = "Content-Length: 0\r\n";
        }
        char headers[256];
        const int length = std::snprintf(
            headers, sizeof(headers),
            "HTTP/1.1 %ld \r\nContent-Type: %s\r\n%sConnection: close\r\n\r\n",
            status, type, framing
        );
        if (length < 0 || static_cast<std::size_t>(length) >= sizeof(headers)) {
            return false;
        }
        // A partially sent status line also prevents sending a separate error response.
        started = true;
        return write(headers, static_cast<std::size_t>(length));
    }
};

int check_downstream(void* context, curl_off_t, curl_off_t, curl_off_t, curl_off_t)
{
    auto& client = *static_cast<ClientResponse*>(context);
    // A write-half close still allows an HTTP client to receive its response.
    pollfd event{client.fd, 0, 0};
    if (::poll(&event, 1, 0) > 0 && (event.revents & (POLLERR | POLLHUP | POLLNVAL))) {
        client.downstream_error = true;
        return 1;
    }
    return 0;
}

std::size_t forward_body(char* data, std::size_t size, std::size_t count, void* context)
{
    const std::size_t length = size * count;
    if (length == 0) {
        return 0;
    }

    auto& client = *static_cast<ClientResponse*>(context);
    if (!client.first_byte) {
        client.first_byte = Clock::now();
    }
    if (!client.started && !client.begin()) {
        return 0;
    }

    if (!client.has_body()) {
        return length;
    }

    char chunk_header[2 * sizeof(std::size_t) + 3];
    const int header_length = std::snprintf(chunk_header, sizeof(chunk_header), "%zx\r\n", length);
    if (header_length < 0 || static_cast<std::size_t>(header_length) >= sizeof(chunk_header) ||
        !client.write(chunk_header, static_cast<std::size_t>(header_length)) ||
        !client.write(data, length) || !client.write("\r\n", 2)) {
        return 0;
    }
    return length;
}

} // namespace

bool DeepSeek::configure()
{
    const char* mode = std::getenv("CPP_PROXY_CHAT_MODE");
    if (mode == nullptr || std::strcmp(mode, "mock") == 0) {
        return true;
    }
    if (std::strcmp(mode, "deepseek") != 0) {
        std::cerr << "CPP_PROXY_CHAT_MODE must be mock or deepseek\n";
        return false;
    }

    const char* key = std::getenv("DEEPSEEK_API_KEY");
    constexpr std::string_view key_chars =
        "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-._~+/=";
    if (key == nullptr || *key == '\0' ||
        std::string_view(key).find_first_not_of(key_chars) != std::string_view::npos) {
        std::cerr << "DeepSeek mode requires a valid DEEPSEEK_API_KEY\n";
        return false;
    }
    api_key_ = key;
    if (const char* ca_bundle = std::getenv("CURL_CA_BUNDLE")) {
        ca_bundle_ = ca_bundle;
    }
    const auto result = curl_global_init(CURL_GLOBAL_DEFAULT);
    if (result != CURLE_OK) {
        std::cerr << "Could not initialize libcurl: " << curl_easy_strerror(result) << '\n';
        return false;
    }
    enabled_ = true;
    return true;
}

DeepSeek::~DeepSeek()
{
    if (enabled_) {
        curl_global_cleanup();
    }
}

ChatRelay DeepSeek::relay(int client_fd, std::string_view body) const
{
    ClientResponse client{nullptr, client_fd};
    const auto started_at = Clock::now();
    {
        std::lock_guard<std::mutex> lock(metrics_lock_);
        ++in_flight_;
    }

    const auto finish = [&](ChatRelay action, Outcome outcome) {
        const auto elapsed = [started_at](Clock::time_point at) {
            return std::chrono::duration_cast<std::chrono::microseconds>(at - started_at).count();
        };
        const auto total_us = elapsed(Clock::now());
        std::lock_guard<std::mutex> lock(metrics_lock_);
        --in_flight_;
        ++outcomes_[static_cast<std::size_t>(outcome)];
        duration_.observe(total_us);
        if (client.first_byte) {
            first_byte_.observe(elapsed(*client.first_byte));
        }
        return action;
    };

    using Headers = std::unique_ptr<curl_slist, decltype(&curl_slist_free_all)>;
    Headers headers(nullptr, curl_slist_free_all);
    const auto add_header = [&headers](const char* text) {
        auto* appended = curl_slist_append(headers.get(), text);
        if (appended == nullptr) {
            return false;
        }
        headers.release();
        headers.reset(appended);
        return true;
    };
    const auto authorization = "Authorization: Bearer " + api_key_;
    if (!add_header("Content-Type: application/json") ||
        !add_header(authorization.c_str()) || !add_header("Expect:")) {
        return finish(ChatRelay::bad_gateway, Outcome::gateway_error);
    }

    using Transfer = std::unique_ptr<CURL, decltype(&curl_easy_cleanup)>;
    Transfer transfer(curl_easy_init(), curl_easy_cleanup);
    if (!transfer) {
        return finish(ChatRelay::bad_gateway, Outcome::gateway_error);
    }
    client.transfer = transfer.get();
    const auto set = [&transfer](CURLoption option, auto value) {
        return curl_easy_setopt(transfer.get(), option, value) == CURLE_OK;
    };

    const timeval send_timeout{5, 0};
    if (::setsockopt(client_fd, SOL_SOCKET, SO_SNDTIMEO, &send_timeout, sizeof(send_timeout)) != 0 ||
        !set(CURLOPT_URL, "https://api.deepseek.com/chat/completions") ||
        !set(CURLOPT_FOLLOWLOCATION, 0L) ||
        !set(CURLOPT_SSL_VERIFYPEER, 1L) || !set(CURLOPT_SSL_VERIFYHOST, 2L) ||
        (!ca_bundle_.empty() && !set(CURLOPT_CAINFO, ca_bundle_.c_str())) ||
        !set(CURLOPT_HTTP_VERSION, static_cast<long>(CURL_HTTP_VERSION_1_1)) ||
        !set(CURLOPT_HTTPHEADER, headers.get()) ||
        !set(CURLOPT_POSTFIELDS, body.data()) ||
        !set(CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(body.size())) ||
        !set(CURLOPT_ACCEPT_ENCODING, "") ||
        !set(CURLOPT_NOSIGNAL, 1L) ||
        !set(CURLOPT_CONNECTTIMEOUT, 5L) || !set(CURLOPT_TIMEOUT, 180L) ||
        !set(CURLOPT_NOPROGRESS, 0L) ||
        !set(CURLOPT_XFERINFOFUNCTION, check_downstream) ||
        !set(CURLOPT_XFERINFODATA, &client) ||
        !set(CURLOPT_WRITEFUNCTION, forward_body) || !set(CURLOPT_WRITEDATA, &client)) {
        return finish(ChatRelay::bad_gateway, Outcome::gateway_error);
    }

    const CURLcode result = curl_easy_perform(transfer.get());
    if (client.downstream_error) {
        return finish(ChatRelay::handled, Outcome::downstream_error);
    }
    if (result != CURLE_OK) {
        std::cerr << "DeepSeek transfer: " << curl_easy_strerror(result) << '\n';
        if (result == CURLE_OPERATION_TIMEDOUT) {
            const auto action = client.started ? ChatRelay::handled : ChatRelay::timeout;
            return finish(action, Outcome::timeout);
        }
        if (client.started) {
            // An incomplete chunked response ends without its terminator.
            return finish(ChatRelay::handled, Outcome::interrupted);
        }
        return finish(ChatRelay::bad_gateway, Outcome::gateway_error);
    }

    if (!client.started && !client.begin()) {
        return client.downstream_error
            ? finish(ChatRelay::handled, Outcome::downstream_error)
            : finish(ChatRelay::bad_gateway, Outcome::gateway_error);
    }
    if (client.has_body() && !client.write("0\r\n\r\n", 5)) {
        return finish(ChatRelay::handled, Outcome::downstream_error);
    }

    switch (client.status / 100) {
    case 2: return finish(ChatRelay::handled, Outcome::success);
    case 4: return finish(ChatRelay::handled, Outcome::upstream_4xx);
    case 5: return finish(ChatRelay::handled, Outcome::upstream_5xx);
    default: return finish(ChatRelay::handled, Outcome::upstream_other);
    }
}

void DeepSeek::write_metrics(std::ostream& out) const
{
    std::array<const char*, static_cast<std::size_t>(Outcome::count)> labels{
        "success", "upstream_4xx", "upstream_5xx", "upstream_other",
        "gateway_error", "timeout", "interrupted", "downstream_error"
    };

    std::lock_guard<std::mutex> lock(metrics_lock_);
    out << "# TYPE cpp_proxy_deepseek_in_flight gauge\n"
        << "cpp_proxy_deepseek_in_flight " << in_flight_ << '\n'
        << "# TYPE cpp_proxy_deepseek_requests_total counter\n";
    for (std::size_t i = 0; i < labels.size(); ++i) {
        out << "cpp_proxy_deepseek_requests_total{outcome=\"" << labels[i] << "\"} "
            << outcomes_[i] << '\n';
    }

    const auto write_timing = [&out](const char* name, const Timing& timing) {
        out << "# TYPE " << name << " summary\n"
            << name << "_count " << timing.samples << '\n'
            << name << "_sum " << std::fixed << timing.total_us / 1'000'000.0 << '\n';
    };
    write_timing("cpp_proxy_deepseek_duration_seconds", duration_);
    write_timing("cpp_proxy_deepseek_first_body_byte_seconds", first_byte_);
}
