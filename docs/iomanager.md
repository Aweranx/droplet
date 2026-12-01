# I/O 协程调度模块 iomanager

## pipeline

`iomanager` 模块在 `Scheduler` 的协程调度能力上叠加 **fd 就绪通知与定时器驱动**：通过多重继承 `Scheduler` 与 `TimerManager`，将 Linux 的 `epoll`、`eventfd` 和协程任务队列连接起来。它负责等待事件，再把回调或协程投递给目标调度器；实际业务逻辑仍由 `Scheduler::run()` 执行。完整主链路如下：

1. **构造与自动启动**：构造 `IOManager(threads, use_caller, name)`。
   - 先由 `Scheduler` 建立线程配置与可选的 caller 调度协程，再创建 `Impl`。
   - 使用 `epoll_create1(EPOLL_CLOEXEC)` 创建 epoll 实例，使用 `eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC | EFD_SEMAPHORE)` 创建唤醒 fd。
   - 将唤醒 fd 以 `EPOLLIN` 注册到 epoll，使用特殊标记 `WAKE_TOKEN` 区分内部唤醒与业务事件。
   - 构造函数主动调用 `start()`，随后把自身加入进程级 IOManager 注册表；业务无需再手动启动。
2. **注册事件（`addEvent()`）**：
   - 校验 `fd >= 0`，且事件只能是单个 `Event::READ` 或 `Event::WRITE`；关闭过程中拒绝新注册。
   - 记录 `Scheduler::GetThis()` 作为事件完成后的目标调度器：传入回调时保存回调，若当前线程没有调度器则回退到本 IOManager；不传回调时保存当前正在执行的 `Fiber::ptr`。
   - 查找或创建 `FdContext`，在该 fd 的互斥锁下拒绝重复注册，通过 `updateInterest()` 更新 epoll，再保存 `EventContext` 并递增 `pendingEventCount_`。
3. **协程挂起与空闲等待**：
   - Fiber 模式下，调用方在注册成功后自行执行 `Fiber::YieldToHold(Fiber::WaitReason::IO)`；`addEvent()` 本身不会挂起协程。
   - 调度线程无任务时切入 `idle_fiber`，执行 IOManager 覆写的 `idle()`；根据 `getNextTimer()` 计算本轮 `epoll_wait()` 的超时时间，最多等待 `3000ms`。
4. **事件收集与任务投递**：
   - `epoll_wait()` 返回后，先通过 `listExpiredCb()` 收集到期定时器回调，并批量 `addTask()` 到当前 IOManager。
   - 随后逐项执行 `processReadyEvent()`：唤醒标记只消费一次 eventfd 计数；业务事件先解码 fd 与 `generation`，校验后取走就绪方向的 `EventContext`，并从监听集合中移除对应方向。
   - 在 fd 锁外递减待处理事件计数，再由 `dispatch()` 将回调或 Fiber 投递到注册时记录的 `Scheduler`。
5. **返回调度循环与收尾**：
   - 每轮处理后，`idle()` 调用 `Fiber::YieldToHold(External)` 切回 `Scheduler::run()`，让新投递的任务有机会执行。
   - 显式 `stop()` 按排空条件等待任务、fd 事件与定时器全部结束；析构则先执行关闭动作、取消剩余定时器和 fd 等待，再调用基类 `stop()` 并关闭内部 fd。

```text
业务线程 / 业务协程
    │ iom.addEvent(fd, READ / WRITE, callback?)
    ▼
FdContext：保存 EventContext{目标 Scheduler*, Fiber / Callback}
    │ updateInterest() -> epoll_ctl(ADD / MOD)
    │ Fiber 模式由调用方 YieldToHold(IO)
    ▼
Scheduler::run() 无任务 -> idle_fiber -> IOManager::idle()
    │ getNextTimer() -> epoll_wait(timeout)
    ├── 定时器到期 -> listExpiredCb() -> 当前 IOManager.addTask(callbacks)
    ├── eventfd 唤醒 -> 消费一个计数
    └── fd 就绪 -> 解码 fd + generation -> 校验 -> 移除就绪方向
                                                     │
                                                     ▼
                                      dispatch(EventContext)（fd 锁外）
                                          ├── Callback -> 目标 Scheduler.addTask(cb)
                                          └── Fiber -> 按需 wake() -> addTask(fiber)
    │
    ▼
YieldToHold(External) -> 返回 run() -> fetchTask() -> resume() 执行业务
```

