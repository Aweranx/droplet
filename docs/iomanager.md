# I/O 协程调度模块 iomanager

## pipeline

`iomanager` 模块通过多重继承 `Scheduler` 与 `TimerManager`，将 Linux 的 `epoll` 事件多路复用、`eventfd` 线程唤醒、毫秒级定时器与 M:N 协程调度融为一体。`IOManager` 负责等待内核 I/O 就绪与定时器到期，并将就绪的回调或挂起协程统一投递到目标调度器，实际业务代码仍由 `Scheduler::run()` 驱动执行。完整主链路如下：

1. **构造与自动启动**：构造 `IOManager(threads, use_caller, name)`。
   - 先初始化基类 `Scheduler`（建立线程配置与可选 `rootFiber_`）和 `TimerManager`，再创建 `Impl`。
   - 调用 `epoll_create1(EPOLL_CLOEXEC)` 创建 epoll 实例，调用 `eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC | EFD_SEMAPHORE)` 创建内部唤醒通道，并将 `wakeFd_` 以水平触发 `EPOLLIN` + `WAKE_TOKEN`（`MAX_U64`）注册到 epoll。
   - 构造函数主动调用 `start()` 拉起后台 worker 线程，并将自身登记到进程级全局注册表；若构造中途任意步骤失败，自动回滚停止线程并关闭已创建的内核 fd。
2. **注册事件（`addEvent()`）**：
   - 校验 `fd >= 0` 且每次仅注册单个方向（`Event::READ` 或 `Event::WRITE`），在 `impl_->mutex_` 下拒绝已进入关闭阶段（`shuttingDown_`）的新注册（置 `errno = ECANCELED`）。
   - 绑定执行归属 `EventContext::scheduler = Scheduler::GetThis()`：传入 `callback` 且当前线程无调度器时回退到 `this`；不传 `callback` 时要求当前位于调度器内且处于 `EXEC` 状态的 `Fiber`，并捕获 `Fiber::GetThis()`。
   - 通过 `getOrCreateContext(fd)` 获取 `FdContext`，在单 fd 互斥锁下拒绝同方向重复注册，调用 `updateInterest()` 执行 `epoll_ctl(ADD/MOD)`，保存 `EventContext` 并递增 `pendingEventCount_`。
3. **挂起等待与 `idle()` 驱动**：
   - Fiber 模式下，`addEvent()` 仅完成注册，调用方随后自行执行 `Fiber::YieldToHold(Fiber::WaitReason::IO)` 让出线程。
   - 当调度线程在 `Scheduler::run()` 中无任务可取时，切入 `idle_fiber` 执行 `IOManager::idle()`：先调用 `canStop(next_timeout)` 检查是否可退出并获取最近定时器剩余时间，再以 `min(next_timeout, 3000ms)` 阻塞在 `epoll_wait()` 上。
4. **事件收集与锁外分发**：
   - `epoll_wait()` 返回后，先调用 `listExpiredCb()` 收集全部到期定时器回调，并以 `std::make_move_iterator` 批量 `addTask()` 到当前 `IOManager`。
   - 随后遍历内核返回的就绪事件，逐项调用 `processReadyEvent()`：
     - 命中 `WAKE_TOKEN` 时读取一次 `wakeFd_` 消费一个信号量计数；
     - 业务 fd 从 `event.data.u64` 解码低 32 位 `fd` 与高 32 位 `generation`，在 `FdContext::mutex` 下校验版本与监听掩码，将 `EPOLLERR | EPOLLHUP` 映射为已注册方向，通过 `updateInterest()` 移除已就绪方向（保留另一仍在等待的方向），取走对应 `EventContext`。
   - 释放 fd 锁后递减 `pendingEventCount_`，再调用 `dispatch()` 将回调或协程（若为 `WAITING` 则先 `wake()`）投递到注册时记录的目标 `Scheduler`。
