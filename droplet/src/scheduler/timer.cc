#include <droplet/macros.h>
#include <droplet/scheduler/timer.h>
#include <droplet/types.h>

#include <algorithm>
#include <iterator>
#include <limits>
#include <mutex>
#include <set>
#include <shared_mutex>
#include <stdexcept>

namespace droplet {

namespace {

[[nodiscard]] Timer::Duration CheckedDuration(u64 milliseconds) {
  using Rep = Timer::Duration::rep;
  constexpr auto MAX = static_cast<u64>(std::numeric_limits<Rep>::max());
  if (milliseconds > MAX) {
    throw std::overflow_error("timer interval exceeds milliseconds range");
  }
  return Timer::Duration(static_cast<Rep>(milliseconds));
}

}  // namespace

struct Timer::Comparator {
  bool operator()(const Timer::ptr& lhs, const Timer::ptr& rhs) const noexcept {
    if (lhs == rhs) {
      return false;
    }
    if (!lhs) {
      return true;
    }
    if (!rhs) {
      return false;
    }
    if (lhs->next_ != rhs->next_) {
      return lhs->next_ < rhs->next_;
    }
    return lhs.get() < rhs.get();
  }
};

struct TimerManager::Impl {
  mutable std::shared_mutex mutex;
  std::set<Timer::ptr, Timer::Comparator> timers;
};

Timer::Timer(Duration interval, Callback callback, bool recurring,
             TimerManager* manager)
    : interval_(interval),
      next_(Clock::now() + interval),
      callback_(std::move(callback)),
      manager_(manager),
      recurring_(recurring) {}

bool Timer::cancel() {
  auto* manager = manager_.load();
  return manager != nullptr && manager->cancel(shared_from_this());
}

bool Timer::refresh() {
  auto* manager = manager_.load();
  return manager != nullptr && manager->refresh(shared_from_this());
}

bool Timer::reset(Duration interval, bool from_now) {
  auto* manager = manager_.load();
  return manager != nullptr &&
         manager->reset(shared_from_this(), interval, from_now);
}

bool Timer::reset(u64 milliseconds, bool from_now) {
  return reset(CheckedDuration(milliseconds), from_now);
}

TimerManager::TimerManager() : impl_(std::make_unique<Impl>()) {}
TimerManager::~TimerManager() { cancelAllTimers(); }

Timer::ptr TimerManager::addTimer(Duration interval, Callback callback,
                                  bool recurring) {
  ASSERT_RETVAL2(callback && (interval > Duration::zero() ||
                              (interval == Duration::zero() && !recurring)),
                 nullptr, "invalid params when adding timer");
  Timer::ptr timer(new Timer(interval, std::move(callback), recurring, this));
  bool inserted_at_front = false;
  {
    // 判断该timer是否插入在最前面
    std::unique_lock lock(impl_->mutex);
    const auto inserted_it = impl_->timers.insert(timer).first;
    inserted_at_front = inserted_it == impl_->timers.begin();
  }
  if (inserted_at_front) {
    onTimerInsertedAtFront();
  }
  return timer;
}

Timer::ptr TimerManager::addTimer(u64 milliseconds, Callback callback,
                                  bool recurring) {
  return addTimer(CheckedDuration(milliseconds), std::move(callback),
                  recurring);
}

Timer::ptr TimerManager::addConditionTimer(Duration interval, Callback callback,
                                           std::weak_ptr<void> condition,
                                           bool recurring) {
  ASSERT_RETVAL2(callback, nullptr,
                 "condition timer callback must not be empty");
  return addTimer(
      interval,
      [condition = std::move(condition),
       callback = std::move(callback)]() mutable {
        if (auto c = condition.lock()) {
          callback();
        }
      },
      recurring);
}

Timer::ptr TimerManager::addConditionTimer(u64 milliseconds, Callback callback,
                                           std::weak_ptr<void> condition,
                                           bool recurring) {
  return addConditionTimer(CheckedDuration(milliseconds), std::move(callback),
                           std::move(condition), recurring);
}

std::optional<TimerManager::Duration> TimerManager::getNextTimeout() const {
  std::shared_lock lock(impl_->mutex);
  if (impl_->timers.empty()) {
    return std::nullopt;
  }
  const Clock::time_point now = Clock::now();
  const Clock::time_point next = (*impl_->timers.begin())->next_;
  if (next <= now) {
    return Duration::zero();
  }
  return std::chrono::ceil<Duration>(next - now);
}

u64 TimerManager::getNextTimer() const {
  const std::optional<Duration> timeout = getNextTimeout();
  if (!timeout) {
    return INVALID64;
  }
  return static_cast<u64>(timeout->count());
}

void TimerManager::listExpiredCb(std::vector<Callback>& callbacks) {
  std::vector<Callback> expired_callbacks;
  const Clock::time_point now = Clock::now();
  {
    std::unique_lock lock(impl_->mutex);
    auto end = impl_->timers.begin();
    while (end != impl_->timers.end() && (*end)->next_ <= now) {
      ++end;
    }
    if (end == impl_->timers.begin()) {
      return;
    }

    std::vector<Timer::ptr> expired(impl_->timers.begin(), end);
    impl_->timers.erase(impl_->timers.begin(), end);
    expired_callbacks.reserve(expired.size());
    for (const Timer::ptr& timer : expired) {
      if (timer->recurring_) {
        expired_callbacks.push_back(timer->callback_);
        timer->next_ = now + timer->interval_;
        impl_->timers.insert(timer);
      } else {
        expired_callbacks.push_back(std::move(timer->callback_));
        timer->manager_ = nullptr;
      }
    }
  }
  callbacks.reserve(callbacks.size() + expired_callbacks.size());
  std::move(expired_callbacks.begin(), expired_callbacks.end(),
            std::back_inserter(callbacks));
}

bool TimerManager::hasTimer() const {
  std::shared_lock lock(impl_->mutex);
  return !impl_->timers.empty();
}

void TimerManager::cancelAllTimers() {
  // 如果callback捕获的对象析构时要获取impl_->mutex
  // 在lock存在期间就有可能造成死锁，所以需要利用discarded_callbacks
  // 把callback的生命周期延长到lock之后
  std::vector<Callback> discarded_callbacks;
  {
    std::unique_lock lock(impl_->mutex);
    discarded_callbacks.reserve(impl_->timers.size());
    for (const Timer::ptr& timer : impl_->timers) {
      timer->manager_ = nullptr;
      if (timer->callback_) {
        discarded_callbacks.push_back(std::move(timer->callback_));
      }
    }
    impl_->timers.clear();
  }
}

bool TimerManager::cancel(const Timer::ptr& timer) {
  [[maybe_unused]] Callback discarded_callback;
  {
    std::unique_lock lock(impl_->mutex);
    if (!timer || timer->manager_ != this || !timer->callback_) {
      return false;
    }
    const auto it = impl_->timers.find(timer);
    if (it == impl_->timers.end()) {
      return false;
    }
    impl_->timers.erase(it);
    timer->manager_ = nullptr;
    discarded_callback = std::move(timer->callback_);
  }
  return true;
}

bool TimerManager::refresh(const Timer::ptr& timer) {
  std::unique_lock lock(impl_->mutex);
  if (!timer || timer->manager_ != this || !timer->callback_) {
    return false;
  }
  const auto it = impl_->timers.find(timer);
  if (it == impl_->timers.end()) {
    return false;
  }
  impl_->timers.erase(it);
  timer->next_ = Clock::now() + timer->interval_;
  impl_->timers.insert(timer);
  return true;
}

bool TimerManager::reset(const Timer::ptr& timer, Duration interval,
                         bool from_now) {
  ASSERT_RETVAL(timer && (interval > Duration::zero() ||
                          (!timer->recurring_ && interval == Duration::zero())),
                false);
  bool inserted_at_front = false;
  {
    std::unique_lock lock(impl_->mutex);
    if (!timer || timer->manager_ != this || !timer->callback_) {
      return false;
    }
    const auto it = impl_->timers.find(timer);
    if (it == impl_->timers.end()) {
      return false;
    }
    const Clock::time_point start =
        from_now ? Clock::now() : timer->next_ - timer->interval_;
    impl_->timers.erase(it);
    timer->interval_ = interval;
    timer->next_ = start + interval;
    const auto inserted_it = impl_->timers.insert(timer).first;
    inserted_at_front = inserted_it == impl_->timers.begin();
  }
  if (inserted_at_front) {
    onTimerInsertedAtFront();
  }
  return true;
}

bool TimerManager::reset(const Timer::ptr& timer, u64 milliseconds,
                         bool from_now) {
  return reset(timer, CheckedDuration(milliseconds), from_now);
}

}  // namespace droplet