---

## 架构

模块头文件位于 `include/droplet/scheduler/iomanager.h`，实现集中在 `src/scheduler/iomanager.cc`，测试位于 `tests/gtest/test_iomanager.cc`，按职责划分为四部分：

### IOManager 与调度扩展点

- **调度能力来自 `Scheduler`**：复用线程池、共享任务队列、`addTask()`、协程执行与 caller 模式，不另建一套业务执行循环。
- **时间管理来自 `TimerManager`**：复用 `addTimer()`、`addConditionTimer()`、`cancel()` / `refresh()` / `reset()` 等接口，用最近定时器的剩余时间控制 epoll 等待。
- **覆写四个扩展点**：
  - `tickle()`：向 eventfd 写入计数，唤醒 epoll 等待。
  - `idle()`：等待内核事件、收集定时器回调，再切回调度循环。
  - `canStop()`：在基类任务排空条件上增加“没有待处理 fd 事件、没有活动定时器”。
  - `onTimerInsertedAtFront()`：调用 `tickle()`，通知等待线程重算最近超时。
- **当前上下文查询**：`IOManager::GetThis()` 对 `Scheduler::GetThis()` 做 `dynamic_cast`；当前调度器不是 IOManager 时返回 `nullptr`，并非查询“哪个 IOManager 正在监听某个 fd”。

### FdContext 与 EventContext

每个 fd 对应一个 `FdContext`，读写方向分别持有独立的执行上下文：

```cpp
struct EventContext {
  Scheduler* scheduler{nullptr};
  std::variant<std::monostate, Fiber::ptr, Callback> action;
};

struct FdContext {
  std::mutex mutex;
  EventContext read;
  EventContext write;
  i32 fd{-1};
  u32 events{0U};
  u32 generation{1};
};
```

- `scheduler` 决定事件完成后由哪个调度器执行，`action` 决定执行回调还是恢复协程。
- `events` 是当前注册方向的位掩码；同一 fd 可以同时监听读和写，但同一方向只能有一个等待方。
- `generation` 标记当前监听轮次，用于过滤已失效的旧 epoll 返回项。
- epoll 的 `data.u64` 只保存 fd 与版本号；回调和 Fiber 保存在用户态 `FdContext` 中，不会作为函数对象交给内核。

### Impl 与上下文索引

`IOManager` 使用 `std::unique_ptr<Impl>` 隐藏 Linux 后端与并发状态：

- `epollFd_` / `wakeFd_`：内核事件队列与内部唤醒通道。
- `contexts_`：`std::unordered_map<int, std::unique_ptr<FdContext>>`，按实际使用的 fd 建立上下文，不按最大 fd 值分配连续数组。
- `contextsMutex_`：保护上下文索引的读写锁；每个 `FdContext::mutex` 进一步保护自身读写事件、监听掩码与版本。
- `pendingEventCount_`：内部原子计数，统计尚未取走的事件方向数，而不是 fd 数；一个 fd 同时注册读写时计为 `2`。
- `mutex_`、`shuttingDown_` 与 `waitCancellations_`：协调新事件注册和析构阶段的等待取消动作。

### 进程级注册表与关闭动作

- **跨管理器取消**：所有构造成功的 IOManager 加入进程级注册表。`CancelFdAcrossManagers(fd)` 遍历并取消各管理器上该 fd 的全部事件，`CancelEventAcrossManagers(fd, event)` 只取消指定方向；它们不会关闭 fd 本身。
- **等待取消动作**：`registerCancellationAction(action)` 保存一个析构阶段执行的清理动作并返回 key；等待正常完成后通过 `unregisterCancellationAction(key)` 移除。
- **关闭状态**：`isShuttingDown()` 表示是否已进入析构清理阶段，不等同于基类 `stop()` 的停止标志。显式 `stop()` 不会自动执行这些关闭动作。

---

## 优化

### PImpl 隔离 epoll 后端

