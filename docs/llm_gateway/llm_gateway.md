# KV-Cache 感知 LLM 调度网关 llm_gateway（总览）

> **子文档导航**：
> - 五条核心生命周期与双边联动设计：[lifecycle.md](./lifecycle.md)
> - 路由、Conversation ID 断连补拉与 `llama-server` 协同：[routing_and_conversation.md](./routing_and_conversation.md)
> - 用户登录、MySQL 持久化、客户端鉴权与 Metrics 接口：[auth_and_observability.md](./auth_and_observability.md)

## pipeline

`llm_gateway` 是构建在 `droplet` 纯协议栈之上的**传输无关（Transport-Agnostic）大模型调度网关**，面向多 `llama-server` / OpenAI 兼容推理节点集群，统一承担**节点自注册与心跳发现、KV-Cache 前缀亲和选路、Conversation ID 断连补拉/取消闭环、用户鉴权登录与可观测性聚合**。

```text
控制面：llama-server (tools/server/gateway/gateway_reporter)
          ├── register / heartbeat(active_conv_ids) / delete ──▶ ControlPlane ──▶ BackendRegistry
          │                                                                          ├── KvPrefixRouter::onBackendRemoved()
          │                                                                          └── ConversationRegistry::syncNode / onBackendRemoved()
          └── GET /metrics ◀──────────────────────────────────── ControlPlane ◀── 监控系统 (/internal/metrics & /internal/backends/:id/metrics)

数据面：Client ══ POST /v1/auth/login (MySQL 8.4) ══▶ AuthService -> Bearer Token
        Client ══ POST /v1/chat/completions (+ Bearer + X-Conversation-Id) ══▶ ClientAuthMiddleware
                                                                                    │
                                                                                    ▼
                                                                             GatewayProxy::handle()
                                                                               ├── 1. PrefixExtractor::extract() -> RouteKey
                                                                               ├── 2. ConversationRegistry 强亲和优先 / KvPrefixRouter 选路
                                                                               ├── 3. ScopedInflight + stripHopHeaders()
                                                                               ├── 4. node->client->sendStream(req, timeouts)
                                                                               └── 5. 逐块零缓冲透传 -> 2xx 完成后学习 KV-Cache 亲和
        Client ══ GET/DELETE /v1/stream?conv_id=...&from=N ══▶ ConversationRegistry::resolve() ──▶ 原 llama-server 节点
```

---

## 架构

`llm_gateway` 单向依赖 `droplet`，**核心调度、路由、代理、鉴权与控制面逻辑全部不依赖 `droplet` 头文件**，只有两处适配层文件触碰 `droplet`（`transport/droplet_adapter.h` 引入 `<droplet/http.h>`，`auth/mysql_user_store.h` 引入 `<droplet/db.h>`）：

```text
llm_gateway/
├── CMakeLists.txt
├── include/llm_gateway/
│   ├── transport/          # 网络底座抽象（ResponseSink / UpstreamStream / UpstreamClient / DropletAdapter）
│   ├── config/             # GatewayConfig（对接 etc/llm_gateway.yml：监听、注册中心、鉴权、数据库、超时）
│   ├── backend/            # BackendNode（RAII ScopedInflight）与 BackendRegistry（双检锁建池 + TTL 摘除）
│   ├── router/             # PrefixExtractor、RoutingStrategy、KvPrefixRouter、ConversationRegistry
│   ├── auth/               # UserStore 抽象、MemoryUserStore、MysqlUserStore、AuthService、ClientAuthMiddleware
│   ├── middleware/         # 传输无关洋葱链 MiddlewareChain、AuthMiddleware、RateLimitMiddleware
│   └── proxy/              # GatewayProxy（推理/模型/补拉取消）、ControlPlane（注册/心跳/Metrics）、forward 工具
└── src/
    └── main.cc             # 组装各组件、挂载全部数据面/控制面路由、启动周期摘除定时器、sigwait 优雅退出
```

### 跨网络底座迁移边界

所有核心模块只面向 `transport/` 下的四个抽象编程：`HttpRequestData`、`ResponseSink`、`UpstreamStream`、`UpstreamClient` / `UpstreamClientFactory`。未来切换到 Boost.Asio 无栈协程或 muduo Reactor 时，只需新增一个 `transport/` 适配器，业务核心与 `tests/llm_gateway_test/test_gateway_core.cc` 全部零改动复用。

---

## 快速端到端联调指南（Docker MySQL 8.4 + `llama-server` Qwen3-0.6B）

```bash
# 1. 启动 llm_gateway（可在 etc/llm_gateway.yml 中开启 auth 与 database）
./bin/llm_gateway/llm_gateway etc/llm_gateway.yml

# 2. 启动 llama-server 实例，自动向网关注册并上报 active_conv_ids 心跳
LLAMA_GATEWAY_URL="http://127.0.0.1:8943" \
LLAMA_NODE_ID="qwen-node-0" \
LLAMA_GATEWAY_MODEL="qwen3-0.6b" \
/home/ranx/work/AIinfra/llama.cpp/build/bin/llama-server \
  -m /home/ranx/work/AIinfra/models/qwen3-0.6b/Qwen3-0.6B-F16.gguf \
  --host 127.0.0.1 --port 8001 --metrics -c 2048 -np 2

# 3. 查询可用模型列表
curl http://127.0.0.1:8943/v1/models

# 4. 发起带 X-Conversation-Id 的流式推理，随后补拉或显式取消
curl -N -X POST http://127.0.0.1:8943/v1/chat/completions \
  -H 'Content-Type: application/json' \
  -H 'X-Conversation-Id: conv-001' \
  -d '{"model":"qwen3-0.6b","stream":true,"messages":[{"role":"user","content":"hello"}]}'

curl -N 'http://127.0.0.1:8943/v1/stream?conv_id=conv-001&from=0'
curl -X DELETE 'http://127.0.0.1:8943/v1/stream?conv_id=conv-001'
```

---

## 总结与后续规划

- `llm_gateway` v2 已完成 `TODO.md` 全部核心闭环：`test_gateway_core`（17/17 PASSED）+ 真实 Docker MySQL 8.4 登录鉴权 + 真实 `llama-server`（`Qwen3-0.6B-F16.gguf`）自动注册、流式推理、补拉、取消与 Prometheus 指标抓取全部端到端验证通过。
- **后续演进方向**：
  - 压缩 Radix Trie 前缀树 + Top-K 多副本亲和选路；
  - 在数据面接入配置化 `RateLimitMiddleware` 与租户级配额统计；
  - 网关优雅排空（Graceful Drain，等待在途流式响应结束再停服）与 TTFT/TPOT 延迟直方图指标。
