#include <droplet/hook/hook.h>
#include <droplet/logger/log.h>
#include <droplet/macros.h>
#include <droplet/scheduler/iomanager.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <shared_mutex>
#include <system_error>
#include <unordered_set>
#include <utility>

namespace droplet {

namespace {
const LoggerPtr g_logger = DROPLET_LOG_NAME("system");
thread_local bool t_prevHookEnable = false;
constexpr int MAX_EPOLL_TIMEOUT_MS = 3000;
constexpr std::size_t MAX_EPOLL_EVENTS = 256;
constexpr u64 WAKE_TOKEN = MAX_U64;

// 和进程同生命周期，管理所有的iomanager
[[nodiscard]] std::unordered_set<IOManager*>& GetIOManagerRegistry() {
  static auto* manager = new std::unordered_set<IOManager*>;
  return *manager;
}

[[nodiscard]] std::mutex& GetIOManagerMutex() {
  static auto* s_mutex = new std::mutex;
  return *s_mutex;
}

void LogEpollError(const char* operation, int fd) noexcept {
  const int error = errno;
  LOG_ERROR << operation << " fd=" << fd << " failed: errno=" << error << " ("
            << std::strerror(error) << ")";
}
}  // namespace

struct IOManager::Impl {
  // FdContext的组件，仅标识所属调度器和操作
  struct EventContext {
    using Callback = std::function<void()>;
    using Action = std::variant<std::monostate, Fiber::ptr, Callback>;
    Scheduler* scheduler{nullptr};
    Action action;

    [[nodiscard]] bool valid() const noexcept {
      if (scheduler == nullptr) {
        return false;
      }
      if (const auto* fiber = std::get_if<Fiber::ptr>(&action)) {
        return static_cast<bool>(*fiber);
      }
      if (const auto* callback = std::get_if<Callback>(&action)) {
        return static_cast<bool>(*callback);
      }
      return false;
    }

    void reset() noexcept {
      scheduler = nullptr;
      action.emplace<std::monostate>();
    }
  };

  static_assert(std::is_nothrow_move_constructible_v<EventContext>);
  static_assert(std::is_nothrow_move_assignable_v<EventContext>);

  // 仅响应读事件和写事件
  struct FdContext {
    explicit FdContext(int descriptor) : fd(descriptor) {}

    [[nodiscard]] EventContext& context(Event event) {
      if (event == Event::READ) {
        return read;
      }
      if (event == Event::WRITE) {
        return write;
      }
      throw std::invalid_argument("invalid IO event");
    }

    void advanceGeneration() noexcept {
      ++generation;
      if (generation == 0U) {
        generation = 1U;
      }
    }

    std::mutex mutex;
    EventContext read;
    EventContext write;
    i32 fd{-1};
    u32 events{0U};
    u32 generation{1};
  };

  [[nodiscard]] FdContext* findContext(int fd) const {
    std::shared_lock lock(contextsMutex_);
    const auto it = contexts_.find(fd);
    return it == contexts_.end() ? nullptr : it->second.get();
  }

  [[nodiscard]] FdContext* getOrCreateContext(int fd) {
    {
      std::shared_lock lock(contextsMutex_);
      const auto it = contexts_.find(fd);
      if (it != contexts_.end()) {
        return it->second.get();
      }
    }
    std::unique_lock lock(contextsMutex_);
    auto [it, inserted] = contexts_.try_emplace(fd);
    if (inserted) {
      it->second = std::make_unique<FdContext>(fd);
    }
    return it->second.get();
  }

