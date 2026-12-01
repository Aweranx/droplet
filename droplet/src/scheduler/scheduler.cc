#include <droplet/logger/log.h>
#include <droplet/scheduler/scheduler.h>
#include <droplet/utils/thread_utils.h>

#include <algorithm>
#include <chrono>
#include <exception>
#include <latch>
#include <mutex>
#include <ostream>
#include <string>
#include <utility>

namespace droplet {

namespace {
const LoggerPtr g_logger = DROPLET_LOG_NAME("system");
// 当前线程运行的scheduler，caller线程的可能会变化
thread_local Scheduler* t_scheduler = nullptr;
// 用来指代 Scheduler::run()（调度循环本身）运行在哪个协程里
// 只有caller线程需要
thread_local Fiber* t_schedulerFiber = nullptr;

[[nodiscard]] std::string WorkerName(const std::string& scheduler_name,
                                     std::size_t index) {
  const std::string base =
      scheduler_name.empty() ? "scheduler" : scheduler_name;
  return base + "_" + std::to_string(index);
}
}  // namespace

Scheduler::Scheduler(std::size_t thread_count, bool use_caller,
                     const std::string& name)
    : name_(name), useCaller_(use_caller) {
  if (thread_count <= 0) {
    throw std::invalid_argument("scheduler requires at least one thread");
  }
  // 使用caller线程一起工作
  if (useCaller_) {
    if (t_scheduler != nullptr) {
      throw std::logic_error(
          "the current thread already owns a caller scheduler");
    }
    --thread_count;
    rootThreadId_ = GetThreadId();
    threadIds_.push_back(rootThreadId_);
    // 为caller线程创建运行Scheduler::run()的协程
    rootFiber_ = std::make_shared<Fiber>([this]() { run(); });
    t_scheduler = this;
    t_schedulerFiber = rootFiber_.get();
    if (!name_.empty()) {
      SetThreadName(name_);
    }
  }
  threadCount_ = thread_count;
}

Scheduler::~Scheduler() {
  try {
    stop();
  } catch (...) {
    std::terminate();
  }
  if (t_scheduler == this) {
    t_scheduler = nullptr;
    t_schedulerFiber = nullptr;
  }
}

Scheduler* Scheduler::GetThis() noexcept { return t_scheduler; }
Fiber* Scheduler::GetMainFiber() noexcept { return t_schedulerFiber; }

// 只会在caller线程被调用
void Scheduler::start() {
  std::latch ready_latch(static_cast<std::ptrdiff_t>(threadCount_));
  {
    std::unique_lock<std::mutex> lock(mutex_);
    if (started_) {
      return;
    }
    if (rootFiber_) {
      const Fiber::State state = rootFiber_->getState();
      if (state == Fiber::State::TERM || state == Fiber::State::EXCEPT) {
        rootFiber_->reset([this]() { run(); });
      } else if (state != Fiber::State::INIT) {
        throw std::logic_error("caller scheduler root fiber is still active");
      }
    }

    autoStop_.store(false, std::memory_order_release);
    stopping_.store(false, std::memory_order_release);
    started_ = true;
    threads_.clear();
    threads_.reserve(threadCount_);

    try {
      for (std::size_t index = 0; index < threadCount_; ++index) {
        threads_.emplace_back([this, index, &ready_latch]() {
          SetThreadName(WorkerName(name_, index));
          {
            std::lock_guard<std::mutex> lock(mutex_);
            threadIds_.push_back(GetThreadId());
          }
          ready_latch.count_down();
          run();
        });
      }
    } catch (...) {
      tasks_.clear();
      autoStop_.store(true, std::memory_order_release);
      stopping_.store(true, std::memory_order_release);
      std::vector<std::thread> threads;
      threads.swap(threads_);
      started_ = false;
      lock.unlock();
      condition_.notify_all();

      for (std::thread& thread : threads) {
        if (thread.joinable()) {
          thread.join();
        }
      }

      throw;
    }
  }
  ready_latch.wait();
}

Scheduler::FetchResult Scheduler::fetchTask(ThreadId current_thread) {
  FetchResult result;
  std::lock_guard<std::mutex> lock(mutex_);

  for (auto it = tasks_.begin(); it != tasks_.end();) {
    if (!it->valid()) {
      it = tasks_.erase(it);
      continue;
    }
    // tickleOthers为true表示该任务绑定了其他的线程，需要通知其他线程
    if (it->threadId != ANYTHREAD && it->threadId != current_thread) {
      result.tickleOthers = true;
      ++it;
      continue;
    }
    if (Fiber::ptr* scheduled_fiber = it->fiber()) {
      Fiber::State state = (*scheduled_fiber)->getState();
      if (state == Fiber::State::TERM || state == Fiber::State::EXCEPT) {
        it = tasks_.erase(it);
        continue;
      }
      // retryPending表示当前有任务暂时取不了，稍后再检查
      // 协程还在执行，不能重复恢复
      if (state == Fiber::State::EXEC) {
        result.retryPending = true;
        ++it;
        continue;
      }
      // 尝试唤醒waitting协程失败，稍后再试
      if (state == Fiber::State::WAITING) {
        if (!(*scheduled_fiber)->wake()) {
          result.retryPending = true;
          ++it;
          continue;
        }
        state = (*scheduled_fiber)->getState();
      }
      if (state != Fiber::State::INIT && state != Fiber::State::READY) {
        ++it;
        continue;
      }
    }
    result.task = std::move(*it);
    tasks_.erase(it);
    activeThreadCount_.fetch_add(1, std::memory_order_acq_rel);
    break;
  }
  return result;
}

void Scheduler::setThis() noexcept { t_scheduler = this; }
void Scheduler::tickle() { condition_.notify_all(); }

void Scheduler::run() {
  // 主要是给caller线程切换scheduler用的
  Scheduler* const previous_scheduler = t_scheduler;
  Fiber* const previous_scheduler_fiber = t_schedulerFiber;

  setThis();
  onRunEnter();
  struct RunExitGuard {
    Scheduler* self;
    ~RunExitGuard() noexcept { self->onRunExit(); }
  } run_exit_guard{this};

  // worker线程在这里的Fiber::Current()是nullptr
  t_schedulerFiber = Fiber::Current();
  const ThreadId thread_id = GetThreadId();

  auto idle_fiber = std::make_shared<Fiber>([this]() { idle(); });
  // 如果fetchTask取出的是callback，用callback_fiber来包装
  Fiber::ptr callback_fiber;
  while (true) {
    FetchResult fetched = fetchTask(thread_id);
    if (fetched.tickleOthers) {
      tickle();
    }
    // FOCUSPOINT:当任务队列为空时，切到idle_fiber
    // 在iomanager中为epoll_wait阻塞，当epoll_wait带着任务返回，再接着fetchTask
    if (!fetched.task.valid()) {
      if (canStop()) {
        break;
      }
      if (fetched.retryPending) {
        std::this_thread::yield();
        continue;
      }

      idleThreadCount_.fetch_add(1, std::memory_order_acq_rel);

      try {
        Fiber::State idle_state = idle_fiber->getState();
        if (idle_state == Fiber::State::WAITING) {
          (void)idle_fiber->wake();
          idle_state = idle_fiber->getState();
        }
        if (idle_state == Fiber::State::INIT ||
            idle_state == Fiber::State::READY) {
          idle_fiber->resume();
        }
      } catch (const std::exception& exception) {
        LOG_ERROR << "scheduler=" << name_
                  << " idle fiber failed: " << exception.what();
      }
      idleThreadCount_.fetch_sub(1, std::memory_order_acq_rel);
      if (idle_fiber->getState() == Fiber::State::EXCEPT) {
        reportFiberFailure(idle_fiber);
        break;
      }
      if (idle_fiber->getState() == Fiber::State::TERM) {
        break;
      }
      continue;
    }

    Fiber::ptr running_fiber;
    const bool callback_task = fetched.task.callback() != nullptr;
    // 将取到的FiberOrCallback处理给running_fiber
    if (Fiber::ptr* fiber = fetched.task.fiber()) {
      running_fiber = std::move(*fiber);
    } else if (Callback* callback = fetched.task.callback()) {
      if (callback_fiber &&
          (callback_fiber->getState() == Fiber::State::TERM ||
           callback_fiber->getState() == Fiber::State::EXCEPT)) {
        callback_fiber->reset(std::move(*callback));
      } else {
        callback_fiber = std::make_shared<Fiber>(std::move(*callback));
      }
      running_fiber = callback_fiber;
    }
    Fiber::State suspend_state = Fiber::State::EXCEPT;
    bool resumed = false;
    try {
      suspend_state = running_fiber->resume();
      resumed = true;
    } catch (const std::exception& exception) {
      LOG_ERROR << "scheduler=" << name_
                << " could not resume fiber=" << running_fiber->getId() << ": "
                << exception.what();
    } catch (...) {
      LOG_ERROR << "scheduler=" << name_
                << " could not resume fiber=" << running_fiber->getId()
                << ": unknown error";
    }

    const Fiber::State state =
        resumed ? suspend_state : running_fiber->getState();
    // task中调用Fiber::YieldToReady();就重新投递
    if (state == Fiber::State::READY) {
      addTask(running_fiber);
      if (callback_task) {
        callback_fiber.reset();
      }
    } else if (state == Fiber::State::WAITING) {
      if (callback_task) {
        callback_fiber.reset();
      }
    } else if (state == Fiber::State::EXCEPT) {
      reportFiberFailure(running_fiber);
    }
    taskFinished();
  }

  t_scheduler = previous_scheduler;
  t_schedulerFiber = previous_scheduler_fiber;
}

void Scheduler::taskFinished() noexcept {
  {
    std::lock_guard<std::mutex> lock(mutex_);
    activeThreadCount_.fetch_sub(1, std::memory_order_acq_rel);
  }
  // 可能有其他线程等待当前线程任务完成一起退出
  condition_.notify_all();
}

bool Scheduler::hasRunnableTaskNoLock(ThreadId current_thread) const {
  for (const Task& task : tasks_) {
    if (task.valid() &&
        (task.threadId == ANYTHREAD || task.threadId == current_thread)) {
      return true;
    }
  }
  return false;
}

void Scheduler::idle() {
  const ThreadId thread_id = GetThreadId();
  while (!canStop()) {
    std::unique_lock<std::mutex> lock(mutex_);
    condition_.wait(lock, [this, thread_id]() {
      return hasRunnableTaskNoLock(thread_id) || canStopNoLock();
    });
    lock.unlock();
    // idle阻塞自己，回到run继续循环
    if (!canStop()) {
      Fiber::YieldToHold(Fiber::WaitReason::External);
    }
  }
}

void Scheduler::stop() {
  // 只能在caller线程调用，和start一样
  if (GetThis() == this && (!useCaller_ || GetThreadId() != rootThreadId_)) {
    throw std::logic_error(
        "Scheduler::stop cannot join its current worker thread");
  }
  if (useCaller_ && GetThreadId() != rootThreadId_) {
    throw std::logic_error(
        "a caller scheduler must be stopped by its construction thread");
  }

  std::size_t wake_count = 0;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    autoStop_.store(true, std::memory_order_release);
    stopping_.store(true, std::memory_order_release);
    if (!started_ && threads_.empty() && tasks_.empty()) {
      return;
    }
    wake_count = threadCount_ + (rootFiber_ ? 1U : 0U);
  }
  condition_.notify_all();
  for (std::size_t index = 0; index < wake_count; ++index) {
    // 用于给派生类定制自己的唤醒机制
    tickle();
  }
  // 处理caller线程的收尾工作
  // 主要适用于Scheduler scheduler(1, true);只有caller线程的情况
  if (rootFiber_ && !canStop()) {
    Fiber::State state = rootFiber_->getState();
    if (state == Fiber::State::WAITING) {
      (void)rootFiber_->wake();
      state = rootFiber_->getState();
    }
    if (state == Fiber::State::INIT || state == Fiber::State::READY) {
      rootFiber_->resume();
    }
    if (rootFiber_->getState() == Fiber::State::EXCEPT) {
      reportFiberFailure(rootFiber_);
    }
  }
  // 清理worker线程和id
  std::vector<std::thread> threads;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    threads.swap(threads_);
  }
  for (std::thread& thread : threads) {
    if (thread.joinable()) {
      thread.join();
    }
  }
  {
    std::lock_guard<std::mutex> lock(mutex_);
    started_ = false;
    if (useCaller_) {
      threadIds_.erase(
          std::remove_if(threadIds_.begin(), threadIds_.end(),
                         [this](ThreadId id) { return id != rootThreadId_; }),
          threadIds_.end());
    } else {
      threadIds_.clear();
    }
  }
}

