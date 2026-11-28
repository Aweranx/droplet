# 协程模块 fiber

## pipeline

`fiber` 模块实现了基于 Boost.Context 的**非对称有栈协程**（Asymmetric Stackful Coroutine），调用方通过 `resume()` 切入协程，协程主动让出或执行完毕后固定切回最近一次调用它的 `caller`。完整主链路如下：

1. **创建与初始化**：通过 `std::make_shared<Fiber>(callback, options)` 构造协程。构造函数分配全局递增 ID（从 `1` 开始），通过 `ValidateStackSize()` 校验栈大小，随后调用 `initializeContext()` 按 `options.guardPage` 选择带保护页或普通定长栈创建 `boost::context::fiber`，初始化状态为 `INIT`、`parked = true`。
2. **恢复执行（`resume()`）**：
   - 状态校验与原子流转：若当前为 `INIT` 先 CAS 为 `READY`，再将 `READY` CAS 为 `EXEC`（若处于 `WAITING` 等其他状态或发生并发 `resume`，直接抛出 `std::logic_error`）。
   - 交接同步：等待 `impl_->parked == true`（确保上一次切出已完整写回 `impl_->context`），随后置 `parked = false`。
   - 上下文切换：构造栈上 RAII 守卫 `CurrentFiberGuard` 将 `g_currentFiber` 设为 `this`，执行 `impl_->context = std::move(impl_->context).resume()` 切入协程栈。
3. **协程运行与切出**：
   - 首次进入入口 lambda 时保存调用方句柄 `impl_->caller = std::move(caller)`，随后调用 `run()` 执行用户回调。
   - **路径 A（主动让出）**：协程内调用 `Fiber::YieldToReady()`（目标 `READY`，`WaitReason::None`）或 `Fiber::YieldToHold(reason)`（目标 `WAITING`，必须提供非 `None` 原因）。`yield()` 先记录 `waitReason`、将 `state` 从 `EXEC` CAS 为目标状态并写入 `suspendState`，再执行 `impl_->caller = std::move(impl_->caller).resume()` 切回调用方。
   - **路径 B（执行结束或抛异常）**：`run()` 正常结束时置状态为 `TERM`，捕获用户异常时存入 `std::exception_ptr` 并置状态为 `EXCEPT`（Boost 内部 `forced_unwind` 除外，必须原样重抛），清空 `callback` 后入口函数 `return std::move(impl_->caller)` 切回调用方并由 Boost 清理控制结构。
4. **调用方返回与唤醒**：
   - `resume()` 恢复后，`CurrentFiberGuard` 析构还原 `g_currentFiber`；读取 `suspendState`，随后置 `parked = true` 并调用 `parked.notify_all()`，向调用方返回本次挂起/终止状态。
   - 处于 `WAITING` 的协程必须先由外部事件源调用 `wake()`（多线程竞争 CAS，仅一次成功将 `WAITING -> READY`）后，才能再次被 `resume()`。
5. **复用（`reset()`）**：协程处于 `TERM` 或 `EXCEPT` 且非当前运行协程时，可调用 `reset(new_callback)` 保留原 ID、清空异常和等待原因，重新初始化上下文回到 `INIT`。

```text
Fiber(cb, options)  [INIT, parked=true]
    │
    ▼  caller 调用 fiber->resume()
state: INIT -> READY -> EXEC（CAS）
    │ 等待 parked == true ──> 置 parked = false
    │ CurrentFiberGuard 压栈 g_currentFiber = this
    ▼  impl_->context = std::move(impl_->context).resume()
┌──────────────────────────────────────────────────────────┐
│                     子协程独立栈                           │
│  entry: impl_->caller = std::move(caller); run();        │
│    ├── YieldToReady()        ──> state=READY,  suspend=READY   ─┐
│    ├── YieldToHold(reason)   ──> state=WAITING,suspend=WAITING ─┼─> std::move(caller).resume()
│    ├── 回调正常返回           ──> state=TERM,   suspend=TERM    ─┤
│    └── 回调抛出未捕获异常      ──> state=EXCEPT, suspend=EXCEPT  ─┘   return std::move(caller)
└──────────────────────────────────────────────────────────┘
    │ 切回 caller
    ▼
CurrentFiberGuard 析构还原 g_currentFiber
    │ 读取 suspendState ──> parked = true + notify_all()
    ▼
resume() 返回本次状态（READY / WAITING / TERM / EXCEPT）
    ├── WAITING ──> 外部调用 wake()（CAS: WAITING -> READY）──> 可再次 resume()
    └── TERM / EXCEPT ──> 可调用 reset(new_cb) 回到 INIT
```

