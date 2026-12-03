# 通用 TCP 服务框架模块 tcpserver

## pipeline

`tcpserver` 模块基于 `Socket` 与 `IOManager` 封装了通用的多线程协程 TCP 服务器基类 `TcpServer`，负责多地址监听、连接接入（`accept`）与连接分发（`handleClient`），是 `HttpServer` 与未来 RPC 服务端的直接父类。完整主链路如下：

1. **构造与配置**：创建 `std::make_shared<MyTcpServer>(worker, io_worker, accept_worker)`（支持三个独立 `IOManager` 分工），默认从配置项 `tcp_server.read_timeout` 读取客户端读超时（默认 `120'000ms`）。
2. **多地址原子绑定（`bind()`）**：
   - 支持单地址或地址列表批量绑定；对每个地址创建 TCP `Socket` 并执行 `bind()` + `listen()`。
   - 采用**全有或全无（all-or-nothing）**语义：任一地址失败则回滚关闭本次已创建的全部监听 socket，把失败地址写入 `failures` 返回 `false`。
3. **启动接入循环（`start()`）**：
   - 校验调度器非空、当前对象由 `std::shared_ptr` 持有且存在至少一个已绑定监听 socket，置 `stopped_ = false`（幂等）。
   - 为每个监听 socket 向 `accept_worker_` 投递一个持有 `self` 的 `startAccept(listener)` 协程。
4. **接入与连接分发（`startAccept()` → `handleClient()`）**：
   - `startAccept()` 在 `accept_worker_` 上循环调用 `listener->accept()`（由 `hook` 自动协程化挂起）。
   - 每收到新连接 `client`，为其设置 `recv_timeout_ms_`，随后向 `io_worker_` 投递 `[self, client] { self->handleClient(client); }` 协程，接入协程立即返回继续接收下一个连接。
   - 遇到 `EMFILE` 等非退出类持续错误时，通过协程化 `::usleep(10ms)` 退避，避免 CPU 100% 空转。
5. **优雅停服（`stop()`）**：
   - 置位 `stopped_ = true`，在锁内 `swap` 走 `listeners_`，随后在锁外对每个监听 socket 依次调用 `cancelAccept()` + `close()`。
   - 跨管理器取消机制会立即唤醒阻塞在 `accept_worker_` 上的接入协程，使其检测到 `isStop()` / `EBADF` / `ECANCELED` 后干净退出；存量 `handleClient()` 协程由派生类自行决定排空或关闭策略。

```text
bind(addresses, failures)   （all-or-nothing：创建 Socket -> bind -> listen）
    │
    ▼ start()
accept_worker_（每监听端口 1 个 startAccept 协程）
    │ while (!isStop()) client = listener->accept()（hook 协程挂起）
    ├── 接入成功 ──> 设置 client->setRecvTimeout() ──> io_worker_->addTask(handleClient)
    ├── 持续错误 ──> ::usleep(10ms) 协程退避
    └── stop() ──> stopped_ = true ──> cancelAccept() + close() ──> 唤醒并退出 accept 循环
```

---

## 架构

模块头文件位于 `include/droplet/tcpserver/tcp_server.h`，实现位于 `src/tcpserver/tcp_server.cc`，单元测试位于 `tests/droplet_test/test_tcp_server.cc`，示例程序位于 `examples/tcp_echo_server.cc`：

### 三调度器职责分离

`TcpServer` 接收三个 `IOManager*`（默认均取 `IOManager::GetThis()`，也可传入不同实例）：

| 调度器 | 职责 | 典型配置 |
| --- | --- | --- |
| `accept_worker_` | 专责监听 socket 的 `accept()` 循环 | 1 条独立线程，防止慢业务阻塞新连接接入 |
| `io_worker_` | 执行 `handleClient()` 网络读写循环 | 多条线程，承载高并发连接收发 |
| `worker_` | 预留给派生类调度耗时业务任务 | 可与 `io_worker_` 复用或单独隔离 |

> 三个 `IOManager*` 为非拥有指针，由外部管理生命周期，必须晚于 `TcpServer::stop()` 停止。

### 核心接口与派生扩展点

- **公开生命周期**：`bind()`（单地址 / 批量）、`start()`、`stop()`、`isStop()` / `isStopped()`。
- **元数据与诊断**：`getName()` / `setName()`、`getType()`、`getRecvTimeout()` / `setRecvTimeout()`、`getSockets()`、`toString()`。
- **派生扩展点（`protected virtual`）**：
  - `handleClient(Socket::ptr client)`：派生类（如 `HttpServer`、`EchoServer`）只需覆写此方法即可接入各自的应用层协议。
  - `startAccept(Socket::ptr listener)`：允许特殊服务定制接入逻辑。
  - `setType(std::string)`：设置服务类型标签（默认 `"tcp"`，HTTP 覆写为 `"http"`）。

---

## 优化

### 接入与业务调度隔离