  [[nodiscard]] bool updateInterest(FdContext& context, u32 new_events) {
    const int operation =
        context.events == 0U
            ? EPOLL_CTL_ADD
            : (new_events == 0U ? EPOLL_CTL_DEL : EPOLL_CTL_MOD);
    epoll_event event{};
    // 边缘触发
    event.events = EPOLLET;
    if (new_events & static_cast<u32>(Event::READ)) {
      event.events |= EPOLLIN;
    }
    if (new_events & static_cast<u32>(Event::WRITE)) {
      event.events |= EPOLLOUT;
    }
    // FOCUSPOINT:在使用时分出fd和generation，如果找到的FdContext版本不对就不执行action
    event.data.u64 = (static_cast<u64>(context.generation) << 32U) |
                     static_cast<u32>(context.fd);
    if (::epoll_ctl(epollFd_, operation, context.fd, &event)) {
      // 目标可能已经关闭或已经从 epoll 中移除，所以操作失败，清除本地记录
      if (new_events == 0U && (errno == EBADF || errno == ENOENT)) {
        // 表示该fd不再监听事件，推进版本让旧事件失效
        context.advanceGeneration();
        context.events = 0U;
        return true;
      }
      LogEpollError("epoll_ctl", context.fd);
      return false;
    }
    if (new_events == 0U) {
      context.advanceGeneration();
    }
    context.events = new_events;
    return true;
  }

  // 取出fd和event对应的eventContext，然后重置
  [[nodiscard]] EventContext takeEvent(FdContext& context, Event event) {
    EventContext result = std::move(context.context(event));
    context.context(event).reset();
    return result;
  }

  // 把eventContext的action投入scheduler
  void dispatch(EventContext event) noexcept {
    if (!event.valid()) {
      return;
    }

    try {
      if (auto* callback = std::get_if<EventContext::Callback>(&event.action)) {
        event.scheduler->addTask(std::move(*callback));
      } else if (auto* fiber = std::get_if<Fiber::ptr>(&event.action)) {
        if ((*fiber)->getState() == Fiber::State::WAITING) {
          (void)(*fiber)->wake();
        }
        event.scheduler->addTask(std::move(*fiber));
      }
    } catch (const std::exception& exception) {
      LOG_ERROR << "could not dispatch IO event: " << exception.what();
    } catch (...) {
      LOG_ERROR << "could not dispatch IO event: unknown error";
    }
  }

  static_assert(static_cast<u32>(Event::READ) == static_cast<u32>(EPOLLIN));
  static_assert(static_cast<u32>(Event::WRITE) == static_cast<u32>(EPOLLOUT));
  void processReadyEvent(const epoll_event& event) {
    const u64 token = event.data.u64;
    if (token == WAKE_TOKEN) {
      u64 value = 0;
      while (::read(wakeFd_, &value, sizeof(value)) < 0 && errno == EINTR) {
      }
      return;
    }
    FdContext* context = findContext(static_cast<int>(static_cast<u32>(token)));
    if (context == nullptr) {
      return;
    }
    EventContext read_context;
    EventContext write_context;
    std::size_t triggered = 0;
    {
      std::lock_guard lock(context->mutex);
      // 已经放弃的旧事件，不执行
      if (context->generation != static_cast<u32>(token >> 32U) ||
          context->events == 0U) {
        return;
      }
      u32 ready_bits = event.events;
      // 把内核抛出的异常事件伪装成IN或OR让应用感知到socket错误
      if (ready_bits & (EPOLLERR | EPOLLHUP)) {
        ready_bits |= EPOLLET | ((EPOLLIN | EPOLLOUT) & context->events);
      }
      u32 ready = ready_bits & (EPOLLIN | EPOLLOUT) & context->events;
      if (ready == 0U) {
        return;
      }
      const u32 registered = context->events;
      // 如果只到了一个读事件，就要把之前关心的写事件再重新更新回去
      const u32 remaining = registered & ~ready;
      u32 dispatch_events = ready;
      if (!updateInterest(*context, remaining)) {
        dispatch_events = registered;
        context->events = 0U;
        context->advanceGeneration();
      }
      if (dispatch_events & static_cast<u32>(Event::READ)) {
        read_context = takeEvent(*context, Event::READ);
        ++triggered;
      }
      if (dispatch_events & static_cast<u32>(Event::WRITE)) {
        write_context = takeEvent(*context, Event::WRITE);
        ++triggered;
      }
    }
    pendingEventCount_.fetch_sub(triggered, std::memory_order_acq_rel);
    dispatch(std::move(read_context));
    dispatch(std::move(write_context));
  }