---

## 架构

模块头文件位于 `include/droplet/fiber/fiber.h`，实现位于 `src/fiber/fiber.cc`，底层汇编上下文库构建脚本位于 `cmake/boost-context/CMakeLists.txt`，按职责划分为四部分：

### Boost.Context 集成

底层上下文切换依托 `third_party/boost_1_89_0`（通过 Boost 官方 `bcp` 工具按需裁剪引入，仅保留 `context` 最小依赖子集）：

```bash
mkdir -p /home/ranx/work/droplet/third_party/boost_1_89_0

dist/bin/bcp \
    --boost=. \
    --exclude=libs/context/build \
    --exclude=libs/context/build.jam \
    boost/context/fiber.hpp \
    boost/context/detail/exception.hpp \
    boost/context/fixedsize_stack.hpp \
    boost/context/protected_fixedsize_stack.hpp \
    boost/context/stack_traits.hpp \
    /home/ranx/work/droplet/third_party/boost_1_89_0

cp LICENSE_1_0.txt \
    /home/ranx/work/droplet/third_party/boost_1_89_0/
```

构建系统由 `cmake/boost-context/CMakeLists.txt` 将其编译为静态库 `boost_context`（别名 `Boost::context`），主库通过 `PRIVATE` 链接该目标：

- 自动探测目标架构（`x86_64` / `arm64` / `riscv64` 等）、二进制格式（`elf` / `pe` / `mach-o`）、调用约定（`sysv` / `ms` / `aapcs` 等）与汇编器（`gas` / `masm` / `armasm`）。
- 默认选用 `fcontext` 汇编后端（`make` / `jump` / `ontop` 三个汇编文件 + `fcontext.cpp`），同时支持通过 CMake 变量 `BOOST_CONTEXT_IMPLEMENTATION` 切换至 `ucontext` 或 `winfib`。
- 按平台自动配对 `posix/stack_traits.cpp` 或 `windows/stack_traits.cpp`。

### Fiber 与 Impl

- **公开类 `Fiber`**（`final`，继承 `std::enable_shared_from_this<Fiber>` 与 `Noncopyable`）：
  - 生命周期与调度接口：`resume()`、`reset(Callback)`、`wake()`、`rethrowIfFailed()`。
  - 状态与属性查询：`getId()`、`getState()`、`getWaitReason()`、`getStackSize()`、`hasGuardPage()`、`getException()`。
  - 静态上下文接口：`Current()`、`GetThis()`、`GetFiberId()`、`TotalFibers()`、`YieldToReady()`、`YieldToHold(reason)`、`StateName()`、`WaitReasonName()`。
- **内部实现 `Fiber::Impl`**（仅定义于 `fiber.cc`）：
  - 持有 `id`、`options`、`callback`、四个原子状态字段（`state`、`suspendState`、`waitReason`、`parked`）、受 `exceptionMutex` 保护的 `exception`，以及两个 `boost::context::fiber` 句柄（`caller` 与 `context`）。

### 状态机与等待原因

`Fiber` 维护六态状态机 `Fiber::State` 与五类挂起原因 `Fiber::WaitReason`：

| 状态 | 含义 | 允许流转 |
| --- | --- | --- |
| `INIT` | 刚创建或 `reset()` 完成，尚未执行 | `resume()` → `READY` → `EXEC` |
| `READY` | 已就绪，可被调度器/调用方恢复 | `resume()` → `EXEC` |
| `EXEC` | 正在当前线程上执行 | `YieldToReady()` → `READY`；`YieldToHold()` → `WAITING`；结束 → `TERM`；异常 → `EXCEPT` |
| `WAITING` | 因外部事件挂起，不可直接 `resume()` | `wake()` → `READY` |
| `TERM` | 回调正常执行完毕 | `reset()` → `INIT` |
| `EXCEPT` | 回调抛出未捕获异常并已截获 | `reset()` → `INIT` |

