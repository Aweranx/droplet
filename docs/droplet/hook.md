# 系统调用 Hook 模块 hook

## pipeline

`hook` 模块通过 `dlsym(RTLD_NEXT, ...)` 拦截 POSIX 阻塞式睡眠与网络 I/O 系统调用，在不改动上层同步代码写法的前提下，将阻塞等待透明转换为 **`IOManager` 事件/定时器 + `Fiber` 协程挂起**，实现“同步代码写法、异步协程调度”。完整主链路如下：

1. **启动期符号解析**：
   - `__attribute__((constructor(101))) hook_init()` 在常规全局对象构造前运行，配合 `std::call_once` 解析全部 23 个 glibc 原生系统调用指针（`sleep_f` ~ `setsockopt_f`）；各 Hook 函数入口同时调用 `EnsureHookInitialized()` 做懒初始化兜底。
   - `HookIniter` 订阅配置项 `tcp.connect.timeout`（默认 `5000ms`），热更新全局连接超时 `g_connectTimeout`。
2. **按线程开启 Hook**：通过 `droplet::SetHookEnable(true)` 开启当前线程的 `thread_local t_hookEnable`（仅影响协程调度线程，不干扰普通线程）。
3. **Socket 纳管与内核非阻塞化**：
   - `socket()`、`socketpair()`、`accept()` 返回有效 fd 后，在开启 Hook 时通过 `GetOrCreateFdCtx(fd)` 创建 `FdCtx`；对于尚未纳管的已有 socket，首次 I/O 时也会懒创建 `FdCtx`。
   - `FdCtx::initialize()` 检查 `S_ISSOCK` 后向内核设置 `O_NONBLOCK`，同时保留用户原始阻塞意图 `userNonBlock_`。
4. **I/O 与睡眠的协程化挂起**：
   - **读写族（`DoIo`）**：先直接尝试原非阻塞系统调用（自动重试 `EINTR`）；立即成功或遇到真实错误则直接返回。遇到 `EAGAIN`/`EWOULDBLOCK` 时，调用 `WaitForEvent()` 注册 `WaitRegistration`（`~IOManager()` 关闭钩子）、可选超时条件定时器及 `iom->addEvent(fd, event, cb)`，再通过 `WaitState::armAndYield(IO)` 挂起协程让出线程；唤醒后校验结果、关闭状态与 `cancelEpoch`，确认正常就绪后循环重试系统调用。
   - **建连（`connect` / `connect_with_timeout`）**：遇到 `EINPROGRESS` 时复用 `WaitForEvent(Event::WRITE)`，唤醒后通过 `getsockopt_f(SOL_SOCKET, SO_ERROR)` 读取真实建连结果。
   - **睡眠族（`sleep` / `usleep` / `nanosleep`）**：通过 `FiberSleepMs()` 复用 `WaitState` + `WaitRegistration` + `addConditionTimer` + `armAndYield(Timer)`，挂起协程而非阻塞 OS 线程。
5. **关闭与跨管理器清理（`close`）**：先 `ctx->markClosed()`、递增读写 `cancelEpoch`、调用 `IOManager::CancelFdAcrossManagers(fd)` 唤醒全部等待方并从 `FdManager` 移除上下文，最后才调用原生 `close_f(fd)`。

```text
业务协程调用同步接口：read() / write() / connect() / sleep()
    │
    ▼ EnsureHookInitialized()（constructor(101) + call_once）
t_hookEnable == false 或 非纳管 socket / 用户显式 O_NONBLOCK ?
    ├── 是 ──▶ 直接透传原系统调用（read_f / write_f / ...）
    └── 否（已纳管阻塞语义 socket）
           │
           ▼ DoIo()：先执行一次非阻塞原系统调用（自动重试 EINTR）
    成功 或 非 EAGAIN 错误 ?
           ├── 是 ──▶ 直接返回结果
           └── 否（EAGAIN / EINPROGRESS）
                  │
                  ▼ WaitForEvent(fd, event, timeout_ms, ctx, epoch)
        ┌─────────┴──────────────────────────────────────────────┐
        │ 1. WaitRegistration（~IOManager 关闭时 claim(-ECANCELED)）│
        │ 2. 可选 addConditionTimer（超时时 claim(-ETIMEDOUT)）    │
        │ 3. iom->addEvent(fd, event, cb)（就绪时 claim(READY)）   │
        └─────────┬──────────────────────────────────────────────┘
                  ▼
        state->armAndYield(WaitReason::IO)（让出线程执行其他协程）
                  │ 唤醒（唯一胜出方通过 schedule() 投递）
                  ▼
        清理 timer / registration ──> 校验 outcome / close / cancelEpoch
                  ├── 失败（ETIMEDOUT / ECANCELED / EBADF）──▶ 返回 -1
                  └── 正常就绪 ──▶ 回到 DoIo() 循环重试原系统调用（connect 查 SO_ERROR）
```

