# 路由、Conversation ID 断连补拉与 llama-server 协同

本文说明 `llm_gateway` 的 **KV-Cache 前缀亲和路由**、**`ConversationRegistry` 会话归属管理**，以及与 `llama.cpp/tools/server/gateway/gateway_reporter` 的双边协同设计。

---

## 1. KV-Cache 前缀亲和路由（`PrefixExtractor` + `KvPrefixRouter`）

### 前缀提取（`router/prefix_extractor.h/cc`）
- 支持 `/v1/chat/completions`（提取 `messages`）与 `/v1/completions`（提取 `prompt`）。
- 使用 `rapidjson` 开启 `kParseValidateEncodingFlag` 校验 UTF-8 与 JSON 合法性，将消息/提示词序列化为紧凑规范 JSON（保留角色与消息边界），并硬限制上限 `max_prefix_bytes` 防止恶意超长输入撑爆内存。

### 64B 分块最长前缀匹配 + 防热点回退（`router/kv_prefix_router.h/cc`）
- 将规范化前缀按 **64 字节**切块，建立 `(model, prefix_chunk) -> std::weak_ptr<BackendNode>` 映射，并以 `std::list` + `splice()` 维护 $O(1)$ LRU 容量淘汰。
- 选路时自长向短查找最长共享前缀：
  - 命中活跃节点且 `preferred->inflight() - min_load <= load_slack_` 时，直接复用该节点以最大化 KV-Cache 命中率；
  - 若热点前缀导致单节点排队过深（超过 `load_slack_`），自动回退到当前 `least-inflight` 节点；
  - 仅在请求返回 `2xx` 且完整流式结束后，才调用 `onRouteCompleted(key, node, true)` 学习前缀亲和。

---

## 2. Conversation ID 强亲和与断连补拉/取消闭环

### 职责切分：网关只存元数据，节点持有 4 MiB 环形缓冲
- `llama-server` 的 `server-stream` 已在节点本地为每个 `X-Conversation-Id` 维护 4 MiB 环形缓冲（`stream_session`），客户端意外断连后推理仍继续向环形缓冲写入。
- `llm_gateway` **不冗余缓存任何 SSE 字节**，仅通过 `ConversationRegistry`（`router/conversation_registry.h/cc`）维护极轻量的 `conv_id -> std::weak_ptr<BackendNode>` 归属表。

### 与 `KvPrefixRouter` 的协同（防算力空跑）
当推理请求携带 `X-Conversation-Id` 时：
1. **强亲和优先**：`GatewayProxy` 先查 `conversations_.resolve(conv_id)`；只要原节点仍健康且支持该 `model`，**直接钉死到原节点**，跳过 `KvPrefixRouter` 的 `load_slack_` 过载切走逻辑，避免同一会话在两个节点上重复计算 KV-Cache 造成 GPU 空跑。
2. **断连保活语义区分**：
   - 无 `X-Conversation-Id` 的普通请求：下游 `sink.writeChunk()` 失败时立即 `up.close()` 取消上游推理；
   - 携带 `X-Conversation-Id` 的可续传请求：网关关闭连接但**保留 `conv_id -> node` 映射**，原 `llama-server` 节点继续往环形缓冲写数据，等待客户端补拉。

### 补拉与显式取消闭环（`GatewayProxy::handleStream`）
| 路由 | 网关行为 | 对应 `llama-server` 行为 |
| :--- | :--- | :--- |
| `GET /v1/stream?conv_id=<id>&from=N` | URL 解码 `conv_id`，查 `ConversationRegistry` 找到原节点，原样转发查询串并零缓冲透传 SSE | `server-stream` 从偏移 `N` 补发断连期间积压字节，追平后无缝切回实时推送 |
| `DELETE /v1/stream?conv_id=<id>` | 找到原节点并转发 `DELETE /v1/stream`，随后从 `ConversationRegistry` 移除 `conv_id` | `evict_and_cancel` 立即中止推理并释放 GPU slot |

---

## 3. `llama-server` 侧轻量接入（`tools/server/gateway/`）

为将对上游 `llama.cpp` 的侵入降到最低（方便 `dev/ranx-llama-server` 分支随时 `git rebase master`），所有自研代码收口在 `/home/ranx/work/AIinfra/llama.cpp/tools/server/gateway/gateway_reporter.{h,cpp}`，仅通过 3 处极小胶水点接入：
1. `tools/server/server-stream.h/cpp`：暴露只读接口 `server_stream_list_active_conv_ids()`；
2. `tools/server/CMakeLists.txt`：将 `gateway/gateway_reporter.{h,cpp}` 加入 `llama-server-impl`（直接复用已链接的 `cpp-httplib` 与 `nlohmann::json`）；
3. `tools/server/server.cpp`：在监听就绪后 `gateway_reporter.start()`，在 `clean_up()` 顶部 `gateway_reporter.stop()`。

### 心跳对账机制与环境变量
- `gateway_reporter` 完全通过**环境变量**配置（不改 `common/arg.cpp`）：
  - `LLAMA_GATEWAY_URL`（如 `http://127.0.0.1:8943`，未设置则自动禁用）
  - `LLAMA_NODE_ID` / `LLAMA_NODE_ORIGIN` / `LLAMA_GATEWAY_MODEL` / `LLAMA_GATEWAY_TOKEN` / `LLAMA_GATEWAY_HEARTBEAT_MS`
- 每次心跳发送 `POST /internal/backends/:id/heartbeat` 并携带 `{"active_conv_ids": [...]}`：
  - 网关 `ControlPlane` 调用 `conversations_.syncNode(node, active_conv_ids)` 完成对账（补齐新会话、清理已结束会话）；
  - 若网关重启返回 `404`，`gateway_reporter` 自动重新注册；
  - 节点优雅退出时发送 `DELETE /internal/backends/:id`，网关同步清理 `BackendRegistry`、`KvPrefixRouter` 与 `ConversationRegistry`。
