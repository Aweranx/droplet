#include <droplet/fiber/fiber.h>
#include <droplet/scheduler/iomanager.h>
#include <fcntl.h>
#include <gtest/gtest.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <future>
#include <stdexcept>

namespace {

using namespace std::chrono_literals;
using droplet::Fiber;
using droplet::IOManager;
using droplet::Timer;

constexpr auto kTimeout = 5s;

// 非阻塞管道用来产生可控的读事件，离开用例时自动关闭。
class Pipe final {
 public:
  Pipe() {
    if (::pipe2(fds_, O_NONBLOCK | O_CLOEXEC) != 0) {
      throw std::runtime_error("pipe2 failed");
    }
  }

  ~Pipe() {
    ::close(fds_[0]);
    ::close(fds_[1]);
  }

  Pipe(const Pipe&) = delete;
  Pipe& operator=(const Pipe&) = delete;

  [[nodiscard]] int readFd() const noexcept { return fds_[0]; }

  void writeByte() const {
    const char byte = 'x';
    EXPECT_EQ(::write(fds_[1], &byte, sizeof(byte)), 1);
  }

  void readByte() const {
    char byte = 0;
    EXPECT_EQ(::read(fds_[0], &byte, sizeof(byte)), 1);
    EXPECT_EQ(byte, 'x');
  }