---

## 架构

模块头文件位于 `include/droplet/hook/hook.h` 与 `include/droplet/hook/fd_manager.h`，实现位于 `src/hook/hook.cc` 与 `src/hook/fd_manager.cc`，按职责划分为四部分：

### 符号拦截与开关控制

- `droplet::IsHookEnable()` / `droplet::SetHookEnable(bool)`：控制线程局部开关 `t_hookEnable`。
- `DROPLET_HOOK_FUN(XX)` 宏集中维护全部 23 个需拦截的系统调用名称，统一生成 `extern "C"` 原始函数指针定义（`*_f`）及 `hook_init()` 中的符号解析，确保 `hook.h` 与 `hook.cc` 严格一致。

### `FdCtx` 与 `FdManager`

定义于 `include/droplet/hook/fd_manager.h` 与 `src/hook/fd_manager.cc`，负责跟踪每个已纳管 fd 的元信息：

- **`FdCtx`**：
  - `initialized_` / `socket_` / `systemNonBlock_`：构造时通过 `fstat` 判定是否为 socket 并为内核开启 `O_NONBLOCK`。
  - `userNonBlock_`（原子）：记录用户视角是否设置了非阻塞（决定 `DoIo` 是否直接透传以及 `fcntl(F_GETFL)` 的返回值）。
  - `recvTimeout_` / `sendTimeout_`（原子，默认 `INVALID64`）：由 `setsockopt(SO_RCVTIMEO / SO_SNDTIMEO)` 写入。
  - `readCancelEpoch_` / `writeCancelEpoch_`（原子）：读写方向独立的取消版本号，供 `WaitForEvent` 识别外部取消或过期唤醒。
  - `closed_`（原子）：标记 fd 是否已关闭。
- **`FdManager`**（继承 `Singleton<FdManager>`）：以 `std::shared_mutex` + `std::unordered_map<int, FdCtx::ptr>` 维护全局 fd 上下文表，提供两阶段读写锁 `get(fd, auto_create)`、`del(fd)`、`close(fd)`、`getAll()`。

### `WaitState` 与 `WaitRegistration`

定义于 `src/hook/hook.cc` 内部，统一协调多源竞争唤醒与生命周期清理：

- **`WaitState`**：
  - `outcome`：`PENDING(0)`、`READY(1)` 或负 `errno`（`-ETIMEDOUT`、`-ECANCELED`、`-EINTR`，避免与 `EPERM == 1` 冲突）；通过 `claim(value)` 的 `compare_exchange_strong` 选出唯一胜出者。
  - `armed` + `scheduled`：`schedule()` 仅在已武装且首次 `scheduled.exchange(true)` 成功时执行 `wake()` + `iom->addTask(fiber)`；`armAndYield(reason)` 负责原子化完成武装、提前就绪检测与按需挂起。
- **`WaitRegistration`**：RAII 封装 `IOManager::registerCancellationAction` 与 `unregisterCancellationAction`（提供 `valid()` 与 `reset()`），确保协程正常唤醒或异常退出时自动注销关闭钩子。

### 分组 Hook 体系

| 分组 | 拦截的系统调用（23 个） | 核心处理逻辑 |
| --- | --- | --- |
| 睡眠族 | `sleep`、`usleep`、`nanosleep` | 统一走 `FiberSleepMs()`（定时器 + 协程挂起，支持关闭返回剩余时间） |
| Socket / 连接族 | `socket`、`socketpair`、`connect`、`accept`（+ `connect_with_timeout`） | 登记 `FdCtx`；`connect` 走 `WaitForEvent(WRITE)` + `SO_ERROR`；`accept` 走 `DoIo(READ)` |
| 读族 | `read`、`readv`、`recv`、`recvfrom`、`recvmsg`、`recvmmsg` | 统一走 `DoIo(..., Event::READ, SO_RCVTIMEO, ...)` |
| 写族 | `write`、`writev`、`send`、`sendto`、`sendmsg` | 统一走 `DoIo(..., Event::WRITE, SO_SNDTIMEO, ...)` |
| 控制与关闭族 | `close`、`fcntl`、`ioctl`、`getsockopt`、`setsockopt` | 清理跨管理器事件、隐藏内核 `O_NONBLOCK`、同步读写超时 |