  // 取消并执行所有的事件
  void cancelEvents() noexcept {
    std::vector<EventContext> canceled;
    std::size_t removed = 0;
    std::unique_lock contexts_lock(contextsMutex_);
    for (auto& [_, context_owner] : contexts_) {
      FdContext& context = *context_owner;
      std::lock_guard context_lock(context.mutex);
      if (context.events == 0U) {
        continue;
      }
      epoll_event ignored{};
      (void)::epoll_ctl(epollFd_, EPOLL_CTL_DEL, context.fd, &ignored);
      if (context.events & static_cast<u32>(Event::READ)) {
        canceled.push_back(takeEvent(context, Event::READ));
        ++removed;
      }
      if (context.events & static_cast<u32>(Event::WRITE)) {
        canceled.push_back(takeEvent(context, Event::WRITE));
        ++removed;
      }
      context.events = 0U;
      context.advanceGeneration();
    }
    contexts_lock.unlock();
    if (removed != 0) {
      pendingEventCount_.fetch_sub(removed, std::memory_order_acq_rel);
    }
    for (auto& event : canceled) {
      dispatch(std::move(event));
    }
  }

  std::atomic<bool> shuttingDown_{false};
  std::mutex mutex_;
  std::unordered_map<u64, std::function<void()>> waitCancellations_;
  u64 nextWaitRegistration_{0};
  int epollFd_{-1};
  int wakeFd_{-1};
  std::atomic<std::size_t> pendingEventCount_{0};
  mutable std::shared_mutex contextsMutex_;
  std::unordered_map<int, std::unique_ptr<FdContext>> contexts_;
};

IOManager::IOManager(std::size_t threads, bool use_caller,
                     const std::string& name)
    : Scheduler(threads, use_caller, name), impl_(std::make_unique<Impl>()) {
  impl_->epollFd_ = ::epoll_create1(EPOLL_CLOEXEC);
  if (impl_->epollFd_ < 0) {
    throw std::system_error(errno, std::generic_category(), "epoll_create1");
  }
  impl_->wakeFd_ = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC | EFD_SEMAPHORE);
  if (impl_->wakeFd_ < 0) {
    const int error = errno;
    ::close(impl_->epollFd_);
    impl_->epollFd_ = -1;
    throw std::system_error(error, std::generic_category(), "eventfd");
  }
  epoll_event event{};
  event.events = EPOLLIN;
  event.data.u64 = WAKE_TOKEN;
  if (::epoll_ctl(impl_->epollFd_, EPOLL_CTL_ADD, impl_->wakeFd_, &event) !=
      0) {
    const int error = errno;
    ::close(impl_->wakeFd_);
    ::close(impl_->epollFd_);
    impl_->wakeFd_ = -1;
    impl_->epollFd_ = -1;
    throw std::system_error(error, std::generic_category(),
                            "epoll_ctl eventfd");
  }
  try {
    start();
    std::lock_guard registry_lock(GetIOManagerMutex());
    GetIOManagerRegistry().insert(this);
  } catch (...) {
    try {
      Scheduler::stop();
    } catch (...) {
    }
    ::close(impl_->wakeFd_);
    ::close(impl_->epollFd_);
    impl_->wakeFd_ = -1;
    impl_->epollFd_ = -1;
    throw;
  }
}

int IOManager::addEvent(int fd, Event event, std::function<void()> callback) {
  // 一次只能传一个事件监听
  ASSERT_RETVAL(fd >= 0 && (event == Event::READ || event == Event::WRITE), -1);
  std::lock_guard lock(impl_->mutex_);
  if (impl_->shuttingDown_.load(std::memory_order_acquire)) {
    errno = ECANCELED;
    return -1;
  }
  Impl::EventContext new_context;
  // FOCUSPOINT:允许监听和调度的scheduler不是同一个
  // 1.线程A没有调度器，监听和调度都是iom
  // 2.线程A有调度器，那就是iom 监听 → scheA.addTask → scheA的线程恢复
  new_context.scheduler = Scheduler::GetThis();
  if (callback) {
    new_context.action.emplace<Impl::EventContext::Callback>(
        std::move(callback));
    if (new_context.scheduler == nullptr) {
      new_context.scheduler = this;
    }
  } else {
    Fiber::ptr fiber = Fiber::GetThis();
    ASSERT_RETVAL(new_context.scheduler && fiber &&
                      fiber->getState() == Fiber::State::EXEC,
                  -1);
    new_context.action.emplace<Fiber::ptr>(std::move(fiber));
  }
  Impl::FdContext* context = impl_->getOrCreateContext(fd);
  std::lock_guard ctx_lock(context->mutex);
  // 同一 fd 的同一种事件已经注册，拒绝覆盖。
  if (context->events & static_cast<u32>(event)) {
    LOG_ERROR << "addEvent fd=" << fd
              << " event=" << static_cast<u32>(context->events);
    ASSERT_RETVAL(false, -1);
  }
  const u32 new_events = context->events | static_cast<u32>(event);
  if (!impl_->updateInterest(*context, new_events)) {
    ASSERT_RETVAL(false, -2);
  }
  context->context(event) = std::move(new_context);
  impl_->pendingEventCount_.fetch_add(1, std::memory_order_acq_rel);
  return 0;
}

