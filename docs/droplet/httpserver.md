# HTTP 协议与流式传输模块 http

## pipeline

`http` 模块架设在 `TcpServer` 与 `SocketStream` 之上，是一个**纯协议层、业务无关的 HTTP/1.1 服务端与客户端栈**：同时支持传统整包请求/响应，以及面向 **SSE（`text/event-stream`）与 Chunked 流式传输** 的增量解析、流式写出与上游流式拉取，并通过中间件与请求级上下文为上层业务模块（如反向代理、调度网关等）预留组合扩展点。完整主链路如下：

1. **服务端请求接入（`HttpServer::handleClient`）**：
   - `TcpServer` 接入连接并投递到 `io_worker_` 后，`HttpServer` 将 `Socket::ptr` 包装为 `HttpSession`，在 Keep-Alive 循环内调用 `session->recvRequest()` 增量解析 HTTP/1.0、HTTP/1.1 请求（保留粘包/流水线剩余字节于 `input_buffer_`）。
2. **路由与中间件扩展管道（`HttpRouter` + `HttpContext`）**：
   - `HttpServer` 默认内置 `HttpRouter`，构造 `HttpContext(request, response, session)` 并依次执行洋葱模型中间件链（`ctx.next()` / `ctx.abort()`）及按 `(Method, Path)` 匹配的路由 Handler（支持 `:param` 路径参数与 `*` 前缀通配符，未匹配自动返回 404）。上层业务/插件通过中间件与 `ctx.set()` / `ctx.get<T>()` 组合接入，无需侵入 `http` 模块内部。
3. **整包或流式响应写出**：
   - **整包模式**：Handler 调用 `ctx.json()` / `ctx.text()` 填充 `HttpResponse`，返回后由 `HttpServer` 统一 `session->sendResponse()`（自动处理 `HEAD` 清空 body 与 Keep-Alive）。
   - **流式 SSE / Chunked 模式**：Handler 调用 `ctx.startStream()` 立即发出 `Transfer-Encoding: chunked` 响应头，随后循环调用 `ctx.writeChunk()` / `ctx.writeSseData()` 实时推送分片，最后调用 `ctx.finishStream()` 发送 `0\r\n\r\n`；`HttpServer` 感知 `ctx.isResponseWritten() == true` 后不再重复发整包。
4. **客户端两段式流式拉取（`HttpConnectionPool::sendStream`）**：
   - 从连接池租借 Keep-Alive 连接（受 `connect_ms` 控制），按 `header_ms`（首包头超时）发送请求并调用 `HttpConnection::RecvResponseHeader()`——底层由 `HttpResponseParser::parseHeader()` 仅解析响应头即返回 `HttpStreamResponse::ptr`。
   - 随后将 socket 读超时切换为 `body_idle_ms`，循环调用 `upstream->readChunk(chunk)`（chunked 响应由 `ChunkedDecoder` 实时增量解码）按块消费；若提前中止则调用 `upstream->close()` 立即关闭上游连接；若正常读到 EOF 且允许 Keep-Alive，租约析构自动归还连接池。

```text
客户端 ══ HTTP/1.1 ══▶ HttpServer::handleClient() ──> HttpSession::recvRequest()
                                                            │
                                                            ▼
                                               HttpRouter::dispatch(HttpContext)
                                                 ├── 洋葱中间件链（上层业务插件扩展点）
                                                 └── 路由 Handler（Method + :param + *）
                                                       ├── 整包：ctx.json() -> HttpServer sendResponse()
                                                       └── 流式传输 / 透传：
                                                             pool->sendStream(req, HttpTimeouts)
                                                               │ parseHeader()
                                                               ▼
                                                             ctx.startStream(status)
                                                             while (upstream->readChunk(chunk))
                                                               ├── 下游写失败 -> upstream->close()
                                                               └── 正常 -> ctx.writeChunk(chunk)
                                                             ctx.finishStream() -> 连接归还连接池
```

---

## 架构

