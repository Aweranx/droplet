#include <droplet/db.h>
#include <droplet/scheduler/iomanager.h>
#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <future>
#include <thread>

namespace droplet::db {
namespace {
using namespace std::chrono_literals;
class MockConnection final : public DbConnection {
 public:
  bool broken{}, transaction{}, fail_ping{};
  int pings{};
  bool hasError() const noexcept override { return broken; }
  bool inTransaction() const noexcept override { return transaction; }
  void close() noexcept override { broken = true; }
  DbResult<void> ping() override {
    ++pings;
    if (fail_ping)
      return std::unexpected(DbError{DbErrorCode::DISCONNECTED, 0, {}, {}});
    return {};
  }
  DbResult<ExecuteResult> execute(std::string_view) override {
    return ExecuteResult{};
  }
  QueryResult query(std::string_view) override { return {}; }
  DbResult<std::unique_ptr<Statement>> prepare(std::string_view) override {
    return {};
  }
  DbResult<std::unique_ptr<Transaction>> beginTransaction() override {
    return {};
  }
};
class MockFactory final : public DbConnectionFactory {
 public:
  std::atomic<int> created{};
  DbResult<std::unique_ptr<DbConnection>> create() override {
    ++created;
    return std::make_unique<MockConnection>();
  }
};
TEST(DbPool, CapacityTimeoutAndReturn) {
  auto factory = std::make_shared<MockFactory>();
  ConnectionPool pool(factory,
                      {.min_idle = 1, .max_size = 2, .acquire_timeout_ms = 30});
  EXPECT_EQ(pool.stats().idle, 1u);
  {
    auto first = pool.acquire();
    auto second = pool.acquire();
    ASSERT_TRUE(first && second);
    auto start = std::chrono::steady_clock::now();
    auto timeout = pool.acquire();
    ASSERT_FALSE(timeout);
    EXPECT_EQ(timeout.error().code, DbErrorCode::TIMEOUT);
    EXPECT_GE(std::chrono::steady_clock::now() - start, 30ms);
  }
  EXPECT_EQ(pool.stats().idle, 2u);
  EXPECT_EQ(factory->created.load(), 2);
}
TEST(DbPool, ReleaseAndCloseWakeWaiters) {
  ConnectionPool pool(std::make_shared<MockFactory>(), {.max_size = 1});
  auto lease = pool.acquire();
  ASSERT_TRUE(lease);
  auto wait = [&] {
    return std::async(std::launch::async, [&] { return pool.acquire(); });
  };
  auto waiter = wait();
  EXPECT_EQ(waiter.wait_for(10ms), std::future_status::timeout);
  lease = std::unexpected(DbError{});
  auto next = waiter.get();
  ASSERT_TRUE(next);
  waiter = wait();
  EXPECT_EQ(waiter.wait_for(10ms), std::future_status::timeout);
  pool.close();
  auto closed = waiter.get();
  ASSERT_FALSE(closed);
  EXPECT_EQ(closed.error().code, DbErrorCode::POOL_CLOSED);
}
TEST(DbPool, DiscardsDirtySessionsAndReplacesFailedPing) {
  auto f = std::make_shared<MockFactory>();
  ConnectionPool pool(f, {.max_size = 1, .ping_idle_threshold_ms = 1});
  for (bool dirty : {false, true}) {
    auto lease = pool.acquire();
    ASSERT_TRUE(lease);
    auto& c = static_cast<MockConnection&>(**lease);
    c.transaction = dirty;
    c.broken = !dirty;
  }
  EXPECT_EQ(pool.stats().total, 0u);
  {
    auto lease = pool.acquire();
    ASSERT_TRUE(lease);
    static_cast<MockConnection&>(**lease).fail_ping = true;
  }
  std::this_thread::sleep_for(5ms);
  ASSERT_TRUE(pool.acquire());
  EXPECT_EQ(f->created.load(), 4);
  std::this_thread::sleep_for(5ms);
  auto lease = pool.acquire();
  ASSERT_TRUE(lease);
  EXPECT_EQ(static_cast<MockConnection&>(**lease).pings, 1);
}
TEST(DbPool, EvictionHonorsIdleFloorAndLifetime) {
  auto f = std::make_shared<MockFactory>();
  ConnectionPool pool(f, {.min_idle = 1,
                          .max_size = 2,
                          .idle_timeout_ms = 1,
                          .max_lifetime_ms = 0});
  {
    auto a = pool.acquire();
    auto b = pool.acquire();
    ASSERT_TRUE(a && b);
  }
  std::this_thread::sleep_for(5ms);
  pool.evictIdle();
  EXPECT_EQ(pool.stats().idle, 1u);
  ConnectionPool short_lived(
      f, {.min_idle = 1, .max_size = 1, .max_lifetime_ms = 1});
  std::this_thread::sleep_for(5ms);
  short_lived.evictIdle();
  EXPECT_EQ(short_lived.stats().total, 0u);
}
TEST(DbExecutor, WorkerHooksAndBlockingSubmit) {
  std::atomic<int> started{}, ended{};
  DbExecutor executor(2, [&] { ++started; }, [&] { ++ended; });
  EXPECT_EQ(started.load(), 2);
  EXPECT_NE(executor.submit([] { return std::this_thread::get_id(); }),
            std::this_thread::get_id());
  EXPECT_THROW(executor.submit([] { throw std::runtime_error("DB failure"); }),
               std::runtime_error);
  executor.stop();
  EXPECT_EQ(ended.load(), 2);
  EXPECT_THROW(executor.submit([] {}), std::runtime_error);
}
TEST(DbExecutor, SingleIoThreadCanRunOtherFibersDuringSubmit) {
  DbExecutor executor(2);
  IOManager iom(1, false);
  std::promise<void> gate, finished;
  auto open = gate.get_future().share();
  std::atomic<int> completed{};
  for (int i = 0; i < 8; ++i) {
    iom.addTask([&, i] {
      auto owner = std::this_thread::get_id();
      auto value = executor.submit([&, i] {
        return open.wait_for(2s) == std::future_status::ready ? i : -1;
      });
      EXPECT_EQ(value, i);
      EXPECT_EQ(owner, std::this_thread::get_id());
      if (++completed == 8) finished.set_value();
    });
  }
  iom.addTask([&] { gate.set_value(); });
  EXPECT_EQ(finished.get_future().wait_for(10s), std::future_status::ready);
  iom.stop();
}
}  // namespace
}  // namespace droplet::db
