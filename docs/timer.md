# 定时器模块 timer

## pipeline

`timer` 模块提供基于单调时钟（`std::chrono::steady_clock`）的高精度毫秒级定时器管理能力，负责维护有序定时任务并在到期时批量导出回调，交由上层事件循环（如 `IOManager`）驱动执行。完整主链路如下：

1. **添加定时器**：业务通过 `TimerManager::addTimer(interval, callback, recurring)` 或 `addConditionTimer(...)` 注册定时器。
   - 校验回调非空且时间间隔合法（周期定时器必须 `interval > 0`，一次性定时器允许 `interval >= 0`）；`u64` 重载先经 `CheckedDuration()` 检查溢出。
   - 构造 `Timer`（计算到期时间点 `next_ = Clock::now() + interval`），加写锁插入有序集合 `impl_->timers`。
   - 若新节点恰好落在集合头部（`inserted_it == timers.begin()`，即成为最早到期任务），在**释放写锁后**触发虚钩子 `onTimerInsertedAtFront()`，通知上层（如 `IOManager` 唤醒 `epoll_wait` 以缩短等待超时）。
2. **查询最近超时时间**：上层事件循环在阻塞前调用 `getNextTimeout()`（返回 `std::optional<Duration>`）或 `getNextTimer()`（返回 `u64`，无定时器时为 `INVALID64`）。加读锁查看 `timers.begin()`，未到期时按 `std::chrono::ceil<Duration>(next - now)` 向上取整返回，已到期直接返回 `0`。
3. **动态变更**：持有 `Timer::ptr` 的业务可在到期前调用：
   - `cancel()`：从集合摘除并解绑 `manager_`，锁外销毁回调；
   - `refresh()`：按原 `interval_` 从当前时间重新计时；
   - `reset(interval, from_now)`：修改间隔并按 `from_now` 选择从现在或原起点重算到期时间，若重插后位于队首则同样在锁外触发 `onTimerInsertedAtFront()`。
4. **批量摘取到期回调**：事件循环醒来后调用 `listExpiredCb(callbacks)`。
   - 以统一 `now = Clock::now()` 加写锁顺序扫描队首所有 `next_ <= now` 的节点并批量移出；
   - **周期定时器**拷贝回调、更新 `next_ = now + interval_` 并重新插回集合；
   - **一次性定时器**移动回调并置 `manager_ = nullptr`；
   - 释放写锁后将到期回调批量移入调用方的 `callbacks` 容器，由上层在锁外执行或投递到 `Scheduler`。

```text
addTimer / addConditionTimer(interval, cb, recurring)
    │ 参数与溢出校验 ──> 构造 Timer(next_ = steady_clock::now() + interval)
    ▼
写锁插入 impl_->timers（std::set<Timer::ptr, Comparator>）
    │ 若 inserted_it == timers.begin()（成为最早到期项）
    ▼ 锁外调用
onTimerInsertedAtFront()  ──> 上层（如 IOManager）唤醒等待线程重算超时
    │
    ▼ 上层事件循环阻塞前
getNextTimeout() / getNextTimer()（读锁看 begin()，ceil 向上取整）
    │ 等待到期或被唤醒
    ▼
listExpiredCb(callbacks)（写锁批量摘取所有 next_ <= now）
    ├── recurring == true  ──> 拷贝 cb，更新 next_ = now + interval_，重插 timers
    └── recurring == false ──> 移动 cb，置 manager_ = nullptr
    │ 释放写锁
    ▼
callbacks 移交上层在锁外执行 / 投递至 Scheduler
```

---

## 架构

模块头文件位于 `include/droplet/scheduler/timer.h`，实现位于 `src/scheduler/timer.cc`，对外导出 `Timer` 与抽象基类 `TimerManager` 两个类，按职责划分为四部分：

### Timer

