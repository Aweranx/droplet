# 协程调度模块 scheduler

## pipeline

`scheduler` 模块实现了基于 `droplet::Fiber` 的 **M:N 协作式协程调度器**，负责把用户提交的协程（`Fiber::ptr`）和普通回调（`Callback`）复用到一组 OS 线程（后台 worker 线程 + 可选的 caller 线程）上执行。完整主链路如下：

1. **构造与线程归属**：构造 `Scheduler(thread_count, use_caller, name)`。
   - 若 `use_caller == true`：将调用方线程计入总线程数（后台 worker 数减 1），记录 `rootThreadId_`，创建承载调度循环的 `rootFiber_`（入口为 `run()`），并立即将调用方线程的 TLS 变量 `t_scheduler = this`、`t_schedulerFiber = rootFiber_.get()`。
   - 若 `use_caller == false`：不触碰调用方线程的 TLS，后台将启动全部 `thread_count` 条 worker 线程。
2. **启动与握手（`start()`）**：
   - 在 `mutex_` 下校验幂等、按需 `reset` 已结束的 `rootFiber_`，置位 `stopping_ = false`、`autoStop_ = false`、`started_ = true`。
   - 创建 `threadCount_` 条后台 worker 线程；每条 worker 线程在入口 lambda 中先设置线程名、加锁注册 `GetThreadId()` 到 `threadIds_`，再触发局部 `std::latch::count_down()`，随后进入 `run()` 主循环。
   - `start()` 释放 `mutex_` 后调用 `ready_latch.wait()`，确保所有后台 worker 完成线程 ID 注册后才返回。
3. **任务投递（`addTask()`）**：
   - 支持单任务（`Fiber::ptr` 或任意可调用对象 + 可选 `thread_id`）及迭代器区间批量投递。
   - 加锁校验任务有效后追加到 `tasks_` 队尾，并在原先队列为空或存在空闲线程时在锁外调用 `tickle()` 唤醒阻塞线程。
4. **调度主循环（`run()`）**：
   - 保存旧 TLS 并设置 `t_scheduler = this`、`t_schedulerFiber = Fiber::Current()`（worker 线程为 `nullptr`，caller 线程为 `rootFiber_.get()`），构造线程局部 `idle_fiber` 与复用槽 `callback_fiber`。
   - 循环调用 `fetchTask(thread_id)` 取任务：
     - **未取到任务**：若满足 `canStop()` 则跳出循环；若 `retryPending` 为真则 `std::this_thread::yield()` 重试；否则递增 `idleThreadCount_` 并 `resume()` `idle_fiber` 阻塞等待新任务或停止信号，醒来后递减计数；若 `idle_fiber` 变为 `TERM` 或 `EXCEPT` 则退出主循环。
     - **取到任务**（此时 `activeThreadCount_` 已递增）：`Fiber` 任务直接使用，`Callback` 任务优先复用 `TERM`/`EXCEPT` 状态的 `callback_fiber`（`reset()`），否则新建协程。调用 `running_fiber->resume()` 执行业务代码，依据返回的 `suspend_state` 分流：
       - `READY`：重新 `addTask(running_fiber)` 排回队尾（若为回调任务则释放 `callback_fiber` 槽位）；
       - `WAITING`：调度器不再管，交由外部事件源或显式 `addTask()` 后续唤醒（同样释放 `callback_fiber` 槽位）；
       - `EXCEPT`：经 `reportFiberFailure()` 记录 `ERROR` 日志，不中断调度线程；
       - `TERM`：自然结束（回调任务保留在 `callback_fiber` 中供下轮 `reset()` 复用）。
     - 最后调用 `taskFinished()` 加锁递减 `activeThreadCount_` 并 `condition_.notify_all()`。
5. **优雅停机（`stop()`）**：
   - 置位 `autoStop_ = true`、`stopping_ = true`，调用 `condition_.notify_all()` 并按线程总数循环调用 `tickle()`。
   - 若存在 `rootFiber_` 且尚未满足 `canStop()`，在 caller 线程中 `resume()` `rootFiber_` 参与把剩余任务排空。
   - 依次 `join()` 所有后台 worker 线程，重置 `started_ = false` 与 `threadIds_`（保留 `rootThreadId_`），支持后续再次 `start()`。