 private:
  int fds_[2]{-1, -1};
};

TEST(TestIOManager, ReadEventDispatchesCallback) {
  Pipe pipe;
  std::promise<void> done;
  auto future = done.get_future();
  std::atomic<int> calls{0};
  // 最后构造 IOManager，保证 worker 先退出，再销毁回调引用的数据。
  IOManager iom(2, false, "io-read");

  ASSERT_EQ(iom.addEvent(pipe.readFd(), IOManager::Event::READ,
                         [&] {
                           EXPECT_EQ(IOManager::GetThis(), &iom);
                           pipe.readByte();
                           calls.fetch_add(1);
                           done.set_value();
                         }),
            0);
  pipe.writeByte();
  ASSERT_EQ(future.wait_for(kTimeout), std::future_status::ready);
  iom.stop();
  EXPECT_EQ(calls.load(), 1);
}

TEST(TestIOManager, DeleteEventDoesNotDispatchCallback) {
  Pipe pipe;
  std::promise<void> called;
  auto future = called.get_future();
  std::atomic<int> calls{0};
  IOManager iom(2, false, "io-delete");

  ASSERT_EQ(iom.addEvent(pipe.readFd(), IOManager::Event::READ,
                         [&] {
                           calls.fetch_add(1);
                           called.set_value();
                         }),
            0);
  ASSERT_TRUE(iom.delEvent(pipe.readFd(), IOManager::Event::READ));
  EXPECT_FALSE(iom.delEvent(pipe.readFd(), IOManager::Event::READ));
  // 删除后再使 fd 可读，原回调仍不应被执行。
  pipe.writeByte();
  EXPECT_EQ(future.wait_for(20ms), std::future_status::timeout);
  iom.stop();
  EXPECT_EQ(calls.load(), 0);
}

TEST(TestIOManager, CallerStopDrainsTimer) {
  std::atomic<bool> fired{false};
  IOManager iom(1, true, "io-caller");
  auto timer = iom.addTimer(2ms, [&] { fired.store(true); });
  ASSERT_NE(timer, nullptr);
  EXPECT_FALSE(fired.load());
  iom.stop();
  EXPECT_TRUE(fired.load());
}

TEST(TestIOManager, RestartExecutesNewTimer) {
  std::promise<void> done;
  auto future = done.get_future();
  IOManager iom(2, false, "io-restart");
  iom.stop();
  iom.start();
  auto timer = iom.addTimer(2ms, [&] { done.set_value(); });
  ASSERT_NE(timer, nullptr);
  ASSERT_EQ(future.wait_for(kTimeout), std::future_status::ready);
  iom.stop();
}

TEST(TestIOManager, ReadEventResumesWaitingFiber) {
  Pipe pipe;
  std::promise<int> registered;
  auto registered_future = registered.get_future();
  std::promise<void> resumed;
  auto resumed_future = resumed.get_future();
  IOManager iom(2, false, "io-fiber");

  iom.addTask([&] {
    EXPECT_EQ(IOManager::GetThis(), &iom);
    const int result = iom.addEvent(pipe.readFd(), IOManager::Event::READ);
    registered.set_value(result);
    ASSERT_EQ(result, 0);
    Fiber::YieldToHold(Fiber::WaitReason::IO);
    pipe.readByte();
    resumed.set_value();
  });
  ASSERT_EQ(registered_future.wait_for(kTimeout), std::future_status::ready);
  ASSERT_EQ(registered_future.get(), 0);
  pipe.writeByte();
  ASSERT_EQ(resumed_future.wait_for(kTimeout), std::future_status::ready);
  iom.stop();
}

TEST(TestIOManager, CancelEventDispatchesCallbackWithoutReadiness) {
  Pipe pipe;
  std::promise<void> canceled;
  auto future = canceled.get_future();
  IOManager iom(2, false, "io-cancel");

  ASSERT_EQ(iom.addEvent(pipe.readFd(), IOManager::Event::READ,
                         [&] { canceled.set_value(); }),
            0);
  // 不写管道，验证取消本身就会调度等待方。
  ASSERT_TRUE(iom.cancelEvent(pipe.readFd(), IOManager::Event::READ));
  ASSERT_EQ(future.wait_for(kTimeout), std::future_status::ready);
  EXPECT_FALSE(iom.cancelEvent(pipe.readFd(), IOManager::Event::READ));
  iom.stop();
}

TEST(TestIOManager, CancelAllDispatchesCallbackAndClearsEvents) {
  Pipe pipe;
  std::promise<void> canceled;
  auto future = canceled.get_future();
  IOManager iom(2, false, "io-cancel-all");

  ASSERT_EQ(iom.addEvent(pipe.readFd(), IOManager::Event::READ,
                         [&] { canceled.set_value(); }),
            0);
  ASSERT_TRUE(iom.cancelAll(pipe.readFd()));
  ASSERT_EQ(future.wait_for(kTimeout), std::future_status::ready);
  EXPECT_FALSE(iom.cancelAll(pipe.readFd()));
  iom.stop();
}

TEST(TestIOManager, OneShotTimerWakesEventLoop) {
  std::promise<void> done;
  auto future = done.get_future();
  std::atomic<int> calls{0};
  IOManager iom(2, false, "io-timer");

  auto timer = iom.addTimer(5ms, [&] {
    calls.fetch_add(1);
    done.set_value();
  });
  ASSERT_NE(timer, nullptr);
  ASSERT_EQ(future.wait_for(kTimeout), std::future_status::ready);
  iom.stop();
  EXPECT_EQ(calls.load(), 1);
}

TEST(TestIOManager, RecurringTimerCancelsItself) {
  std::atomic<int> calls{0};
  std::promise<void> done;
  auto future = done.get_future();
  std::promise<Timer::ptr> published;
  auto timer_future = published.get_future().share();
  // 单 worker 避免其他线程在第三次回调取消前又投递一次到期回调。
  IOManager iom(1, false, "io-recurring");

  // 回调通过 future 获取句柄，避免读取尚未赋值的局部 shared_ptr。
  auto timer = iom.addTimer(
      2ms,
      [&, timer_future] {
        const auto current_timer = timer_future.get();
        if (calls.fetch_add(1) + 1 == 3) {
          EXPECT_TRUE(current_timer->cancel());
          done.set_value();
        }
      },
      true);
  published.set_value(timer);
  ASSERT_NE(timer, nullptr);
  const auto status = future.wait_for(kTimeout);
  // 即使用例超时，也停止循环定时器，让 IOManager 能正常收尾。
  (void)timer->cancel();
  iom.stop();
  ASSERT_EQ(status, std::future_status::ready);
  EXPECT_EQ(calls.load(), 3);
}

}  // namespace
