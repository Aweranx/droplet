#include <arpa/inet.h>
#include <droplet/hook/fd_manager.h>
#include <droplet/hook/hook.h>
#include <droplet/scheduler/iomanager.h>
#include <gtest/gtest.h>
#include <netinet/in.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <future>
#include <string>

namespace {

using namespace std::chrono_literals;
using droplet::FdCtx;
using droplet::FdManager;
using droplet::IOManager;

constexpr auto kTimeout = 2s;

class ScopedHookEnable final {
 public:
  explicit ScopedHookEnable(bool enabled = true) noexcept
      : previous_(droplet::IsHookEnable()) {
    droplet::SetHookEnable(enabled);
  }
  ~ScopedHookEnable() noexcept { droplet::SetHookEnable(previous_); }

  ScopedHookEnable(const ScopedHookEnable&) = delete;
  ScopedHookEnable& operator=(const ScopedHookEnable&) = delete;

 private:
  bool previous_;
};

class ScopedFd final {
 public:
  ScopedFd() = default;
  explicit ScopedFd(int fd) noexcept : fd_(fd) {}
  ~ScopedFd() noexcept { reset(); }

  ScopedFd(const ScopedFd&) = delete;
  ScopedFd& operator=(const ScopedFd&) = delete;

  [[nodiscard]] int get() const noexcept { return fd_; }

  void reset(int fd = -1) noexcept {
    if (fd_ >= 0) {
      ::close(fd_);
    }
    fd_ = fd;
  }