将 `accept_worker_` 与 `io_worker_` 分离后，即使业务协程出现短时 CPU 尖峰，新连接的三次握手与 `accept()` 仍能被独立线程及时消费，显著降低全连接队列溢出丢包风险。

### 锁外关闭与跨线程即时唤醒

`stop()` 仅在 `mutex_` 内 `swap` 走 `listeners_`，释放锁后再逐个执行 `cancelAccept()` + `close()`；结合 `Socket::cancelAccept()` 的跨管理器取消能力，无论从主线程、信号处理线程还是任意工作线程调用 `stop()`，都能在毫秒级唤醒阻塞的 `accept()` 协程且无锁顺序死锁风险。

### 异常退避防忙等

`startAccept()` 在遭遇 `EMFILE`（进程 fd 耗尽）等暂时无法立即恢复的 `accept` 错误时，调用 `::usleep(10 * 1000)`——在 `IOManager` 线程中会被 `hook` 为 10ms 协程定时器挂起，既不烧 CPU 也不阻塞同线程其他协程。

---

## tcpserver的实现细节

### 全有或全无绑定与 `std::expected` 错误返回

- `bind()` 与 `start()` 统一返回 `TcpServer::Result = std::expected<void, std::error_code>`，不再向全局 `errno` 写错误码：
  - 地址列表为空或无有效监听 socket 时返回 `std::errc::invalid_argument`；
  - 服务器处于运行态再次调用 `bind()` 返回 `std::errc::device_or_resource_busy`；
  - 底层 `Socket::bind`/`listen` 失败时在边界通过 `CaptureSocketError()` 转为 `std::error_code` 返回，并回滚关闭本次已创建的全部监听 socket。
- `startAccept()` 在 `listener->accept()` 失败时同样立刻转为 `std::error_code` 判断停服/取消条件并记录日志。

### `shared_from_this` 生命周期保活

- `start()` 先通过 `weak_from_this().lock()` 检查 `TcpServer` 必须由 `std::shared_ptr` 持有（栈对象调用 `start()` 返回 `std::unexpected(std::errc::invalid_argument)`）。
- 每个 `startAccept()` 与 `handleClient()` 协程均按值捕获 `TcpServer::ptr self`，确保在所有监听和连接协程彻底退出前 `TcpServer` 对象不会被提前析构。

### 幂等启停与析构兜底

- `start()` 与 `stop()` 均为幂等操作，重复调用安全无副作用；未 `start()` 时调用 `stop()` 也会正确关闭已 `bind()` 的监听 socket。
- `~TcpServer()` 会自动 `swap` 并关闭残留监听 socket，避免未显式 `stop()` 时泄漏监听 fd。

### 使用示例

```cpp
#include <droplet/scheduler/iomanager.h>
#include <droplet/socket/address.h>
#include <droplet/stream/socket_stream.h>
#include <droplet/tcpserver/tcp_server.h>

class EchoServer final : public droplet::TcpServer {
 public:
  using TcpServer::TcpServer;

 protected:
  void handleClient(droplet::Socket::ptr client) override {
    droplet::SocketStream stream(std::move(client));
    char buf[4096];
    while (true) {
      const auto n = stream.read(buf, sizeof(buf));
      if (!n || *n == 0) {
        break;
      }
      const auto w = stream.writeFixSize(buf, *n);
      if (!w || *w != *n) {
        break;
      }
    }
  }
};

void run() {
  droplet::IOManager io_worker(2, false, "io");
  droplet::IOManager accept_worker(1, false, "accept");

  auto server = std::make_shared<EchoServer>(&io_worker, &io_worker, &accept_worker);
  if (server->bind(droplet::IPv4Address::Create("0.0.0.0", 8080))) {
    server->start();
    // ... 等待退出信号 ...
    server->stop();
  }
  accept_worker.stop();
  io_worker.stop();
}
```

---

## 总结

`tcpserver` 模块提供了 **简洁、并发安全、可扩展的多线程协程 TCP 服务端基类**：

- 支持多地址全有或全无绑定、`accept_worker` / `io_worker` / `worker` 职责分离、配置驱动默认读超时与幂等启停；
- 借助 `Socket::cancelAccept()` 与 `hook` 实现跨线程优雅停服与错误退避，并由 `tests/droplet_test/test_tcp_server.cc`（5 个用例）与 `examples/tcp_echo_server.cc` 完整验证。

---

## TODO

- **存量连接追踪与优雅排空（Graceful Drain）**：当前 `stop()` 仅停止接收新连接，存量 `handleClient()` 连接由派生类自行管理；后续用于大模型网关时可增加在途连接计数与优雅关闭等待上限（等待进行中的 SSE 流式响应完成后再强制断开）。
- **连接数上限与准入限流**：可在 `startAccept()` 中增加最大并发连接数控制，防止突发连接打满 fd。
- **支持 `SO_REUSEPORT` 多线程并行接入**：超高新建连接吞吐场景下可为多 worker 开启 `SO_REUSEPORT` 分摊 `accept()` 压力。