bool IOManager::delEvent(int fd, Event event) {
  Impl::FdContext* context = impl_->findContext(fd);
  if (context == nullptr) {
    return false;
  }
  [[maybe_unused]] Impl::EventContext discarded;
  {
    std::lock_guard lock(context->mutex);
    const u32 event_mask = static_cast<u32>(event);
    // 判断事件是否存在
    if (!(context->events & event_mask)) {
      return false;
    }
    if (!impl_->updateInterest(*context, context->events & ~event_mask)) {
      return false;
    }
    discarded = impl_->takeEvent(*context, event);
  }
  impl_->pendingEventCount_.fetch_sub(1, std::memory_order_acq_rel);
  return true;
}

bool IOManager::cancelEvent(int fd, Event event) {
  Impl::FdContext* context = impl_->findContext(fd);
  if (context == nullptr) {
    return false;
  }
  Impl::EventContext canceled;
  {
    std::lock_guard lock(context->mutex);
    const u32 event_mask = static_cast<u32>(event);
    if (!(context->events & event_mask)) {
      return false;
    }
    if (!impl_->updateInterest(*context, context->events & ~event_mask)) {
      return false;
    }
    canceled = impl_->takeEvent(*context, event);
  }
  impl_->pendingEventCount_.fetch_sub(1, std::memory_order_acq_rel);
  impl_->dispatch(std::move(canceled));
  return true;
}

bool IOManager::cancelAll(int fd) {
  Impl::FdContext* context = impl_->findContext(fd);
  if (context == nullptr) {
    return false;
  }
  Impl::EventContext read_context;
  Impl::EventContext write_context;
  std::size_t canceled = 0;
  {
    std::lock_guard lock(context->mutex);
    if (context->events == 0U) {
      return false;
    }
    const u32 old_events = context->events;
    if (!impl_->updateInterest(*context, 0U)) {
      return false;
    }
    if (old_events & static_cast<u32>(Event::READ)) {
      read_context = impl_->takeEvent(*context, Event::READ);
      ++canceled;
    }
    if (old_events & static_cast<u32>(Event::WRITE)) {
      write_context = impl_->takeEvent(*context, Event::WRITE);
      ++canceled;
    }
  }
  impl_->pendingEventCount_.fetch_sub(canceled, std::memory_order_acq_rel);
  impl_->dispatch(std::move(read_context));
  impl_->dispatch(std::move(write_context));
  return true;
}

bool IOManager::CancelFdAcrossManagers(int fd) {
  bool canceled = false;
  std::lock_guard registry_lock(GetIOManagerMutex());
  for (IOManager* manager : GetIOManagerRegistry()) {
    canceled = manager->cancelAll(fd) || canceled;
  }
  return canceled;
}

bool IOManager::CancelEventAcrossManagers(int fd, Event event) {
  bool canceled = false;
  std::lock_guard lock(GetIOManagerMutex());
  for (auto* manager : GetIOManagerRegistry()) {
    canceled = manager->cancelEvent(fd, event) || canceled;
  }
  return canceled;
}

IOManager* IOManager::GetThis() noexcept {
  return dynamic_cast<IOManager*>(Scheduler::GetThis());
}

