#include <droplet/db/db_executor.h>
#include <droplet/scheduler/iomanager.h>
#include <droplet/utils/thread_utils.h>

#include <condition_variable>
#include <deque>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <vector>

namespace droplet::db {
struct DbExecutor::Impl {
  std::mutex mutex;
  std::once_flag joined;
  std::condition_variable cv;
  std::deque<std::function<void()>> queue;
  std::vector<std::thread> workers;
  bool stopped{};
};
DbExecutor::DbExecutor(std::size_t threads, std::function<void()> init,
                       std::function<void()> exit)
    : impl_(std::make_unique<Impl>()) {
  if (!threads) throw std::invalid_argument("DB executor needs a worker");
  try {
    for (std::size_t i = 0; i < threads; ++i) {
      std::promise<void> ready;
      auto started = ready.get_future();
      impl_->workers.emplace_back([this, init, exit,
                                   ready = std::move(ready)]() mutable {
        try {
          if (init) init();
          ready.set_value();
        } catch (...) {
          ready.set_exception(std::current_exception());
          return;
        }
        for (;;) {
          std::function<void()> job;
          {
            std::unique_lock lock(impl_->mutex);
            impl_->cv.wait(
                lock, [&] { return impl_->stopped || !impl_->queue.empty(); });
            if (impl_->queue.empty()) break;
            job = std::move(impl_->queue.front());
            impl_->queue.pop_front();
          }
          job();
        }
        if (exit) exit();
      });
      started.get();
    }
  } catch (...) {
    stop();
    throw;
  }
}
DbExecutor::~DbExecutor() { stop(); }
void DbExecutor::stop() {
  std::call_once(impl_->joined, [&] {
    {
      std::lock_guard lock(impl_->mutex);
      impl_->stopped = true;
    }
    impl_->cv.notify_all();
    for (auto& worker : impl_->workers) worker.join();
  });
}
void DbExecutor::dispatch(std::function<void()> fn) {
  auto* iom = IOManager::GetThis();
  auto fiber = iom ? Fiber::GetThis() : nullptr;
  bool suspend = fiber && fiber.get() != Scheduler::GetMainFiber() &&
                 fiber->getState() == Fiber::State::EXEC;
  // External jobs do not contribute to IOManager's pending I/O count.
  // Keep a scheduler registration until this fiber has actually resumed.
  struct Pending {
    Timer::ptr timer;
    ~Pending() {
      if (timer) timer->cancel();
    }
  } pending;
  if (suspend) {
    pending.timer = iom->addTimer(std::chrono::hours(24), [] {}, true);
    auto owner = GetThreadId();
    fn = [work = std::move(fn), iom, fiber, owner] {
      work();
      // The owner can run this callback only after the submitting fiber yields.
      iom->addTask(
          [iom, fiber, owner] {
            if (fiber->wake()) iom->addTask(fiber, owner);
          },
          owner);
    };
  }
  {
    std::lock_guard lock(impl_->mutex);
    if (impl_->stopped) throw std::runtime_error("DB executor stopped");
    impl_->queue.push_back(std::move(fn));
  }
  impl_->cv.notify_one();
  if (suspend) Fiber::YieldToHold(Fiber::WaitReason::External);
}
}  // namespace droplet::db