```text
addTask(fiber / cb, thread_id)                调度线程 run() 主循环（worker 原生栈 / caller rootFiber_）
    │ 加锁入队 tasks_                                     │
    │ 若原队空或有 idle 线程 ──> tickle()                 ▼
    ▼                                          fetchTask(thread_id)
tasks_（共享任务队列）────────────────────────▶ • 亲和性不符 ──> tickleOthers = true
                                               • EXEC / wake 失败 ──> retryPending = true
                                               • WAITING ──> wake() 转 READY
                                               • 成功取出 ──> ++activeThreadCount_
                                                     │
                ┌────────────────────────────────────┴────────────────────────────────────┐
                │ 取到任务                                                                 │ 未取到任务
                ▼                                                                         ▼
   Callback 优先复用 callback_fiber                                                canStop() ? ──是──▶ 退出 run()
   running_fiber->resume()                                                         retryPending ? ──是──▶ thread::yield()
                │                                                                         │ 否
   ┌────────────┼────────────┬──────────────┐                                             ▼
   ▼            ▼            ▼              ▼                                 ++idleThreadCount_
 READY       WAITING       EXCEPT          TERM                               idle_fiber->resume()
   │            │            │              │                                 (condition_.wait 阻塞等待)
 重新入队    交给外部唤醒   记录错误日志    正常结束                             --idleThreadCount_
 (释放槽位)   (释放槽位)    (不崩线程)    (可复用槽位)                           TERM/EXCEPT ? ──是──▶ 退出 run()
   └────────────┴────────────┴──────────────┘
                │
                ▼
     taskFinished()（--activeThreadCount_ + notify_all）
```

---

## 架构

模块头文件位于 `include/droplet/scheduler/scheduler.h`，实现集中在 `src/scheduler/scheduler.cc`，对外导出 `Scheduler` 与 `SchedulerSwitcher` 两个类，按职责划分为四部分：

### Task 与统一任务队列

- **统一任务载体 `Task`**：通过 `Work = std::variant<std::monostate, Fiber::ptr, Callback>` 消除协程与函数指针的双字段冗余，携带 `ThreadId threadId{ANYTHREAD}`（`ANYTHREAD = 0` 表示任意线程可执行，非零值表示绑定指定线程）。
- **编译期约束构造**：`MakeTask` 对 `Fiber::ptr` 与任意满足 `std::invocable<std::decay_t<Callable>&> && std::constructible_from<Callback, Callable>` 的可调用对象分别重载，配合 `Task::valid()` 过滤空协程与空回调。
- **取任务结果 `FetchResult`**：打包取出的 `task` 与两个并发协调标志：`tickleOthers`（队中存在绑定其他线程的任务，需唤醒其他线程）和 `retryPending`（队中存在暂时不可取的 `EXEC` 或 `wake()` 竞争失败协程，需让步重试而非直接休眠）。

### 双模式线程模型（`use_caller`）与 TLS 上下文

模块通过两个线程局部变量维护调度归属：
- `thread_local Scheduler* t_scheduler`（`Scheduler::GetThis()`）：当前线程归属的调度器。
- `thread_local Fiber* t_schedulerFiber`（`Scheduler::GetMainFiber()`）：当前线程上运行 `Scheduler::run()` 调度循环的协程。

两者在 Caller 线程与 Worker 线程上的行为差异如下：

| 对比维度 | Caller 线程（`use_caller = true`） | Worker 线程（`start()` 创建） |
| --- | --- | --- |
| 运行载体 | 独立协程 `rootFiber_`（原生栈留给外部调用方） | 线程原生栈直接执行 `run()` |
| `t_scheduler` 生命周期 | 构造 `Scheduler` 时绑定为 `this`，直到 `~Scheduler()` 才清空 | 进入 `run()` 时设为 `this`，退出 `run()` 时还原 |
| `t_schedulerFiber` 取值 | `rootFiber_.get()`（非空） | `nullptr`（进入 `run()` 时 `Fiber::Current() == nullptr`） |
| 同线程并发实例上限 | 同一时刻最多 **1 个**（重复构造抛 `std::logic_error`） | `use_caller = false` 时主线程可同时持有 **任意多个** 后台调度器 |