`WaitReason` 用于区分 `WAITING` 的阻塞来源，支持 `None`、`IO`、`Timer`、`Semaphore`、`External`（`YieldToHold` 默认值为 `External`，禁止传入 `None`）；当 `wake()`、回调结束、异常或 `reset()` 发生时均清除为 `None`。

### 栈管理与保护页

- **默认配置**：`Fiber::Options` 默认 `stackSize = DEFAULT_STACK_SIZE`（128 KiB）、`guardPage = true`。
- **范围校验**：构造时调用 `ValidateStackSize()`，依据 `boost::context::stack_traits::minimum_size()` 与 `maximum_size()`（当 `!is_unbounded()` 时）检查合法性，非法直接抛出 `std::invalid_argument`。
- **分配策略**：
  - `guardPage = true`：使用 `boost::context::protected_fixedsize_stack`，在栈底额外分配一页不可访问的保护页，发生栈溢出时立即触发段错误，避免静默破坏相邻堆内存。
  - `guardPage = false`：使用 `boost::context::fixedsize_stack`，省去额外保护页的虚拟内存与 `mprotect` 开销，适用于内存受限或大量受控浅调用栈场景。

---

## 优化

### PImpl 隔离 Boost.Context 依赖

`Fiber` 对外仅暴露 `std::unique_ptr<Impl>`，所有 `boost::context` 头文件、异常类型与栈分配器完全收敛在 `src/fiber/fiber.cc` 内部：

- 业务代码 `#include <droplet/fiber/fiber.h>` 无需引入任何 Boost 头文件，显著降低编译时间与宏/符号污染。
- 未来若调整底层上下文实现（如更换汇编后端或引入自定义栈池），对外头文件与动态库 ABI 保持稳定。

### fcontext 纯用户态汇编切换

Boost.Context 默认的 `fcontext` 后端直接用平台汇编保存/恢复 ABI 规定的 callee-saved 寄存器、帧指针与栈指针，全程在用户态完成：

- 相比 POSIX `ucontext`（`swapcontext` 需调用 `sigprocmask` 陷入内核保存和恢复信号掩码），避免了系统调用开销，上下文切换延迟降低一个数量级以上。

### 原子状态机与无锁竞争唤醒

协程的整个生命周期流转（`INIT` / `READY` / `EXEC` / `WAITING` / `TERM` / `EXCEPT`）均由 `std::atomic<State>` + CAS 驱动，热路径不引入互斥锁：

- **精确一次唤醒（`wake()`）**：多线程调度环境下（例如 IO 事件与超时定时器同时触发），多个线程可能并发调用同一协程的 `wake()`。`wake()` 通过 `compare_exchange_strong(WAITING -> READY)` 保证**有且仅有一个线程返回 `true`**，由该胜出线程负责将协程重新投递回调度器，天然避免重复调度。
- **防并发重入（`resume()`）**：进入执行前必须通过 `compare_exchange_strong(READY -> EXEC)` 抢占执行权，同一协程不可能同时在两个线程上运行。

### parked 与 suspendState 解决跨线程交接竞态

在多线程 M:N 调度模型中，协程切出与外部唤醒之间存在一个经典竞态窗口：

```text
线程 A（运行协程）                       线程 B（IO / 定时器线程）
───────────────────                     ─────────────────────────
yield():
  state CAS: EXEC -> WAITING   ─────▶   wake(): CAS WAITING -> READY（成功！）
  suspendState = WAITING                调度器将协程分给线程 C
  std::move(caller).resume()
                                        线程 C:
  （线程 A 尚未把新 context               resume(): CAS READY -> EXEC（成功！）
    写回 impl_->context！）               while (!parked) parked.wait(false); ◀── 阻塞等待
  impl_->context = ...（写回完成）
  读取 suspendState（= WAITING）
  parked.store(true, release)  ─────▶   被 notify_all() 唤醒，安全读取最新 impl_->context
  parked.notify_all()
```

模块通过两个原子字段协同彻底消除了该竞态：

