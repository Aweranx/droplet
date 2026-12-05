# 网络库适配与防腐层（Adapter / ACL）设计总结

本文以 `llm_gateway` 适配底层网络库 `droplet::http`（即 `llm_gateway/transport/`）为真实工程案例，总结软件工程中**依赖反转（DIP）**、**端口-适配器（Ports & Adapters / 六边形架构）**与**防腐层（Anti-Corruption Layer）**在 C++ 网络服务中的落地方法、设计原则与避坑清单。

---

## 1. 为什么要做网络库适配层？

如果不做适配层，让网关的路由、鉴权、会话管理、转发逻辑直接 `#include <droplet/http.h>`，很快会出现四个典型工程病：

1. **业务与框架强耦合**：`GatewayProxy`、`Middleware`、`BackendRegistry` 到处充斥 `droplet::http::HttpContext`、`HttpStatus`、`HttpConnectionPool`、`HttpResult::Error`，业务代码实质上变成了某一个网络库的插件。
2. **核心逻辑难以单元测试**：想测“上游中途断流时网关是否正确中止响应”“下游断开时是否立即关闭上游连接”，就必须起真实 TCP 监听、`IOManager` 调度器和 Mock HTTP Server，测试又慢又脆，且很难精准构造半包、超时、EOF 等边界故障。
3. **底层语义泄漏与污染**：底层网络库的错误码（`HttpResult::Error`）、连接复用状态（`setClose(true)`）、头表实现细节会渗入业务层，导致业务代码被迫关心传输层脏活。
4. **演进与替换成本高**：未来若要支持上游 HTTPS/HTTP2、替换底层网络库，或者把网关核心逻辑复用到另一个进程/协议中，几乎要重写整个业务层。

**核心解法**：在业务核心与底层网络库之间切出一道**极薄、面向业务语义的抽象边界**，让依赖方向发生反转：

```text
                业务核心（纯逻辑，零网络库依赖）
       proxy / router / middleware / backend / auth
                           │
                           ▼ 仅依赖抽象接口（Port）
        ┌──────────────────────────────────────────┐
        │         llm_gateway/transport/           │
        │  Request / TimeoutOptions / PoolOptions  │
        │  ResponseWriter                          │
        │  UpstreamClient / UpstreamResponse       │
        │  UpstreamFactory                         │
        └──────────────────▲───────────────────────┘
                           │ 实现接口（Adapter）
        ┌──────────────────┴───────────┬───────────┴───────────────┐
        │  droplet_adapter.{h,cc}      │  test_gateway_core.cc     │
        │  (生产适配：唯一引入          │  (测试替身：纯内存 Mock， │
        │   <droplet/http.h> 的位置)   │   零 Socket / 4 ms 跑完)  │
        └──────────────┬───────────────┴───────────────────────────┘
                       ▼
                 droplet::http
```

> **依赖反转的本质**：不是“高层调用低层”，而是**高层定义自己需要的端口（Port），低层通过适配器（Adapter）来迎合高层**。

---

## 2. 端口（Port）设计的 4 条核心原则

写好适配层的关键不在适配器实现，而在**抽象接口（Port）怎么切**。`llm_gateway/transport/` 遵循了四条原则：

### 2.1 最小完备原则（不要 1:1 镜像底层库）

底层 `droplet::http` 提供了几十个类和方法（`HttpRequest`、`HttpResponse`、`HttpSession`、`HttpRouter`、`HttpConnection`、`HttpStreamResponse` 等），但网关业务真正需要的交互只有**三件事**：

| 业务诉求 | 抽象出的最小接口 | 核心方法 |
| :--- | :--- | :--- |
| 读入下游请求 | `Request`（值/视图结构体） | `method` / `path` / `query` / `headers` / `body` / `client_id` |
| 写出下游响应 | `ResponseWriter` | `sendJson` / `sendText` / `startStream` / `writeChunk` / `finishStream` |
| 向上游转发并读取响应 | `UpstreamClient` + `UpstreamResponse` + `UpstreamFactory` | `send(req, timeouts)` / `status()` / `headers()` / `readChunk()` / `close()` |