---

## 优化

### 线程局部开关

`t_hookEnable` 为 `thread_local`，只有显式开启的协程调度线程才会将阻塞调用转成协程挂起；主线程、日志线程、监控线程或第三方库自建线程保持原生 POSIX 语义，零侵入、无额外开销。

### `WaitState` 零竞态多源竞争与免挂起快路径

在 `WaitForEvent()` 与 `FiberSleepMs()` 中，epoll 回调、超时定时器、关闭钩子多方可能同时触发。`WaitState` 通过 `seq_cst` 序的 `armed` / `outcome` 与 `scheduled.exchange(true)` 达成两点优化与保证：

- **精确一次唤醒**：无论多方如何并发，只有一个结果能通过 `claim()` 胜出，且 `fiber` 严格最多被 `addTask()` 一次，彻底消除“就绪与超时同微秒碰撞误判 `ETIMEDOUT`”以及重复入队问题。
- **免挂起快路径**：若在 `armAndYield()` 执行前，回调已经抢先完成 `claim()` 且尚未投递，当前协程通过 `scheduled.exchange(true)` 抢占后直接**跳过 `Fiber::YieldToHold()`**，省去一次无意义的上下文切换。

### `WaitForEvent` 复用与 `DoIo` 变参模板

- 将事件注册、超时管理、关闭钩子、协程挂起与唤醒校验整体抽离为 `WaitForEvent()`，由 `DoIo()` 与 `connect_with_timeout()` 共享，同时预留 `stop_flag` 扩展外部主动打断能力。
- `DoIo()` 使用 C++ 变参模板完美转发参数，编译期实例化为各具体系统调用的直调路径，无虚函数或额外封装开销。

### `constructor(101)` + `call_once` + `std::bit_cast`

- `hook_init()` 使用 `__attribute__((constructor(101)))` 以最高用户优先级在常规全局对象构造前完成符号解析，内部再以 `std::call_once` 保护，避免与更早期触发的 `EnsureHookInitialized()` 重复解析。
- 符号解析使用 C++23 `std::bit_cast<Function>(::dlsym(RTLD_NEXT, name))`，在 `-std=gnu++23 -Werror -Wall -Wextra -Wpedantic` 下零警告通过。

### `RawFcntl` 直调 `fcntl_f` 避免初始化重入死锁

`FdManager::get(fd, true)` 在持有 `FdManager::mutex_` 写锁期间构造 `FdCtx`，而 `FdCtx::initialize()` 内部需要查询并设置 `O_NONBLOCK`。`fd_manager.cc` 通过 `RawFcntl()` 直接调用原生符号 `fcntl_f`（若早于 `hook_init()` 则回退 `dlsym(RTLD_NEXT, "fcntl")`），从根源上绕过被 Hook 的 `fcntl()`，彻底消除任何路径下重入 `FdManager::mutex_` 导致的自死锁。

---

## hook的实现细节

### `fcntl` 与 `ioctl` 对内核 `O_NONBLOCK` 的透明隐藏

为了既保证调度线程永不被单个 socket 卡死，又不破坏上层业务对阻塞/非阻塞状态的认知：

- **`fcntl(F_SETFL)`**：记录用户传入的 `(arg & O_NONBLOCK) != 0` 到 `ctx->setUserNonBlock()`；但对已纳管 socket（`ctx->getSysNonBlock()` 为真），传给内核时始终强制 `arg |= O_NONBLOCK`。
- **`fcntl(F_GETFL)`**：拿到内核标志后，按 `ctx->getUserNonBlock()` 决定返回给用户的标志是否携带 `O_NONBLOCK`。
- **`ioctl(FIONBIO)`**：同步更新 `ctx->setUserNonBlock()`；若用户设为阻塞（`0`），立即通过 `fcntl_f` 补回内核 `O_NONBLOCK`。

### `connect_with_timeout` 的非阻塞三步法与配置热更新

