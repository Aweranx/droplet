# KV-Cache 感知 LLM 调度网关模块 llm_gateway

## pipeline

`llm_gateway` 是构建在 `droplet` 纯 HTTP 协议栈之上的**传输无关（Transport-Agnostic）大模型调度网关**，面向多 `llama-server` / `vLLM` 等 OpenAI 兼容推理节点集群，负责动态节点注册发现、KV-Cache 前缀亲和选路与零缓冲 SSE 流式反向代理。系统分为**数据面（Inference）**与**控制面（Control Plane）**两条主链路：

1. **控制面：推理节点自注册与心跳保活（`ControlPlane` + `BackendRegistry`）**：
   - 上游推理节点启动后主动调用 `POST /internal/backends/register` 上报 `id`、`origin` 与支持的 `models` 列表；
   - `ControlPlane` 先经 `MiddlewareChain`（含可选 `AuthMiddleware` Bearer Token 校验）放行，再交由 `BackendRegistry::registerNode()` 创建上游连接池（通过 `UpstreamClientFactory`）并写入活跃节点表；
   - 节点周期性调用 `POST /internal/backends/:id/heartbeat` 续约；网关后台定时器（`evict_interval_ms`）定期执行 `registry.evictExpired()`，将超过 `heartbeat_ttl_ms` 未续约的失活节点摘除并回调 `router.onBackendRemoved(node)` 清理陈旧 KV-Cache 路由索引。
2. **数据面：KV-Cache 亲和选路与零缓冲 SSE 透传（`GatewayProxy` + `KvPrefixRouter`）**：
   - 客户端向 `POST /v1/chat/completions` 或 `POST /v1/completions` 发起请求，传输适配层（`DropletResponseSink` + `fromDroplet()`）将其转换为与网络库无关的 `HttpRequestData` 与 `ResponseSink`；
   - `PrefixExtractor::extract()` 校验请求 JSON 并提取规范化前缀 `RouteKey{model, prefix_key, stream}`；
   - `BackendRegistry::getHealthyNodes(model)` 过滤存活且支持该模型的候选节点，交由 `KvPrefixRouter::selectBackend()` 执行 **64 字节分块最长共享前缀匹配 + 过载保护回退（`least-inflight`）**；
   - `ScopedInflight` RAII 递增目标节点在途请求计数，去除 RFC 9110 hop-by-hop 请求头后调用 `node->client->sendStream()` 发起上游流式请求；
   - 收到上游响应头后立即 `sink.startStream()`，循环 `up.readChunk(chunk)` → `sink.writeChunk(chunk)` **收一块发一块**；一旦下游写失败（客户端停止生成或断连），立刻调用 `up.close()` 掐断上游推理；
   - 仅当响应返回 `2xx` 且完整流式结束时，调用 `router.onRouteCompleted(key, node, true)` 学习前缀亲和关系。

```text
控制面：llama-server ── register / heartbeat / delete ──▶ ControlPlane ──▶ BackendRegistry
                                                                                │ evictExpired()
                                                                                ▼
                                                                       KvPrefixRouter::onBackendRemoved()

数据面：Client ══ POST /v1/chat/completions ══▶ DropletAdapter (HttpRequestData + DropletResponseSink)
                                                        │
                                                        ▼
                                                GatewayProxy::handle()
                                                  ├── 1. PrefixExtractor::extract() -> RouteKey(model, prefix)
                                                  ├── 2. BackendRegistry::getHealthyNodes(model)
                                                  ├── 3. KvPrefixRouter::selectBackend() [最长前缀亲和 / 最小在途回退]
                                                  ├── 4. ScopedInflight + stripHopHeaders()
                                                  ├── 5. node->client->sendStream(req, timeouts)
                                                  ├── 6. while (up.readChunk(chunk)) -> sink.writeChunk(chunk)
                                                  │        └── 下游写失败 -> up.close() 级联取消上游推理
                                                  └── 7. 2xx 完成 -> router.onRouteCompleted() 学习 KV-Cache 亲和
```

---

## 架构

`llm_gateway` 位于仓库顶层目录 `llm_gateway/`，单向依赖 `droplet` 核心库，单元测试位于 `tests/llm_gateway_test/test_gateway_core.cc`。整体按职责划分为 6 个内聚子模块，**核心业务层对 `droplet` 零头文件依赖**：

