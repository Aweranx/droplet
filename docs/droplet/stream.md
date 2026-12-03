# 字节流与二进制序列化模块 stream

## pipeline

`stream` 模块位于 `socket` 与上层协议（HTTP / RPC）之间，由 **`ByteArray`（链式二进制序列化缓冲）**、**`Stream`（统一流接口）** 和 **`SocketStream`（Socket 无缓冲适配器）** 三部分组成。它解决两个核心问题：向上层屏蔽 TCP 短读/短写，以及为二进制/RPC 协议提供定长/变长序列化与 `iovec` 零拷贝收发。完整主链路如下：

1. **序列化写入（发送端）**：
   - 业务或 RPC 协议层将数据写入 `ByteArray`（定长整数、ZigZag+Varint 变长整数、IEEE-754 浮点数、长度前缀字符串或原始字节）。
   - `ByteArray` 按 `base_size_`（默认 4096B）动态挂接链式 `Node` 块，并基于 `current_` 指针顺序推进 `position_` 与 `size_`。
   - 写完后调用 `setPosition(0)` 将游标回拨至起始位置，交给 `SocketStream::writeFixSize(byte_array, len)`。
2. **分散聚集发送（`SocketStream::write`）**：
   - `Stream::writeFixSize()` 循环调用 `SocketStream::write()`，直到全部 `len` 字节发完或遇到连接关闭/错误。
   - 每次 `SocketStream::write(ByteArray::ptr, remaining)` 调用 `ByteArray::getReadBuffers()` 导出跨多个 `Node` 的 `iovec` 数组，交由 `Socket::send(iovec*, count)`（底层 `sendmsg`）零拷贝发送，并按实际发送字节数推进 `ByteArray` 游标。
3. **分散聚集接收与反序列化（接收端）**：
   - `Stream::readFixSize(byte_array, len)` 循环调用 `SocketStream::read()`：通过 `ByteArray::getWriteBuffers()` 预扩容并导出可写 `iovec` 数组，交由 `Socket::recv(iovec*, count)`（底层 `recvmsg`）直接写入链式内存块，随后推进 `position_` 与 `size_`。
   - 读满后调用 `setPosition(0)`，按协议格式调用 `readFuint32()` / `readUint64()` / `readStringVint()` 等接口反序列化。

```text
发送方业务 / RPC 协议                                  接收方业务 / RPC 协议
    │ writeFuint32 / writeUint64 / writeStringVint         ▲ readFuint32 / readUint64 / readStringVint
    ▼                                                      │ setPosition(0)
ByteArray（链式定长 Node 块，大端/小端 + ZigZag+Varint）   ByteArray（链式定长 Node 块）
    │ setPosition(0)                                       ▲
    │ writeFixSize(ba, len)                                │ readFixSize(ba, len)
    ▼                                                      │
Stream::writeFixSize（循环消除 TCP 短写）             Stream::readFixSize（循环消除 TCP 短读）
    │ getReadBuffers() -> vector<iovec>                    │ getWriteBuffers() -> vector<iovec>
    ▼                                                      │
SocketStream::write -> Socket::send(iovec) ══ TCP ══▶ SocketStream::read -> Socket::recv(iovec)
```

---

## 架构

模块头文件位于 `include/droplet/stream/`（`bytearray.h`、`stream.h`、`socket_stream.h`），实现位于 `src/stream/`（`bytearray.cc`、`stream.cc`、`socket_stream.cc`），单元测试位于 `tests/droplet_test/test_bytearray.cc` 与 `tests/droplet_test/test_stream.cc`：

### `ByteArray`（链式序列化缓冲区）

