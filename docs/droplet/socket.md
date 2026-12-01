# 网络地址与套接字模块 socket（含 address）

## pipeline

`socket` 模块包含 **网络地址抽象（`Address`）** 与 **套接字 RAII 封装（`Socket`）** 两部分，是 `droplet` 衔接底层 `hook` / `IOManager` 与上层 `Stream` / `TcpServer` / `HttpServer` 的网络传输层。完整主链路如下：

1. **地址构建与解析（`Address`）**：
   - 通过 `IPv4Address::Create()`、`IPv6Address::Create()`、`UnixAddress` 直接构造地址，或调用 `Address::Lookup()` / `LookupAny()` / `LookupAnyIPAddress()` 解析 `host:port` / `[ipv6]:port`，也可通过 `Address::GetInterfaceAddresses()` 枚举本机网卡地址与前缀长度。
2. **Socket 创建与初始化**：
   - 使用静态工厂（`CreateTCP` / `CreateUDP` / `CreateTCPSocket` / `CreateUDPSocket` / `CreateTCPSocket6` / `CreateUnixTCPSocket` 等）创建 `Socket::ptr`。
   - UDP 工厂在构造后立即调用 `newSock()` 申请底层 fd；TCP Socket 则延迟到 `bind()` 或 `connect()` 时才调用 `newSock()`，并在创建后通过 `initSock()` 自动开启 `SO_REUSEADDR` 和 TCP `TCP_NODELAY`。
3. **服务端监听与客户端建连**：
   - **服务端**：`bind(addr)`（若为文件系统 Unix 套接字先 `unlink` 遗留路径）→ `listen(backlog)` → `accept()`（将新 fd 交由 `Socket::init()` 包装、登记 `FdManager`、配置选项并缓存本端/对端地址）。
   - **客户端**：`connect(addr, timeout_ms)`（未指定超时走 `::connect()`，指定超时走 `::connect_with_timeout()`）；失败时保存真实 `errno` 后自动 `close()`；支持 `reconnect(timeout_ms)` 按原 `remote_address_` 重连。
4. **协程化同步收发**：
   - 在 `IOManager` 调度线程中（`IOManager::onRunEnter()` 自动开启 `SetHookEnable(true)`），`send` / `sendTo` / `recv` / `recvFrom`（含 `iovec` 重载）直接调用 POSIX 接口，由 `hook` 层透明转换为非阻塞 epoll 挂起与超时唤醒，业务代码保持同步阻塞写法。
5. **外部取消与关闭**：
   - 任意线程可调用 `cancelRead()` / `cancelWrite()` / `cancelAccept()` / `cancelAll()` 推进 `FdCtx` 取消版本号并跨全部 `IOManager` 唤醒阻塞协程；`close()` 与 `~Socket()` 自动释放 fd 并清理残留事件。

```text
Address::Lookup / IPv4Address::Create / IPv6Address::Create / UnixAddress
    │ 生成 Address::ptr（sockaddr + socklen_t）
    ▼
Socket::CreateTCPSocket() / CreateUDPSocket() ...
    ├── 服务端：bind(addr) ──> listen() ──> accept() ──> 新连接 Socket::ptr（init + FdManager 登记）
    └── 客户端：connect(addr, timeout_ms) / reconnect() ──> ::connect / ::connect_with_timeout
    │
    ▼ 在 IOManager 协程线程中（onRunEnter 自动开启 Hook）
send / sendTo / recv / recvFrom（支持单缓冲与 iovec 分散聚集）
    │ hook 拦截 EAGAIN ──> WaitForEvent 挂起协程 ──> epoll 就绪 / 超时唤醒
    ▼
cancelRead / cancelWrite / cancelAll（推进 cancelEpoch + CancelAcrossManagers）
close() / ~Socket()（RAII 关闭 fd，触发 hook::close 跨管理器清理）
```

---

## 架构

模块头文件位于 `include/droplet/socket/address.h` 与 `include/droplet/socket/socket.h`，实现位于 `src/socket/address.cc` 与 `src/socket/socket.cc`，合并后的单元测试位于 `tests/gtest/test_socket.cc`，按职责划分为三部分：

### `Address` 类层次

```text
Address（抽象基类：family_、getAddr/getAddrLen、toString、比较运算符、DNS/网卡查询）
├── IPAddress（IP 基类：getPort/setPort、networkAddress、broadcastAddress、subnetMask）
│   ├── IPv4Address（封装 sockaddr_in）
│   └── IPv6Address（封装 sockaddr_in6）
├── UnixAddress（封装 sockaddr_un，支持普通路径与 Linux abstract namespace）
└── UnknownAddress（封装 sockaddr_storage，兜底未知协议族）
```