epoll 类型、eventfd、上下文容器与内部锁均定义在 `.cc` 文件中，公开头文件仅暴露事件类型和管理接口。业务代码不需要直接依赖 `<sys/epoll.h>`；后续替换内部索引或等待后端时，可以减少对外部调用代码的影响。

### 两阶段查找与按 fd 加锁

`getOrCreateContext()` 先在共享锁下查找，命中即返回；只有未命中时才释放共享锁、获取独占锁并通过 `try_emplace()` 再次确认是否需要创建：

- 已存在的 fd 支持并发查找，不必每次都占用索引的写锁。
- 独占锁内的二次检查处理两个线程同时发现“未命中”的情况，避免重复创建。
- 上下文保存在 `unique_ptr` 中，且当前实现不会在运行中删除 map 节点，返回的裸指针在 IOManager 存活期间保持有效。

不同 fd 的事件处理使用各自的互斥锁；但 `addEvent()` 仍持有 `impl_->mutex_`，并不是所有注册操作都能完全并行。

### 一次性消费与锁外分发

业务 fd 使用 `EPOLLET`，就绪后由 IOManager 主动移除对应方向，再移动其 `EventContext` 并在锁外 `dispatch()`：

- 回调执行前已解除本轮注册，避免同一注册项被反复投递；这是一套用户态的一次性消费逻辑，并未设置 `EPOLLONESHOT`。
- 若另一方向仍在等待，只移除已就绪方向，通过 `EPOLL_CTL_MOD` 保留另一方向。
- 调度器入队发生在 fd 锁外，避免持有事件锁时再进入任务队列锁。
- `delEvent()` 把丢弃的上下文移到锁外局部变量后销毁；`unregisterCancellationAction()` 同样在解锁后销毁回调，降低捕获对象析构时重入造成的死锁风险。

### 单调时钟与有界 epoll 等待

`idle()` 复用 TimerManager 基于 `steady_clock` 的剩余时间计算，将本轮超时设为 `min(next_timeout, 3000ms)`；没有定时器时使用 `3000ms`。新任务、最早定时器插入通知与停机唤醒通过 eventfd 打断等待，避免仅依靠固定周期轮询发现新工作。

---

## iomanager的实现细节

### `addEvent` 的监听归属与执行归属

注册调用所在的线程不一定属于负责监听的 IOManager。`EventContext::scheduler` 把“谁监听”和“谁执行”分开：

| 注册场景 | 监听方 | 完成后的执行方 |
| --- | --- | --- |
| 普通线程，无当前 Scheduler，传入回调 | 被调用的 IOManager | 被调用的 IOManager |
| 调度器 A 的线程，传入回调 | 被调用的 IOManager | 注册时的调度器 A |
| 调度器 A 中的运行协程，不传回调 | 被调用的 IOManager | 调度器 A 恢复原协程 |

无回调模式必须同时具有当前 Scheduler 与处于 `EXEC` 状态的 Fiber；普通线程不能直接使用。注册不代表转移当前执行线程，也不代表自动挂起。

目标调度器以裸指针保存，因此必须保证它在事件完成、取消与分发期间仍然存活且能继续处理任务。IOManager 不接管其他 Scheduler 的生命周期，也不保证恢复到原来的同一条 OS 线程。

### `generation` 与 epoll 数据编码

注册到内核的 token 按高低各 32 位打包：

```cpp
event.data.u64 = (static_cast<u64>(context.generation) << 32U) |
                 static_cast<u32>(context.fd);
```

取回时先从低 32 位查找 `FdContext`，再比较高 32 位版本。全部监听方向移除后，`advanceGeneration()` 推进版本并跳过 `0`；这样旧批次中已经返回、但尚未处理的事件不会命中新一轮注册。

`new_events == 0` 表示不再监听该 fd 的任何方向，**不是检测到了 fd 复用**。版本校验也不等于自动感知所有 `close()` / fd 复用：调用方仍需在关闭前取消旧注册，部分方向单独删除再添加也不会独立推进版本。

### `updateInterest` 与返回值处理

该函数根据本地旧掩码和目标新掩码选择操作：

| 条件 | epoll 操作 |
| --- | --- |
| `context.events == 0`，新增方向 | `EPOLL_CTL_ADD` |
| 旧掩码非零，`new_events == 0` | `EPOLL_CTL_DEL` |
| 旧掩码非零，仍保留监听方向 | `EPOLL_CTL_MOD` |