凡是业务层用不到的底层能力（如解析器状态机、底层 fd、socket 选项、chunked 编码细节），**一律不放进抽象接口**。

### 2.2 用业务语义命名，且保持对称

命名直接决定接口的心智负担。本仓库在演进中曾出现过一组容易混淆的旧命名，后来重构为对称的业务语言：

| 旧命名（偏向实现细节） | 新命名（面向业务角色） | 改进点 |
| :--- | :--- | :--- |
| `HttpRequestData` + `UpstreamRequest` | **`Request`** | 去掉冗余后缀，直接传 `send(request, timeouts)` 消灭 `req.request` 套娃 |
| `ResponseSink` vs `UpstreamStream` | **`ResponseWriter`** vs **`UpstreamResponse`** | 下游写响应、上游读响应，主语对称，且覆盖普通 JSON 与 SSE 流 |
| `StreamTimeouts` / `UpstreamPoolConfig` | **`TimeoutOptions`** / **`PoolOptions`** | 统一 `Options` 后缀风格 |
| `fromDroplet(...)` | **`AdaptRequest(...)`** | 明确表达“适配转换出 `Request`” |

> **命名自检法**：如果脱离底层网络库的名字（比如把 `droplet` 换成 `asio` 或 `libcurl`），端口层的类名和方法名依然完全自然，说明抽象立住了。

### 2.3 错误模型翻译（防腐边界）

底层网络库有自己的错误体系（`droplet::http::HttpResult::Error::TIMEOUT`、socket `errno` 等）。适配层必须做**防腐翻译（Anti-Corruption）**，绝不让底层错误枚举泄漏到业务层：

- 在 `DropletUpstreamClient::send()` 与 `DropletUpstreamResponse::readChunk()` 边界处，统一翻译为标准库 `std::error_code`（`std::errc::timed_out` / `std::errc::io_error` / `std::errc::invalid_argument`）。
- 业务层 `forward.cc` 只需区分三类结果：`true`（读到新块）、`false`（正常 EOF）、`unexpected(ec)`（超时 → 504，其他 I/O 失败 → 502），彻底与底层错误定义解耦。

### 2.4 性能与生命周期契约显式化

做抽象最怕为了解耦引入无谓的性能损耗（例如把整个大模型 Prompt Body 多拷贝一两遍）：

- `Request::body` 使用 `std::string_view` 零拷贝借用 `droplet::http::HttpRequest::getBody()`。
- **工程纪律**：只要接口里引入了非拥有视图（`string_view`）或引用借用（`HttpContext&`），就必须在头文件中**显式写明存活契约**——本模块明确约定：`Request::body` 与 `DropletResponseWriter` 的生命周期严格限定在当前同步/协程 `handle()` 调用栈内，禁止异步逃逸保存。

---

## 3. 适配器（Adapter）解剖：以 `droplet_adapter.{h,cc}` 为例

打开 `llm_gateway/src/transport/droplet_adapter.cc`，可以看到一个好的适配器只做**四件纯胶水与防御性的事**，不包含任何业务规则（没有路由、没有鉴权、没有限流）：

1. **入站数据转换 (`AdaptRequest`)**：
   - 将 `droplet::http::HttpRequest` 的方法、路径、查询串、大小写无关头表与零拷贝 `body` 视图打包为 `Request`。
2. **协议脏活兜底 (`DropletResponseWriter`)**：
   - HTTP/1.1 Keep-Alive 下，如果流式响应已经发出响应头（`startStream()`），但中途上游断流导致未调用 `finishStream()`，直接复用这条 TCP 连接会把后续响应污染成当前响应的正文。
   - `DropletResponseWriter` 用一个私有的 `unfinished_` 标记 + **RAII 析构函数**彻底兜住这个细节：只要未正常完成 `finishStream()`，析构时强制 `ctx_.request()->setClose(true); ctx_.response()->setClose(true);` 断开下游连接。业务层完全不需要知道 Keep-Alive 连接污染这件事。