- `Timer`（`final`，继承 `std::enable_shared_from_this<Timer>`）代表单个定时任务句柄，构造函数为 `private`，仅允许友元 `TimerManager` 创建。
- 内部持有：`interval_`（间隔）、`next_`（绝对到期时间点）、`callback_`（回调）、`std::atomic<TimerManager*> manager_`（所属管理器指针）以及 `recurring_`（是否周期触发）。
- 对外提供 `cancel()`、`refresh()`、`reset(interval, from_now)`（支持 `Duration` 与 `u64` 重载），所有操作均通过原子加载 `manager_` 转发回 `TimerManager` 统一在锁内完成。

### TimerManager 与 Impl

- `TimerManager`（继承 `Noncopyable`）是定时器的核心管理基类，采用 PImpl 将内部状态收敛在 `TimerManager::Impl` 中：
  ```cpp
  struct TimerManager::Impl {
    mutable std::shared_mutex mutex;
    std::set<Timer::ptr, Timer::Comparator> timers;
  };
  ```
- 提供定时器增删改查（`addTimer` / `addConditionTimer` / `cancel` / `refresh` / `reset` / `cancelAllTimers`）以及供事件循环对接的查询与消费接口（`getNextTimeout` / `getNextTimer` / `listExpiredCb` / `hasTimer`）。

### 排序规则与数据结构

- 底层采用 `std::set<Timer::ptr, Timer::Comparator>`（红黑树）按到期时间升序维护全部活跃定时器：
  - 获取最早到期时间（`begin()`）：$O(1)$；
  - 插入、取消、刷新、重置：$O(\log N)$；
  - 批量摘取 $k$ 个到期定时器：$O(k + \log N)$（顺序遍历队首前缀后区间 `erase`）。

### 条件定时器与上层集成钩子

- **条件定时器（`addConditionTimer`）**：接收一个 `std::weak_ptr<void> condition`，通过外层 lambda 包装在触发时执行 `if (auto c = condition.lock()) { callback(); }`。当依赖对象（如连接、会话）已销毁时自动跳过回调，避免悬空指针访问，且 `lock()` 得到的临时 `shared_ptr` 还能保证回调执行期间对象存活。
- **纯虚通知钩子（`protected: virtual void onTimerInsertedAtFront() = 0`）**：`TimerManager` 本身不绑定线程或 `epoll`，仅在最早到期时间提前时回调该钩子；上层子类（如 `IOManager`）继承 `TimerManager` 并将其实现为 `tickle()`，即可无缝融入事件循环。

---

## 优化

### 单调时钟 `steady_clock` 免时钟回拨

不同于旧式基于系统墙上时间（`gettimeofday` / `system_clock`）的定时器需要手写“时钟回拨检测（`detectClockRollover`）”来防止 NTP 校时或人工改时间导致定时器失效，`droplet::Timer` 直接采用 `std::chrono::steady_clock`：

- 时间单调递增，不受系统时间跳变影响；
- 无需额外维护上次检查时间戳与回拨全量触发逻辑，实现更简洁且行为确定。

### PImpl 隐藏容器与锁实现

`TimerManager` 通过 `std::unique_ptr<Impl>` 将 `std::shared_mutex`、`std::set` 与 `Timer::Comparator` 完全隐藏在 `timer.cc` 中：

- 头文件只依赖标准库轻量类型，降低编译耦合、保持动态库 ABI 稳定；
- 后续若将底层数据结构从 `std::set` 切换为最小堆或时间轮，对外头文件无需任何改动。

### 锁外析构回调与锁外通知防死锁

在定时器模块中，用户回调（`std::function<void()>`）捕获的闭包对象在析构或执行时，极易再次访问 `TimerManager`（例如对象析构时顺带取消另一个定时器）。模块在多处严格执行**“锁内移出、锁外析构/回调”**：