bool Scheduler::canStopNoLock() const noexcept {
  return autoStop_.load(std::memory_order_acquire) &&
         stopping_.load(std::memory_order_acquire) && tasks_.empty() &&
         activeThreadCount_.load(std::memory_order_acquire) == 0;
}
bool Scheduler::canStop() {
  std::lock_guard<std::mutex> lock(mutex_);
  return canStopNoLock();
}

void Scheduler::reportFiberFailure(const Fiber::ptr& fiber) const noexcept {
  try {
    fiber->rethrowIfFailed();
  } catch (const std::exception& exception) {
    LOG_ERROR << "scheduler=" << name_ << " fiber=" << fiber->getId()
              << " failed: " << exception.what();
  } catch (...) {
    LOG_ERROR << "scheduler=" << name_ << " fiber=" << fiber->getId()
              << " failed with an unknown exception";
  }
}

// 哪个scheduler调用switchTo，就投递给谁
void Scheduler::switchTo(ThreadId thread_id) {
  Scheduler* const source = GetThis();
  // 目标就是当前线程，无需切换
  if (source == this &&
      (thread_id == ANYTHREAD || thread_id == GetThreadId())) {
    return;
  }
  Fiber::ptr current = Fiber::GetThis();
  if (!current) {
    throw std::logic_error("Scheduler::switchTo must be called inside a Fiber");
  }
  addTask(current, thread_id);
  Fiber::YieldToHold(Fiber::WaitReason::External);
}

std::ostream& Scheduler::dump(std::ostream& output) const {
  std::lock_guard<std::mutex> lock(mutex_);
  output << "[Scheduler name=" << name_ << " workers=" << threadCount_
         << " active=" << activeThreadCount_.load(std::memory_order_acquire)
         << " idle=" << idleThreadCount_.load(std::memory_order_acquire)
         << " stopping=" << stopping_.load(std::memory_order_acquire)
         << "]\n    ";
  for (std::size_t index = 0; index < threadIds_.size(); ++index) {
    if (index != 0) {
      output << ", ";
    }
    output << threadIds_[index];
  }
  return output;
}

SchedulerSwitcher::SchedulerSwitcher(Scheduler* target)
    : caller_(Scheduler::GetThis()) {
  if (target != nullptr) {
    target->switchTo();
  }
}

SchedulerSwitcher::~SchedulerSwitcher() noexcept {
  if (caller_ == nullptr) {
    return;
  }
  try {
    caller_->switchTo();
  } catch (const std::exception& exception) {
    LOG_ERROR << "SchedulerSwitcher could not return to the caller: "
              << exception.what();
  } catch (...) {
    LOG_ERROR
        << "SchedulerSwitcher could not return to the caller: unknown error";
  }
}

}  // namespace droplet