- **链式定长块结构（`Node`）**：由 `root_`、`tail_`、`current_` 管理多个大小均为 `base_size_`（默认 4KB）的 `Node`，扩容只需在尾部追加新块，不产生整块 `memcpy`。
- **统一游标模型**：`position_` 同时作为读写游标，`size_` 记录有效数据上限，`capacity_` 记录已分配总字节数，恒满足 $0 \le \text{position\_} \le \text{size\_} \le \text{capacity\_}$。
- **完备的编解码接口**：
  - 定长整数：`writeFint{8,16,32,64}` / `writeFuint{8,16,32,64}` 及对应 `read*`，默认大端序（网络字节序），支持 `setIsLittleEndian()` 切换；
  - 变长整数：`writeInt{32,64}`（ZigZag + Varint）与 `writeUint{32,64}`（Varint）及对应 `read*`；
  - 浮点数：`writeFloat` / `writeDouble` / `readFloat` / `readDouble`（通过 `std::bit_cast` 无 UB 转换 IEEE-754 位模式）；
  - 字符串：支持 16/32/64 位定长前缀、Varint 前缀及无前缀写入；
  - 辅助能力：文件持久化 `writeToFile` / `readFromFile`、调试转储 `toString` / `toHexString`、以及 `getReadBuffers` / `getWriteBuffers` 零拷贝 `iovec` 导出。

### `Stream`（统一字节流抽象基类）

- 统一使用 C++23 值返回错误类型 `using IoResult = std::expected<std::size_t, std::error_code>;`：
  - 有值且 `> 0`：实际读写字节数；
  - 有值且 `== 0`：对端正常关闭（EOF）或请求长度为 `0`；
  - `std::unexpected(std::error_code)`：I/O 或参数错误（不依赖全局 `errno`）。
- 定义 4 个纯虚原子操作：`read(void*, len)`、`read(ByteArray::ptr, len)`、`write(const void*, len)`、`write(ByteArray::ptr, len)` 以及 `close()`。
- 在基类中统一实现 `readFixSize` / `writeFixSize`（原始缓冲与 `ByteArray::ptr` 双重载），屏蔽底层单次读写不完整问题；遇对端关闭（`0`）或出错（`unexpected`）立即终止并返回。

### `SocketStream`（无缓冲 Socket 适配器）

- 继承 `Stream` 与 `Noncopyable`，持有 `Socket::ptr socket_` 与 `bool owner_`（`owner_ == true` 时析构自动 `close()`，适合所有权转移；`false` 时仅借用）。
- **无内部粘包缓冲区**：直接将 `read`/`write` 映射到 `Socket::recv`/`send`，依赖 `IOManager` + `hook` 的协程挂起完成阻塞语义；协议层（如 `HttpSession` / `HttpConnection`）继承 `SocketStream` 后按需自行管理解析缓冲 `input_buffer_`。
- 提供连接状态与地址查询：`isConnected()`、`getSocket()`、`getRemoteAddress()`、`getLocalAddress()`、`getRemoteAddressString()`、`getLocalAddressString()`。

---

## 优化

### `current_` 游标直接定位实现 $O(1)$ 顺序读写

由于 `ByteArray` 所有节点大小均为 `base_size_`，节点内偏移恒为 `position_ % base_size_`：

- `write()`、`read()`、`getReadBuffers(buffers, length)`、`getWriteBuffers()` 均直接从 `current_` 指针出发并在跨块时同步步进 `current_ = current_->next`，避免每次调用都从 `root_` 线性遍历链表（将高频小字段序列化的复杂度从 $O(N^2)$ 降至 $O(N)$）。
- `addCapacity()` 在 `current_ == nullptr`（游标恰好落在容量末尾）时自动把首块新节点赋给 `current_`，保证状态不变式始终成立。

### 链式分块 + `iovec` 分散/聚集零拷贝

- `ByteArray` 扩容只需追加 `Node`，彻底避免 `std::vector` 扩容搬迁大块内存。
- `SocketStream::read/write(ByteArray::ptr, len)` 直接通过 `getWriteBuffers()` / `getReadBuffers()` 导出 `std::vector<iovec>`，交由 `Socket` 走 `recvmsg` / `sendmsg` 一次系统调用完成跨块收发，无需先把多块数据拼成连续字符串。

### ZigZag + Varint 紧凑变长编码

- 无符号整数每字节低 7 位存载荷、最高位 `0x80` 作延续位，小整数仅占 1 字节；
- 有符号整数先经 ZigZag 映射（`0 -> 0, -1 -> 1, 1 -> 2, -2 -> 3`），消除负数补码高位全 1 导致的 5/10 字节膨胀，非常适合 RPC 请求 ID、长度前缀与整型参数传输。

---

## stream的实现细节

