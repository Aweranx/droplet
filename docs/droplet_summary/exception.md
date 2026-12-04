# droplet 异常处理与错误处理设计总结

本文总结 `droplet` 与 `llm_gateway` 中四种错误处理机制（`assert`、`errno`、`throw-try-catch`、`std::expected`）的定位、底层原理与适用边界，结合当前代码库的真实落点，形成统一的工程选型规范。

---

## 1. 先区分错误来源：内源性错误 vs 外源性错误

选择错误处理方式之前，必须先判断一个错误是**内源性**还是**外源性**：

| 维度 | 内源性错误（Endogenous / Program Bug） | 外源性错误（Exogenous / Runtime Failure） |
| :--- | :--- | :--- |
| **来源** | 程序自身逻辑缺陷或调用方违反前置契约 | 外部环境、不可信输入或运行时资源波动 |
| **典型例子** | 空指针解引用、对运行中的 `Fiber` 调用 `reset()`、非协程上下文调用 `YieldToReady()`、数组/缓冲越界、非法配置栈大小 | TCP 对端断连（`EPIPE`/`ECONNRESET`）、I/O 超时（`ETIMEDOUT`）、端口被占用（`EADDRINUSE`）、客户端发畸形 HTTP/JSON、上游节点 502、数据库查询超时 |
| **发生频率** | 理论上应为 **0**（一旦发生说明代码有 Bug） | **高频常态**（生产环境每分钟都在发生） |
| **恢复策略** | 不应静默吞掉，应尽早暴露并修复代码（或在顶层隔离边界兜底防止进程崩溃） | 属于正常业务分支，调用方**必须**显式处理（重试、回退节点、返回 4xx/5xx、释放租约） |
| **推荐机制** | `assert`（内部不变式）或 `throw`（公开 API 违约防御） | **`std::expected<T, E>`** / 结构化结果对象（如 `HttpResult`） |

> **一句话原则**：**Bug 用断言或异常暴露，常态故障用值返回（`std::expected`）纳入正常控制流。**

---

## 2. 四种机制的适用场景与 `droplet` 现状对照

### 2.1 `assert`：内部不变式与不可达分支

- **定位**：验证“只要代码没写错就绝对不可能为假”的内部不变式（Debug 期立即 `abort()` 暴露现场，Release 期可裁剪）。
- **适用场景**：内部状态机不变式、调度器私有队列一致性、永不应该出现的内部空指针。
- **反模式**：绝不能用 `assert` 校验用户输入、网络报文或外部配置文件（Release 下禁用 `assert` 会直接变成安全漏洞或 UB）。

### 2.2 `errno`：仅限 POSIX / C ABI 兼容边界

- **定位**：Linux 系统调用与 C 标准库的历史约定（线程局部整型全局变量）。
- **为什么必须保留在底层**：`droplet/src/hook/hook.cc` 接管了 `read` / `write` / `connect` / `accept` 等 POSIX C 函数，第三方库或 POSIX 调用方严格依赖 `返回值 == -1` 且通过 `errno` 判断 `EAGAIN` / `ETIMEDOUT` / `EINTR`，因此 **`hook` 与 `socket` 底层必须完整保留 `errno` 语义**。
- **为什么禁止向上层蔓延**：
  1. `errno` 是隐式全局状态，中间打一行日志、做一次内存分配或发生一次协程切换都可能意外覆盖 `errno`；
  2. 函数签名里完全看不出失败原因，调用方极易漏检。
- **`droplet` 当前边界设计**：在 `SocketStream`（`socket_stream.cc`）、`TcpServer`（`tcp_server.cc`）与 `HttpConnection::DoRequest`（`http_connection.cc`）三处接触 `Socket` 的最外缘，通过 `CaptureSocketError()` **只读捕获一次 `errno` 并立刻转为值语义的 `std::error_code`**；`stream` / `tcpserver` / `http` / `llm_gateway` 内部**零 `errno = ...` 写入**。

### 2.3 `throw / try / catch`：低频偶发错误与独立旁路控制流

- **定位**：将极其少见的异常从正常主流程中剥离，沿调用栈自动向上冒泡，直到某个明确的隔离边界统一捕获处理。
- **前提条件**：
  1. **沿途资源严格 RAII**：所有锁、fd、连接租约都由栈对象管理，栈展开时能安全析构；
  2. **明确知道上层一定有 `catch` 边界**：不能放任异常逃逸到线程入口或协程入口导致 `std::terminate()`。