### 调度主循环与内置协程角色

每条运行 `run()` 的调度线程内部存在三类协程角色：

- **`rootFiber_`**（仅 Caller 线程）：承载 `run()` 循环本身；`stop()` 时在 caller 线程原生栈上被 `resume()` 参与排空任务，重启 `start()` 时若处于 `TERM`/`EXCEPT` 会自动 `reset()`。
- **`idle_fiber`**（每条调度线程各 1 个）：无任务时切入执行 `idle()`；做成协程而非普通函数，是为了让派生类（如 `IOManager`）在覆写 `idle()` 为 `epoll_wait` 时，能够通过 `Fiber::YieldToHold()` 与 `run()` 协作切换。
- **`callback_fiber`**（每条调度线程本地槽位）：专用于承载 `Callback` 任务；结束后复用，若任务中途挂起则立即 `reset()` 释放槽位所有权。

### 扩展点与跨调度器切换

- **模板方法钩子（`protected virtual`）**：
  - `tickle()`：唤醒空闲线程（基类为 `condition_.notify_all()`，子类可改为写 `eventfd`/管道）。
  - `idle()`：无任务时的阻塞逻辑（基类在 `condition_.wait()` 上等待本线程可执行任务或停机条件，醒来后若未停止则 `Fiber::YieldToHold(External)` 切回 `run()`）。
  - `canStop()`：停机判定（基类检查 `canStopNoLock()`，子类可叠加待处理 IO 事件与定时器条件）。
- **协程迁移接口**：
  - `Scheduler::switchTo(ThreadId thread_id = ANYTHREAD)`：把当前正在执行的协程迁移到目标调度器（或目标线程）继续执行。
  - `SchedulerSwitcher`（`final : public Noncopyable`）：`switchTo()` 的 RAII 封装，构造时记录原调度器 `caller_` 并切到目标调度器，析构时自动切回 `caller_`。

---

## 优化

### C++20 `std::latch` 解耦启动握手

`start()` 在栈上构造局部 `std::latch ready_latch(static_cast<std::ptrdiff_t>(threadCount_))` 协调后台 worker 启动：

- **职责解耦**：`condition_` 只负责任务调度与停机，不再与启动注册混用，避免 `tickle()` / `taskFinished()` 与启动等待互相干扰。
- **注册前移**：worker 线程的 `threadIds_.push_back(GetThreadId())` 与 `ready_latch.count_down()` 放在线程入口 lambda（`run()` 之前），使 `run()` 对 worker 和 caller 完全统一，不再需要 `m_registeredWorkers` 计数器。
- **锁外等待防死锁**：`start()` 通过独立 `{ ... }` 作用域先释放 `mutex_`，再调用 `ready_latch.wait()`，避免持锁阻塞导致 worker 注册时抢锁死锁。

### `callback_fiber` 线程局部复用

对普通回调任务，调度线程在 `callback_fiber` 处于 `TERM` 或 `EXCEPT` 时直接调用 `callback_fiber->reset(std::move(*callback))` 复用已有 `Fiber` 对象与协程 ID；仅当回调中途挂起（返回 `READY` 或 `WAITING`）时才调用 `callback_fiber.reset()` 交出所有权，避免重复构造协程对象的同时防止下轮循环覆写挂起中的协程。

### 按需唤醒与精准让步

