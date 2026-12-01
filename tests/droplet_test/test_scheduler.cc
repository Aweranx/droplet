#include <droplet/fiber/fiber.h>
#include <droplet/scheduler/scheduler.h>
#include <droplet/utils/thread_utils.h>
#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <functional>
#include <future>
#include <stdexcept>
#include <thread>
#include <vector>

namespace {

using namespace std::chrono_literals;
using droplet::Fiber;
using droplet::GetThreadId;
using droplet::Scheduler;
using droplet::SchedulerSwitcher;

constexpr auto kTaskTimeout = 5s;
std::atomic<int> g_function_counter{0};

void FunctionTask() {
  g_function_counter.fetch_add(1, std::memory_order_relaxed);
}

TEST(TestScheduler, ExecutesCallbacksAndReschedulesReadyFiber) {
  g_function_counter.store(0, std::memory_order_relaxed);
  std::atomic<int> callback_count{0};
  std::atomic<int> fiber_steps{0};
  std::promise<void> fiber_done;
  auto fiber_done_future = fiber_done.get_future();

  // 调度器最后构造，确保退出用例时先回收 worker，再销毁任务引用的数据。
  Scheduler scheduler(3, false, "s-basic");
  scheduler.start();
  scheduler.addTask(&FunctionTask);

  for (int index = 0; index < 64; ++index) {
    scheduler.addTask([&] {
      EXPECT_EQ(Scheduler::GetThis(), &scheduler);
      callback_count.fetch_add(1, std::memory_order_relaxed);
    });
  }

  // callback 首次执行时包装成 Fiber；READY 后以同一个 Fiber 重新入队。
  scheduler.addTask([&] {
    for (int step = 0; step < 3; ++step) {
      fiber_steps.fetch_add(1, std::memory_order_relaxed);
      if (step != 2) {
        Fiber::YieldToReady();
      }
    }
    fiber_done.set_value();
  });

  ASSERT_EQ(fiber_done_future.wait_for(kTaskTimeout), std::future_status::ready)
      << "READY fiber was not rescheduled";
  scheduler.stop();
  EXPECT_EQ(callback_count.load(std::memory_order_relaxed), 64);
  EXPECT_EQ(fiber_steps.load(std::memory_order_relaxed), 3);
  EXPECT_EQ(g_function_counter.load(std::memory_order_relaxed), 1);
}

TEST(TestScheduler, ExplicitlyScheduledWaitingFiberResumes) {
  std::promise<Fiber::ptr> suspended;
  auto suspended_future = suspended.get_future();
  std::promise<void> resumed;
  auto resumed_future = resumed.get_future();
  Scheduler scheduler(2, false, "s-waiting");
  scheduler.start();

  scheduler.addTask([&] {
    suspended.set_value(Fiber::GetThis());
    Fiber::YieldToHold(Fiber::WaitReason::External);
    resumed.set_value();
  });
  ASSERT_EQ(suspended_future.wait_for(kTaskTimeout), std::future_status::ready)
      << "fiber did not publish its waiting handle";
  Fiber::ptr fiber = suspended_future.get();
  ASSERT_NE(fiber, nullptr);

  // 发布句柄发生在 yield 前，因此需要等待状态确实变成 WAITING。
  const auto deadline = std::chrono::steady_clock::now() + kTaskTimeout;
  while (fiber->getState() != Fiber::State::WAITING &&
         std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(100us);
  }
  ASSERT_EQ(fiber->getState(), Fiber::State::WAITING);
  EXPECT_EQ(fiber->getWaitReason(), Fiber::WaitReason::External);
  EXPECT_EQ(resumed_future.wait_for(0s), std::future_status::timeout);

  // fetchTask() 会唤醒被显式重新投递的 WAITING 协程。
  scheduler.addTask(fiber);
  ASSERT_EQ(resumed_future.wait_for(kTaskTimeout), std::future_status::ready)
      << "explicitly scheduled WAITING fiber did not resume";
  scheduler.stop();
  EXPECT_EQ(fiber->getState(), Fiber::State::TERM);
  EXPECT_EQ(fiber->getWaitReason(), Fiber::WaitReason::None);
}

// 线程亲和性和重启
TEST(TestScheduler, HonorsThreadAffinityAndCanRestart) {
  std::promise<Scheduler::ThreadId> selected_thread;
  auto selected_thread_future = selected_thread.get_future();
  constexpr int kTaskCount = 32;
  std::atomic<int> completed{0};
  std::promise<void> all_done;
  auto all_done_future = all_done.get_future();
  std::promise<void> restarted;
  auto restarted_future = restarted.get_future();
  Scheduler scheduler(2, false, "s-affinity");
  scheduler.start();

  scheduler.addTask([&] { selected_thread.set_value(GetThreadId()); });
  ASSERT_EQ(selected_thread_future.wait_for(kTaskTimeout),
            std::future_status::ready)
      << "could not discover a scheduler worker thread";
  const Scheduler::ThreadId thread_id = selected_thread_future.get();
  EXPECT_NE(thread_id, Scheduler::ANYTHREAD);

  for (int index = 0; index < kTaskCount; ++index) {
    scheduler.addTask(
        [&, thread_id] {
          EXPECT_EQ(GetThreadId(), thread_id);
          if (completed.fetch_add(1, std::memory_order_acq_rel) + 1 ==
              kTaskCount) {
            all_done.set_value();
          }
        },
        thread_id);
  }
  ASSERT_EQ(all_done_future.wait_for(kTaskTimeout), std::future_status::ready)
      << "thread-affine tasks timed out";
  scheduler.stop();
  EXPECT_EQ(completed.load(std::memory_order_relaxed), kTaskCount);

  // stop 后重新创建 worker，验证同一个 Scheduler 可以再次启动。
  scheduler.start();
  scheduler.addTask([&] { restarted.set_value(); });
  ASSERT_EQ(restarted_future.wait_for(kTaskTimeout), std::future_status::ready)
      << "restarted scheduler did not execute tasks";
  scheduler.stop();
}

TEST(TestScheduler, SchedulerSwitcherMigratesAndReturnsToSource) {
  std::promise<void> finished;
  auto finished_future = finished.get_future();
  std::atomic<Scheduler::ThreadId> first_thread{Scheduler::ANYTHREAD};
  std::atomic<Scheduler::ThreadId> second_thread{Scheduler::ANYTHREAD};
  std::atomic<Scheduler::ThreadId> returned_thread{Scheduler::ANYTHREAD};
  Scheduler first(1, false, "s-first");
  Scheduler second(1, false, "s-second");
  first.start();
  second.start();

  first.addTask([&] {
    EXPECT_EQ(Scheduler::GetThis(), &first);
    first_thread.store(GetThreadId(), std::memory_order_relaxed);
    {
      // 构造时迁移到 second，析构时自动投递回 first。
      SchedulerSwitcher switcher(&second);
      EXPECT_EQ(Scheduler::GetThis(), &second);
      second_thread.store(GetThreadId(), std::memory_order_relaxed);
    }
    EXPECT_EQ(Scheduler::GetThis(), &first);
    returned_thread.store(GetThreadId(), std::memory_order_relaxed);
    finished.set_value();
  });

  ASSERT_EQ(finished_future.wait_for(kTaskTimeout), std::future_status::ready)
      << "SchedulerSwitcher migration timed out";
  first.stop();
  second.stop();
  EXPECT_NE(first_thread.load(std::memory_order_relaxed),
            second_thread.load(std::memory_order_relaxed));
  EXPECT_EQ(first_thread.load(std::memory_order_relaxed),
            returned_thread.load(std::memory_order_relaxed));
}

TEST(TestScheduler, CallerDrainsBatchDespiteCallbackException) {
  std::atomic<int> executions{0};
  std::vector<std::function<void()>> callbacks;
  callbacks.emplace_back([&] {
    executions.fetch_add(1, std::memory_order_relaxed);
  });
  callbacks.emplace_back([] {
    throw std::runtime_error("expected scheduler test failure");
  });
  callbacks.emplace_back([&] {
    executions.fetch_add(1, std::memory_order_relaxed);
  });

  // 只有 caller、没有 worker；stop() 恢复 rootFiber_ 排空批量任务。
  Scheduler scheduler(1, true, "s-caller");
  EXPECT_EQ(Scheduler::GetThis(), &scheduler);
  ASSERT_NE(Scheduler::GetMainFiber(), nullptr);
  scheduler.start();
  scheduler.addTask(callbacks.begin(), callbacks.end());
  EXPECT_EQ(executions.load(std::memory_order_relaxed), 0);
  scheduler.stop();
  EXPECT_EQ(executions.load(std::memory_order_relaxed), 2);
}

}  // namespace
