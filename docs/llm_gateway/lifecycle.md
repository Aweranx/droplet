# 核心生命周期与双边联动设计（Lifecycle）

在 `llm_gateway` + `llama-server` 架构中，一条请求背后同时交织着**五条不同尺度的生命周期**。如果各条生命周期脱节（例如网关用静态 TTL 猜缓存过期、客户端断连就误杀可续传推理、或节点下线后路由表仍指向死节点），就会出现**算力空跑、补拉 404、越权串话或内存泄漏**。

本文集中梳理这五条生命周期的边界、状态流转以及它们之间的**联动闭环**。

---

## 1. 五条核心生命周期全景对照

| 生命周期对象 | 归属方 | 存储介质 | 典型存活时长 | 创建时机 | 销毁 / 失效触发器 |
| :--- | :--- | :--- | :--- | :--- | :--- |
| **① 客户端身份与 API Key** | `llm_gateway` | MySQL 8.4（`gateway_users`、`gateway_api_keys`） | 天 ~ 月（持久化） | `gateway_keygen` / `/v1/auth/register` | 管理员禁用 `active=0`、Token 轮换 |
| **② 推理节点租约（`BackendNode`）** | `llm_gateway` + `llama-server` | 网关内存（`BackendRegistry`） | 节点进程存续期（心跳 `TTL=15s`） | `llama-server` 启动后 `POST /internal/backends/register` | 节点优雅退出 `DELETE`、或超时未心跳被 `evictExpired()` 摘除 |
| **③ 会话归属（`Conversation ID`）** | `llm_gateway` | 网关内存（`ConversationRegistry`） | 单次生成 ~ 多轮对话 | 客户端首次推理时由网关生成（`conv-<client>-<seq>-<rand>`）或校验客户端传入 ID | 节点异步 `POST /:id/evict`、心跳 `active_conv_ids` 差集对账、客户端 `DELETE /v1/stream`、节点下线 |
| **④ 流式补拉缓冲（`stream_session`）** | `llama-server` | 节点内存（4 MiB 环形缓冲） | 生成中 + 完成后短暂窗口（`STREAM_SESSION_TTL_SECONDS`） | 收到带 `X-Conversation-Id` 的推理请求 | `gc_loop()` 过期淘汰（触发异步 `evict` 推送）、客户端 `DELETE /v1/stream` |
| **⑤ KV-Cache 亲和索引（`KvPrefixRouter`）** | `llm_gateway` + `llama-server` | 节点显存（`server_slot`）+ 网关内存（64B 分块 LRU） | 跨多轮对话，直到被 LRU 挤出或节点下线 | 请求 `2xx` 完整结束后 `onRouteCompleted()` 学习 | 网关 LRU 容量淘汰、节点下线 `onBackendRemoved()` |

---

## 2. 生命周期之间的关键联动关系

```mermaid
flowchart LR
    U["① Client / API Key (MySQL)"] -->|"鉴权产出 client_id"| C["③ Conversation ID (client_id ↔ conv_id ↔ node)"]
    N["② BackendNode 租约 (BackendRegistry)"] -->|"节点注册 / 心跳 / 摘除"| C
    N -->|"onBackendRemoved()"| K["⑤ KvPrefixRouter 亲和表"]
    C -->|"强亲和优先 (绕过 load_slack_)"| K
    C <-->|"X-Conversation-Id 透传 / GET·DELETE /v1/stream"| S["④ llama-server stream_session (4 MiB 环形缓冲)"]
    S -->|"GC 淘汰 -> 异步 POST /:id/evict (快路径)"| C
    S -->|"周期心跳 active_conv_ids (兜底对账)"| C
```

### 联动 1：客户端身份（①）→ 会话隔离与防撞车（③）
1. `ClientAuthMiddleware::authenticate()` 校验 `Bearer sk-...` 或登录 Token 后，将唯一身份写入 `HttpRequestData::client_id`（如 `user-5`；免鉴权模式为 `anonymous`）。
2. 当客户端首次发起 `POST /v1/chat/completions` 且未带 `X-Conversation-Id` 时，`GatewayProxy` 调用 `ConversationRegistry::generateId(client_id)` 生成全局唯一 ID（格式 `conv-<client>-<seq>-<16位随机hex>`），注入上游请求头并通过 `forwardRequest(..., extra_response_headers)` **在下游响应头中回传 `X-Conversation-Id`**。
3. `ConversationRegistry` 维护 `conv_id -> {client_id, weak_ptr<BackendNode>}`：任何其他 `client_id` 尝试复用、补拉（`GET /v1/stream`）或取消（`DELETE /v1/stream`）该 `conv_id` 时，网关直接拦截返回 **`403 Forbidden`**，彻底杜绝跨用户撞车与越权。

