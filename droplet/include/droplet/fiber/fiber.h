#pragma once

#include <droplet/export.h>
#include <droplet/types.h>

#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <memory>

#include "droplet/utils/noncopyable.h"

namespace droplet {

class Scheduler;

/**
 * @brief 有栈协程。
 * @details 底层使用 Boost.Context fiber 做上下文切换，
 *          上下文、栈内存和保护页封装在 Impl 中。
 *
 *          使用约束（有栈协程的通例，违反即为未定义行为）：
 *          - 协程必须在其创建线程上 resume/yield，不允许跨线程切换，
 *            否则 TLS 状态（logger、当前协程指针等）会错乱；
 *          - 处于 HOLD/READY 的协程不允许析构：持有 ptr 的一方负责协程存活，
 *            后续调度器会依赖存活协程；
 *          - 协程内部不能 resume 自己；主协程（代表线程自身栈）不能被 resume。
 *
 *          状态流转：
 *          INIT --resume--> EXEC --回调结束--> TERM
 *                           |
 *                     yield_to_hold / yield_to_ready
 *                           v
 *                      HOLD / READY --resume--> EXEC
 *          INIT / TERM / EXCEPT --reset--> INIT
 *          回调抛出未捕获异常时进入 EXCEPT，异常不跨栈传播，
 *          可通过 rethrowException 重抛。
 */
 // 对外提供的API：切换状态、获取异常
class DROPLET_API Fiber final : public std::enable_shared_from_this<Fiber>,
                                public Noncopyable {
 public:
  using ptr = std::shared_ptr<Fiber>;
  using Callback = std::function<void()>;
  enum class State : u8 {
    INIT,
    READY,
    EXEC,
    WAITING,
    TERM,
    EXCEPT,
  };

  enum class WaitReason : u8 {
    None,
    IO,
    Timer,
    Semaphore,
    External,
  };

  static constexpr std::size_t DEFAULT_STACK_SIZE = 128U * 1024U;

  struct Options {
    std::size_t stackSize = DEFAULT_STACK_SIZE;
    bool guardPage = true;
  };

  explicit Fiber(Callback callback);
  Fiber(Callback callback, Options options);
  ~Fiber() noexcept;

  Fiber(const Fiber&) = delete;
  Fiber& operator=(const Fiber&) = delete;
  Fiber(Fiber&&) = delete;
  Fiber& operator=(Fiber&&) = delete;

  State resume();

  void reset(Callback callback);

  [[nodiscard]] bool wake() noexcept;
  [[nodiscard]] u64 getId() const noexcept;
  [[nodiscard]] State getState() const noexcept;
  [[nodiscard]] WaitReason getWaitReason() const noexcept;
  [[nodiscard]] std::size_t getStackSize() const noexcept;
  [[nodiscard]] bool hasGuardPage() const noexcept;
  [[nodiscard]] std::exception_ptr getException() const noexcept;

  void rethrowIfFailed() const;

  [[nodiscard]] static Fiber* Current() noexcept;
  [[nodiscard]] static ptr GetThis();
  [[nodiscard]] static u64 GetFiberId() noexcept;
  [[nodiscard]] static u64 TotalFibers() noexcept;

  static void YieldToReady();
  static void YieldToHold(WaitReason reason = WaitReason::External);

  [[nodiscard]] static std::string_view StateName(State state) noexcept;
  [[nodiscard]] static std::string_view WaitReasonName(
      WaitReason reason) noexcept;

 private:
  void initializeContext(Callback callback);
  void run();
  void yield(State target, WaitReason reason);

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace droplet