- **`parked`（C++20 `std::atomic<bool>::wait` / `notify_all`）**：切入协程前置 `false`，切出返回且 `impl_->context` 已安全落盘、局部状态读取完毕后再置 `true` 并通知；即使另一线程在极窄窗口内完成了 `wake()` + `resume()`，也会在 `parked.wait(false)` 处短暂等待，绝不会读取到未写回的旧 `context`。
- **`suspendState`**：由于切出后 `impl_->state` 可能立刻被其他线程通过 `wake()` 改为 `READY` 甚至 `EXEC`，线程 A 不能再通过读 `impl_->state` 来决定 `resume()` 的返回值；通过专用的 `suspendState` 记录本次挂起/终止原因，并在释放 `parked = true` 之前读出，确保调用方始终获得准确的返回状态。

---

## fiber的实现细节

### 非对称切换与一次性上下文句柄

`boost::context::fiber` 是 move-only 的一次性 continuation 句柄：每次调用 `.resume()` 都会消费原句柄，并在对方切回时返回一个代表新暂停点的句柄，因此必须成对写回：

```cpp
// 调用方切入子协程；返回时保存子协程新的暂停位置
impl_->context = std::move(impl_->context).resume();

// 子协程让出回调用方；下次被恢复时保存新的调用方上下文
impl_->caller = std::move(impl_->caller).resume();
```

与传统 Sylar 风格中维护一个 `id == 0` 的“主协程对象”不同，当前实现没有显式主协程实体：线程原生栈直接作为 `caller` 参与切换，未处于任何协程内时 `Fiber::Current() == nullptr`、`Fiber::GetThis() == nullptr`、`Fiber::GetFiberId() == 0`。

### CurrentFiberGuard 与当前协程登记

- 线程局部指针 `thread_local Fiber* g_currentFiber = nullptr` 标记当前线程正在执行的协程。
- `CurrentFiberGuard` 在 `resume()` 中通过 RAII 保存旧值 `previous_` 并在作用域退出（含异常展开）时恢复，因此天然支持**嵌套 `resume()`**（协程 A 内 `resume` 协程 B，B 切出后自动恢复 `g_currentFiber` 为 A）。
- `Fiber::GetThis()` 对 `Current()` 调用 `weak_from_this().lock()` 返回强引用 `Fiber::ptr`；若当前协程不是由 `std::shared_ptr` 管理，会抛出 `std::logic_error`。
- `Fiber::~Fiber()` 显式防御 `if (g_currentFiber == this) std::terminate();`，防止正在自身栈上运行的协程被析构引发未定义行为。

### 异常捕获与 forced_unwind 处理

C++ 异常不能安全跨越独立的协程栈传播，因此采用**栈内捕获 + 跨栈重抛**策略：

- `run()` 使用 `try / catch (...)` 截获用户回调的所有未捕获异常，在 `exceptionMutex` 保护下存入 `impl_->exception`，释放 `callback` 并将状态标记为 `EXCEPT`；调用方在 `resume()` 返回 `State::EXCEPT` 后，可通过 `getException()` 检查或 `rethrowIfFailed()` 在调用方栈上重抛原始异常。
- 必须单独放行 Boost.Context 内部用于销毁挂起协程的栈展开异常：
  ```cpp
  } catch (const boost::context::detail::forced_unwind&) {
    throw;
  }
  ```
  切不可吞掉 `forced_unwind`，否则协程栈上未退出的局部对象将无法正常析构，并触发未定义行为。
- `resume()` 外层同样包含 `try / catch (...)` 兜底：若底层切换本身抛出异常且 `state` 仍停留在 `EXEC`，会同步保存异常、转入 `EXCEPT` 并恢复 `parked = true` + `notify_all()`，避免其他等待线程永久挂起。

### YieldToReady / YieldToHold 与 wake 协议

- `YieldToReady()`：仅可在协程内部调用，将状态切为 `READY`、`waitReason` 置为 `None`，切回后调用方可直接再次 `resume()`。
- `YieldToHold(reason)`：仅可在协程内部调用，且强制校验 `reason != WaitReason::None`（否则抛 `std::invalid_argument`），将状态切为 `WAITING` 并记录原因；在外部调用 `wake()` 将其转为 `READY` 之前，直接 `resume()` 会抛出 `std::logic_error`。

