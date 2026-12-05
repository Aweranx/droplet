# Redis 模块（原生 RESP2 协程客户端）

## pipeline

```text
业务协程 / 线程
  │  client.get(key) / client.set(key, val, ttl) / client.hset(...) / client.eval(...)
  ▼
redis::Client::acquire()（内置连接池）
  │  1. 若在 hooked IOManager 协程内，名额满时通过 hooked usleep 挂起让出（不阻塞 IO 线程）
  │  2. 若在普通 OS 线程内，通过 condition_variable::wait_until 阻塞等待
  │  3. 优先复用空闲连接；空闲超 ping_idle_threshold_ms 时先 PING 探活
  │  4. 池未满时新建 Connection::connect()（TCP 建连 + 可选 AUTH + 可选 SELECT）
  ▼
redis::PooledConnection（RAII 独占租约）
  │  持有唯一 Connection，离开作用域自动归还（健康且未超寿命）或销毁（异常/断连）
  ▼
redis::Connection::command(args)
  │  EncodeCommand(args) -> RESP2 Array of Bulk Strings (*N\r\n$len\r\n...\r\n)
  │  SocketStream::writeFixSize()  ──► IOManager hook 协程非阻塞发送
  │  SocketStream::read() + DecodeValue() ──► 增量解析 RESP2 响应帧
  ▼
redis::Result<T>（std::expected<T, redis::Error>）
```

## 架构

`droplet::redis` 采用**零外部依赖、纯 C++23 原生 RESP2** 路线，命名对齐 `go-redis` / `redis-plus-plus` 风格，直接复用 `droplet` 自身的 `Socket`、`SocketStream` 与 `IOManager` hook 体系：

- **统一公开入口**：`<droplet/redis.h>`（聚合 `client.h`、`connection.h`、`value.h`、`error.h`）。
- **私有协议编解码**：`droplet/src/redis/resp_codec.{h,cc}` 不对外暴露，负责 RESP2 命令行编码与增量帧解码。
- **核心类职责（均在 `namespace droplet::redis` 下，无冗余 `Redis` 前缀）**：
  - `Client`：业务唯一常用的顶层入口（线程安全 & 协程安全，内部自带连接池），提供 `cmd(args...)`、`ping`/`get`/`set`/`del`/`exists`/`expire`/`incr`/`incrBy`/`hset`/`hget`/`hdel`/`eval` 以及 `acquire()`、`evictIdle()`、`stats()`、`close()`。
  - `Connection`：底层单条 RESP2 TCP 连接（非线程安全），负责建连、AUTH/SELECT 握手、命令收发与帧解析。
  - `PooledConnection`：RAII 独占连接租约，仅在需要单连接多命令连续执行（如 `MULTI`/`EXEC` 事务）时通过 `client.acquire()` 获取。
  - `Options`：统一配置结构体，同时承载连接参数与内置连接池参数。
  - `Value`：强类型二进制安全 RESP2 值容器（`NIL`、`SIMPLE_STRING`、`BULK_STRING`、`INTEGER`、`ERROR`、`ARRAY`）。
  - `Error` / `Result<T>`：基于 `std::expected<T, Error>` 的零异常错误传播模型。

## 优化

1. **协程安全等待，杜绝 IO 线程死锁**：
   - `Client::acquire()` 在 `IOManager::GetThis() != nullptr && IsHookEnable()` 路径下绝不调用 OS 级 `std::condition_variable::wait_until`，而是释放锁后通过被 hook 的 `::usleep()` 挂起当前协程并交还调度权；普通 OS 线程路径继续使用 `cv.wait_until` 实现零延迟唤醒。
2. **原生 `SocketStream` 协程非阻塞 I/O**：
   - 相比引入同步 C 库 `hiredis`（必须额外开线程池隔离阻塞 I/O），原生 RESP2 直接走 `Socket::connect` / `SocketStream::read` / `writeFixSize`，在 `IOManager` 下单线程即可承载高并发 Redis 读写，零额外线程切换开销。