- **在 `droplet` 中的实际落点**：
  - **状态机违约与构造期非法参数**：
    - `Fiber`（`droplet/src/fiber/fiber.cc`）：栈大小非法、回调为空、对非 `INIT/READY` 协程执行 `resume()`、非协程内 `yield()` 等抛出 `std::invalid_argument` / `std::logic_error`；
    - `Logger` / `Formatter` / `FileLogAppender`（`droplet/src/logger/`）：构造期空名称、非法格式串、无法打开日志文件抛出 `std::invalid_argument` / `std::system_error`；
    - `Timer` / `UnixAddress`：时间间隔溢出、Unix socket 路径超长抛出 `std::overflow_error` / `std::length_error`；
    - `ByteArray`（`droplet/src/stream/bytearray.cc`）：越界读、容量溢出、畸形 Varint 抛出 `std::out_of_range` / `std::length_error`。
  - **明确的顶层 `try / catch` 隔离边界（把异常挡在安全舱内）**：
    - `Fiber::MainFunc`（`fiber.cc`）：捕获协程内所有未处理异常，记录状态为 `EXCEPT`，防止异常跨 `Boost.Context` 的 `fcontext` 逃逸（唯一例外：必须重抛 `boost::context::detail::forced_unwind`）；
    - `Scheduler`（`scheduler.cc`）：保护工作线程主循环不因单个任务异常崩溃；
    - `HttpServer::handleClient`（`http_server.cc`）：兜底业务 Handler 意外抛出的异常，统一转为 `500 Internal Server Error`（若流式响应已发出则标记连接不完整并强制关闭）；
    - **第三方异常收敛边界**：`ConfigVar::fromNode`（`config_var.h`）与 `LoadGatewayConfig`（`llm_gateway/src/config/gateway_config.cc`）在内部捕获 `yaml-cpp` 抛出的 `YAML::Exception`，对外转换为错误报告或 `std::expected<GatewayConfig, std::error_code>`。

### 2.4 `std::expected<T, E>`（及结构化结果）：高频可预期错误与类型签名约束

- **定位**：C++23 标准的值返回“二选一”容器——要么持有成功值 `T`（无返回值时用 `void`），要么持有错误值 `E`（如 `std::error_code` 或自定义 `DbError`）。
- **核心优势**：
  1. **将错误写入函数签名，强制调用方处理**：比 `int`/`bool` + `errno` 更安全，不能假装成功值直接使用；
  2. **把高频错误融入常规控制流**：客户端断连、上游超时、注册 ID 冲突、非法请求 JSON 本就是网关日常分支，用 `if (!res)` 或 `.and_then()` 表达比层层 `try / catch` 清晰得多；
  3. **零栈展开开销、恒定延迟、协程绝对安全**：不触发 `_Unwind_RaiseException`，不涉及全局表锁，跨 `jump_fcontext` 切换零风险。
- **在 `droplet` & `llm_gateway` 中的实际落点**：
  - `Stream` / `SocketStream`：`IoResult = std::expected<std::size_t, std::error_code>`（`>0` 字节数、`0` EOF、`unexpected` 错误）；
  - `TcpServer`：`TcpServer::Result = std::expected<void, std::error_code>`（`bind()`、`start()`，支持 `server->bind(addr).and_then([&] { return server->start(); })` 单子链式调用）；
  - `HttpSession` / `HttpConnection`：`sendResponse()` / `sendRequest()` 返回 `IoResult`，客户端整包与流式统一使用 `HttpResult::Error` 结构化错误；
  - `llm_gateway` 全核心层：`LoadGatewayConfig`、`DropletUpstreamClientFactory::create`、`UpstreamClient::sendStream`、`UpstreamStream::readChunk`、`BackendRegistry::registerNode`、`PrefixExtractor::extract`、`parseRegistration` 全部统一使用 `std::expected<T, std::error_code>`。

---

## 3. 底层机制对比：栈展开、性能开销与冷热路径

### 3.1 独立控制流（栈展开）vs 显式控制流（值返回）