5. **切回调度循环与关闭收尾**：
   - 每轮处理结束，`idle()` 调用 `Fiber::YieldToHold(External)` 切回 `Scheduler::run()`，让本轮新投递的定时器和 I/O 任务立即得到执行。
   - 显式 `stop()` 采用**排空语义**（等待任务、fd 事件、定时器全部归零）；`~IOManager()` 采用**主动清理语义**（置关闭位、移出全局表、执行注册的关闭动作、取消全部定时器与 fd 等待、排空停止并关闭内部 fd）。

```text
业务线程 / 业务协程
    │ iom.addEvent(fd, READ / WRITE, callback?)
    ▼
FdContext（单 fd 锁）：保存 EventContext{目标 Scheduler*, Fiber / Callback}
    │ updateInterest() -> epoll_ctl(ADD / MOD, EPOLLET)
    │ Fiber 模式由调用方 YieldToHold(WaitReason::IO)
    ▼
Scheduler::run() 无任务 ──> idle_fiber ──> IOManager::idle()
    │ canStop(next_timeout) ──> epoll_wait(min(next_timeout, 3000ms))
    ├── 定时器到期 ──> listExpiredCb() ──> addTask(move_iterator...)
    ├── WAKE_TOKEN ──> read(wakeFd_) 消费 1 个信号量计数
    └── 业务 fd 就绪 ──> 解码 fd + generation ──> 校验版本 ──> 移除已就绪方向
                                                              │
                                                              ▼ 释放 fd 锁
                                                --pendingEventCount_
                                                dispatch(EventContext)
                                                  ├── Callback ──> 目标 Scheduler::addTask(cb)
                                                  └── Fiber    ──> wake() + 目标 Scheduler::addTask(fiber)
    │
    ▼
Fiber::YieldToHold(External) ──> 返回 Scheduler::run() 执行新任务
```

---

## 架构

模块头文件位于 `include/droplet/scheduler/iomanager.h`，实现集中在 `src/scheduler/iomanager.cc`，单元测试位于 `tests/gtest/test_iomanager.cc`，按职责划分为四部分：

### IOManager 与四项扩展点

`IOManager` 继承自 `Scheduler` 与 `TimerManager`，不另起线程循环，仅覆写四个虚函数将三者串接：

- **`tickle()`**：向 `wakeFd_` 写入 `u64(1)`（重试 `EINTR`，忽略 `EAGAIN`），打断阻塞在 `epoll_wait()` 上的线程。
- **`onTimerInsertedAtFront()`**：直接调用 `tickle()`，当有更早到期的定时器插入队首时唤醒事件循环重新计算 `epoll_wait` 超时。
- **`canStop()` / `canStop(u64& timeout)`**：在 `Scheduler::canStop()` 基础上叠加 `getNextTimer() == INVALID64`（无活动定时器）与 `pendingEventCount_ == 0`（无待处理 fd 事件）。
- **`idle()`**：替代基类的 `condition_.wait()`，改为在 `epoll_wait()` 上同时等待内核 I/O 事件、定时器和 `eventfd` 唤醒。
- **`IOManager::GetThis()`**：对 `Scheduler::GetThis()` 做 `dynamic_cast<IOManager*>`，获取当前线程所属的 `IOManager`（非 `IOManager` 调度线程返回 `nullptr`）。

### `FdContext` 与 `EventContext`

每个被监听的 fd 在用户态对应一个 `FdContext`，读写两个方向各自维护独立的 `EventContext`：

```cpp
struct EventContext {
  using Callback = std::function<void()>;
  using Action = std::variant<std::monostate, Fiber::ptr, Callback>;
  Scheduler* scheduler{nullptr};
  Action action;
};

struct FdContext {
  std::mutex mutex;
  EventContext read;
  EventContext write;
  i32 fd{-1};
  u32 events{0U};      // 当前已注册方向的位掩码（READ | WRITE）
  u32 generation{1};   // 监听轮次版本号（永不为 0）
};
```

- `EventContext` 静态断言满足 `nothrow` 移动构造与移动赋值，避免锁内移出上下文时发生异常。
- `Event::READ`（`0x1`）与 `Event::WRITE`（`0x4`）在编译期通过 `static_assert` 严格对齐 `EPOLLIN` / `EPOLLOUT`，可直接按位运算组合。