```text
llm_gateway/
├── CMakeLists.txt
├── include/llm_gateway/
│   ├── transport/          # 网络底座抽象边界（唯一与 droplet 接触的适配层）
│   │   ├── types.h         # 传输无关的 HttpRequestData / HeaderMap / StreamTimeouts
│   │   ├── response_sink.h # 下游写出抽象接口 ResponseSink
│   │   ├── upstream_client.h # 上游流式客户端抽象 UpstreamStream / UpstreamClient / Factory
│   │   └── droplet_adapter.h # 唯一 #include <droplet/http.h> 的适配层实现
│   ├── config/             # GatewayConfig 与 YAML 加载（对应 etc/llm_gateway.yml）
│   ├── backend/            # BackendNode（RAII ScopedInflight）与动态节点注册中心 BackendRegistry
│   ├── router/             # PrefixExtractor、RoutingStrategy 抽象接口与 KvPrefixRouter
│   ├── middleware/         # 传输无关洋葱链 MiddlewareChain、AuthMiddleware、RateLimitMiddleware
│   └── proxy/              # 数据面 GatewayProxy 与控制面 ControlPlane
└── src/
    ├── transport/droplet_adapter.cc
    ├── config/gateway_config.cc
    ├── backend/backend_registry.cc
    ├── router/{prefix_extractor.cc, kv_prefix_router.cc}
    ├── middleware/middleware.cc
    ├── proxy/{gateway_proxy.cc, control_plane.cc}
    └── main.cc             # 组合各组件、挂载路由与定时摘除器、信号优雅退出
```

### 跨网络底座迁移边界（可替换 `droplet` / Asio / muduo）

所有核心调度与代理逻辑只面向 `transport/` 下的四个极简抽象编程：

| 抽象接口 | 职责 | 迁移到其他网络库（如 Boost.Asio / muduo）需实现的内容 |
| :--- | :--- | :--- |
| `HttpRequestData` | 请求方法、路径、查询串、大小写不敏感请求头、请求体 | 将目标网络库的 Request 转为 `HttpRequestData` |
| `ResponseSink` | `sendJson` / `sendText` / `startStream` / `writeChunk` / `finishStream` | 封装目标网络库的响应写出与断连检测（如 `DropletResponseSink`） |
| `UpstreamStream` | `status()` / `headers()` / `readChunk()` / `close()` | 封装上游 HTTP 流式读句柄与主动断开取消 |
| `UpstreamClient` & `UpstreamClientFactory` | 按 `origin` 构造连接池并发起分级超时 `sendStream()` | 封装目标网络库的 HTTP 连接池与客户端 |

因此，核心代码（`config`、`backend`、`router`、`middleware`、`proxy`）不仅可以直接复用在不同的协程/事件循环底座上，还可以完全脱离真实 socket，通过内存 `MockUpstreamClient` + `MockResponseSink` 在 0ms 内完成全链路单元测试。

---

## 优化

### 锁外建池与双检续约（`BackendRegistry`）

`BackendRegistry::registerNode()` 采用**双检锁（Double-Checked Locking）**：
- 若活跃 `id` 重复注册且 `(id, origin, models)` 完全一致，直接原地续约并**复用既有上游连接池**（幂等安全）；若配置冲突则返回 `std::errc::file_exists`（HTTP `409 Conflict`）。
- 首次注册需要调用 `factory_.create()` 初始化连接池时，**先释放 `std::shared_mutex` 再建池**，避免慢操作阻塞数据面 `getHealthyNodes()` 并发读。

### 64B 分块最长前缀匹配 + 防热点过载回退（`KvPrefixRouter`）

- 将规范化后的前缀按 64 字节切块建立 `(model, prefix_chunk) -> weak_ptr<BackendNode>` 索引，并用 `std::list` + `splice()` 维护 $O(1)$ LRU 容量淘汰。
- 选路时自长向短查找最长共享前缀：命中后检查目标节点是否仍活跃且 `preferred->inflight() - min_load <= load_slack_`；若热点前缀导致单节点排队过深，自动回退到当前 `least-inflight` 节点，在 **KV-Cache 命中率**与**集群负载均衡**之间取得平衡。
- 使用 `std::weak_ptr<BackendNode>` 避免路由缓存反向延长已下线节点的生命周期。

### 逐块零缓冲透传与级联断连取消（`GatewayProxy`）

- `forward()` 在每次 `up.readChunk(chunk)` 返回后立刻 `sink.writeChunk(chunk)`，不累积整包正文，确保 TTFT 零额外缓冲延迟。
- 一旦 `sink.startStream()` 或 `sink.writeChunk()` 失败，立即调用 `up.close()` 关闭上游连接；同时 `DropletResponseSink` 析构时若发现流式未正常 `finishStream()`，强制标记下游连接关闭，避免残留半帧污染 Keep-Alive 连接。

### RFC 9110 Hop-by-Hop 头剥离

请求转发上游与响应回传下游前均调用 `stripHopHeaders()`，解析 `Connection` 头中列出的自定义逐跳头，并一并剔除 `Keep-Alive`、`Proxy-Connection`、`TE`、`Trailer`、`Transfer-Encoding`、`Upgrade`、`Content-Length`，防止上下游连接管理语义冲突。

---

## llm_gateway的实现细节

### 控制面与数据面 HTTP API