u64 IOManager::registerCancellationAction(std::function<void()> action) {
  ASSERT_RETVAL2(action, INVALID64,
                 "wait cancellation action must not be empty");
  std::lock_guard lock(impl_->mutex_);
  if (impl_->shuttingDown_.load(std::memory_order_acquire)) {
    return 0;
  }
  const u64 key = ++impl_->nextWaitRegistration_;
  impl_->waitCancellations_.emplace(key, std::move(action));
  return key;
}

void IOManager::unregisterCancellationAction(u64 key) noexcept {
  [[maybe_unused]] std::function<void()> discarded;
  {
    std::lock_guard lock(impl_->mutex_);
    const auto it = impl_->waitCancellations_.find(key);
    if (it == impl_->waitCancellations_.end()) {
      return;
    }
    discarded = std::move(it->second);
    impl_->waitCancellations_.erase(it);
  }
}

bool IOManager::isShuttingDown() const noexcept {
  return impl_->shuttingDown_.load(std::memory_order_acquire);
}

void IOManager::tickle() {
  constexpr u64 ONE = 1;
  ssize_t result = 0;
  do {
    result = ::write(impl_->wakeFd_, &ONE, sizeof(ONE));
  } while (result < 0 && errno == EINTR);

  if (result < 0 && errno != EAGAIN) {
    LogEpollError("eventfd write", impl_->wakeFd_);
  }
}

bool IOManager::canStop(u64& timeout) {
  timeout = getNextTimer();
  return timeout == INVALID64 &&
         impl_->pendingEventCount_.load(std::memory_order_acquire) == 0 &&
         Scheduler::canStop();
}

bool IOManager::canStop() {
  u64 timeout = INVALID64;
  return canStop(timeout);
}

// FOCUSPOINT:重写了Scheduler的idle，在start里被调度
void IOManager::idle() {
  std::array<epoll_event, MAX_EPOLL_EVENTS> events{};
  while (true) {
    int ready_count = 0;
    do {
      u64 next_timeout = INVALID64;
      if (canStop(next_timeout)) {
        return;
      }
      const int timeout = next_timeout == INVALID64
                              ? MAX_EPOLL_TIMEOUT_MS
                              : static_cast<int>(std::min<u64>(
                                    next_timeout, MAX_EPOLL_TIMEOUT_MS));
      ready_count = ::epoll_wait(impl_->epollFd_, events.data(),
                                 static_cast<int>(events.size()), timeout);
    } while (ready_count < 0 && errno == EINTR);

    std::vector<TimerManager::Callback> callbacks;
    // 处理超时事件
    listExpiredCb(callbacks);
    if (!callbacks.empty()) {
      addTask(std::make_move_iterator(callbacks.begin()),
              std::make_move_iterator(callbacks.end()));
    }
    // 处理网络事件
    for (int index = 0; index < ready_count; ++index) {
      impl_->processReadyEvent(events[static_cast<std::size_t>(index)]);
    }
    Fiber::YieldToHold(Fiber::WaitReason::External);
  }
}

void IOManager::onTimerInsertedAtFront() { tickle(); }

void IOManager::onRunEnter() noexcept {
  t_prevHookEnable = IsHookEnable();
  SetHookEnable(true);
}

void IOManager::onRunExit() noexcept {
  SetHookEnable(t_prevHookEnable);
}

IOManager::~IOManager() {
  std::unordered_map<u64, std::function<void()>> cancellations;
  {
    std::lock_guard lock(impl_->mutex_);
    impl_->shuttingDown_.store(true, std::memory_order_release);
    cancellations.swap(impl_->waitCancellations_);
  }
  {
    std::lock_guard registry_lock(GetIOManagerMutex());
    GetIOManagerRegistry().erase(this);
  }

  for (auto& [_, cb] : cancellations) {
    cb();
  }
  cancelAllTimers();
  impl_->cancelEvents();
  try {
    Scheduler::stop();
  } catch (...) {
    std::terminate();
  }
  if (impl_->wakeFd_ >= 0) {
    ::close(impl_->wakeFd_);
  }
  if (impl_->epollFd_ >= 0) {
    ::close(impl_->epollFd_);
  }
}

}  // namespace droplet