模块对外统一入口为 `include/droplet/http.h`（聚合 `include/droplet/http/` 下的公开模型、路由、服务端与客户端头文件），内部解析器与会话头文件（`http_parser.h`、`http_session.h`）下沉于 `src/http/` 对外隐藏；测试覆盖 `test_http.cc`、`test_uri.cc`、`test_http_response_parser.cc`、`test_http_session.cc`、`test_http_server.cc`、`test_http_connection.cc` 与 `test_http_stream.cc`，按职责分为四层：

### 协议数据模型与 URI

- `http.h/cc`：`HttpMethod`、`HttpStatus`、ASCII 大小写不敏感比较器 `CaseInsensitiveLess` 与 `HttpMap`。
- `uri.h/cc`：RFC 3986 风格的 `Uri::Create()` 解析与 `createAddress()`（直转 `IPAddress::ptr`）。
- `http_request.h/cc` 与 `http_response.h/cc`：请求/响应模型；`HttpResponse` 提供 `dumpHeader()` / `toHeaderString()` 支持仅序列化状态行与响应头（流式模式下不强加 `Content-Length`）。

### 增量流式解析器（`http_parser.h/cc`）

- **`HttpRequestParser` / `HttpResponseParser`**：支持整包 `execute()` 与流式首部 **`HttpResponseParser::parseHeader()`**（遇 `\r\n\r\n` 立即完成并返回消耗字节数，标记 `isChunked()` / `hasContentLength()` / `isCloseDelimited()` / `hasNoBody()`）。
- **`ChunkedDecoder`**：独立增量状态机（`SIZE_LINE` → `DATA` → `DATA_CRLF` → `TRAILERS` → `FINISHED`），支持任意字节分片（甚至单字节喂入）、chunk 扩展字段（`;ext=val`）、trailer 校验与最大 body 体积防护。

### 服务端层与扩展接口（`HttpSession` / `HttpContext` / `HttpRouter` / `HttpServer`）

- **`HttpSession`**（继承 `SocketStream`）：除整包 `recvRequest()` / `sendResponse()` 外，提供 `sendResponseHeader()`、`writeChunk()`（`std::to_chars` 十六进制封装）与 `finishChunked()`。
- **`HttpContext` & `HttpRouter` & `RouteGroup`**（`router.h/cc`）：提供面向组合的通用扩展接口——请求读写、路径参数 `param()`、类型安全请求级键值袋 `set()`/`get<T>()`、全局洋葱中间件 `use()`/`next()`/`abort()`、**支持嵌套的路由分组 `group(prefix)`**（加法组合专属中间件，执行顺序严格为 `全局 middlewares → 外层分组 → 内层子分组 → Handler`，避免危险的 `unuse()` 黑名单豁免），以及流式写出 `startStream`/`writeChunk`/`writeSseData`/`finishStream`。上层业务模块（如鉴权、限流、上游选路、指标打点等）均通过这些接口外部组合接入。
- **`HttpServer`**（继承 `TcpServer`）：默认持有 `HttpRouter::ptr`（可通过 `setRouter()` 替换），统一经由 `HttpContext` 与 `HttpRouter::dispatch()` 处理所有请求。

### 流式客户端与连接池（`http_connection.h/cc`）

- **`HttpTimeouts`**：拆分 `connect_ms`（建连）、`header_ms`（响应头首包超时）、`body_idle_ms`（流式分片间空闲超时）。
- **`HttpStreamResponse`**：独占连接租约，统一封装 `chunked`（`ChunkedDecoder`）、`Content-Length` 与 `close-delimited` 三种响应体的逐块拉取；`close()` 立即关闭上游连接且永不归还脏连接。
- **`HttpConnectionPool`**：按 origin 维护线程安全 Keep-Alive 连接池，支持整包 `doGet`/`doPost`/`doRequest` 与流式 `sendStream()`。

---

## 优化

### 两段式解析与零缓冲流式转发

上游 `HttpConnection::RecvResponseHeader()` 一旦解析完 `\r\n\r\n` 即立刻返回 `HttpStreamResponse`，且将同一次 `read()` 多收到的首批 body 字节留在 `input_buffer_` 中由首次 `readChunk()` 无缝消费；配合 `Socket` 默认开启的 `TCP_NODELAY`，实现分片到达即立刻写出，无整包缓冲延迟。