`epoll_ctl()` 成功返回 `0`，失败返回 `-1`，因此 `if (::epoll_ctl(...))` 进入的是失败分支：

- 删除时若遇到 `EBADF` / `ENOENT`，实现按目标已关闭或注册已不存在处理，清零本地掩码并推进版本，允许上层继续清理等待上下文。
- 其他失败记录错误并返回 `false`，不按成功提交新的本地掩码。
- 正常删除成功也推进版本；添加或修改成功则保存 `context.events = new_events`。

`addEvent()` 成功返回 `0`，参数、状态或重复注册等失败路径返回 `-1`，底层监听更新失败返回 `-2`。相关校验使用断言宏，Debug 下不能把触发断言视为普通的可恢复错误路径。

### 就绪分发、错误事件与提前唤醒

- **错误通知**：`EPOLLERR` / `EPOLLHUP` 会被转换为已注册方向的就绪通知，让等待方恢复后通过实际 `read()` / `write()` 等操作发现 EOF 或错误；IOManager 不替业务完成这些系统调用。
- **监听更新失败兜底**：处理就绪项时，若无法更新剩余监听方向，则清空本地掩码、推进版本，并取出该 fd 上全部已注册方向进行分发，避免等待方一直滞留。
- **事件早于协程挂起**：`addEvent()` 成功后，其他 worker 可能在当前协程 `YieldToHold()` 之前就取得就绪事件。`dispatch()` 会把协程入队；`Scheduler::fetchTask()` 看到 `EXEC` 时通过 `retryPending` 重试，待其切出后再 `wake()` / `resume()`，并由 Fiber 的 `parked` 完成上下文交接同步。
- **唤醒后仍需检查结果**：就绪或取消只表示等待结束，不保证读写成功。非阻塞 I/O 仍需处理 `EAGAIN`、`EINTR`、EOF 与错误，持续监听时需要重新 `addEvent()`；ET 模式下通常应读写到 `EAGAIN`。

### `delEvent` 与 `cancelEvent` 的语义边界

| 接口 | 移除监听 | 投递原等待方 |
| --- | --- | --- |
| `delEvent(fd, event)` | 指定方向 | 否 |
| `cancelEvent(fd, event)` | 指定方向 | 是 |
| `cancelAll(fd)` | 该 fd 的全部方向 | 是 |

这些接口只处理尚在注册表中的等待项，不会撤回已经入队或正在执行的任务。取消也不会自动把 Fiber 置为 `TERM`，或自动向它抛异常；业务需要通过共享的取消状态、错误码或 fd 状态决定恢复后如何退出。若用 `delEvent()` 删除一个协程等待，调用方还需负责该协程的后续调度与生命周期。

### eventfd 唤醒与 `idle` 的让出时机

业务 fd 使用边缘触发，内部 eventfd 则仅注册 `EPOLLIN`，采用水平触发。`EFD_SEMAPHORE` 使一次成功读取只消费一个计数，而非把累计计数全部清空；`stop()` 多次 `tickle()` 可提供多个可消费的唤醒计数，但不保证每个计数由不同 worker 获取。

`processReadyEvent()` 识别 `WAKE_TOKEN` 后只读取计数，不直接取业务任务。真正的任务位于 `Scheduler::tasks_`，所以本轮事件处理后必须 `YieldToHold(External)` 回到 `run()`；若在 `idle()` 中直接再次等待，刚投递的任务就可能得不到及时执行。

### 显式停止、caller 模式与析构清理