3. **出站连接池与安全边界校验 (`DropletUpstreamFactory` / `DropletUpstreamClient`)**：
   - 在 `create(origin, options)` 中拦截非法后端地址（非 `http://`、含 `?#@` 或控制字符、带多余路径、端口为 `0`），把不合法输入挡在网络层门外。
   - 在 `send()` 中重写 `Host` 头为后端 `authority`、显式 `setClose(false)` 启用上游长连接复用，并透传 `TimeoutOptions`。
4. **组装根（Composition Root：`llm_gateway/src/main.cc`）**：
   - 只有 `main.cc` 同时知道业务核心与具体适配器：启动时构造 `DropletUpstreamFactory` 注入 `BackendRegistry`，每个请求回调里构造 `AdaptRequest(*ctx.request())` 和 `DropletResponseWriter(ctx)` 交给 `GatewayProxy::handle()`。

---

## 4. 这套适配层带来的直接工程收益

1. **极速、确定性的核心单元测试**：
   - `tests/llm_gateway_test/test_gateway_core.cc` 只需几十行内存 Mock（`MockUpstreamClient`、`MockFactory`、`MockResponseWriter`），就能精准模拟：
     - 每读到一个上游 chunk 立刻转发给下游（流式零缓冲验证）；
     - 下游写失败/断连时，立刻调用 `UpstreamResponse::close()` 中止上游生成；
     - 响应头写出失败时不继续读上游；
     - 上游中途读错时绝不调用 `finishStream()`；
     - 超时返回 504、节点不可用返回 503、跨客户端 `X-Conversation-Id` 隔离返回 403。
   - 全部 19 个核心测试不启任何线程和端口，**4 ms 内 100% 确定性跑完**。
2. **可替换与可扩展**：
   - 未来若要新增基于 `libcurl` / `Boost.Beast` / `nghttp2` 的 HTTPS/HTTP2 上游客户端，只需新增一个 `UpstreamFactory` 实现类并在 `main.cc` 切换注入，业务核心代码一行不改。
3. **跨模块复用同一套架构范式**：
   - 本仓库中 `llm_gateway/auth/mysql_user_store.{h,cc}` 适配 `droplet::db` 同样遵循完全一致的思路（业务只依赖纯虚 `UserStore` 接口，MySQL 驱动细节被完全关在 `mysql_user_store.cc` 内部）。

---

## 5. 常见反模式与避坑清单（Checklist）

在自己项目中写外部库适配层时，可以按下面 5 条做 Code Review 自检：

- [ ] **反模式 1：过度抽象（1:1 透传壳）**
  - 把第三方库的几十个接口原封不动包一层虚函数，既没简化心智，又增加维护成本。正确做法是**按业务用例反推最小端口**。
- [ ] **反模式 2：底层类型泄漏**
  - 在抽象头文件里 `#include` 第三方库头文件，或在接口签名里暴露底层枚举/结构体。正确做法是**编译期硬隔离**：抽象头文件只允许依赖标准库与自有 POD 类型。
- [ ] **反模式 3：业务规则溜进适配器**
  - 在 `droplet_adapter.cc` 里写鉴权判断、加业务头（如 `X-Conversation-Id`）或解析 LLM JSON。正确做法是适配器只做**协议翻译与资源托管**，业务头处理一律留在 `proxy/` 或 `middleware/`。
- [ ] **反模式 4：借用视图未约束生命周期**
  - 为了零拷贝使用 `std::string_view` 或引用成员，却没有明确存活边界，导致异步化后悬空引用（UB）。必须写清契约，或在跨异步边界时显式转为拥有型 `std::string`。
- [ ] **反模式 5：把协议善后工作甩给业务层**
  - 让业务代码自己记得在异常路径调用底层 `setClose(true)` 或归还连接。应该用 RAII 封装在适配器内部（如 `~DropletResponseWriter()`、`PooledConnection`），保证**正确使用容易，错误使用很难**。