| 方法 | 路径 | 鉴权 | 说明 |
| :--- | :--- | :--- | :--- |
| `GET` | `/healthz` | 无 | 网关存活探针，返回 `{"status":"ok"}` |
| `POST` | `/internal/backends/register` | 可选 Bearer Token | 节点自注册（请求体 `{"id","origin","models":[...]}`），重复一致注册幂等续约，冲突返回 `409` |
| `POST` | `/internal/backends/:id/heartbeat` | 可选 Bearer Token | 节点心跳续约，未知或已过期节点返回 `404` |
| `DELETE` | `/internal/backends/:id` | 可选 Bearer Token | 节点主动优雅下线并清理其 KV-Cache 路由缓存 |
| `GET` | `/internal/backends` | 可选 Bearer Token | 查询当前注册节点及实时 `inflight` 负载 |
| `POST` | `/v1/chat/completions` | 数据面 | OpenAI 对话补全代理（提取 `model` + 规范化 `messages` 前缀） |
| `POST` | `/v1/completions` | 数据面 | OpenAI 文本补全代理（提取 `model` + 规范化 `prompt` 前缀） |

### 前缀提取与安全边界（`PrefixExtractor`）

- 使用 `rapidjson` 开启 `kParseValidateEncodingFlag` 校验 UTF-8 合法性，拒绝含空字符或非法 JSON 的请求。
- 将 `messages` 或 `prompt` 序列化为紧凑规范 JSON（保留角色、消息边界与多模态结构），并硬限制最大前缀长度 `max_prefix_bytes`（防止超长输入撑爆前缀表）。

### 错误处理与资源安全

- 全模块遵循 C++23 `std::expected` / `std::error_code` 值返回错误处理，无裸 `errno` 写入。
- `BackendNode` 通过 `ScopedInflight` RAII 管理在途请求计数，确保无论正常结束、上游超时还是客户端中途断连，`inflight` 计数永不泄漏。
- `main.cc` 使用 `server->bind(addr).and_then([&] { return server->start(); })` 单子链式启动，并配合 `pthread_sigmask` + `sigwait` 在 `SIGINT`/`SIGTERM` 时按 `timer->cancel()` → `server->stop()` → `accept.stop()` → `io.stop()` 顺序优雅停服。

### 快速启动与验证示例

```bash
# 1. 启动一个上游推理节点（或使用 mock 示例服务模拟 llama-server）
./bin/examples/http_server 127.0.0.1 8001

# 2. 启动 llm_gateway（默认加载 etc/llm_gateway.yml）
./bin/llm_gateway/llm_gateway etc/llm_gateway.yml

# 3. 上游节点向网关注册
curl -X POST http://127.0.0.1:8080/internal/backends/register \
  -H 'Content-Type: application/json' \
  -d '{"id":"llama-0","origin":"http://127.0.0.1:8001","models":["qwen-7b"]}'

# 4. 发起流式 SSE 对话请求
curl -N -X POST http://127.0.0.1:8080/v1/chat/completions \
  -H 'Content-Type: application/json' \
  -d '{"model":"qwen-7b","stream":true,"messages":[{"role":"user","content":"hello"}]}'
```

---

## 总结

`llm_gateway` v1 已完成端到端可运行的雏形闭环，具备清晰的工程分层与跨底座扩展能力：

- **传输层与调度核心完全解耦**：仅 `droplet_adapter` 一处依赖 `<droplet/http.h>`，未来可平滑适配 Boost.Asio 无栈协程、muduo 等任意网络库；
- **核心能力完备**：支持 YAML 配置、推理节点自注册与心跳 TTL 摘除、64B 分块最长前缀 KV-Cache 亲和路由 + 过载回退、洋葱中间件（鉴权/限流）、零缓冲 SSE 透传与断连级联取消；
- **验证充分**：`tests/llm_gateway_test/test_gateway_core.cc` 13 个 GTest 用例全部通过，且已完成真实 `llm_gateway` → mock `llama-server` 的端到端 SSE 流式冒烟验证。

---

## TODO

- **可观测性与指标导出**：在 `GatewayProxy` 与中间件链中补充 TTFT（首字延迟）、TPOT（逐 token 延迟）、KV-Cache 亲和命中率与 Prometheus `/metrics` 暴露。
- **精细化前缀索引与多副本亲和**：当前 v1 采用 64B 分块哈希 LRU + 单节点亲和；后续可升级为压缩 Radix Trie（按 token/块级前缀树）并支持同一前缀关联多个候选节点（Top-K 亲和节点中选 `least-inflight`）。
- **数据面中间件挂载与配置化限流**：将 `RateLimitMiddleware` 与租户级 API Key 鉴权接入 `etc/llm_gateway.yml` 并挂载到数据面 `/v1/*` 入口。
- **上游主动健康检查与优雅排空**：补充对已注册节点的 `/health` 主动探测，以及网关 `stop()` 时等待在途流式响应完成的优雅排空（Graceful Drain）。
- **多底座适配器示例**：后续如需验证无栈协程或 Reactor 底座，可在 `transport/` 下并行新增 `asio_adapter` / `muduo_adapter`，复用 100% 核心代码。