- **`cancel()`**：将 `timer->callback_` `std::move` 到锁外局部变量 `discarded_callback`，离开临界区释放 `impl_->mutex` 后再析构回调。
- **`cancelAllTimers()`**：将所有待清空定时器的回调收集到锁外局部 `std::vector<Callback> discarded_callbacks` 中，解锁后再统一销毁。
- **`addTimer()` / `reset()`**：在写锁内仅计算布尔标记 `inserted_at_front`，释放锁后再调用虚函数 `onTimerInsertedAtFront()`，防止子类钩子内重入 `TimerManager` 死锁。
- **`listExpiredCb()`**：锁内仅做回调提取与周期重插，释放锁后再交付调用方执行。

### 读写分离锁与 `ceil` 向上取整防忙等

- **读写分离**：`getNextTimeout()`、`getNextTimer()`、`hasTimer()` 仅加 `std::shared_lock`，支持多线程并发查询最近超时时间；仅修改集合时加 `std::unique_lock`。
- **向上取整防忙等**：`getNextTimeout()` 使用 `std::chrono::ceil<Duration>(next - now)` 而非默认的向零截断 `duration_cast`。如果距离到期还剩 `0.3 ms`，截断成 `0 ms` 会让上层 `epoll_wait(0)` 反复立即返回、空转消耗 CPU；向上取整为 `1 ms` 彻底避免了毫秒边界的忙等抖动。

---

## timer的实现细节

### `Comparator` 严格弱序与同刻去重避免

`std::set` 要求比较器满足严格弱序，且等价元素会被去重。若只比较 `lhs->next_ < rhs->next_`，同一毫秒到期的两个不同定时器会被视为等价导致第二个插入失败。`Timer::Comparator` 在 `next_` 相等时进一步按原始指针地址 `lhs.get() < rhs.get()` 排序：

```cpp
if (lhs->next_ != rhs->next_) {
  return lhs->next_ < rhs->next_;
}
return lhs.get() < rhs.get();
```

同时对自比较（`lhs == rhs`）与空指针做了防御处理，保证所有不同 `Timer` 实例都能共存且可精确 `find()`。

### 零间隔校验与溢出检查

- **参数约束**：`addTimer()` 与 `reset()` 均通过断言检查：
  - 一次性定时器允许 `interval == 0ms`（用于“尽快在下一轮事件循环触发”）；
  - 周期定时器强制 `interval > 0ms`，防止 `0ms` 周期定时器导致 `listExpiredCb()` 与事件循环无限空转；
  - 回调函数禁止为空。
- **整数溢出保护**：`u64 milliseconds` 重载统一经 `CheckedDuration()` 校验不超过 `std::chrono::milliseconds::rep`（有符号 64 位整数）上限，超界抛出 `std::overflow_error`。

### `listExpiredCb` 的批量摘取与周期重排

- 函数开头只采集一次 `const Clock::time_point now = Clock::now()`，保证本批次所有定时器的到期判断与周期重算基准一致。
- 扫描队首前缀并先拷贝到期句柄到局部 `std::vector<Timer::ptr> expired`，再一次性 `impl_->timers.erase(begin, end)` 区间删除，最后遍历 `expired`：
  - 周期定时器：拷贝 `callback_`（保留供下次触发），将 `next_` 设为 `now + interval_` 后重插回 `set`（注意是以本次触发的 `now` 为基准，而非累加旧 `next_`，避免进程卡顿后发生“补触发风暴”）；
  - 一次性定时器：`std::move` 走 `callback_` 并置 `timer->manager_ = nullptr`。

### `refresh` 与 `reset(from_now)` 语义差异

- **`refresh()`**：保持 `interval_` 不变，将 `next_` 推后到 `Clock::now() + interval_`（只可能延后、不会早于原队首，因此无需调用 `onTimerInsertedAtFront()`）。
- **`reset(interval, from_now)`**：
  - `from_now == true`：以 `Clock::now()` 为起点重算 `next_ = now + interval`；
  - `from_now == false`：反推出原起点 `start = timer->next_ - timer->interval_`，重算 `next_ = start + interval`（若新间隔更短，可能立刻提前甚至成为队首）。
  - 两种模式修改 `next_` 前都必须先 `erase(it)` 再 `insert(timer)`，严禁在 `std::set` 内原地修改排序键破坏红黑树不变式；重插后若落在 `begin()` 则在锁外触发 `onTimerInsertedAtFront()`。