1. 先执行 `connect_f()`：返回 `0` 直接成功，返回非 `EINPROGRESS` 错误直接返回。
2. 遇到 `EINPROGRESS`：调用 `WaitForEvent(fd, Event::WRITE, timeout_ms, ctx, start_epoch)`（TCP 握手完成或出错都会触发可写事件）；若不在 `IOManager` 协程中（`ENOTSUP`），还原 `errno = EINPROGRESS` 返回 `-1`。
3. 正常唤醒后必须调用 `getsockopt_f(fd, SOL_SOCKET, SO_ERROR, &error, &len)` 检查真正的建连结果：`error == 0` 返回 `0`，否则置 `errno = error` 返回 `-1`。
4. `connect()` 默认使用 `g_connectTimeout`，并随配置项 `tcp.connect.timeout` 的变更实时生效。

### `close()` 的先取消后关闭顺序

`close(fd)` 严格按以下顺序执行：

```cpp
ctx->markClosed();
ctx->cancelWait(true);
ctx->cancelWait(false);
(void)IOManager::CancelFdAcrossManagers(fd);
FdManager::GetInstance().close(fd);
return close_f(fd);
```

必须在调用 `close_f(fd)` 之前完成全部事件取消与上下文标记；否则内核可能瞬间将刚释放的 fd 编号分配给其他线程的新连接，导致延迟执行的取消逻辑误伤新连接。

### `setsockopt` 与睡眠的亚毫秒向上取整

- `setsockopt` 拦截 `SOL_SOCKET` 下的 `SO_RCVTIMEO` / `SO_SNDTIMEO`：`timeval` 为 `{0, 0}` 时表示无超时（写入 `INVALID64`）；任意正的亚毫秒时间（如 `500us`）向上取整为 `1ms`，避免被截断成 `0ms` 导致立即超时。
- `usleep()` 与 `nanosleep()` 同样对正的亚毫秒时间向上取整为 `1ms`；若在 `nanosleep()` 期间 `IOManager` 析构取消睡眠，按 POSIX 语义返回 `-1`、置 `errno = EINTR`，并在 `rem != nullptr` 时回填向上取整的剩余时间。

### 使用示例

```cpp
#include <droplet/hook/hook.h>
#include <droplet/scheduler/iomanager.h>
#include <arpa/inet.h>
#include <sys/socket.h>
#include <unistd.h>

void example() {
  droplet::IOManager iom(2, false, "io");

  iom.addTask([] {
    // 在当前协程执行线程开启 Hook（通常由调度器/框架统一开启）
    droplet::SetHookEnable(true);

    // 1. 协程化睡眠：挂起协程而不阻塞 worker 线程
    ::sleep(1);

    // 2. 像写同步阻塞代码一样执行非阻塞建连与读写
    int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    timeval tv{2, 0};
    ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(8080);
    ::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);

    if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0) {
      char buf[1024];
      ssize_t n = ::read(fd, buf, sizeof(buf));  // EAGAIN 自动挂起，超时返回 ETIMEDOUT
      (void)n;
    }
    ::close(fd);
  });

  iom.stop();
}
```

---

## 总结

`hook` 模块是连接 **标准 POSIX 同步接口** 与 **`droplet` 异步协程引擎** 的核心桥梁：

- **透明无侵入**：按线程开关控制，透明隐藏内核 `O_NONBLOCK`，完整覆盖睡眠、建连、读写、控制与关闭 23 个核心系统调用。
- **严谨并发与生命周期**：借助 `WaitState`（`outcome` + `armed` + `scheduled`）与 `WaitRegistration`，在 epoll 就绪、超时、`close()` 与 `~IOManager()` 关闭并发竞争下实现精确一次唤醒且无悬空。
- **高内聚易维护**：`WaitForEvent()` 统一封装挂起协议，`DoIo()` 统一承载读写族系统调用，并在 `-std=gnu++23 -Werror -Wall -Wextra -Wpedantic` 下零警告编译。

---

## TODO

- **清理旧版 `socket/fd_manager` 重复文件**：仓库中仍残留旧版 `include/droplet/socket/fd_manager.h` 与 `src/socket/fd_manager.cc`，迁移完 `socket` 层后应删除并统一使用 `droplet/hook/fd_manager.h`。
- **按需补齐其余系统调用**：如后续业务需要，可扩展 `accept4`、`sendmmsg`、`poll`/`select` 及 `Scheduler::run()` 内自动开启/恢复 `SetHookEnable` 的联动。