3. **二进制安全增量解码与错误隔离**：
   - `DecodeValue()` 按严格长度解析 `$N\r\n...\r\n`（支持 payload 中含 `\0` 与 `\r\n`），半包返回 `INCOMPLETE` 继续读取，协议损坏或 I/O 失败立即置位 `broken_` 并关闭连接；`PooledConnection` 归还时自动丢弃损坏连接，避免把半包/错位响应污染给下一个调用方。
4. **锁外建连与探活**：
   - TCP 建连、AUTH/SELECT 握手与空闲超时 PING 探活均在互斥锁外执行，避免慢网络阻塞池内其他协程借出连接。

## redis的实现细节

- **RESP2 编解码 (`droplet/src/redis/resp_codec.{h,cc}`)**：
  - `EncodeCommand(std::span<const std::string_view>)` 预估算缓冲区容量一次拼装 `*<argc>\r\n$<len>\r\n<arg>\r\n...`。
  - `DecodeValue(std::string_view)` 递归解析 `+`（Simple String）、`-`（Error）、`:`（Integer）、`$`（Bulk String / `$-1` Nil）、`*`（Array / `*-1` Nil），并校验结尾 `\r\n` 与整数合法性，返回 `{status, value, consumed, error_message}`。
- **单连接协议交互 (`droplet/src/redis/connection.cc`)**：
  - `connect()` 使用 `IPv4Address::Create` + `Socket::CreateTCP` + `connect(addr, connect_timeout_ms)`，随后设置收发超时并用 `SocketStream` 接管；若配置了 `password` 或 `db != 0`，自动顺序执行 `AUTH` 与 `SELECT`。
  - `command()` 同步发送请求并循环 `readReply()` 直到解析出完整 `Value`；若服务端返回 `-ERR ...` 错误帧，转为 `ErrorCode::SERVER_ERROR` 返回。
- **顶层客户端与内置连接池 (`droplet/src/redis/client.cc`)**：
  - `ClientState` 维护 `std::deque<IdleEntry>`、`total` 计数与 `closed` 标记。
  - `~PooledConnection()` 自动调用 `state_->release()`：仅当客户端未关闭、连接健康（`isConnected() && !hasError()`）且未超过 `max_lifetime_ms` 时放回空闲队列，否则直接销毁并释放名额。
- **配置项 (`etc/droplet.yml`)**：
  - `redis:` 配置段对应 `droplet::redis::Options`，包含 `host`/`port`/`password`/`db`/`connect_timeout_ms`/`io_timeout_ms` 及 `pool.*` 参数。

## 总结

`droplet::redis` 以极简、零外部依赖的 C++23 实现补齐了 `droplet` 的高性能缓存与分布式状态能力：

- 业务代码只需持有单个线程/协程安全的 `droplet::redis::Client`，无需手管连接池生命周期；
- 面向 `llm_gateway` 的核心能力闭环：API Key / 用户信息热点缓存（`get`/`set` + TTL）、多实例共享会话路由表（`hset`/`hget`/`expire`）、原子限流脚本（`eval` 执行 Lua 滑动窗口/令牌桶）；
- 完整的离线测试（`test_resp_codec`：编解码 + 回环 Mock 16 协程并发压测）与在线集成测试（`test_redis`：针对 Docker Redis 7.4，未设环境变量时自动 `GTEST_SKIP()`）。

## TODO

- [ ] 支持 RESP2 Pipeline 批量发送（单 RTT 并发多条命令）与 `EVALSHA` 脚本缓存回退。
- [ ] 支持 Redis Pub/Sub 独立订阅连接（可用于多网关实例广播会话失效或配置变更事件）。
- [ ] 接入 `llm_gateway`：用 `redis::Client` 实现 API Key 缓存、分布式 RPM/TPM Lua 限流器与跨实例 `X-Conversation-Id` 状态同步。