### 协程重置（reset）与全局计数

- `reset(Callback)` 仅允许在 `TERM` 或 `EXCEPT` 状态且 `g_currentFiber != this` 时调用，复用原有 `id` 并通过 `initializeContext()` 重新绑定新回调与新 Boost.Context 上下文（清除旧异常与等待原因，回到 `INIT`）。
- 全局原子计数 `g_nextFiberId` 从 `1` 单调递增分配协程 ID；`g_fiberCount` 在构造时递增、析构时递减，`Fiber::TotalFibers()` 可用于单元测试和运行时泄漏排查（如 `tests/gtest/test_fiber.cc` 中每个用例前后比对计数）。

### 使用约束与示例

- 协程应由 `std::shared_ptr<Fiber>` 管理（调用 `GetThis()` 的前提），且处于 `READY` / `WAITING` 状态时须由调度器或事件持有方保障存活。
- 禁止在协程内部 `resume()` 自身或析构自身；禁止在协程外部调用 `YieldToReady()` / `YieldToHold()`。

```cpp
#include <droplet/fiber/fiber.h>
#include <memory>

auto fiber = std::make_shared<droplet::Fiber>([] {
  droplet::Fiber::YieldToReady();
  droplet::Fiber::YieldToHold(droplet::Fiber::WaitReason::IO);
});

fiber->resume();  // 返回 State::READY
fiber->resume();  // 返回 State::WAITING，getWaitReason() == WaitReason::IO
fiber->wake();    // WAITING -> READY（多线程并发调用仅一次返回 true）
fiber->resume();  // 返回 State::TERM

// 结束后可重置并复用原协程 ID
fiber->reset([] {});
fiber->resume();  // 返回 State::TERM
```

---

## 总结

`fiber` 模块基于 **Boost.Context `fcontext`** 构建了一套轻量、并发安全的**非对称有栈协程**基础设施：

- **低开销与强隔离**：默认纯用户态汇编切换，配合 PImpl 将 Boost 依赖完全封装在 `.cc` 内部，支持默认开启栈底保护页的定长栈。
- **严谨的并发状态机**：六态原子状态机 + CAS 驱动 `resume()` / `yield()` / `wake()`，借助 `parked`（C++20 `atomic::wait`）与 `suspendState` 消除多线程调度下“切出未落盘即被唤醒恢复”的竞态窗口。
- **完备的异常与生命周期安全**：通过 `CurrentFiberGuard` 支持嵌套切换，隔离用户异常并正确放行 `forced_unwind`，禁止自析构并提供 `TotalFibers()` 泄漏观测。

---

## TODO

- **上下文切换方案对比**：补充 `Boost.Context fcontext`、`libco coctx` 与 POSIX `ucontext` 在寄存器保存集合、系统调用开销、跨平台兼容性与微基准耗时上的实测对比。
- **栈内存复用与池化**：当前 `reset()` 会直接构造新的 `boost::context::fiber` 并向 Boost 重新申请栈内存，频繁 `reset()` 会触发重复的 `mmap` / `mprotect` / `munmap`；后续可通过 `boost::context::preallocated` + 自定义 `BorrowedStack` 或线程局部栈池真正复用物理栈内存。
- **接入默认栈大小配置**：`fiber.cc` 已预留 `<droplet/config/config.h>` 引用，后续可接入 `fiber.stack_size` 配置项（如 `Options::stackSize == 0` 时读取配置）。
- **代码细节打磨**：
  - `Fiber::wake()` 当前在 CAS 之前执行了 `waitReason.store(WaitReason::None)`，若 CAS 失败或与刚进入 `WAITING` 竞争可能误清等待原因，建议调整为 CAS 成功后再清除（并将 CAS 内存序统一为 `acq_rel`）。
  - `include/droplet/fiber/fiber.h` 类注释中仍残留旧 API 名称（`HOLD`、`yield_to_hold`、`rethrowException`、主协程、`INIT` 可 `reset`），建议与当前实现同步。
  - `src/utils/system_utils.cc` 中的 `droplet::GetFiberId()` 当前返回占位 `0`，后续接入 `Fiber::GetFiberId()` 即可在日志 `%F` 中输出真实协程 ID。
