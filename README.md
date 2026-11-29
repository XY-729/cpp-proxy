# cpp-proxy

面向 DeepSeek Chat Completions 的 Linux C++17 反向代理。通过一个本地 HTTP 接口发送聊天请求，支持普通 JSON 响应与 SSE 流式响应。项目也提供多后端转发、轮询和故障切换的本地演示。

```mermaid
flowchart LR
    C["curl / HTTP 客户端"] -->|"POST /v1/chat/completions"| P["cpp_proxy · 127.0.0.1:8080"]
    P -->|"deepseek · HTTPS"| D["DeepSeek"]
    P -->|"mock · HTTP"| M["Python 模拟后端"]
    C -->|"GET /proxy/..."| P
    P -->|"轮询和故障切换"| B["本地 HTTP 后端"]
```

## 构建

需要 Linux、支持 C++17 的编译器、CMake 3.16 或更高版本和 libcurl 开发包。无密钥演示和自动验证还需要 Python 3.7 或更高版本，TLS 测试使用 OpenSSL 命令行工具。

```bash
# Rocky Linux 9
sudo dnf install gcc-c++ cmake make libcurl-devel ca-certificates python3 openssl

# Ubuntu / Debian
sudo apt install g++ cmake make libcurl4-openssl-dev ca-certificates python3 openssl

cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel 2
```

## 连接 DeepSeek

在代理所在终端输入 API 密钥并启用真实模式。`read -s` 输入时隐藏密钥，示例命令本身也无需包含密钥。

```bash
read -rsp 'DeepSeek API key: ' DEEPSEEK_API_KEY
printf '\n'
export DEEPSEEK_API_KEY
CPP_PROXY_CHAT_MODE=deepseek ./build/cpp_proxy
```

启动后，从另一个终端请求普通 JSON 响应。

```bash
curl -sS http://127.0.0.1:8080/v1/chat/completions \
  -H 'Content-Type: application/json' \
  --data '{"model":"deepseek-flash","messages":[{"role":"user","content":"用一句话介绍 epoll"}],"stream":false}'
```

要逐段接收 SSE，使用 `stream: true` 和 `curl -N`。输出中会出现多条 `data:` 事件，DeepSeek 用 `data: [DONE]` 标记结束。

```bash
curl -sS -N http://127.0.0.1:8080/v1/chat/completions \
  -H 'Content-Type: application/json' \
  --data '{"model":"deepseek-flash","messages":[{"role":"user","content":"用一句话介绍 epoll"}],"stream":true}'
```

