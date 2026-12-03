#include <droplet/fiber/fiber.h>

#include <droplet/config/config.h>
#include <droplet/logger/log.h>
#include <droplet/macros.h>

#include <algorithm>
#include <atomic>
#include <boost/context/detail/exception.hpp>
#include <boost/context/fiber.hpp>
#include <boost/context/fixedsize_stack.hpp>
#include <boost/context/preallocated.hpp>
#include <boost/context/protected_fixedsize_stack.hpp>
#include <boost/context/stack_traits.hpp>
#include <exception>
#include <limits>
#include <stdexcept>
#include <utility>

namespace droplet {

namespace {

// 创建fiber的id计数
std::atomic<u64> g_nextFiberId{0};
std::atomic<u64> g_fiberCount{0};

thread_local Fiber* g_currentFiber = nullptr;
// 切换协程用，自动恢复caller
class CurrentFiberGuard final {
 public:
  explicit CurrentFiberGuard(Fiber* current) noexcept
      : previous_(g_currentFiber) {
    g_currentFiber = current;
  }

  ~CurrentFiberGuard() noexcept { g_currentFiber = previous_; }

  CurrentFiberGuard(const CurrentFiberGuard&) = delete;
  CurrentFiberGuard& operator=(const CurrentFiberGuard&) = delete;

 private:
  Fiber* previous_;
};

void ValidateStackSize(std::size_t stack_size) {
  const std::size_t minimum = boost::context::stack_traits::minimum_size();
  if (stack_size < minimum) {
    throw std::invalid_argument(
        "fiber stack size is smaller than Boost.Context minimum");
  }

  if (!boost::context::stack_traits::is_unbounded() &&
      stack_size > boost::context::stack_traits::maximum_size()) {
    throw std::invalid_argument(
        "fiber stack size exceeds Boost.Context maximum");
  }
}
}  // namespace

struct Fiber::Impl {
  Impl(u64 fiber_id, Options fiber_options)
      : id(fiber_id), options(fiber_options) {}