### `Impl` 与并发索引结构

`IOManager` 使用 PImpl（`std::unique_ptr<Impl>`）封装全部 Linux 内核句柄与并发数据结构：

- **`epollFd_` / `wakeFd_`**：内核 epoll 实例与 `eventfd` 唤醒通道。
- **`contexts_` + `contextsMutex_`**：`std::unordered_map<int, std::unique_ptr<FdContext>>` 配合 `std::shared_mutex`，按实际使用的 fd 按需建表，不随最大 fd 值预分配稀疏数组。
- **`pendingEventCount_`**：原子计数器，记录尚未消费的事件方向总数（单 fd 同时监听读写计为 `2`）。
- **`mutex_`、`shuttingDown_`、`waitCancellations_`**：序列化关闭标志切换、新事件注册以及析构清理动作的注册/移除。

### 进程级注册表与关闭取消动作

- **进程级注册表**：`GetIOManagerRegistry()` 与 `GetIOManagerMutex()` 采用永不析构的堆上静态单例（`static auto* = new ...`），规避静态对象析构顺序问题。对外提供 `CancelFdAcrossManagers(fd)` 与 `CancelEventAcrossManagers(fd, event)`，便于跨管理器统一取消指定 fd 的挂起等待（例如在 `close()` hook 前清理残留事件）。
- **析构取消钩子**：`registerCancellationAction(action)` 注册在 `~IOManager()` 阶段触发的自定义清理回调（返回递增 `key`；关闭中返回 `0`），正常完成时通过 `unregisterCancellationAction(key)` 注销；业务可通过 `isShuttingDown()` 感知是否已进入析构关闭阶段。

---

## 优化

### PImpl 隔离 Linux epoll 后端

所有 `<sys/epoll.h>`、`<sys/eventfd.h>`、上下文映射表与内部锁完全收敛在 `src/scheduler/iomanager.cc` 中，公开头文件 `iomanager.h` 保持平台无关且轻量，降低业务编译耦合与 ABI 变更风险。

### 两阶段读写锁查找与单 fd 细粒度锁

- `getOrCreateContext(fd)` 先在 `contextsMutex_` 的 `shared_lock` 下查找，命中直接返回裸指针；仅首次出现的新 fd 才升级为 `unique_lock` 并通过 `try_emplace()` 二次确认创建，热路径避免独占锁竞争。
- 由于 `FdContext` 存放在 `std::unique_ptr` 中且运行期不删除 map 节点，已获取的 `FdContext*` 在 `IOManager` 存活期间稳定有效；不同 fd 的事件修改与就绪处理各自只争用自身的 `FdContext::mutex`，并发度高。

### 边缘触发一次性消费与锁外分发

- 业务 fd 统一采用 `EPOLLET` 边缘触发，每次就绪后在 `FdContext::mutex` 内主动移除就绪方向并 `takeEvent()` 移走 `EventContext`，避免同一事件在未处理完前被其他 worker 重复触发。
- `dispatch()`、`delEvent()` 的 `discarded` 销毁、`unregisterCancellationAction()` 的回调销毁均在**释放内部锁后**执行，既避免“持 fd 锁再去抢 `Scheduler::mutex_`”的锁序反转，也防止回调捕获对象析构重入导致死锁。

### `eventfd` 信号量唤醒与有界 `epoll_wait`

- 内部 `wakeFd_` 使用 `EFD_SEMAPHORE` + 水平触发 `EPOLLIN`：每次 `read()` 只消耗 1 个计数，多个并发 `tickle()`（如 `stop()` 唤醒所有 worker）不会因单次读取被全部吞掉。
- `epoll_wait()` 超时上限为 `MAX_EPOLL_TIMEOUT_MS = 3000ms`，有定时器时精确收敛至 `min(next_timeout, 3000ms)`；新任务、最早定时器变化与停机均通过 `eventfd` 立即打断等待，兼顾低延迟与低空闲功耗。

---

## iomanager的实现细节