- **按需 `tickle()`**：`scheduleNoLock()` 仅在入队前 `tasks_.empty() || hasIdleThreads()` 时返回 `need_tickle = true`，并在释放 `mutex_` 后才调用 `tickle()`，减少高频投递下的无效唤醒与锁竞争。
- **`tickleOthers` 与 `retryPending`**：
  - 当扫描到绑定其他线程的任务时标记 `tickleOthers = true`，由 `run()` 唤醒目标线程来领走；
  - 当遇到 `EXEC`（例如刚被 `switchTo()` 入队但原线程尚未切出）或 `wake()` 竞争失败的协程时，标记 `retryPending = true`，本线程只做 `std::this_thread::yield()` 短暂让步并立刻重试，避免盲目陷入 `idle()` 睡眠导致任务延迟或遗漏。

### 基于 `suspend_state` 的无竞态状态分流

`run()` 直接接收 `suspend_state = running_fiber->resume()` 作为本次执行结束的状态判断依据（仅在 `resume()` 抛异常时回退读取 `running_fiber->getState()`）。由于协程在 `WAITING` 切出后可能瞬间被其他线程 `wake()` 改为 `READY`，直接使用 `resume()` 返回的 `suspend_state` 彻底避免了切回后重读 `getState()` 导致的竞态误判。

---

## scheduler的实现细节

### `fetchTask` 的任务筛选与状态协调

`fetchTask(current_thread)` 在持有 `mutex_` 时线性扫描 `tasks_`，按以下顺序处理每个节点：

1. 无效任务（`!it->valid()`）或已终止协程（`TERM` / `EXCEPT`）：直接从队列移除。
2. 线程亲和性不匹配（`it->threadId != ANYTHREAD && it->threadId != current_thread`）：保留任务并置 `result.tickleOthers = true`。
3. 协程仍在执行（`EXEC`）：保留任务并置 `result.retryPending = true`。
4. 协程处于挂起态（`WAITING`）：主动调用 `(*scheduled_fiber)->wake()` 将其原子转为 `READY`；若竞争失败则置 `result.retryPending = true`。
5. 命中可执行任务（`Callback`，或 `INIT`/`READY` 态 `Fiber`）：移出队列并原子递增 `activeThreadCount_` 后返回。

### 优雅停机（`stop()`）与可重启能力

- **调用线程校验**：禁止当前调度器的 worker 线程调用 `stop()`（否则会 `join` 自己死锁）；`use_caller = true` 时必须由构造线程（`rootThreadId_`）调用 `stop()`，违者抛 `std::logic_error`。
- **排空四条件（`canStopNoLock()`）**：同时满足 `autoStop_ == true`、`stopping_ == true`、`tasks_.empty()`、`activeThreadCount_ == 0` 才允许退出。
  - 在 `stop()` 期间仍允许 `READY` 协程重新入队并跑完；每个任务结束调用 `taskFinished()` 递减 `activeThreadCount_` 并 `condition_.notify_all()`，确保等待排空的空闲线程能及时感知归零。
- **可重启设计**：`stop()` 在 `join()` 全部后台线程后重置 `started_ = false`，清空 worker 的 `threadIds_`（`useCaller_ == true` 时保留 `rootThreadId_`）；再次调用 `start()` 时会自动 `reset()` 已结束的 `rootFiber_` 并重新拉起 worker 线程。

### 异常隔离与故障恢复

- **`start()` 创建线程异常回滚**：若 `threads_.emplace_back` 中途抛异常，`catch (...)` 会清空队列、置停机标志、解锁并 `notify_all()`，随后将已启动的线程全部 `join()` 完毕后再重抛异常——既不泄漏线程，也保证栈上的 `ready_latch` 不会在后台线程访问前提前析构。
- **业务协程异常隔离**：`run()` 捕获 `resume()` 异常，并对 `EXCEPT` 状态的业务协程与 `rootFiber_` 统一调用 `reportFiberFailure()`（通过 `rethrowIfFailed()` 经 `"system"` 日志器输出 `ERROR` 日志），单个回调抛异常不会影响调度线程继续排空后续任务。
- **析构兜底**：`~Scheduler()` 调用 `stop()` 并对未知异常 `std::terminate()`，随后若 `t_scheduler == this` 则清空 `t_scheduler` 与 `t_schedulerFiber`。

### `switchTo` 与 `SchedulerSwitcher` 的安全迁移机制

