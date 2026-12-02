# cpp-proxy

面向 DeepSeek Chat Completions 的高并发、多用户、多 API Key 共享 Linux C++17 反向代理服务端。底层采用 **Multi-Reactor `epoll` + `libcurl multi_socket`（HTTP/2 连接复用）** 异步事件循环，支持普通 JSON 与 SSE 流式转发、多 Key 粘性缓存路由与故障切换、虚拟 Key 鉴权限流、SQLite WAL 异步用量统计以及面向未来前端的 `/admin/*` 管理接口。

```mermaid
flowchart LR
    C["客户端 / OpenAI SDK / 未来 Web 前端"] -->|"POST /v1/chat/completions (Bearer 虚拟 Key)"| P["cpp_proxy · Multi-Reactor epoll + curl_multi"]
    C -->|"GET/POST/PATCH/DELETE /admin/* (Admin Token)"| P
    P -->|"HTTP/2 + 粘性路由 + 首字节前故障切换"| D["DeepSeek 多 API Key 池"]
    P -->|"异步批量落库 (WAL)"| S["SQLite (users / keys / usage_logs)"]
    P -->|"mock / /proxy"| B["本地 HTTP 后端"]
```

## v2 核心能力（本地后端）

- **高并发异步引擎**：每工作线程独立 `epoll` + `SO_REUSEPORT` + `timerfd` + `CURLM`（`curl_multi_socket_action`），启用 `CURL_HTTP_VERSION_2TLS` 连接复用与下游背压暂停（`CURL_WRITEFUNC_PAUSE`）；支持 `Expect: 100-continue`、`Transfer-Encoding: chunked` 请求体、可配置大请求体（默认 4 MiB）以及连接/首字空闲/总时长三级超时。
- **多 API Key 池与 DeepSeek 缓存亲和**：支持多上游 Key / 自定义 `base_url` / 权重 / 最大并发上限；按用户一致哈希粘性绑定首选 Key（最大化 DeepSeek Prompt Cache 命中率），过载时平滑溢出至 Least-In-Flight 节点；首字节前遇 `429`/`401`/`402`/`5xx`/网络异常自动换 Key 重试并触发冷却熔断。
- **多人共用与配额隔离**：支持按用户签发虚拟 Key（`sk-proxy-...`，库内仅存 SHA-256 哈希），提供单用户最大并发数、RPM 滑动窗口限流、模型白名单与 Token 总配额控制；流式 SSE 自动注入 `stream_options.include_usage: true` 并解析 `prompt_cache_hit_tokens` 等明细，异步批量写入 SQLite WAL。
- **前端就绪的控制面 API**：内置可配置 CORS、`GET /v1/models` 以及 Admin Token 保护的 `/admin/keys`、`/admin/users`、`/admin/stats`、`/admin/logs` REST 接口（支持运行时热增删改 Key、轮换用户虚拟 Key、查询统计与日志）。

## 配置文件启动（推荐，多用户 + 多 Key 模式）

复制 [config.example.json](config.example.json) 为 `config.json` 并填入真实上游 Key 与 `admin_token`，然后启动：

```bash
./build/cpp_proxy --config config.json
```

控制面常用接口（需带 `Authorization: Bearer <admin_token>`）：

| 接口 | 用途 |
| --- | --- |
| `GET /ui/` | 内置可视化控制台（读取 `ui_dir`，默认 `web/dist`，展示实时并发趋势、TTFT 分布、调用记录、Key 池负载与用户配额） |
| `GET /admin/realtime` | 返回实时活跃连接、DeepSeek In-Flight 并发、TTFT 分桶、结果分布及各 Key / 用户实时状态 |
| `GET /admin/keys`、`POST /admin/keys`、`PATCH /admin/keys/<id>`、`DELETE /admin/keys/<id>` | 查看（脱敏）/ 热新增 / 启停 / 删除上游 API Key |
| `GET /admin/users`、`POST /admin/users`、`PATCH /admin/users/<id>`、`DELETE /admin/users/<id>` | 管理用户、签发/轮换虚拟 Key（`rotate_key: true`）、设置并发/RPM/Token 配额 |
| `GET /admin/stats?since=<unix_ts>` | 按全局、用户、Key、模型维度汇总请求数、Token 与缓存命中统计 |
| `GET /admin/logs?limit=50&offset=0&user_id=...&key_id=...` | 分页查询调用明细日志（含 TTFT、总耗时、状态与 Token） |
| `GET /v1/models` | OpenAI 兼容模型列表 |

### 前端可视化界面 (`web/`)

- **开箱即用**：已预构建静态资源在 `web/dist`，启动后端后直接浏览器打开 `http://<服务器地址>:8080/ui/`，在右上角填写 `admin_token` 即可查看实时并发与调用记录（也可点“演示模式”预览）。
- **本地二次开发**：
  ```bash
  cd web
  pnpm install
  pnpm dev     # 默认 http://localhost:5173/ui/
  pnpm build   # 重新生成 web/dist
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
python3 tests/verify_v2.py
```

- `tests/verify.py` 验证原有兼容性（GET/HEAD 轮询与故障切换、优雅退出、分段 UTF-8、TLS 校验、上游 429 透传、SSE 流式首包、截断中断、TCP 半关闭与 RST 取消、Prometheus 指标）。
- `tests/verify_v2.py` 验证 v2 网关全能力（`/v1/models`、CORS、`Expect: 100-continue`、chunked POST、>64 KiB 大请求体、首字节前 429 换 Key 故障切换、粘性缓存路由、虚拟 Key 鉴权/模型白名单/并发限制/Token 配额、SSE `include_usage` 注入与 SQLite WAL 落库、`/admin/*` CRUD 与 Key 轮换，以及 **2 工作线程承载 30 路并发 SSE 长连接** 压测）。

## 并发对照实验

从仓库根目录运行：

```bash
python3 tests/benchmark.py
```

以下是在同一台 Rocky Linux 虚拟机上（2 逻辑 CPU，GCC 11.5，后端每请求固定延迟 50 ms）v1 阻塞线程池与 v2 异步 Multi-Reactor `epoll` 的实测对比：

| 并发客户端 | 代理工作线程 | v1 吞吐量（req/s） | v2 吞吐量（req/s） | v1 p95（ms） | v2 p95（ms） |
| ---: | ---: | ---: | ---: | ---: | ---: |
| 1 | 1 | 19.49 | 19.45 | 51.53 | 51.54 |
| 1 | 4 | 19.52 | 19.45 | 51.38 | 51.50 |
| 8 | 1 | 19.58 | **153.07** | 409.04 | **52.80** |
| 8 | 4 | 77.87 | **153.30** | 102.98 | **52.65** |

此外在 `tests/verify_v2.py` 中，仅用 **2 个工作线程** 同时处理 **30 路持续 350 ms 的 SSE 流式请求**，全部完成耗时约 **1.38 s**，且期间 `/health` 响应延迟低于 **1 ms**。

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