  u64 id;
  Options options;
  Callback callback;
  std::atomic<State> state{State::INIT};
  std::atomic<State> suspendState{State::INIT};
  std::atomic<WaitReason> waitReason{WaitReason::None};
  std::atomic<bool> parked{true};
  mutable std::mutex exceptionMutex;
  std::exception_ptr exception;
  boost::context::fiber caller;
  boost::context::fiber context;
};

Fiber::Fiber(Callback callback) : Fiber(std::move(callback), Options{}) {}

Fiber::Fiber(Callback callback, Options options)
    : impl_(std::make_unique<Impl>(
          g_nextFiberId.fetch_add(1, std::memory_order_relaxed) + 1, options)) {
  ValidateStackSize(options.stackSize);
  initializeContext(std::move(callback));
  g_fiberCount.fetch_add(1, std::memory_order_relaxed);
}

Fiber::~Fiber() noexcept {
  if (g_currentFiber == this) {
    std::terminate();
  }
  g_fiberCount.fetch_sub(1, std::memory_order_relaxed);
}

void Fiber::initializeContext(Callback callback) {
  if (!callback) {
    throw std::invalid_argument("fiber callback must not be empty");
  }

  // caller代表调用当前协程的协程，在当前协程执行结束后返回到caller
  auto entry = [this](boost::context::fiber&& caller) -> boost::context::fiber {
    impl_->caller = std::move(caller);
    run();
    return std::move(impl_->caller);
  };

  boost::context::fiber new_context;
  // FOCUSPOINT: VMA的概念，协程数过多时带guardPage的影响
  if (impl_->options.guardPage) {
    new_context = boost::context::fiber(
        std::allocator_arg,
        boost::context::protected_fixedsize_stack(impl_->options.stackSize),
        std::move(entry));
  } else {
    new_context = boost::context::fiber(
        std::allocator_arg,
        boost::context::fixedsize_stack(impl_->options.stackSize),
        std::move(entry));
  }

  {
    std::lock_guard lock(impl_->exceptionMutex);
    impl_->exception = nullptr;
  }

  impl_->callback = std::move(callback);
  impl_->caller = {};
  impl_->context = std::move(new_context);
  impl_->waitReason.store(WaitReason::None, std::memory_order_relaxed);
  impl_->parked.store(true, std::memory_order_relaxed);
  impl_->suspendState.store(State::INIT, std::memory_order_relaxed);
  impl_->state.store(State::INIT, std::memory_order_release);
}

Fiber::State Fiber::resume() {
  State state = impl_->state.load(std::memory_order_acquire);
  // INIT -> READY -> EXEC
  if (state == State::INIT) {
    if (!impl_->state.compare_exchange_strong(state, State::READY,
                                              std::memory_order_acq_rel,
                                              std::memory_order_acquire)) {
      throw std::logic_error(
          "fiber state changed concurrently while becoming ready");
    }
    state = State::READY;
  }

  if (state != State::READY) {
    throw std::logic_error("only INIT or READY fiber can be resumed");
  }

  if (!impl_->state.compare_exchange_strong(state, State::EXEC,
                                            std::memory_order_acq_rel,
                                            std::memory_order_acquire)) {
    throw std::logic_error("fiber was resumed concurrently");
  }

  // FOCUSPOINT: parked 标识协程是否已完全切出且 context 已安全写回，用于防止跨线程交接时读到未归位的 context
  while (!impl_->parked.load(std::memory_order_acquire)) {
    impl_->parked.wait(false, std::memory_order_acquire);
  }

  if (!impl_->context) {
    impl_->suspendState.store(State::EXCEPT, std::memory_order_relaxed);
    impl_->state.store(State::EXCEPT, std::memory_order_release);
    throw std::logic_error("fiber has no resumable Boost.Context state");
  }

  impl_->parked.store(false, std::memory_order_relaxed);
  try {
    CurrentFiberGuard current_guard(this);
    // FOCUSPOINT: parked就是用来防止这里的resume是通过YieldToReady返回，
    // 但是还没有完成对impl_->context赋值操作就被另一个线程抢走使用
    impl_->context = std::move(impl_->context).resume();
  } catch (...) {
    if (impl_->state.load(std::memory_order_acquire) == State::EXEC) {
      {
        std::lock_guard lock(impl_->exceptionMutex);
        impl_->exception = std::current_exception();
      }
      impl_->suspendState.store(State::EXCEPT, std::memory_order_relaxed);
      impl_->state.store(State::EXCEPT, std::memory_order_release);
    }
    impl_->parked.store(true, std::memory_order_release);
    impl_->parked.notify_all();
    throw;
  }
  const State suspend_state =
      impl_->suspendState.load(std::memory_order_acquire);
  impl_->parked.store(true, std::memory_order_release);
  impl_->parked.notify_all();
  return suspend_state;
}

void Fiber::yield(State target, WaitReason reason) {
  impl_->waitReason.store(reason, std::memory_order_relaxed);
  State expected = State::EXEC;
  if (!impl_->state.compare_exchange_strong(expected, target,
                                            std::memory_order_acq_rel,
                                            std::memory_order_acquire)) {
    impl_->waitReason.store(WaitReason::None, std::memory_order_relaxed);
    throw std::logic_error("only running fiber can yield");
  }
  impl_->suspendState.store(target, std::memory_order_release);
  if (!impl_->caller) {
    impl_->state.store(State::EXCEPT, std::memory_order_release);
    throw std::logic_error("fiber has no caller context to yield to");
  }
  // 回到caller继续执行
  impl_->caller = std::move(impl_->caller).resume();
}

void Fiber::YieldToReady() {
  if (g_currentFiber == nullptr) {
    throw std::logic_error("YieldToReady must be called inside a fiber");
  }
  g_currentFiber->yield(State::READY, WaitReason::None);
}

void Fiber::YieldToHold(WaitReason reason) {
  if (g_currentFiber == nullptr) {
    throw std::logic_error("YieldToHold must be called inside a fiber");
  }
  if (reason == WaitReason::None) {
    throw std::invalid_argument("waiting fiber requires a wait reason");
  }
  g_currentFiber->yield(State::WAITING, reason);
}

// 仅可在该协程结束或者异常状态下reset
void Fiber::reset(Callback callback) {
  const State state = impl_->state.load(std::memory_order_acquire);
  if (state != State::TERM && state != State::EXCEPT) {
    throw std::logic_error("fiber can only be reset after TERM or EXCEPT");
  }
  if (g_currentFiber == this) {
    throw std::logic_error("running fiber cannot reset itself");
  }
  initializeContext(std::move(callback));
}

bool Fiber::wake() noexcept {
  if (impl_->state.load(std::memory_order_acquire) != State::WAITING) {
    return false;
  }
  impl_->waitReason.store(WaitReason::None, std::memory_order_relaxed);
  State expected = State::WAITING;
  if (!impl_->state.compare_exchange_strong(expected, State::READY,
                                            std::memory_order_release,
                                            std::memory_order_relaxed)) {
    return false;
  }
  return true;
}

void Fiber::run() {
  try {
    impl_->callback();
    // 正常执行结束的状态
    impl_->callback = nullptr;
    impl_->waitReason.store(WaitReason::None, std::memory_order_relaxed);
    impl_->suspendState.store(State::TERM, std::memory_order_relaxed);
    impl_->state.store(State::TERM, std::memory_order_release);
  } catch (const boost::context::detail::forced_unwind&) {
    throw;
  } catch (...) {
    {
      std::lock_guard lock(impl_->exceptionMutex);
      impl_->exception = std::current_exception();
    }
    impl_->callback = nullptr;
    impl_->waitReason.store(WaitReason::None, std::memory_order_relaxed);
    impl_->suspendState.store(State::EXCEPT, std::memory_order_relaxed);
    impl_->state.store(State::EXCEPT, std::memory_order_release);
  }
}

u64 Fiber::getId() const noexcept { return impl_->id; }

Fiber::State Fiber::getState() const noexcept {
  return impl_->state.load(std::memory_order_acquire);
}

Fiber::WaitReason Fiber::getWaitReason() const noexcept {
  return impl_->waitReason.load(std::memory_order_acquire);
}

std::size_t Fiber::getStackSize() const noexcept {
  return impl_->options.stackSize;
}

bool Fiber::hasGuardPage() const noexcept { return impl_->options.guardPage; }
std::exception_ptr Fiber::getException() const noexcept {
  std::lock_guard lock(impl_->exceptionMutex);
  return impl_->exception;
}

void Fiber::rethrowIfFailed() const {
  if (const std::exception_ptr exception = getException()) {
    std::rethrow_exception(exception);
  }
}

Fiber* Fiber::Current() noexcept { return g_currentFiber; }

Fiber::ptr Fiber::GetThis() {
  Fiber* current = Current();
  if (current == nullptr) {
    return nullptr;
  }
  ptr owner = current->weak_from_this().lock();
  if (!owner) {
    throw std::logic_error("current fiber is not owned by std::shared_ptr");
  }
  return owner;
}

u64 Fiber::GetFiberId() noexcept {
  return g_currentFiber == nullptr ? 0 : g_currentFiber->getId();
}

u64 Fiber::TotalFibers() noexcept {
  return g_fiberCount.load(std::memory_order_relaxed);
}


std::string_view Fiber::StateName(State state) noexcept {
  switch (state) {
#define XX(name)    \
  case State::name: \
    return #name;
    XX(INIT)
    XX(READY)
    XX(EXEC)
    XX(WAITING)
    XX(TERM)
    XX(EXCEPT)
#undef XX
  }
  return "UNKNOWN";
}

std::string_view Fiber::WaitReasonName(WaitReason reason) noexcept {
  switch (reason) {
    case WaitReason::None:
      return "NONE";
    case WaitReason::IO:
      return "IO";
    case WaitReason::Timer:
      return "TIMER";
    case WaitReason::Semaphore:
      return "SEMAPHORE";
    case WaitReason::External:
      return "EXTERNAL";
  }
  return "UNKNOWN";
}

}  // namespace droplet