### 分级超时与断连级联关闭

- 建连、响应头等待与流式数据体读取分别使用独立的 `connect_ms`、`header_ms`、`body_idle_ms`，兼顾慢首包与长流式连接场景。
- 下游写入失败时上层调用 `upstream->close()` 立即关闭上游 TCP 连接，配合 `~HttpStreamResponse()` 防漏关闭，避免下游断开后上游继续无谓输出。

### 连接池严格复用边界

`HttpStreamResponse` 构造时即把 `connection_->reusable_` 置为 `false`，仅当完整读到 `0\r\n\r\n` / 读满 `Content-Length` 且服务端允许 Keep-Alive 时才恢复 `reusable_ = true`，杜绝半包残留污染后续复用请求。

### `std::to_chars` 零分配 chunk 头编码

`HttpSession::writeChunk()` 使用栈上 `std::array<char, 24>` + `std::to_chars(..., 16)` 格式化十六进制块长，避免 `std::ostringstream` 开销。

---

## http的实现细节

### 统一值返回错误处理

- `HttpSession` 完全移除 `<cerrno>`：`sendResponse()` 返回 `IoResult`（`std::expected<std::size_t, std::error_code>`），`recvRequest()` 通过 `getLastError()` 暴露 `std::error_code`（解析失败为 `std::errc::protocol_error`，读取失败直接透传底层 `IoResult.error()`）。
- `HttpConnection` 与 `HttpStreamResponse` 全程直接消费 `IoResult.error()`（统一通过 `IsTimeoutError(std::error_code)` 判定超时）并映射为结构化 `HttpResult::Error` + 错误消息；`sendRequest()` 返回 `IoResult`，仅在 `Socket::connect()` 边界保留 1 处 `CaptureSocketError()`。
- 业务 Handler 意外抛出的 C++ 异常由 `HttpServer::handleClient()` 在边界 `try/catch` 统一兜底转为 `500 Internal Server Error`（若流式响应已发出则标记连接不完整并强制关闭）。

### 流式异常与 Keep-Alive 安全

`HttpServer::handleClient()` 记录 `response_written` 与 `stream_incomplete = ctx.isStreamStarted() && !ctx.isStreamFinished()`：若流式响应中途出错或未调用 `finishStream()`，强制 `close_after_response = true` 关闭连接，防止下游无法定位下一条请求边界。

### 路由匹配优先级

`HttpRouter::dispatch()` 先拼接全局 `middlewares_` 再按注册顺序匹配路由：支持精确路径、`:param` 单段参数提取以及末尾 `*` 前缀通配符，并严格校验 `HttpMethod`（`any()` 注册为 `INVALID_METHOD` 表示匹配所有方法）。

### SSE 与 `llama-server` 的关系及差异

`http` 模块本身保持纯协议层定位，不内置任何具体业务协议或 JSON schema；当上层业务模块对接 `llama-server`（OpenAI 兼容推理服务）等支持 SSE 的上游服务时，二者的关系与差异如下：

| 对比维度 | `llama-server`（典型 SSE 业务服务端） | `droplet` HTTP 模块（纯协议传输层） | 关系说明 |
| :--- | :--- | :--- | :--- |
| HTTP 响应头 | `HTTP/1.1 200 OK`<br>`Content-Type: text/event-stream`<br>`Cache-Control: no-cache`<br>`Transfer-Encoding: chunked` | **协议头完全一致**（`ctx.startStream()` 自动设置） | 传输层 100% 兼容，标准 SSE 客户端与 `curl -N` 可直接互通 |
| SSE 帧格式 | `data: <json>\n\n`<br>结束帧：`data: [DONE]\n\n` | **帧边界完全一致**（`ctx.writeSseData(payload)` 封装 `data: <payload>\n\n` 并按 chunk 立即写出） | 既支持自产 SSE，也支持原样字节流透传 |
| Payload 语义 | 强绑定 OpenAI `chat.completion.chunk` JSON 结构（`id`、`choices[].delta`、`finish_reason`、`usage` 等） | **完全业务无关**：仅处理字节流与帧边界；`examples/http_server.cc` 仅用于演示最小 SSE 帧格式 | 上层业务如需透传，直接 `upstream->readChunk()` → `ctx.writeChunk()`，无需在 `http` 层解析业务 JSON |
| 断连取消配合 | 感知连接关闭后中止当前推理任务 | 下游写失败时暴露 `false` 返回值，由上层调用 `upstream->close()` 关闭上游 socket | 传输层提供级联关闭原语，具体策略由上层业务组合决定 |