- **`throw-try-catch` 是“旁路控制流”**：
  - 优点：正常路径代码干净，深层函数出错可直接跳过 5 层中间调用直达顶层 `catch`（如业务 Handler 里深处 `ByteArray` 越界，直接由 `HttpServer::handleClient` 兜底成 500）。
  - 缺点：控制流隐蔽，阅读代码时看不出哪一行会中途跳出；一旦中间某段代码未严格遵循 RAII（或忘了在协程边界兜底），就会泄漏资源或直接 `std::terminate()`。
- **`std::expected` 是“显式控制流”**：
  - 优点：每一处可能失败的调用都在类型签名和代码路径上清晰可见，无隐藏跳转；可通过 C++23 的 `and_then` / `transform` / `or_else` 组合减少样板 `if`。
  - 缺点：跨多层透传错误时，每层签名都需要携带 `std::expected`（对网络 I/O、路由、代理这类每层本来就要感知成败的代码反而是优点）。

### 3.2 性能开销：Itanium ABI 零开销异常模型的“两面性”

Linux x86_64/ARM64 上 GCC/Clang 采用 Itanium C++ ABI 的表驱动异常（Zero-Cost Exception Model）：

| 路径 | `throw / try / catch` | `std::expected<T, std::error_code>` |
| :--- | :--- | :--- |
| **正常路径（Happy Path）** | 几乎零额外执行指令，但需生成 `.eh_frame` / LSDA 元数据，略微增大二进制体积并限制部分跨异常点优化 | 多一次轻量的 `bool` / tag 分支判断（CPU 分支预测命中率 >99%，开销约 1~2 ns） |
| **错误路径（Sad Path）** | **极高开销**：触发 `_Unwind_RaiseException` 两阶段栈展开（查找 `.eh_frame` 帧表 + 逐层析构），libgcc 查表期间在多线程下会争抢 `dl_iterate_phdr` 全局锁，耗时通常为 **微秒级（比值返回慢 100× ~ 1000×）** | **与正常路径几乎同级**（纳秒级栈上值返回，无堆分配、无全局锁、无栈展开） |
| **高并发尾延迟（P99）** | 一旦出现断连潮/超时潮，多线程同时 `throw` 会互相阻塞在全局 unwind 锁上，直接打抖 P99 | 完全无锁竞争，P99 稳定可预测 |
| **有栈协程（`fcontext`）** | 异常**严禁**跨越 `jump_fcontext` 逃逸；必须在协程入口 `try/catch` 截断并单独放行 `forced_unwind` | 普通栈上返回值，协程挂起/恢复/跨线程迁移零额外约束 |

### 3.3 冷路径 vs 热路径的工程选择策略

1. **热路径（Hot Path：每个请求/每个 chunk 都会经过）**
   - 包括：`SocketStream::read/write`、`HttpSession` / `HttpConnection` 读写、`HttpStreamResponse::readChunk`、`GatewayProxy` 流式转发、`PrefixExtractor::extract`、`KvPrefixRouter`、以及后续的 **DB 连接池 `acquire()` 与 SQL `query()`/`execute()`**。
   - **铁律**：**禁用 `throw` 处理业务/I/O 错误，统一使用 `std::expected<T, Error>`**。网络断连、超时、畸形请求、SQL 唯一键冲突在高并发下都属于热路径常规分支。
2. **冷路径（Cold Path：进程启动、配置加载、对象构造、极端状态违约）**
   - 包括：程序初始化参数校验、`Logger`/`Fiber` 构造期契约检查、`ByteArray` 越界保护。
   - **策略**：允许 `throw` 快速暴露编程错误；若是**跨模块对外 API**（如 `LoadGatewayConfig`、`TcpServer::bind`、`TcpServer::start`），优先在边界收敛为 `std::expected`，把是否退出进程的决定权交给调用方 `main()`。

### 3.4 为什么 `Fiber` / `Scheduler` 协程层更适合 `throw-try-catch` 而非 `std::expected`？

观察 `droplet` 现状会发现，绝大部分 `throw / try / catch` 集中在 `Fiber` 与 `Scheduler` 层，这并非历史遗留，而是有四个明确优势：