- 统一使用 `ptr = std::shared_ptr<...>` 智能指针别名。
- `Address::Create(const sockaddr*, socklen_t)` 按 `sa_family` 自动分发构造 `IPv4Address`、`IPv6Address`、`UnixAddress` 或 `UnknownAddress`。
- `operator<` / `operator==` / `operator!=` 按原始 `sockaddr` 字节序与长度严格比较，可直接作为 `std::map` / `std::set` 键使用。

### `Socket` 封装

`Socket`（继承 `std::enable_shared_from_this<Socket>` 与 `Noncopyable`）以 RAII 管理单个内核套接字 fd：

- **工厂族**：`CreateTCP(addr)`、`CreateUDP(addr)`、`CreateTCPSocket()`、`CreateUDPSocket()`、`CreateTCPSocket6()`、`CreateUDPSocket6()`、`CreateUnixTCPSocket()`、`CreateUnixUDPSocket()`。
- **选项与超时**：泛型 `getOption<T>()` / `setOption<T>()`、`getSendTimeout()` / `setSendTimeout()`、`getRecvTimeout()` / `setRecvTimeout()`、`getError()`。
- **连接与收发**（均为 `virtual`，为后续 `SSLSocket` 派生预留多态扩展位）：`bind`、`listen`、`accept`、`connect`、`reconnect`、`close`、`send`、`sendTo`、`recv`、`recvFrom`（全部提供 `void*` 与 `iovec*` 双重载）。
- **状态与诊断**：`getLocalAddress()`、`getRemoteAddress()`、`isConnected()`、`isValid()`、`getSocket()`、`dump()`、`toString()`。
- **取消接口**：`cancelRead()`、`cancelWrite()`、`cancelAccept()`、`cancelAll()`。

### 与 `Hook` / `IOManager` / `FdManager` 的协作边界

- `Socket` 本身不直接操作 `epoll` 或 `Fiber`，而是保持纯同步 POSIX 调用语义；在 `IOManager` 线程中，`IOManager::onRunEnter()` 自动开启 `SetHookEnable(true)`，使 `Socket` 的阻塞操作无缝协程化。
- 超时缓存与取消版本号统一复用 `droplet/hook/fd_manager.h` 中的 `FdManager::GetInstance()`（原重复的 `socket/fd_manager` 已移除）。

---

## 优化

### TCP 延迟建 fd 与默认低延迟选项

- TCP `Socket` 在构造时不立即调用 `::socket()`，推迟到真正 `bind()` / `connect()` 时再按需创建，避免仅构造对象但未建连时占用内核 fd。
- `initSock()` 默认开启 `SO_REUSEADDR`（避免服务重启受 `TIME_WAIT` 阻塞），并对 TCP 默认开启 **`TCP_NODELAY`**（禁用 Nagle 算法），显著降低小包交互及大模型 SSE 流式逐 token 转发延迟。

### 超时读取优先命中 `FdManager` 缓存

`getSendTimeout()` 与 `getRecvTimeout()` 先查询 `FdManager::GetInstance().get(socket_)` 中的原子缓存超时，命中时直接返回，无需陷入内核执行 `getsockopt()`；仅在未纳管时回退到系统调用。

### 本端与对端地址缓存

`getLocalAddress()` 与 `getRemoteAddress()` 首次查询后缓存在 `local_address_` / `remote_address_` 中，在 `bind()`、`connect()`、`reconnect()`、`init()` 时精准重置并刷新，避免日志打印或业务层高频读取地址时反复发起 `getsockname` / `getpeername`。

### 分散/聚集 I/O（`iovec`）

`send` / `sendTo` / `recv` / `recvFrom` 均内置基于 `msghdr` + `sendmsg` / `recvmsg` 的 `iovec` 重载，供上层 `ByteArray` 或 HTTP 分块响应头+体零拷贝合并收发，减少中间缓冲拷贝与系统调用次数。

### 跨线程安全取消

`cancelRead()` / `cancelWrite()` / `cancelAll()` 在递增 `FdCtx::cancelWait()` 版本号后调用 `IOManager::CancelEventAcrossManagers()` / `CancelFdAcrossManagers()`，因此即便在非 `IOManager` 的外部控制线程上调用，也能可靠唤醒正在另一个 `IOManager` 线程上挂起的读写协程。

---

## socket与address的实现细节

### `Address` 域名拆分与子网计算

- **`SplitHostService()`**：
  - `[2001:db8::1]:443` → 识别方括号，拆出节点 `2001:db8::1` 与端口 `443`；
  - 含多个冒号且无方括号（如 `2001:db8::1`）→ 视为裸 IPv6 地址，不拆分端口；
  - 仅含单个冒号（如 `127.0.0.1:8080` 或 `example.com:80`）→ 拆分主机与端口。
