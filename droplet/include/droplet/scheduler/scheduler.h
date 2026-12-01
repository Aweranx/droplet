#pragma once

#include <droplet/export.h>
#include <droplet/fiber/fiber.h>
#include <droplet/types.h>

#include <atomic>
#include <concepts>
#include <condition_variable>
#include <functional>
#include <iosfwd>
#include <list>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "droplet/utils/noncopyable.h"

namespace droplet {

class DROPLET_API Scheduler : public Noncopyable {
 public:
  using ptr = std::shared_ptr<Scheduler>;
  using ThreadId = u64;

  static constexpr ThreadId ANYTHREAD = 0;

  explicit Scheduler(std::size_t thread_count = 1, bool use_caller = true,
                     const std::string& name = "");

  virtual ~Scheduler();

  [[nodiscard]] const std::string& getName() const noexcept { return name_; }
  [[nodiscard]] static Scheduler* GetThis() noexcept;
  [[nodiscard]] static Fiber* GetMainFiber() noexcept;

  void start();
  void stop();

  template <typename FiberOrCallback>
  void addTask(FiberOrCallback&& task, ThreadId thread_id = ANYTHREAD) {
    bool need_tickle = false;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      need_tickle =
          scheduleNoLock(std::forward<FiberOrCallback>(task), thread_id);
    }
    if (need_tickle) {
      tickle();
    }
  }

  template <typename InputIterator>
  void addTask(InputIterator begin, InputIterator end) {
    bool need_tickle = false;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      while (begin != end) {
        need_tickle = scheduleNoLock(*begin, ANYTHREAD) || need_tickle;
        ++begin;
      }
    }
    if (need_tickle) {
      tickle();
    }
  }

  void switchTo(ThreadId thread_id = ANYTHREAD);

  std::ostream& dump(std::ostream& output) const;

 protected:
  virtual void tickle();

  void run();

  [[nodiscard]] virtual bool canStop();

  virtual void idle();

  virtual void onRunEnter() noexcept {}
  virtual void onRunExit() noexcept {}

  void setThis() noexcept;

  [[nodiscard]] bool hasIdleThreads() const noexcept {
    return idleThreadCount_.load(std::memory_order_acquire) != 0;
  }

 private:
  using Callback = std::function<void()>;
  using Work = std::variant<std::monostate, Fiber::ptr, Callback>;

  struct Task {
    Work work;
    ThreadId threadId{ANYTHREAD};

    Task() = default;

    Task(Fiber::ptr fiber, ThreadId thread_id)
        : work(std::move(fiber)), threadId(thread_id) {}

    Task(Callback callback, ThreadId thread_id)
        : work(std::move(callback)), threadId(thread_id) {}

    [[nodiscard]] Fiber::ptr* fiber() noexcept {
      return std::get_if<Fiber::ptr>(&work);
    }
    [[nodiscard]] Callback* callback() noexcept {
      return std::get_if<Callback>(&work);
    }

    [[nodiscard]] bool valid() const noexcept {
      if (const auto* value = std::get_if<Fiber::ptr>(&work)) {
        return static_cast<bool>(*value);
      }
      if (const auto* value = std::get_if<Callback>(&work)) {
        return static_cast<bool>(*value);
      }
      return false;
    }
  };

  struct FetchResult {
    Task task;
    bool tickleOthers{false};
    bool retryPending{false};
  };

  [[nodiscard]] static Task MakeTask(Fiber::ptr fiber, ThreadId thread_id) {
    return Task(std::move(fiber), thread_id);
  }
  template <typename Callable>
    requires std::invocable<std::decay_t<Callable>&> &&
             std::constructible_from<Callback, Callable>
  [[nodiscard]] static Task MakeTask(Callable&& callback, ThreadId thread_id) {
    return Task(Callback(std::forward<Callable>(callback)), thread_id);
  }

  template <typename FiberOrCallback>
  bool scheduleNoLock(FiberOrCallback&& task, ThreadId thread_id) {
    Task t = MakeTask(std::forward<FiberOrCallback>(task), thread_id);
    if (!t.valid()) {
      return false;
    }
    const bool need_tickle = tasks_.empty() || hasIdleThreads();
    tasks_.emplace_back(std::move(t));
    return need_tickle;
  }

  // get task from tasks_ according current_thread
  [[nodiscard]] FetchResult fetchTask(ThreadId current_thread);

  [[nodiscard]] bool hasRunnableTaskNoLock(ThreadId current_thread) const;

  [[nodiscard]] bool canStopNoLock() const noexcept;

  void taskFinished() noexcept;

  void reportFiberFailure(const Fiber::ptr& fiber) const noexcept;

 private:
  mutable std::mutex mutex_;
  std::condition_variable condition_;
  std::vector<std::thread> threads_;
  std::list<Task> tasks_;
  Fiber::ptr rootFiber_;
  std::string name_;
  bool useCaller_{false};
  bool started_{false};

 protected:
  std::vector<ThreadId> threadIds_;
  std::size_t threadCount_{0};
  std::atomic<std::size_t> activeThreadCount_{0};
  std::atomic<std::size_t> idleThreadCount_{0};
  std::atomic<bool> stopping_{true};
  std::atomic<bool> autoStop_{false};
  ThreadId rootThreadId_{ANYTHREAD};
};

class DROPLET_API SchedulerSwitcher final : public Noncopyable {
 public:
  explicit SchedulerSwitcher(Scheduler* target = nullptr);
  ~SchedulerSwitcher() noexcept;

 private:
  Scheduler* caller_{nullptr};
};

}  // namespace droplet