代理使用 libcurl 连接固定上游 `https://api.deepseek.com/chat/completions`，验证证书和主机名，并从进程环境添加 Bearer 密钥。代理自行生成上游 Host 和 Authorization 请求头。可通过 `CURL_CA_BUNDLE` 指定信任证书文件。真实模式使用自己的上游地址，聊天请求可以在没有 Python 后端的情况下运行。监听地址为 `127.0.0.1`，同一台机器上能访问该端口的进程可以使用这把密钥发起计费请求。 [DeepSeek 官方接口文档](https://api-docs.deepseek.com/api/create-chat-completion/)

## 本地演示

默认使用 `mock` 模式。在一号和二号终端分别启动两个模拟后端，在三号终端启动代理。

```bash
# 一号终端
python3 demo_backend.py 9000 backend

# 二号终端
python3 demo_backend.py 9001 backend-b

# 三号终端
CPP_PROXY_CHAT_MODE=mock ./build/cpp_proxy 8080 4 9000 9001
```

参数依次为监听端口、工作线程数和一个或多个本地后端端口。省略参数时使用上面的默认值。此时调用前面的普通聊天请求会得到 `Mock: 用一句话介绍 epoll`，聊天 POST 仅发给列表中的第一个后端。

也可以重复下列请求，观察 JSON 中的 `backend` 在 9000 和 9001 之间交替。停掉其中一个后端，再发送请求，另一个仍可返回结果。

```bash
curl -sS 'http://127.0.0.1:8080/proxy/api/add?a=7&b=5'
```

## 路由与指标

| 路径 | 行为 |
| --- | --- |
| `/v1/chat/completions` | 通过 POST 接收 JSON，转发到 DeepSeek 或本地模拟后端 |
| `/proxy`、`/proxy/...` | 通过 GET 或 HEAD 转发给本地后端，移除 `/proxy` 前缀并保留查询参数 |
| `/health` | 返回代理进程的健康状态 |
| `/backend-check` | 检查列表中第一台本地后端的 TCP 连接 |
| `/metrics` | 返回 Prometheus 文本格式的指标 |

| 指标 | 含义 |
| --- | --- |
| `cpp_proxy_connections_total` | 工作线程处理过的客户端连接累计数 |
| `cpp_proxy_active_connections` | 当前正在处理的连接数，包含本次指标请求 |
| `cpp_proxy_header_timeouts_total` | 客户端请求头读取超时次数 |
| `cpp_proxy_backend_attempts_total` | `/proxy` 后端尝试次数，包含重试 |
| `cpp_proxy_proxy_502_total` | `/proxy` 因所有尝试失败而自行生成的 `502` 次数 |

### DeepSeek 聊天指标

| 指标 | 含义 |
| --- | --- |
| `cpp_proxy_deepseek_in_flight` | 网关正在处理的真实模式聊天请求数 |
| `cpp_proxy_deepseek_requests_total{outcome="..."}` | 按结果累计请求，区分成功、上游 4xx / 5xx、连接错误、超时、响应中断和客户端连接错误等 |
| `cpp_proxy_deepseek_duration_seconds` | 真实模式请求的耗时总和与样本数，从发起转发到完成 |
| `cpp_proxy_deepseek_first_body_byte_seconds` | 收到上游首个响应体字节的耗时总和与样本数，也统计上游错误响应。可用 `_sum / _count` 求平均值 |

客户端 TCP 连接报错或发送响应失败时，网关会中止当前上游传输。对仍可接收响应的写半关闭，网关继续转发。部分正常关闭只有在网关下一次写入时才能发现。

## 自动验证

```bash
python3 tests/verify.py
```

脚本使用临时回环端口，无需 API 密钥或 DeepSeek 网络连接。覆盖 GET/HEAD 轮询与故障切换、优雅退出、分段发送的 UTF-8 请求体、TLS 证书校验、上游 `429` 透传，以及上游结束前客户端即可读到第一条 SSE。测试还覆盖响应中断、空闲上游的请求取消、TCP 半关闭和聊天指标。成功时显示 `PASS  Integration verification complete`。

## 并发对照实验

从仓库根目录运行：

```bash
python3 tests/benchmark.py
```

脚本在 `build/benchmark` 构建 Release 版，启动两个本地后端和两个代理实例。两个代理运行同一份二进制，分别配置 1 和 4 个工作线程。每台后端收到加法请求后等待 50 ms，使工作线程有可观察的 I/O 等待。脚本依次用 1 或 8 个并发客户端发送请求。每组每轮发 40 次 GET，重复 3 轮，表中每列取各轮统计值的中位数。

以下是在 Rocky Linux 虚拟机上测得的一次结果（2 个逻辑 CPU，GCC 11.5，Python 3.9，回环 TCP）。延迟从客户端发起连接开始，到读取完整响应为止。

| 并发客户端 | 代理工作线程 | 吞吐量（请求/秒） | p50（毫秒） | p95（毫秒） |
| ---: | ---: | ---: | ---: | ---: |
| 1 | 1 | 19.49 | 51.19 | 51.53 |
| 1 | 4 | 19.52 | 51.18 | 51.38 |
| 8 | 1 | 19.58 | 407.91 | 409.04 |
| 8 | 4 | 77.87 | 101.97 | 102.98 |

p50 是中位延迟，p95 表示约 95% 的请求能在这个时间以内完成。只有一个客户端时，两种配置的请求耗时接近。有 8 个客户端时，4 个线程能同时等待多个后端响应，吞吐量约为单线程的 4 倍，p95 约降到四分之一。这组数字用于解释 I/O 等待和排队，实际表现会随硬件、后端和请求类型变化。

## epoll 入门示例

`epoll_health` 是独立的单线程示例。它把监听描述符和客户端描述符注册到同一个 epoll 实例。每条客户端连接各自保存请求缓冲区和发送进度，能在一条连接等待数据时处理另一条连接。示例只在本机监听，`GET /health HTTP/1.1` 返回 `200`，其他完整的请求返回空正文的 `404`。

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug
cmake --build build --target epoll_health --parallel 2
./build/epoll_health 8085
```

另开终端执行 `curl -i --max-time 5 http://127.0.0.1:8085/health`，应看到 `200 OK` 和 `ok`。示例使用默认的水平触发模式。读完请求头时，把该连接关注的事件从 `EPOLLIN` 切换到 `EPOLLOUT`。这是学习事件循环的示例，请求头时限、后端转发和优雅退出由前面的 `cpp_proxy` 演示。

## 实现范围

- 聊天入口需要 `Content-Type: application/json` 和 `Content-Length`。请求头和正文分别有 3 秒读取时限，聊天正文最多 64 KiB。
- DeepSeek 模式的上游连接时限为 5 秒，整体上游传输时限为 180 秒。上游的 HTTP 状态码与正文照常回传。响应开始前的传输错误返回 `502`，超时返回 `504`。聊天 POST 不自动重试。
- 代理接受本地 HTTP/1.1，每条连接处理一次请求。工作线程数量固定，正在传输的流式请求占用一个工作线程。收到 `SIGTERM` 或 Ctrl+C 后，代理停止接收新连接并等待正在处理的请求结束。
- 原有本地 `/proxy` 路由仅在尚未开始写客户端响应时尝试其他后端。
