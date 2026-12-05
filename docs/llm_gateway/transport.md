# Transport 抽象与 Droplet 适配层

## pipeline

```text
下游客户端 (HTTP / SSE)
  │  droplet::http::HttpContext
  ▼
AdaptRequest(ctx.request()) ──► llm_gateway::Request（body 为只读 string_view 零拷贝）
  │
  ▼
GatewayProxy / Middleware / ControlPlane（纯业务逻辑，不依赖 <droplet/http.h>）
  │  1. 短路响应 / 鉴权失败 / 管控面响应 ──► ResponseWriter::sendJson / sendText
  │  2. 推理转发 ──► UpstreamClient::send(request, timeouts)
  ▼
DropletUpstreamClient（封装 HttpConnectionPool::sendStream）
  │  发送带后端 authority Host 头的 HTTP 请求
  ▼
UpstreamResponse（DropletUpstreamResponse 包装 HttpStreamResponse）
  │  循环 readChunk(chunk) ──► ResponseWriter::writeChunk(chunk)
  │  正常 EOF ──► ResponseWriter::finishStream()
  │  中途出错 / 下游断连 ──► UpstreamResponse::close()，~DropletResponseWriter() 强制断开下游连接
  ▼
下游客户端收到完整流式/非流式响应
```

## 架构

`llm_gateway/transport` 是网关核心逻辑与底层网络框架（`droplet::http`）之间的**唯一隔离边界**，分为两层：

1. **传输无关抽象层**（零 `droplet` 依赖，便于单元测试直接 Mock）：
   - `types.h`：
     - `HeaderLess` / `HeaderMap`：ASCII 大小写无关透明比较的 HTTP 头表（支持 `std::string_view` 直接查找，零临时 `std::string` 构造）。
     - `Request`：入站请求视图（`method`/`path`/`query`/`headers`/`body`/`client_id`），其中 `body` 为 `std::string_view` 零拷贝借用底层缓冲区。
     - `TimeoutOptions`：单次转发的分级超时（`connect_ms` / `header_ms` / `body_idle_ms`），限制网络停滞而非整个长推理耗时。
     - `PoolOptions`：上游连接池参数（`max_size` / `max_alive_ms` / `max_requests`）。
   - `response_writer.h`：
     - `ResponseWriter`：下游响应写入接口，同时覆盖一次性响应（`sendJson` / `sendText`）与流式响应（`startStream` / `writeChunk` / `finishStream`）。
   - `upstream_client.h`：
     - `UpstreamResponse`：上游响应统一读取抽象（普通 JSON 与 SSE 流式响应共用），提供 `status()`、`headers()`、`readChunk(chunk)`、`close()`。
     - `UpstreamClient`：单个后端节点的出站客户端抽象，核心接口 `send(const Request&, const TimeoutOptions&)`。
     - `UpstreamFactory`：根据后端 `origin` 与 `PoolOptions` 创建 `UpstreamClient` 的工厂接口。
2. **Droplet 适配实现层**（全网关唯一 `#include <droplet/http.h>` 的位置）：
   - `droplet_adapter.{h,cc}`：
     - `AdaptRequest(const droplet::http::HttpRequest&)`：将 `droplet` 请求转为网关 `Request`。
     - `MakeRecoveryMiddleware()` / `MakeAccessLogMiddleware()`：配合 `HttpRouter::use()` 与 `ctx.next()` 的 HTTP 接入层洋葱中间件，统一兜底未捕获异常（区分未发流返回 500 JSON 与已发流强制断连）并记录请求端到端耗时日志。
     - `DropletResponseWriter`：包装 `droplet::http::HttpContext`，实现 `ResponseWriter`。
     - `DropletUpstreamFactory` / `DropletUpstreamClient` / `DropletUpstreamResponse`：包装 `HttpConnectionPool` 与 `HttpStreamResponse`，将底层 `HttpResult::Error` 映射为标准 `std::error_code`（`timed_out` / `io_error` / `invalid_argument`）。

## 优化

1. **请求体零拷贝 (`Request::body`)**：
   - `AdaptRequest()` 直接将 `std::string_view` 指向 `droplet::http::HttpRequest::getBody()`，在同步/协程 `handle()` 生命周期内避免对大模型长 Prompt JSON 做整块拷贝。
2. **头表透明查找 (`HeaderLess::is_transparent`)**：
   - `HeaderMap` 支持直接用 `std::string_view` 调用 `find()`，在鉴权、提取 `X-Conversation-Id`、过滤 hop-by-hop 头时零堆分配。
3. **残缺流防连接污染 (`~DropletResponseWriter()`)**：
   - `startStream()` 发送响应头前即置位 `unfinished_ = true`，仅当 `finishStream()` 成功发送分块结束标记后清零；一旦上游中途断流或写入失败，析构函数强制设置 `setClose(true)` 销毁下游 Keep-Alive 连接，避免后续请求错位读取脏数据。
4. **严格的 Origin 边界校验**：
   - `DropletUpstreamFactory::create()` 拒绝非 `http://`、含 `?`/`#`/`@`/控制字符、含路径后缀或端口 `0` 的非法后端地址，防止 SSRF 与连接池配置异常。

## transport的实现细节

- **错误语义分层**：
  - `UpstreamResponse::readChunk(std::string& chunk)` 返回 `std::expected<bool, std::error_code>`：
    - `true`：读到新数据块，调用方应立刻转发；
    - `false`：上游正常 EOF，可安全发送 `finishStream()`；
    - `unexpected(ec)`：读超时（`std::errc::timed_out`）或网络错误（`std::errc::io_error`），代理层应中止发送 `finishStream()` 并关闭连接。
- **Host 头重写**：
  - `DropletUpstreamClient::send()` 会将转发请求的 `Host` 头覆盖为后端 `authority`（包含显式端口），并设置 `setClose(false)` 以复用连接池中的 Keep-Alive 长连接。
- **无状态可测试性**：
  - `tests/llm_gateway_test/test_gateway_core.cc` 通过实现轻量的 `MockUpstreamClient` / `MockFactory` / `MockResponseWriter`，在不启动真实 Socket 与 `IOManager` 的情况下 4 ms 内跑完 19 项路由、鉴权、会话隔离、断流中止与心跳同步核心测试。

## 总结

`llm_gateway/transport` 通过 `Request` / `ResponseWriter` / `UpstreamClient` / `UpstreamResponse` / `UpstreamFactory` 这一组对称、精简的抽象，把网关核心业务与 `droplet::http` 彻底解耦：

- 业务层零框架依赖、可高速纯内存单测；
- 适配层集中处理零拷贝借用、流式分块安全关闭、超时/错误码映射与 Origin 校验；
- 未来若需替换底层网络库或增加 HTTPS/HTTP2 上游协议，只需新增一套 `UpstreamFactory` + `ResponseWriter` 适配实现即可。

## TODO

- [ ] 支持上游 HTTPS (`https://`) 与 TLS 证书配置。
- [ ] 在 `DropletUpstreamClient::send()` 中消除 `wire->setBody(std::string(request.body))` 的最后一次转发拷贝（需底层 `HttpRequest` 支持只读 body 视图或零拷贝发送缓冲）。
- [ ] 支持按后端节点暴露上游连接池实时指标（活跃连接、空闲连接、复用率）到 `/metrics`。