- **同位置零开销短路**：若 `GetThis() == this` 且目标为 `ANYTHREAD` 或等于当前线程 ID，`switchTo()` 直接返回。
- **先入队再挂起为何安全**：`switchTo()` 先调用 `addTask(current, thread_id)` 再调用 `Fiber::YieldToHold(External)`。即使目标线程抢在原线程切出前就扫到了该任务，`fetchTask()` 看到 `EXEC` 会通过 `retryPending` 让步等待；待原线程切出进入 `WAITING` 后，目标线程通过 `wake()` + `Fiber` 内部的 `parked` 同步安全接管并恢复执行。
- **`SchedulerSwitcher` 用法技巧**：支持传入 `target` 在构造时直接切换并在析构时切回 `caller_`；也可无参构造（`target = nullptr`）仅记录 `caller_`，在作用域内自由手动 `switchTo()`，离开作用域时自动切回原调度器（析构函数 `noexcept`，异常仅记日志不外泄）。

### 使用示例

```cpp
#include <droplet/scheduler/scheduler.h>
#include <droplet/utils/thread_utils.h>

// 1. 仅使用 caller 线程（threads = 1, use_caller = true）
droplet::Scheduler caller_sched(1, true, "caller");
caller_sched.start();
caller_sched.addTask([] {
  droplet::Fiber::YieldToReady();  // 主动让出，调度器自动重新入队
});
caller_sched.stop();  // caller 线程通过 rootFiber_ 排空任务

// 2. 多后台调度器配合 SchedulerSwitcher 临时切换并自动切回
droplet::Scheduler io_sched(2, false, "io");
droplet::Scheduler cpu_sched(2, false, "cpu");
io_sched.start();
cpu_sched.start();

io_sched.addTask([&cpu_sched] {
  {
    droplet::SchedulerSwitcher switcher(&cpu_sched);
    // 此处已运行在 cpu_sched 的 worker 线程上
  }  // 离开作用域自动切回 io_sched
});

io_sched.stop();
cpu_sched.stop();
```

---

## 总结

`scheduler` 模块是一个基于 `droplet::Fiber` 与 C++20/23 特性构建的 **M:N 协作式协程调度器**：

- **简洁统一的模型**：用 `std::variant` 统一封装协程与回调，支持 `use_caller` 双模式、线程亲和性、批量投递、可重启以及基于 `switchTo()` / `SchedulerSwitcher` 的跨调度器无缝迁移。
- **稳健的并发设计**：借助 `std::latch` 分离启动握手，配合 `suspend_state`、`retryPending`、`tickleOthers` 与 `activeThreadCount_` 严格处理跨线程迁移和优雅排空中的竞态窗口。
- **清晰的可扩展边界**：通过 `tickle()` / `idle()` / `canStop()` 三个虚函数与上层 `IOManager` 解耦，基类专注纯协程调度。

---

## TODO

- **保持重入队时的线程亲和性**：当前 `run()` 在业务协程返回 `State::READY` 时调用 `addTask(running_fiber)` 未透传原任务的 `fetched.task.threadId`，若绑核任务主动 `YieldToReady()` 会丢失亲和性，建议改为 `addTask(running_fiber, fetched.task.threadId)`。
- **与上层 `IOManager` / `hook` 对齐新版接口**：当前仓库中的 `iomanager*.cc` 与 `hook.cc` 仍引用旧版 `Scheduler` / `Fiber` 接口（如 `schedule`、`yield_to_hold`），后续需统一迁移至新版 `addTask` / `YieldToHold` / `canStop`。
- **高并发队列锁竞争优化**：当前所有 worker 共享单一 `mutex_ + std::list<Task>`，高吞吐短任务场景下易成为锁热点，后续可演进为每线程本地队列 + Work-Stealing 架构。
- **细化 `tickle()` 唤醒粒度**：基类 `tickle()` 当前使用 `condition_.notify_all()`，多核高并发下可能产生惊群，后续可评估在单任务入队且无亲和性冲突时改为 `notify_one()`（`stop()` 仍保留 `notify_all()`）。