- **子网 / 广播 / 掩码计算**：`IPv4Address` 校验 `prefix_length <= 32`，`IPv6Address` 校验 `prefix_length <= 128`（越界返回 `nullptr`）；`networkAddress` 与 `broadcastAddress` 保留原端口，`subnetMask` 端口固定为 `0`；`GetInterfaceAddresses` 通过 `CountMaskBits()` 将网卡 `ifa_netmask` 换算为 CIDR 前缀长度。

### `UnixAddress` 普通路径与抽象命名空间

- 普通文件系统路径：末尾补 `'\0'`，地址长度为 `offsetof(sockaddr_un, sun_path) + path.size() + 1`；路径过长抛 `std::length_error`；`Socket::bind()` 时自动先 `::unlink()` 清理上次退出遗留的套接字文件。
- Linux 抽象命名空间（首字节为 `'\0'`）：不包含末尾 `'\0'`，长度为 `offsetof(sockaddr_un, sun_path) + path.size()`，`toString()` 格式化为 `\0name`，`Socket::bind()` 跳过 `unlink`。

### `connect()` 失败保留真实 `errno` 与 `reconnect()` 语义

`Socket::connect()` 建连失败后会先保存 `const int saved_errno = errno;`，再调用 `close()` 释放失效 fd，最后恢复 `errno = saved_errno`，确保调用方能够准确识别 `ETIMEDOUT`、`ECONNREFUSED` 等真实错误原因。`reconnect()` 则清空 `local_address_`、重置 `connected_ = false` 后复用已保存的 `remote_address_` 重新建连。

### 超时约定

- `getSendTimeout()` / `getRecvTimeout()` 返回 `-1` 表示未设置超时（对应 `FdCtx` 内的 `INVALID64` 或内核 `timeval{0, 0}`）。
- `setSendTimeout(ms)` / `setRecvTimeout(ms)` 传入负数时归零（清除超时），内部换算为 `timeval` 经 `setsockopt()` 同时写入内核与 `FdCtx`。

### 使用示例

```cpp
#include <droplet/scheduler/iomanager.h>
#include <droplet/socket/address.h>
#include <droplet/socket/socket.h>

void example() {
  droplet::IOManager iom(2, false, "net");  // worker 线程自动开启 Hook

  // 1. 解析地址并启动 TCP 服务端协程
  auto bind_addr = droplet::IPv4Address::Create("127.0.0.1", 8080);
  iom.addTask([bind_addr] {
    auto server = droplet::Socket::CreateTCP(bind_addr);
    if (!server->bind(bind_addr) || !server->listen()) {
      return;
    }
    if (auto client = server->accept()) {
      client->setRecvTimeout(5000);
      char buf[1024];
      const ssize_t n = client->recv(buf, sizeof(buf));
      if (n > 0) {
        (void)client->send(buf, static_cast<std::size_t>(n));
      }
    }
  });

  // 2. TCP 客户端建连（带 1000ms 超时）
  iom.addTask([] {
    auto target = droplet::Address::LookupAnyIPAddress("127.0.0.1:8080");
    auto sock = droplet::Socket::CreateTCP(target);
    if (sock && sock->connect(target, 1000)) {
      (void)sock->send("ping", 4);
      char resp[16]{};
      (void)sock->recv(resp, sizeof(resp));
    }
  });

  iom.stop();
}
```

---

## 总结

`socket` 与 `address` 模块在 `droplet` 中构成了完整的 **POSIX 协议无关地址体系与同步风格协程套接字层**：

- **地址体系完备**：统一覆盖 IPv4、IPv6、Unix 普通/抽象域套接字、DNS 解析、网卡枚举与子网掩码计算。
- **套接字封装稳健**：RAII 管理 fd 生命周期、默认开启 `SO_REUSEADDR` / `TCP_NODELAY`、支持 `iovec` 分散聚集 I/O、超时缓存与跨线程安全取消，并由 `tests/gtest/test_socket.cc`（10 个用例）完整覆盖。
- **与调度器无缝协作**：依托 `IOManager::onRunEnter()` 自动开启 Hook，业务代码以同步写法获得异步并发能力。

---

## TODO

- **TLS / `SSLSocket` 扩展**：`Socket` 的核心方法均已设为 `virtual`，后续如需直连 HTTPS 上游或对外提供 TLS 终止，可基于 OpenSSL 派生 `SSLSocket`。
- **异步 DNS 解析 / 域名缓存**：`Address::Lookup()` 当前直接调用阻塞式 `::getaddrinfo()`，高并发连接外部域名场景可增加异步解析线程池或短 TTL 缓存。
- **`recvFrom` 地址长度回写**：当前 `recvFrom()` 调用 `::recvfrom()` 后未将实际返回的 `address_length` 回写给 `UnixAddress`，后续可按需补充 `UnixAddress::setAddrLen()`。
