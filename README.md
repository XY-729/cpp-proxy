# cpp-proxy

使用 C++17 和 Linux socket 实现的 HTTP 反向代理。代理监听本机端口，把 `/proxy/...` 请求分发给多个后端，再把后端响应流式转回客户端。附带两个可区分的 Python 后端，方便演示轮询、故障切换和监控。

```mermaid
flowchart LR
    C["curl / HTTP 客户端"] -->|"GET /proxy/api/add?a=7&b=5"| P["cpp-proxy · 8080"]
    P -->|"GET /api/add?a=7&b=5"| A["后端 A · 9000"]
    P -->|"GET /api/add?a=7&b=5"| B["后端 B · 9001"]
```

每个请求先按轮询选择一个后端。如果失败且尚未开始向客户端写响应，按顺序尝试其他后端。所有尝试都失败时，代理返回 `502 Bad Gateway`。后端返回的 HTTP 状态（例如 `404`）会随响应一起转发。

## 构建和自动验证

需要 Linux、支持 C++17 的编译器、CMake 3.16 或更高版本，以及用于示例和验证的 Python 3.7 或更高版本。从仓库根目录运行：

```bash
python3 tests/verify.py
```

脚本会配置和构建项目，用临时回环端口启动代理和示例后端，检查以下行为：

- GET 查询参数转发、双后端轮询，以及 HEAD 无响应正文。
- 停止一个后端后继续返回成功响应。两台都停止后返回 `502`，本地健康检查仍可用。
- 客户端请求头超时返回 `408`，并核对后端尝试次数、`408` 和 `502` 的指标。
- 收到 `SIGTERM` 后停止接受新连接，完成正在处理的请求并退出。

成功时显示 `PASS  Integration verification complete`。脚本结束时清理自己启动的进程，失败时打印相关日志的末尾。

## 手动演示

在仓库根目录编译：

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug
cmake --build build --parallel 2
```

先打开两个终端，在仓库根目录分别运行两个后端：

```bash
python3 demo_backend.py 9000 backend
```

```bash
python3 demo_backend.py 9001 backend-b
```

在第三个终端启动代理：

```bash
./build/cpp_proxy 8080 4 9000 9001
```

参数依次为监听端口、工作线程数和一个或多个后端端口。直接运行 `./build/cpp_proxy` 会使用上面的默认值。代理和示例后端都监听在 `127.0.0.1`。

在第四个终端重复执行这条请求，观察 JSON 中的 `backend` 在 9000 和 9001 之间交替：

```bash
curl -sS --max-time 5 -w '\n' 'http://127.0.0.1:8080/proxy/api/add?a=7&b=5'
```

```json
{"sum": 12, "backend": 9000}
{"sum": 12, "backend": 9001}
```

在后端 A 的终端按 Ctrl+C，再请求几次，结果都应由 9001 返回。再停止 B，使用 `curl -i --max-time 5 http://127.0.0.1:8080/proxy/` 可以看到代理生成的 `502`。在代理所在终端按 Ctrl+C 可触发优雅退出。

## HTTP 接口

| 路径 | 行为 |
| --- | --- |
| `/` | 返回代理本地欢迎信息 |
| `/health` | 返回代理自身的健康检查结果 |
| `/proxy`、`/proxy/...` | 去掉 `/proxy` 前缀再转发，保留查询参数 |
| `/backend-check` | 检查列表中第一台后端的 TCP 连接 |
| `/metrics` | 返回 Prometheus 文本格式的指标 |

```bash
curl -sS --max-time 5 http://127.0.0.1:8080/metrics
```

| 指标 | 含义 |
| --- | --- |
| `cpp_proxy_connections_total` | 工作线程处理过的客户端连接累计数 |
| `cpp_proxy_active_connections` | 当前正在处理的连接数，包含本次指标请求 |
| `cpp_proxy_header_timeouts_total` | 客户端请求头读取超时次数 |
| `cpp_proxy_backend_attempts_total` | `/proxy` 后端尝试次数，包含重试 |
| `cpp_proxy_proxy_502_total` | `/proxy` 因所有尝试失败而自行生成的 `502` 次数 |

## 实现范围

- 面向无请求体的 HTTP/1.1 GET、HEAD。每个客户端连接处理一个请求。代理构造新的上游请求，原始请求头、请求体、TLS、连接复用和完整的上游响应定界属于后续扩展。
- 固定数量的工作线程共享一个监听 socket。用 RAII 管理文件描述符，使用原子计数器进行轮询和统计。
- 客户端请求头有 3 秒总时限。每次后端读取有 2 秒等待上限。后端连接和写入尚未设专门时限，因此这两个数字也不构成整个代理请求或退出流程的总时限。