- **构造即启动，但 caller 不立即执行调度循环**：`use_caller = true` 时，caller 计入 `threads` 总数；`start()` 只启动其余 worker 并等待注册完成，不阻塞在 caller 的 `run()` 中。只有 caller、没有 worker 的 `IOManager(1, true)`，通常在 `stop()` 恢复 `rootFiber_` 后才开始排空任务和事件。
- **显式 `stop()` 是排空，不是强制取消**：必须同时满足基类停止标志已设置、任务队列为空、活动任务数为零、`pendingEventCount_ == 0`、没有活动定时器。一直不就绪的 fd 或未取消的周期定时器可能使 `stop()` 持续等待。
- **停止线程约束沿用基类**：不能由本调度器的 worker 调用 `stop()` 等待自身；caller 模式必须由构造线程停止。显式停止完成后可以再 `start()`。
- **析构执行主动清理**：先设置 `shuttingDown_` 并取走关闭动作，再从进程注册表移除自身；锁外执行关闭动作、取消剩余定时器、取出并分发剩余 fd 等待，最后 `Scheduler::stop()` 排空并关闭 eventfd / epoll fd。
- **清理不是业务完成保证**：已经入队的定时器回调不会因 `cancelAllTimers()` 被撤回，取消唤醒的业务也必须识别关闭状态并退出。关闭动作应自行处理异常；当前析构实现不会逐个捕获这些动作抛出的异常。

### 使用示例

```cpp
#include <droplet/scheduler/iomanager.h>
#include <unistd.h>

#include <chrono>
#include <stdexcept>

// fd 由外部持有，已设为非阻塞，并保证存活到等待处理结束。
void registerRead(droplet::IOManager& iom, int fd) {
  if (iom.addEvent(fd, droplet::IOManager::Event::READ, [fd] {
        char buffer[128];
        const auto received = ::read(fd, buffer, sizeof(buffer));
        // 按 received 处理数据、EOF 或错误；持续读取时应循环到 EAGAIN。
        (void)received;
      }) != 0) {
    throw std::runtime_error("addEvent failed");
  }
}

void example(int fd) {
  droplet::IOManager iom(2, false, "io");  // 自动启动两个 worker

  // 不传回调：保存当前业务协程，事件完成后恢复它。
  iom.addTask([&iom, fd] {
    if (iom.addEvent(fd, droplet::IOManager::Event::READ) != 0) {
      return;
    }
    droplet::Fiber::YieldToHold(droplet::Fiber::WaitReason::IO);
    // 从这里继续；实际读写前仍需确认是否因取消或关闭而唤醒。
  });

  iom.addTimer(std::chrono::milliseconds(100), [] {
    // 到期后作为普通回调任务在 iom 的调度线程中执行。
  });

  // 本例依赖外部使 fd 就绪；否则应显式协调取消，不能期待 stop 强制终止等待。
  iom.stop();
}
```

`registerRead()` 与示例中的 Fiber 模式是两种独立用法，不应同时为同一 fd 注册相同方向。两者都由调用方负责 fd 的生命周期，IOManager 不会代为关闭业务 fd。

### GoogleTest 覆盖

`tests/gtest/test_iomanager.cc` 使用独立 `TEST(TestIOManager, ...)` 用例，覆盖读事件回调、删除不触发、单事件取消、整 fd 取消、等待协程恢复、一次性定时器、周期定时器自取消、caller 停止排空与停止后重启。

测试通过非阻塞管道制造读就绪，通过 `promise` / `future` 等待完成并设置超时；周期定时器用例通过共享 future 发布句柄，避免回调在局部 `Timer::ptr` 赋值前访问它。

---

## 总结

`iomanager` 模块是连接 **协程调度、fd 就绪与定时器** 的 Linux 事件驱动层：

- **职责分离**：epoll 只报告就绪，`FdContext` 保存等待方，`Scheduler` 负责实际执行；监听方与目标执行调度器可以不同。
- **统一唤醒路径**：fd 就绪、定时器到期和外部任务最终汇入 `addTask()`，由 `idle_fiber` 与 `run()` 协作完成调度。
- **明确的生命周期边界**：事件一次性消费，删除与取消语义不同，显式停止等待排空，析构负责主动清理；业务仍需管理 fd、目标 Scheduler 和取消状态。

---

## TODO

- **细化事件版本粒度**：当前 `generation` 仅在全部方向移除时推进，可评估每方向注册令牌与更明确的 fd 关闭协议，进一步覆盖部分方向删除重注册、fd 快速复用等边界。
- **补充并发与错误路径测试**：增加读写同时注册、错误/挂断、旧版本事件过滤、跨 Scheduler 分发、跨管理器取消、析构关闭动作与注册竞争等覆盖。
- **完善长期资源与关闭边界**：当前上下文 map 保留所有曾注册过的 fd；可评估安全回收方案，并补充关闭动作异常隔离和跨调度器生命周期约束。
