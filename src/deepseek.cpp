#include "deepseek.hpp"
#include "net.hpp"

#include <curl/curl.h>
#include <sys/socket.h>
#include <sys/time.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <memory>

namespace {

struct ClientResponse
{
    CURL* transfer;
    int fd;
    long status = 0;
    bool started = false;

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
        return send_all(fd, headers, static_cast<std::size_t>(length));
    }
};

std::size_t forward_body(char* data, std::size_t size, std::size_t count, void* context)
{
    const std::size_t length = size * count;
    if (length == 0) {
        return 0;
    }

    auto& client = *static_cast<ClientResponse*>(context);
    if (!client.started && !client.begin()) {
        return 0;
    }

    if (!client.has_body()) {
        return length;
    }

    char chunk_header[2 * sizeof(std::size_t) + 3];
    const int header_length = std::snprintf(chunk_header, sizeof(chunk_header), "%zx\r\n", length);
    if (header_length < 0 || static_cast<std::size_t>(header_length) >= sizeof(chunk_header) ||
        !send_all(client.fd, chunk_header, static_cast<std::size_t>(header_length)) ||
        !send_all(client.fd, data, length) ||
        !send_all(client.fd, "\r\n", 2)) {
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
        return ChatRelay::bad_gateway;
    }

    using Transfer = std::unique_ptr<CURL, decltype(&curl_easy_cleanup)>;
    Transfer transfer(curl_easy_init(), curl_easy_cleanup);
    if (!transfer) {
        return ChatRelay::bad_gateway;
    }
    ClientResponse client{transfer.get(), client_fd};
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
        !set(CURLOPT_WRITEFUNCTION, forward_body) || !set(CURLOPT_WRITEDATA, &client)) {
        return ChatRelay::bad_gateway;
    }

    const CURLcode result = curl_easy_perform(transfer.get());
    if (result != CURLE_OK) {
        std::cerr << "DeepSeek transfer: " << curl_easy_strerror(result) << '\n';
        if (client.started) {
            return ChatRelay::handled; // An incomplete chunked response ends without its terminator.
        }
        return result == CURLE_OPERATION_TIMEDOUT ? ChatRelay::timeout : ChatRelay::bad_gateway;
    }

    if (!client.started && !client.begin()) {
        return client.started ? ChatRelay::handled : ChatRelay::bad_gateway;
    }
    if (client.has_body()) {
        send_all(client_fd, "0\r\n\r\n", 5);
    }
    return ChatRelay::handled;
}