### 联动 2：会话归属（③）× KV-Cache 亲和路由（⑤）防算力空跑
- **普通无会话请求**：由 `KvPrefixRouter` 做 64B 分块最长前缀匹配；若首选节点排队过深（`inflight - min_load > load_slack_`），自动回退至 `least-inflight` 节点。
- **携带/已绑定 `conv_id` 的请求**：`GatewayProxy` 先查 `ConversationRegistry::resolve(conv_id, client_id)`；只要原节点仍存活且支持该 `model`，**直接强亲和锁定到原节点**，不触发 `load_slack_` 切走，避免同一会话在两台 GPU 节点上重复 Prefill 与空跑。

### 联动 3：节点流式缓冲（④）→ 网关会话失效（③）：**Push 快路径 + Heartbeat 兜底对账**
网关**不给 `conv_id` 硬编码静态 TTL**，而是完全对齐 `llama-server` 真实的缓存生命周期：

1. **快路径（实时异步推送）**：
   - `llama-server` 的 `server-stream.cpp` 在 `gc_loop()` 淘汰过期 `stream_session` 时，触发 `server_stream_set_evict_callback` 回调；
   - `tools/server/gateway/gateway_reporter` 将淘汰的 `conv_id` 推入内存队列 `pending_evicts_` 并立刻 `cv_.notify_one()` 唤醒后台上报线程（**绝不阻塞推理线程与 GC 锁**）；
   - 后台线程批量发送 `POST /internal/backends/:id/evict`（`{"conv_ids": [...]}`），网关 `ControlPlane` 立即调用 `ConversationRegistry::evictFromNode(node, ids)` 解除绑定。
2. **兜底路径（心跳全量对账）**：
   - 每次周期心跳 `POST /internal/backends/:id/heartbeat` 都会携带 `server_stream_list_active_conv_ids()` 返回的全量活跃会话列表；
   - 即使某次 `evict` 推送因网络抖动丢失，下一个心跳周期 `ConversationRegistry::syncNode()` 也会按差集自动清理过期项，同时保留存活会话原有的 `client_id` 归属。

### 联动 4：节点租约（②）下线/失活 → 全局级联清理（③ + ⑤）
无论节点是优雅退出（`gateway_reporter.stop()` 发 `DELETE /internal/backends/:id`）还是宕机超时（`IOManager` 定时器触发 `registry.evictExpired()`）：
1. `BackendNode::active_` 置为 `false`，连接池随最后一个 `shared_ptr` 释放而销毁；
2. 同步触发 `strategy.onBackendRemoved(node)`（清理 `KvPrefixRouter` 中所有指向该节点的前缀块）与 `conversations.onBackendRemoved(node)`（清理该节点名下所有 `conv_id`）；
3. `KvPrefixRouter` 与 `ConversationRegistry` 均只持有 `std::weak_ptr<BackendNode>`，从根源上杜绝已下线节点被路由缓存反向保活导致的内存/连接泄漏。

---

## 3. 典型场景时序图

### 场景 A：自动分配 `conv_id` → 断连补拉 → 节点 GC 驱逐通知

```mermaid
sequenceDiagram
    participant C as Client (user-5)
    participant G as llm_gateway
    participant L as llama-server (node-0)

    C->>G: POST /v1/chat/completions (Bearer sk-...)
    G->>G: 鉴权得 client_id=user-5<br/>生成 conv_id=conv-user-5-1-xxxx
    G->>L: POST /v1/chat/completions (X-Conversation-Id: conv-user-5-1-xxxx)
    L-->>G: 200 OK (SSE chunked)
    G-->>C: 200 OK (响应头回传 X-Conversation-Id) + 实时 SSE
    Note over C,G: 客户端网络意外中断
    G--xL: 关闭当前代理读连接（保留 conv_id 映射）
    Note over L: server-stream 继续写入 4 MiB 环形缓冲
    C->>G: GET /v1/stream?conv_id=conv-user-5-1-xxxx&from=N (Bearer sk-...)
    G->>G: 校验 client_id==user-5，解析到 node-0
    G->>L: GET /v1/stream?conv_id=...&from=N
    L-->>C: 从偏移 N 补发积压 SSE 并无缝切回实时流
    Note over L: 生成结束且超过 STREAM_SESSION_TTL_SECONDS，gc_loop() 淘汰
    L->>G: 异步 POST /internal/backends/node-0/evict {"conv_ids":["conv-user-5-1-xxxx"]}
    G->>G: evictFromNode() 立即释放 conv_id 映射
```

### 场景 B：显式取消（用户点击“停止生成”）

```mermaid
sequenceDiagram
    participant C as Client (user-5)
    participant G as llm_gateway
    participant L as llama-server (node-0)

    C->>G: DELETE /v1/stream?conv_id=conv-user-5-1-xxxx (Bearer sk-...)
    G->>G: 校验 client_id==user-5，定位到 node-0
    G->>L: DELETE /v1/stream?conv_id=conv-user-5-1-xxxx
    L->>L: evict_and_cancel() 中止解码并释放 GPU slot
    L-->>G: 204 No Content
    G->>G: removeIfOwned() 移除 conv_id 映射
    G-->>C: 204 No Content
```
