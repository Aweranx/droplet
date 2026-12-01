#include <droplet/fiber/fiber.h>
#include <droplet/types.h>
#include <gtest/gtest.h>

#include <atomic>
#include <memory>
#include <stdexcept>
#include <thread>
#include <vector>

namespace {

using droplet::Fiber;

struct DestructionProbe {
  explicit DestructionProbe(std::atomic<int>& destructions)
      : count(destructions) {}

  ~DestructionProbe() { count.fetch_add(1, std::memory_order_relaxed); }

  std::atomic<int>& count;
};

class TestFiber : public ::testing::Test {
 protected:
  void SetUp() override { baseline_ = Fiber::TotalFibers(); }

  // 每个用例销毁局部协程后，检查生命周期计数是否恢复。
  void TearDown() override {
    EXPECT_EQ(Fiber::TotalFibers(), baseline_) << "fiber lifetime counter leaked";
  }

 private:
  u64 baseline_ = 0;
};

TEST_F(TestFiber, YieldToReadyPreservesExecutionOrder) {
  std::vector<int> steps;
  Fiber::ptr fiber = std::make_shared<Fiber>([&] {
    // 使用非致命断言，检查失败后仍继续执行协程的挂起流程。
    EXPECT_EQ(Fiber::Current(), fiber.get())
        << "Current() did not return running fiber";
    EXPECT_EQ(Fiber::GetThis(), fiber)
        << "GetThis() did not preserve shared ownership";
    EXPECT_EQ(Fiber::GetFiberId(), fiber->getId()) << "running fiber id mismatch";
    steps.push_back(1);
    Fiber::YieldToReady();
    steps.push_back(3);
  });

  ASSERT_EQ(fiber->getState(), Fiber::State::INIT)
      << "new fiber must start in INIT";
  EXPECT_EQ(fiber->resume(), Fiber::State::READY);
  ASSERT_EQ(fiber->getState(), Fiber::State::READY)
      << "yielded fiber must be READY";
  steps.push_back(2);
  EXPECT_EQ(fiber->resume(), Fiber::State::TERM);
  EXPECT_EQ(fiber->getState(), Fiber::State::TERM)
      << "completed fiber must be TERM";
  EXPECT_EQ(steps, (std::vector<int>{1, 2, 3}))
      << "fiber execution order mismatch";
  EXPECT_EQ(Fiber::Current(), nullptr)
      << "caller must not be reported as a fiber";
  EXPECT_EQ(Fiber::GetFiberId(), 0U) << "caller fiber id must be zero";
}

// 测试 wake
TEST_F(TestFiber, WaitingFiberRequiresExactlyOneSuccessfulWake) {
  int executions = 0;
  auto fiber = std::make_shared<Fiber>([&] {
    ++executions;
    Fiber::YieldToHold(Fiber::WaitReason::IO);
    ++executions;
  });

  EXPECT_EQ(fiber->resume(), Fiber::State::WAITING);
  ASSERT_EQ(fiber->getState(), Fiber::State::WAITING)
      << "held fiber must be WAITING";
  EXPECT_EQ(fiber->getWaitReason(), Fiber::WaitReason::IO)
      << "wait reason was not retained";
  // 没有 wake 直接 resume 会抛异常
  EXPECT_THROW(fiber->resume(), std::logic_error)
      << "WAITING fiber resumed without wake()";

  // 多个线程竞争唤醒，但只有一个线程能完成 WAITING -> READY。
  std::atomic<int> successful_wakes{0};
  std::vector<std::thread> wake_threads;
  for (int index = 0; index < 8; ++index) {
    wake_threads.emplace_back([&] {
      if (fiber->wake()) {
        successful_wakes.fetch_add(1, std::memory_order_relaxed);
      }
    });
  }
  for (std::thread& thread : wake_threads) {
    thread.join();
  }

  EXPECT_EQ(successful_wakes.load(std::memory_order_relaxed), 1);
  ASSERT_EQ(fiber->getState(), Fiber::State::READY);
  EXPECT_EQ(fiber->getWaitReason(), Fiber::WaitReason::None)
      << "wake() must clear wait reason";
  EXPECT_EQ(fiber->resume(), Fiber::State::TERM);
  EXPECT_EQ(fiber->getState(), Fiber::State::TERM)
      << "woken fiber did not terminate";
  EXPECT_EQ(executions, 2) << "woken fiber did not resume at suspension point";
}

TEST_F(TestFiber, ExceptionCanBeRethrownAndResetClearsFailure) {
  auto fiber = std::make_shared<Fiber>([] {
    throw std::runtime_error("fiber failure");
  });
  const u64 id = fiber->getId();

  EXPECT_EQ(fiber->resume(), Fiber::State::EXCEPT);
  ASSERT_EQ(fiber->getState(), Fiber::State::EXCEPT)
      << "throwing fiber must be EXCEPT";
  ASSERT_NE(fiber->getException(), nullptr)
      << "fiber exception was not retained";
  try {
    fiber->rethrowIfFailed();
    ADD_FAILURE() << "original fiber exception was not rethrown";
  } catch (const std::runtime_error& exception) {
    EXPECT_STREQ(exception.what(), "fiber failure");
  }

  bool reset_flag = false;
  fiber->reset([&] { reset_flag = true; });
  ASSERT_EQ(fiber->getState(), Fiber::State::INIT)
      << "reset fiber must return to INIT";
  EXPECT_EQ(fiber->getException(), nullptr)
      << "reset fiber retained old exception";
  EXPECT_EQ(fiber->getId(), id) << "reset must preserve fiber identity";
  EXPECT_EQ(fiber->resume(), Fiber::State::TERM);
  EXPECT_TRUE(reset_flag) << "reset task did not complete";
  EXPECT_EQ(fiber->getState(), Fiber::State::TERM)
      << "reset task did not complete";
}

TEST_F(TestFiber, ValidatesStackSizeAndSupportsCustomStackOptions) {
  Fiber::Options invalid_options;
  invalid_options.stackSize = 1;
  EXPECT_THROW(std::make_shared<Fiber>([] {}, invalid_options),
               std::invalid_argument)
      << "invalid stack size was accepted";

  Fiber::Options options;
  options.stackSize = Fiber::DEFAULT_STACK_SIZE * 2;
  options.guardPage = false;
  auto fiber = std::make_shared<Fiber>([] {}, options);
  EXPECT_EQ(fiber->getStackSize(), options.stackSize)
      << "custom stack size was not retained";
  EXPECT_FALSE(fiber->hasGuardPage()) << "guard-page option was not retained";
  EXPECT_EQ(fiber->resume(), Fiber::State::TERM);
  EXPECT_EQ(fiber->getState(), Fiber::State::TERM)
      << "custom-stack fiber did not terminate";
}

TEST_F(TestFiber, NestedFiberResumeRestoresOuterCurrent) {
  std::vector<int> steps;
  Fiber::ptr outer = std::make_shared<Fiber>([&] {
    steps.push_back(1);
    auto inner = std::make_shared<Fiber>([&] {
      steps.push_back(3);
      Fiber::YieldToReady();
      steps.push_back(5);
    });
    Fiber::YieldToReady();
    EXPECT_EQ(inner->resume(), Fiber::State::READY);
    EXPECT_EQ(Fiber::Current(), outer.get())
        << "nested yield did not restore outer fiber";
    steps.push_back(4);
    EXPECT_EQ(inner->resume(), Fiber::State::TERM);
    EXPECT_EQ(inner->getState(), Fiber::State::TERM)
        << "nested fiber did not terminate";
    steps.push_back(6);
  });

  EXPECT_EQ(outer->resume(), Fiber::State::READY);
  steps.push_back(2);
  EXPECT_EQ(outer->resume(), Fiber::State::TERM);
  EXPECT_EQ(outer->getState(), Fiber::State::TERM)
      << "outer fiber did not terminate";
  EXPECT_EQ(steps, (std::vector<int>{1, 2, 3, 4, 5, 6}))
      << "nested caller switching is incorrect";
}

TEST_F(TestFiber, DestroyingSuspendedFiberUnwindsStackObjects) {
  std::atomic<int> destructions{0};
  auto fiber = std::make_shared<Fiber>([&] {
    DestructionProbe probe(destructions);
    Fiber::YieldToHold();
  });

  EXPECT_EQ(fiber->resume(), Fiber::State::WAITING);
  ASSERT_EQ(fiber->getState(), Fiber::State::WAITING)
      << "fiber did not suspend before destruction";
  fiber.reset();
  EXPECT_EQ(destructions.load(std::memory_order_relaxed), 1)
      << "fiber did not unwind stack objects";
}

TEST_F(TestFiber, MigratedFiberResumesOnWorkerThread) {
  std::thread::id first_thread;
  std::thread::id second_thread;
  auto fiber = std::make_shared<Fiber>([&] {
    first_thread = std::this_thread::get_id();
    Fiber::YieldToReady();
    second_thread = std::this_thread::get_id();
  });

  EXPECT_EQ(fiber->resume(), Fiber::State::READY);
  std::thread worker([fiber] { EXPECT_EQ(fiber->resume(), Fiber::State::TERM); });
  worker.join();
  EXPECT_EQ(fiber->getState(), Fiber::State::TERM)
      << "migrated fiber did not terminate";
  EXPECT_NE(first_thread, second_thread)
      << "fiber did not resume on the worker thread";
}

// 测试parked
TEST_F(TestFiber, ConcurrentContextHandoffCompletesReliably) {
  for (int i = 0; i < 2000; ++i) {
    std::atomic<bool> entered{false};
    std::atomic<bool> completed{false};
    auto fiber = std::make_shared<Fiber>([&] {
      entered.store(true, std::memory_order_release);
      Fiber::YieldToReady();
      completed.store(true, std::memory_order_release);
    });

    std::thread first_resume([fiber] { fiber->resume(); });
    while (!entered.load(std::memory_order_acquire)) {
      std::this_thread::yield();
    }
    while (fiber->getState() != Fiber::State::READY) {
      std::this_thread::yield();
    }
    EXPECT_EQ(fiber->resume(), Fiber::State::TERM);
    first_resume.join();
    ASSERT_TRUE(completed.load(std::memory_order_acquire))
        << "concurrent context handoff lost execution at iteration " << i;
    ASSERT_EQ(fiber->getState(), Fiber::State::TERM)
        << "concurrent context handoff did not terminate at iteration " << i;
  }
}

}  // namespace