**两种流式写出方式的区别**：
- **上游字节流透传**：上游（如 `llama-server`）已经输出了完整的 `data: {...}\n\n` SSE 帧，上层通过 `upstream->readChunk(chunk)` 获取解码后的字节块后，应直接调用 **`ctx.writeChunk(chunk)`** 原样转发（不要再调用 `writeSseData`，避免二次包裹出 `data: data: ...`）。
- **本地主动生成 SSE**：当服务端自己产生事件流时，使用 **`ctx.writeSseData(payload)`** 自动补齐 `data: ...\n\n` 帧格式。

### 组合扩展与流式透传示例

```cpp
auto pool = droplet::http::HttpConnectionPool::Create(
    "http://127.0.0.1:8000", "127.0.0.1:8000", 32, 60'000, 1000);

auto router = server->getRouter();

// 上层业务/插件可通过中间件与 HttpContext::set/get 组合挂载自定义逻辑
router->use([](droplet::http::HttpContext& ctx) {
  ctx.set("request_id", std::string("req-001"));
  ctx.next();
});

router->post("/stream-proxy", [pool](droplet::http::HttpContext& ctx) {
  auto up_req = std::make_shared<droplet::http::HttpRequest>(0x11, false);
  up_req->setMethod(droplet::http::HttpMethod::POST);
  up_req->setPath("/v1/chat/completions");
  up_req->setHeader("Content-Type", "application/json");
  up_req->setBody(ctx.request()->getBody());

  droplet::http::HttpTimeouts timeouts{3000, 30000, 30000};
  auto up = pool->sendStream(up_req, timeouts);
  if (!up) {
    ctx.text(droplet::http::HttpStatus::BAD_GATEWAY, "upstream unavailable");
    return;
  }
  if (!ctx.startStream(up->status())) {
    up->close();
    return;
  }
  std::string chunk;
  while (up->readChunk(chunk)) {
    if (!ctx.writeChunk(chunk)) {
      up->close();  // 下游断开，立即关闭上游连接
      return;
    }
  }
  if (!up->hasError()) {
    (void)ctx.finishStream();
  }
});
```

---

## 总结

`http` 模块聚焦纯粹、业务无关的现代协程 **HTTP/1.1 整包 + 流式传输栈**：

- 服务端由 `HttpServer` 原生驱动 `HttpRouter` + `HttpContext`，以洋葱中间件、请求级上下文袋和流式写出接口作为清晰的上层扩展边界；
- 客户端提供 `HttpTimeouts` 分级超时、`HttpResponseParser::parseHeader` + `ChunkedDecoder` 增量解码、`HttpStreamResponse` 与安全 Keep-Alive 连接池，可被任意上层业务/网关模块直接组合复用。

---

## TODO

- **请求体流式读取**：当前 `HttpSession::recvRequest()` 为整包读取请求体；若未来需要支持超大请求体流式上传，可对称补齐 `HttpRequestParser::parseHeader()` + `HttpSession::readBodyChunk()`。
- **HTTPS / TLS 支持**：当前 `HttpConnectionPool` 与 `HttpServer` 仅支持明文 HTTP，后续接入 `SSLSocket` 后即可无缝支持 HTTPS。
- **路由表树化**：当前 `HttpRouter` 为线性扫描（中小规模路由开销极低），若未来路由规模达数千条可演进为 Radix Trie。