### Varint 畸形数据防护与整数溢出检查

- `readUint32()` 最多读取 5 字节，且校验第 5 字节 `byte <= 0x0f`（$4 \times 7 + 4 = 32$ 位）；`readUint64()` 最多读取 10 字节，校验第 10 字节 `byte <= 0x01`（$9 \times 7 + 1 = 64$ 位），拒绝超长或高位溢出的恶意 Varint 并抛出 `std::out_of_range`。
- 读取长度前缀字符串前先校验 `length <= getReadSize()`，防止伪造超大长度触发恶意内存分配；`addCapacity()` 与 `write()` 均先做 `size_t` 加法/乘法溢出检查。

### `clear()` 保留首块与 `setPosition()` 规则

- `clear()` 释放 `root_->next` 之后的所有扩展节点，保留 `root_` 本身并将 `position_ = 0`、`size_ = 0`、`capacity_ = base_size_`，便于长连接复用同一个 `ByteArray` 对象减少首块分配。
- `setPosition(pos)` 允许将游标设到 `[0, capacity_]` 任意位置（超界抛 `std::out_of_range`）；当 `pos > size_` 时同步抬升 `size_ = pos`（供 `SocketStream::read(ByteArray::ptr)` 在 `recvmsg` 写入后直接推进 `size_`）。

### `SocketStream` 错误边界与 `owner_` 生命周期

- `SocketStream` 在接触底层 POSIX `Socket::recv`/`send` 的唯一边界处通过 `CaptureSocketError()` 捕获 `errno` 并转为 `std::error_code` 返回，模块内不写入全局 `errno`。
- `read`/`write` 校验连接状态与参数合法性：未连接返回 `std::errc::not_connected`，空指针返回 `std::errc::invalid_argument`，`length > ssize_t::max()` 返回 `std::errc::message_size`。
- `owner_ = false` 允许在某个作用域内临时用 `SocketStream` 包装已有 `Socket::ptr` 做读写，离开作用域时不关闭底层连接。

### 使用示例

```cpp
#include <droplet/stream/bytearray.h>
#include <droplet/stream/socket_stream.h>

// 1. 构造二进制 RPC 帧：[4B 大端长度][Varint req_id][Varint 字符串 payload]
auto body = std::make_shared<droplet::ByteArray>(4096);
body->writeUint64(1024);
body->writeStringVint("kv.lookup");

auto frame = std::make_shared<droplet::ByteArray>(4096);
frame->writeFuint32(static_cast<u32>(body->getSize()));
body->setPosition(0);
frame->writeStringWithoutLength(body->toString());
frame->setPosition(0);

// 2. 通过 SocketStream 零拷贝分散聚集发送（自动处理短写）
droplet::SocketStream stream(connected_socket);
if (const auto res = stream.writeFixSize(frame, frame->getSize()); !res) {
  // res.error() 为 std::error_code，可直接读取 res.error().message()
}
```

---

## 总结

`stream` 模块提供了 **零拷贝链式二进制缓冲（`ByteArray`）** 与 **无缓冲统一流抽象（`Stream` / `SocketStream`）**：

- 对上层 HTTP/SSE 协议：`Stream::readFixSize` / `writeFixSize` 与 `SocketStream` 消除 TCP 短读/短写样板代码并统一管理 `Socket` 生命周期；
- 对未来二进制 RPC 协议：`ByteArray` 提供 $O(1)$ 顺序读写、大小端整数、ZigZag + Varint、IEEE-754 浮点、长度前缀字符串以及直通 `sendmsg`/`recvmsg` 的 `iovec` 导出，并由 `test_bytearray.cc` 与 `test_stream.cc` 完整覆盖。

---

## TODO

- **补齐 `write(ByteArray&)` 直接追加**：当前把一个 `ByteArray` 拼入另一个 `ByteArray`（如加帧头）需先 `toString()`，后续可增加 `write(const ByteArray&, std::size_t)` 直接按 `iovec` 拷贝。
- **`ZlibStream` 压缩流扩展**：依托 `Stream` 基类与仓库已集成的 `zlib`，后续如需 HTTP `gzip` / `deflate` 压缩或 RPC 载荷压缩，可直接派生 `ZlibStream`。