### `TimerManager` 析构与 `manager_` 解绑

- `TimerManager::~TimerManager()` 调用 `cancelAllTimers()`，将集合内所有定时器的 `manager_` 原子置为 `nullptr` 并清空集合；后续即使外部仍持有旧 `Timer::ptr` 并调用 `cancel()`/`refresh()`/`reset()`，也会因 `manager_.load() == nullptr` 直接安全返回 `false`。
- 在 `TimerManager::cancel()` / `refresh()` / `reset()` 内部，加写锁后还会二次校验 `timer->manager_ == this && timer->callback_` 及 `timers.find(timer) != end()`，避免并发取消或已触发定时器产生重复操作。

### 使用示例

```cpp
#include <droplet/scheduler/timer.h>
#include <memory>
#include <vector>

class SimpleTimerManager final : public droplet::TimerManager {
 protected:
  void onTimerInsertedAtFront() override {
    // 实际场景中此处唤醒阻塞在 epoll_wait / condition_variable 的线程
  }
};

void example() {
  SimpleTimerManager manager;

  // 1. 一次性定时器（支持 chrono 字面量与毫秒整数）
  auto once = manager.addTimer(std::chrono::milliseconds(100), [] {
    // 到期执行
  });

  // 2. 周期定时器 + 刷新/重置/取消
  auto tick = manager.addTimer(50, [] { /* 每 50ms 触发 */ }, true);
  tick->refresh();
  tick->reset(std::chrono::milliseconds(200), true);
  tick->cancel();

  // 3. 条件定时器（依赖对象销毁后自动跳过执行）
  auto session = std::make_shared<int>(42);
  manager.addConditionTimer(100, [] { /* session 存活时才执行 */ },
                            std::weak_ptr<void>(session));

  // 4. 事件循环查询等待时间并消费到期回调
  if (auto timeout = manager.getNextTimeout()) {
    // 等待 *timeout ...
  }
  std::vector<droplet::TimerManager::Callback> expired;
  manager.listExpiredCb(expired);
  for (auto& cb : expired) {
    cb();
  }
}
```

---

## 总结

`timer` 模块是一个**基于 `steady_clock` + 有序集合 + PImpl** 的线程安全毫秒级定时器组件：

- **准确可靠**：单调时钟天然免疫系统时间跳变，`ceil` 向上取整避免毫秒级忙等，严格弱序比较器支持同刻多定时器共存。
- **并发与异常安全**：`shared_mutex` 读写分离，全面贯彻锁外析构回调与锁外通知钩子，彻底杜绝回调重入死锁。
- **低耦合易集成**：通过单一纯虚函数 `onTimerInsertedAtFront()` 与上层 `IOManager` 解耦，同时提供条件定时器与丰富的 `cancel` / `refresh` / `reset` 控制能力。

---

## TODO

- **周期条件定时器自动自清理**：当前 `addConditionTimer(..., recurring = true)` 在 `condition` 过期后仍会按周期继续被重插和空跑；可在包装回调中检测到 `condition.expired()` 时自动取消自身，避免僵尸周期定时器长期滞留。
- **`Timer` 回调方法与 `~TimerManager()` 的跨线程析构安全**：当前 `Timer::cancel()` / `refresh()` / `reset()` 先读取裸指针 `manager_.load()` 再调用成员函数，依赖调用方保证 `TimerManager` 生命周期长于并发操作；后续可考虑在 `TimerManager::Impl` 外包 `std::shared_ptr` 并在 `Timer` 中持 `std::weak_ptr<Impl>` 彻底消除悬空指针窗口。
- **大规模场景数据结构演进**：当前 `std::set` 在十万级以上并发定时器场景存在红黑树节点堆分配与缓存不友好问题，后续如有高密定时需求可评估最小堆或分层时间轮（Timing Wheel）替换 `Impl` 内部实现。