### 监听归属与执行归属解耦（`addEvent`）

`EventContext::scheduler` 将“哪个 `IOManager` 负责 epoll 监听”与“事件就绪后由哪个 `Scheduler` 执行”解耦：

| 调用上下文 | 监听方 | 就绪后的执行方 |
| --- | --- | --- |
| 普通线程（无当前 `Scheduler`），传 `callback` | 当前 `IOManager` | 当前 `IOManager` |
| 调度器 A 的线程，传 `callback` | 当前 `IOManager` | 调度器 A |
| 调度器 A 中运行态 `Fiber`，不传 `callback` | 当前 `IOManager` | 调度器 A 恢复原协程 |

> 注意：`EventContext::scheduler` 为非拥有裸指针，若监听方与执行方不是同一个调度器，调用方必须保证目标 `Scheduler` 在事件触发或取消前持续存活。

### `generation` 版本编码与陈旧事件过滤

注册给内核的 `epoll_event::data.u64` 按高低 32 位编码：

```cpp
event.data.u64 = (static_cast<u64>(context.generation) << 32U) |
                 static_cast<u32>(context.fd);
```

当 `updateInterest()` 将 `new_events` 降为 `0`（全部方向均已移除，含 `EBADF` / `ENOENT` 清理分支）或处理失败兜底清空时，调用 `advanceGeneration()` 递增版本并跳过 `0`。`processReadyEvent()` 收到事件后先比对 `context->generation == static_cast<u32>(token >> 32U)`，从而过滤掉上一轮已取消/已消费但仍滞留在 `epoll_wait` 返回数组中的陈旧事件。

### `updateInterest` 状态转换与错误兜底

| 条件 | `epoll_ctl` 操作 | 说明 |
| --- | --- | --- |
| `context.events == 0` 且新增方向 | `EPOLL_CTL_ADD` | 首次加入 epoll |
| `context.events != 0` 且 `new_events == 0` | `EPOLL_CTL_DEL` | 全部移除；遇到 `EBADF`/`ENOENT` 视为已移除并推进 `generation` |
| `context.events != 0` 且 `new_events != 0` | `EPOLL_CTL_MOD` | 仅增减单方向，保留另一方向 |

- **异常事件映射**：收到 `EPOLLERR` 或 `EPOLLHUP` 时，将其映射为当前已注册的 `EPOLLIN` / `EPOLLOUT` 就绪位，确保等待方被唤醒并在实际读写时感知错误或对端关闭。
- **更新剩余方向失败兜底**：在 `processReadyEvent()` 中若 `updateInterest(*context, remaining)` 失败，则直接清空 `context->events`、推进版本并将全部已注册方向一并取出分发，避免另一方向永久悬挂。
- **提前就绪竞态处理**：若 `addEvent()` 刚返回、当前协程还未执行到 `Fiber::YieldToHold(IO)` 时另一 worker 就已触发 `dispatch()`，`dispatch()` 会把该协程投入队列；`Scheduler::fetchTask()` 见到 `EXEC` 状态会通过 `retryPending` 让步重试，待其切出为 `WAITING` 后再 `wake()` / `resume()`，配合 `Fiber` 的 `parked` 同步确保无竞态丢失。

### `delEvent`、`cancelEvent` 与 `cancelAll` 语义区别

| 接口 | 移除内核监听 | 投递原等待方 | 适用场景 |
| --- | --- | --- | --- |
| `delEvent(fd, event)` | 指定方向 | **否**（锁外丢弃） | 放弃等待且无需通知原回调/协程（若为协程需调用方自行管理生命周期） |
| `cancelEvent(fd, event)` | 指定方向 | **是** | 超时或主动中止等待，需要唤醒原协程/回调执行错误处理 |
| `cancelAll(fd)` | 全部方向 | **是** | 关闭 fd 前一次性唤醒该 fd 上所有读写等待方 |

### 显式 `stop()` 与 `~IOManager()` 析构差异