1. **不污染高频“必然成功”的正常路径**：`YieldToReady()`、`YieldToHold()`、`resume()`、`switchTo()` 在正确程序里 100% 成功；若强行返回 `std::expected`，每处调用都要写无意义的 `if (!res)` 且局部根本无法恢复，反而增加样板代码与分支噪音。
2. **构造函数无法返回 `std::expected`**：`Fiber(cb, options)`、`Logger(name)`、`FileLogAppender(file)` 在构造期即需校验合法性，`throw` 可直接阻止半残对象产生，无需强迫所有类隐藏构造函数改写工厂方法。
3. **隔离任意业务代码抛出的未知异常**：`std::expected` 只能约束自己的返回值，拦不住用户在协程里调用 STL（`std::bad_alloc`、`std::out_of_range`）或第三方库抛出的异常；只有 `Fiber::MainFunc` 与 `Scheduler` 入口的 `try / catch (...)` 能把未知异常隔离在单个协程内（置 `EXCEPT`），防止进程 `std::terminate()`。
4. **配合 `Boost.Context` 的 `forced_unwind` 栈展开**：当一个挂起在多层调用栈中的 `Fiber` 被销毁时，`Boost.Context` 内部正是通过抛出 `forced_unwind` 沿私有栈逐帧触发 RAII 析构，这是值返回机制无法替代的能力。

### 3.5 接口契约视角：是否要求调用方感知错误？

从对外 API 契约来看，两者的本质区别在于**是否要求调用方在常规业务代码里感知错误分支**：

- **不返回 `expected`（内部 `assert` / `throw`）的接口契约**：
  > “只要你按规矩调用，我就承诺一定正常服务；真出事说明违约了或遇到了局部处理不了的故障，走异常旁路交给顶层隔离边界兜底或直接暴露崩溃，正常业务代码**无需感知**。”
- **返回 `std::expected` 的接口契约**：
  > “即便你完全按规矩调用，外部环境（网络、磁盘、对端、数据库）依然可能让我失败，失败本身就是正常业务分支的一部分，因此把错误写进返回类型，**强制调用方感知**并决策（重试、切换节点或返回 4xx/5xx）。”

> **设计新接口时的一句话自检**：*“调用方在正常代码里需不需要、能不能针对这个失败做分支处理？”*——不需要就用 `throw` / `assert`，需要就用 `std::expected`。

---

## 4. `droplet` 错误处理决策树（统一规范）

新增模块（如后续 `droplet/db` 数据库与连接池模块）时，按以下顺序选型：

```text
错误发生
  ├── 是否是 POSIX / C ABI 替换函数（如 hook）？
  │     └── 是 ──▶ 保留 errno 语义（仅限最底层）
  ├── 是否是“代码没写错就绝不可能发生”的内部不变式？
  │     └── 是 ──▶ assert / DROPLET_ASSERT
  ├── 是否属于外源性故障（网络、磁盘、DB、外部输入、超时、资源池满）或高频分支？
  │     └── 是 ──▶ std::expected<T, E>（E 用 std::error_code 或模块级 Error 如 DbError）
  └── 是否属于低频内源性违约（非法状态机调用、构造期参数错误、越界）？
        └── 是 ──▶ throw std::logic_error / std::invalid_argument / std::out_of_range
                   （并确保协程入口 / HttpServer::handleClient 等边界有 try/catch 兜底）
```

---

## 5. 小结

- `droplet` 不是“一刀切禁异常”或“到处抛异常”，而是**按错误来源（内源 vs 外源）和执行路径（冷路径 vs 热路径）分层治理**：
  - **`hook` / `socket`**：保留 `errno` 兼容 POSIX，但在 `SocketStream` / `TcpServer` / `HttpConnection` 边界立刻转为 `std::error_code`；
  - **`stream` / `tcpserver` / `http` / `llm_gateway`（及未来 `db`）热路径**：统一 `std::expected`，获得类型强制约束、零栈展开开销与协程安全性；
  - **`fiber` / `logger` / `bytearray` 违约检查 + 第三方库异常**：保留 `throw`，并在 `Fiber::MainFunc`、`Scheduler`、`HttpServer::handleClient`、`LoadGatewayConfig` 等明确边界收口兜底。


## TODO
理清fiber的forced_unwind异常的路径，为什么会触发这个异常，最后被谁处理。