 private:
  int fd_{-1};
};

TEST(TestHook, SleepAndNanosleepRunConcurrentlyOnSingleWorker) {
  std::atomic<int> finished{0};
  std::promise<void> all_done;
  auto future = all_done.get_future();

  // 单 worker 线程：若两个 60ms 睡眠真正走协程挂起，总耗时应显著小于 120ms。
  IOManager iom(1, false, "hook-sleep");
  const auto start = std::chrono::steady_clock::now();

  iom.addTask([&] {
    ScopedHookEnable hook;
    EXPECT_EQ(::usleep(60'000), 0);
    if (finished.fetch_add(1, std::memory_order_acq_rel) + 1 == 2) {
      all_done.set_value();
    }
  });

  iom.addTask([&] {
    ScopedHookEnable hook;
    timespec req{0, 60'000'000L};
    EXPECT_EQ(::nanosleep(&req, nullptr), 0);
    if (finished.fetch_add(1, std::memory_order_acq_rel) + 1 == 2) {
      all_done.set_value();
    }
  });

  ASSERT_EQ(future.wait_for(kTimeout), std::future_status::ready);
  const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::steady_clock::now() - start);
  iom.stop();

  EXPECT_EQ(finished.load(), 2);
  EXPECT_LT(elapsed.count(), 110);
}

TEST(TestHook, FcntlAndIoctlHideKernelNonBlockFlag) {
  ScopedHookEnable hook;
  ScopedFd sock(::socket(AF_INET, SOCK_STREAM, 0));
  ASSERT_GE(sock.get(), 0);

  FdCtx::ptr ctx = FdManager::GetInstance().get(sock.get());
  ASSERT_NE(ctx, nullptr);
  EXPECT_TRUE(ctx->isSocket());
  EXPECT_TRUE(ctx->getSysNonBlock());
  EXPECT_FALSE(ctx->getUserNonBlock());

  // 用户未设 O_NONBLOCK，F_GETFL 应对用户隐藏内核态 O_NONBLOCK。
  const int initial_flags = ::fcntl(sock.get(), F_GETFL);
  ASSERT_GE(initial_flags, 0);
  EXPECT_EQ(initial_flags & O_NONBLOCK, 0);
  EXPECT_NE(fcntl_f(sock.get(), F_GETFL) & O_NONBLOCK, 0);

  // 用户显式设置 O_NONBLOCK 后，F_GETFL 应反映用户意图。
  ASSERT_EQ(::fcntl(sock.get(), F_SETFL, initial_flags | O_NONBLOCK), 0);
  EXPECT_TRUE(ctx->getUserNonBlock());
  EXPECT_NE(::fcntl(sock.get(), F_GETFL) & O_NONBLOCK, 0);

  // 用户通过 ioctl(FIONBIO, 0) 设回阻塞，内核仍必须保持 O_NONBLOCK。
  int nonblock = 0;
  ASSERT_EQ(::ioctl(sock.get(), FIONBIO, &nonblock), 0);
  EXPECT_FALSE(ctx->getUserNonBlock());
  EXPECT_EQ(::fcntl(sock.get(), F_GETFL) & O_NONBLOCK, 0);
  EXPECT_NE(fcntl_f(sock.get(), F_GETFL) & O_NONBLOCK, 0);
}

TEST(TestHook, SocketpairReadSuspendsUntilPeerWrites) {
  IOManager iom(1, false, "hook-rw");
  int sv[2]{-1, -1};
  {
    ScopedHookEnable hook;
    ASSERT_EQ(::socketpair(AF_UNIX, SOCK_STREAM, 0, sv), 0);
  }
  ScopedFd reader(sv[0]);
  ScopedFd writer(sv[1]);

  std::promise<std::string> received;
  auto future = received.get_future();

  iom.addTask([&] {
    ScopedHookEnable hook;
    char buf[16]{};
    const ssize_t n = ::read(reader.get(), buf, sizeof(buf));
    if (n > 0) {
      received.set_value(std::string(buf, static_cast<std::size_t>(n)));
    } else {
      received.set_value({});
    }
  });

  iom.addTask([&] {
    ScopedHookEnable hook;
    ::usleep(20'000);
    constexpr char payload[] = "ping";
    EXPECT_EQ(::write(writer.get(), payload, 4), 4);
  });

  ASSERT_EQ(future.wait_for(kTimeout), std::future_status::ready);
  EXPECT_EQ(future.get(), "ping");
  iom.stop();
}

TEST(TestHook, RecvTimeoutReturnsETimedOut) {
  IOManager iom(1, false, "hook-timeout");
  int sv[2]{-1, -1};
  {
    ScopedHookEnable hook;
    ASSERT_EQ(::socketpair(AF_UNIX, SOCK_STREAM, 0, sv), 0);
  }
  ScopedFd reader(sv[0]);
  ScopedFd peer(sv[1]);

  std::promise<std::pair<ssize_t, int>> result_promise;
  auto future = result_promise.get_future();

  iom.addTask([&] {
    ScopedHookEnable hook;
    timeval tv{0, 30'000};
    ASSERT_EQ(::setsockopt(reader.get(), SOL_SOCKET, SO_RCVTIMEO, &tv,
                           sizeof(tv)),
              0);
    char buf[16]{};
    const ssize_t n = ::recv(reader.get(), buf, sizeof(buf), 0);
    result_promise.set_value({n, errno});
  });

  ASSERT_EQ(future.wait_for(kTimeout), std::future_status::ready);
  const auto [n, err] = future.get();
  EXPECT_EQ(n, -1);
  EXPECT_EQ(err, ETIMEDOUT);
  iom.stop();
}

TEST(TestHook, ConnectAndAcceptWorkThroughHook) {
  IOManager iom(2, false, "hook-tcp");

  ScopedFd listener;
  {
    ScopedHookEnable hook;
    listener.reset(::socket(AF_INET, SOCK_STREAM, 0));
  }
  ASSERT_GE(listener.get(), 0);

  int reuse = 1;
  ASSERT_EQ(::setsockopt(listener.get(), SOL_SOCKET, SO_REUSEADDR, &reuse,
                         sizeof(reuse)),
            0);

  sockaddr_in bind_addr{};
  bind_addr.sin_family = AF_INET;
  bind_addr.sin_port = htons(0);
  ASSERT_EQ(::inet_pton(AF_INET, "127.0.0.1", &bind_addr.sin_addr), 1);
  ASSERT_EQ(::bind(listener.get(), reinterpret_cast<sockaddr*>(&bind_addr),
                   sizeof(bind_addr)),
            0);
  ASSERT_EQ(::listen(listener.get(), 8), 0);

  sockaddr_in local_addr{};
  socklen_t local_len = sizeof(local_addr);
  ASSERT_EQ(::getsockname(listener.get(),
                          reinterpret_cast<sockaddr*>(&local_addr), &local_len),
            0);

  std::promise<std::string> server_got;
  std::promise<std::string> client_got;
  auto server_future = server_got.get_future();
  auto client_future = client_got.get_future();

  iom.addTask([&] {
    ScopedHookEnable hook;
    sockaddr_in peer_addr{};
    socklen_t peer_len = sizeof(peer_addr);
    ScopedFd conn(::accept(listener.get(),
                           reinterpret_cast<sockaddr*>(&peer_addr), &peer_len));
    if (conn.get() < 0) {
      server_got.set_value({});
      return;
    }
    char buf[16]{};
    const ssize_t n = ::read(conn.get(), buf, sizeof(buf));
    server_got.set_value(
        n > 0 ? std::string(buf, static_cast<std::size_t>(n)) : std::string{});
    EXPECT_EQ(::write(conn.get(), "ok", 2), 2);
  });

  iom.addTask([&] {
    ScopedHookEnable hook;
    ScopedFd client(::socket(AF_INET, SOCK_STREAM, 0));
    if (client.get() < 0) {
      client_got.set_value({});
      return;
    }
    const int rc = ::connect_with_timeout(
        client.get(), reinterpret_cast<const sockaddr*>(&local_addr),
        sizeof(local_addr), 1000);
    if (rc != 0) {
      client_got.set_value({});
      return;
    }
    EXPECT_EQ(::write(client.get(), "hi", 2), 2);
    char buf[16]{};
    const ssize_t n = ::read(client.get(), buf, sizeof(buf));
    client_got.set_value(
        n > 0 ? std::string(buf, static_cast<std::size_t>(n)) : std::string{});
  });

  ASSERT_EQ(server_future.wait_for(kTimeout), std::future_status::ready);
  ASSERT_EQ(client_future.wait_for(kTimeout), std::future_status::ready);
  EXPECT_EQ(server_future.get(), "hi");
  EXPECT_EQ(client_future.get(), "ok");
  iom.stop();
}

TEST(TestHook, CloseWakesBlockedReaderAcrossManagers) {
  IOManager iom(2, false, "hook-close");
  int sv[2]{-1, -1};
  {
    ScopedHookEnable hook;
    ASSERT_EQ(::socketpair(AF_UNIX, SOCK_STREAM, 0, sv), 0);
  }
  ScopedFd peer(sv[1]);
  const int reader_fd = sv[0];

  std::promise<void> started;
  auto started_future = started.get_future();
  std::promise<std::pair<ssize_t, int>> read_result;
  auto read_future = read_result.get_future();

  iom.addTask([&] {
    ScopedHookEnable hook;
    started.set_value();
    char buf[16]{};
    const ssize_t n = ::read(reader_fd, buf, sizeof(buf));
    read_result.set_value({n, errno});
  });

  ASSERT_EQ(started_future.wait_for(kTimeout), std::future_status::ready);
  std::this_thread::sleep_for(20ms);
  ASSERT_EQ(::close(reader_fd), 0);

  ASSERT_EQ(read_future.wait_for(kTimeout), std::future_status::ready);
  const auto [n, err] = read_future.get();
  EXPECT_EQ(n, -1);
  EXPECT_TRUE(err == EBADF || err == ECANCELED) << "unexpected errno=" << err;
  iom.stop();
}

TEST(TestHook, IOManagerDestructionCancelsPendingSleep) {
  std::promise<void> started;
  auto started_future = started.get_future();
  std::promise<std::pair<int, int>> sleep_result;
  auto sleep_future = sleep_result.get_future();

  const auto start = std::chrono::steady_clock::now();
  {
    IOManager iom(1, false, "hook-shutdown");
    iom.addTask([&] {
      ScopedHookEnable hook;
      started.set_value();
      timespec req{5, 0};
      timespec rem{0, 0};
      const int rt = ::nanosleep(&req, &rem);
      sleep_result.set_value({rt, errno});
    });
    ASSERT_EQ(started_future.wait_for(kTimeout), std::future_status::ready);
    std::this_thread::sleep_for(20ms);
  }  // 离开作用域触发 ~IOManager()，应立即打断 5s 睡眠

  const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::steady_clock::now() - start);
  ASSERT_EQ(sleep_future.wait_for(kTimeout), std::future_status::ready);
  const auto [rt, err] = sleep_future.get();
  EXPECT_EQ(rt, -1);
  EXPECT_EQ(err, EINTR);
  EXPECT_LT(elapsed.count(), 1000);
}

}  // namespace
