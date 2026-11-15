#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#include <cstddef>
#include <cerrno>
#include <string>
#include <sstream>

#include <cstdio>
#include <iostream>

bool send_all(int fd, const char* data, std::size_t size)
{
    std::size_t total_sent = 0;

    while (total_sent < size) {
        const ssize_t sent = ::send(
            fd,
            data + total_sent,
            size - total_sent,
            MSG_NOSIGNAL
        );

        if (sent == -1) {
            if (errno == EINTR) {
                continue;
            }

            std::perror("send");
            return false;
        }

        if (sent == 0) {
            std::cerr << "send made no progress\n";
            return false;
        }

        total_sent += static_cast<std::size_t>(sent);
    }

    return true;
}
int connect_to_backend()
{
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);

    if (fd == -1) {
        std::perror("socket backend");
        return -1;
    }

    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(9000);
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

    if (::connect(
            fd,
            reinterpret_cast<const sockaddr*>(&address),
            sizeof(address)) == -1) {
        std::perror("connect backend");
        ::close(fd);
        return -1;
    }

    return fd;
}
bool proxy_to_backend(int client_fd,
                      const std::string& method,
                      const std::string& backend_target,
                      bool& response_started)
{
    response_started = false;

    const int backend_fd = connect_to_backend();

    if (backend_fd == -1) {
        return false;
    }

    std::cout << "Forwarding to 127.0.0.1:9000"
              << backend_target << std::endl;

    std::string backend_request =
        method + " " + backend_target + " HTTP/1.1\r\n";

    backend_request += "Host: 127.0.0.1:9000\r\n";
    backend_request += "Connection: close\r\n";//请返回响应，然后关闭这条连接
    backend_request += "\r\n";

    if (!send_all(backend_fd,
                  backend_request.data(),
                  backend_request.size())) {
        ::close(backend_fd);
        return false;
    }

    char buffer[4096]{};

    while (true) {
        const ssize_t received =
            ::recv(backend_fd, buffer, sizeof(buffer), 0);

        if (received == -1) {
            if (errno == EINTR) {
                continue;
            }

            std::perror("recv backend");
            ::close(backend_fd);
            return false;
        }

        if (received == 0) {
            ::close(backend_fd);
            return response_started;
        }

        response_started = true;

        if (!send_all(client_fd,
                      buffer,
                      static_cast<std::size_t>(received))) {
            ::close(backend_fd);
            return false;
        }
    }
}
int main()
{
    // 1. 创建 IPv4 TCP socket
    const int listen_fd = ::socket(AF_INET, SOCK_STREAM, 0);

    if (listen_fd == -1) {
        std::perror("socket");
        return 1;
    }

    // 2. 准备本地地址
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(8080);
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

    // 3. 把地址绑定到 socket
    if (::bind(listen_fd,
               reinterpret_cast<const sockaddr*>(&address),
               sizeof(address)) == -1) {
        std::perror("bind");
        ::close(listen_fd);
        return 1;
    }

    // 4. 进入监听状态
    if (::listen(listen_fd, 128) == -1) {
        std::perror("listen");
        ::close(listen_fd);
        return 1;
    }

    std::cout << "Listening on 127.0.0.1:8080\n";

    while (true) {
        std::cout << "Waiting for a client..." << std::endl;

        const int client_fd = ::accept(listen_fd, nullptr, nullptr);

        if (client_fd == -1) {
            if (errno == EINTR) {
                continue;
            }

            std::perror("accept");
            ::close(listen_fd);
            return 1;
        }

        std::string request;
        char buffer[1024]{};
        bool headers_complete = false;

        // 累积数据，直到请求头完整
        while (true) {
            const ssize_t received =
                ::recv(client_fd, buffer, sizeof(buffer), 0);

            if (received == -1) {
                if (errno == EINTR) {
                    continue;
                }

                std::perror("recv");
                break;
            }

            if (received == 0) {
                std::cerr << "Connection ended before headers completed\n";
                break;
            }

            request.append(
                buffer,
                static_cast<std::size_t>(received)
            );

            // 本阶段给累计数据设置一个简单上限
            if (request.size() > 8192) {
                std::cerr << "Request data too large\n";
                break;
            }

            if (request.find("\r\n\r\n") != std::string::npos) {
                headers_complete = true;
                break;
            }
        }

        if (headers_complete) {
            std::cout << "Received request:\n"
                      << request << std::endl;

            // 取出请求的第一行，不包含行末的 \r\n
            const std::size_t line_end = request.find("\r\n");
            const std::string request_line = request.substr(0, line_end);

            std::istringstream line(request_line);

            std::string method;
            std::string target;
            std::string version;
            std::string extra;

            const bool parsed =
                static_cast<bool>(line >> method >> target >> version);

            std::string status;//返回给客户端的内容
            std::string body;
            std::string extra_headers;

            if (!parsed || (line >> extra) || target.empty() || target[0] != '/') {
                status = "400 Bad Request";
                body = "bad request\n";
            } else if (version != "HTTP/1.1") {
                status = "505 HTTP Version Not Supported";
                body = "only HTTP/1.1 is supported\n";
            } else if (method != "GET" && method != "HEAD") {
                status = "405 Method Not Allowed";
                body = "method not allowed\n";
                extra_headers = "Allow: GET, HEAD\r\n";
            } else {
                // 暂时将查询参数从路径中分离
                const std::string path = target.substr(0, target.find('?'));

                if (path == "/") {
                    status = "200 OK";
                    body = "hello from cpp-proxy\n";
                } else if (path == "/health") {
                    status = "200 OK";
                    body = "ok\n";
                } else if (path == "/proxy" || path.find("/proxy/") == 0) {
                    // 删除前面的 /proxy，长度为 6
                    std::string backend_target = target.substr(6);

                    // /proxy 对应 /，/proxy?x=1 对应 /?x=1
                    if (backend_target.empty() || backend_target[0] == '?') {
                        backend_target = "/" + backend_target;
                    }

                    bool response_started = false;

                    const bool ok = proxy_to_backend(
                        client_fd,
                        method,
                        backend_target,
                        response_started
                    );

                    if (ok || response_started) {
                        ::close(client_fd);
                        continue;
                    }

                    status = "502 Bad Gateway";
                    body = "bad gateway\n"; 
                } else if (path == "/backend-check") {
                    const int backend_fd = connect_to_backend();

                    if (backend_fd == -1) {
                        status = "502 Bad Gateway";
                        body = "cannot connect to backend\n";
                    } else {
                        ::close(backend_fd);

                        status = "200 OK";
                        body = "backend TCP connection succeeded\n";
                    }
                } else {
                    status = "404 Not Found";
                    body = "not found\n";
                }
            }

            std::string response = "HTTP/1.1 ";
            response += status;
            response += "\r\n";
            response += "Content-Type: text/plain; charset=utf-8\r\n";
            response += "Content-Length: ";
            response += std::to_string(body.size());
            response += "\r\n";
            response += extra_headers;
            response += "Connection: close\r\n";
            response += "\r\n";

            // HEAD 返回响应头，但不发送正文
            if (method != "HEAD") {
                response += body;
            }

            if (!send_all(client_fd, response.data(), response.size())) {
                std::cerr << "Failed to send response\n";
            }
        }

        ::close(client_fd);
    }
}