- **构造即启动，caller 延迟参与**：`use_caller = true` 时，构造函数内的 `start()` 只拉起后台 `threads - 1` 条 worker；对于 `IOManager(1, true)`，任务和定时器会在显式调用 `stop()` 恢复 `rootFiber_` 时才开始排空执行。
- **显式 `stop()` 仅做排空**：等待任务队列、活跃任务、待处理 fd 事件和活动定时器全部归零才返回，**不会**强制取消未就绪的 fd 或周期定时器；完成后可再次调用 `start()` 重启。
- **`~IOManager()` 强制清理**：按顺序执行置 `shuttingDown_ = true` → 摘取 `waitCancellations_` → 移出进程级注册表 → 锁外执行全部关闭动作 → `cancelAllTimers()` → `impl_->cancelEvents()` → `Scheduler::stop()` → 关闭 `wakeFd_` 与 `epollFd_`。

### 使用示例

```cpp
#include <droplet/scheduler/iomanager.h>
#include <unistd.h>

#include <chrono>

void example(int nonblock_fd) {
  droplet::IOManager iom(2, false, "io");  // 构造即自动启动 2 个 worker

  // 1. 回调模式：fd 可读时在调度线程执行回调
  iom.addEvent(nonblock_fd, droplet::IOManager::Event::READ, [nonblock_fd] {
    char buf[128];
    const ssize_t n = ::read(nonblock_fd, buf, sizeof(buf));
    (void)n;  // ET 模式下实际业务应循环读写至 EAGAIN
  });

  // 2. 协程模式：不传回调，注册后主动挂起，就绪或取消时原地恢复
  iom.addTask([&iom, nonblock_fd] {
    if (iom.addEvent(nonblock_fd, droplet::IOManager::Event::WRITE) == 0) {
      droplet::Fiber::YieldToHold(droplet::Fiber::WaitReason::IO);
      // 恢复后执行写操作或处理取消状态
    }
  });

  // 3. 定时器：到期自动投递到调度器执行
  auto timer = iom.addTimer(std::chrono::milliseconds(100), [] {
    // 定时任务逻辑
  });

  // 排空全部任务、事件与定时器后退出
  iom.stop();
}
```

---

## 总结

`iomanager` 模块是 `droplet` 基于 Linux `epoll` + `eventfd` 的**事件驱动协程调度层**：

- **高度复用**：多重继承 `Scheduler` 与 `TimerManager`，仅通过 4 个钩子函数即可统一驱动网络 I/O、定时器与协程任务。
- **精细并发**：PImpl 隔离后端、两阶段读写锁索引、单 fd 独立锁、`generation` 版本防陈旧事件、锁外分发与锁外析构回调避免死锁。
- **清晰边界**：监听与执行调度器可分离，`delEvent` 与 `cancelEvent` 语义明确，显式 `stop()` 排空与析构强制清理各司其职，并由 `tests/gtest/test_iomanager.cc` 覆盖核心 I/O、取消、定时器、caller 排空与重启场景。

---

## TODO

- **缩小 `addEvent()` 的全局锁粒度**：当前 `addEvent()` 全程持有 `impl_->mutex_` 直到 `epoll_ctl` 完成，高并发短连接注册场景下不同 fd 的 `addEvent()` 会相互串行化；可将 `shuttingDown_` 与 `FdContext` 的同步细化以释放跨 fd 并发度。
- **按方向独立版本或令牌校验**：目前 `generation` 仅在 fd 全部方向归零（`new_events == 0`）时递增，若 fd 持续保活写监听而反复删/加读监听，无法通过版本区分同一方向的新旧注册。
- **`contexts_` 长期内存回收**：当前 `contexts_` 只增不减，长时间运行且 fd 数值跨度较大的服务可能积累大量空闲 `FdContext`，后续可在安全时机（或结合 fd 关闭钩子与引用计数）回收空闲上下文。
- **析构取消动作的异常隔离**：`~IOManager()` 执行 `waitCancellations_` 回调时未逐个 `try/catch`，若某个关闭动作抛异常会跳过后续的 `cancelAllTimers()` / `cancelEvents()` 并直接触发 `std::terminate()`，建议加上异常保护并记日志。
