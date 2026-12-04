#include <droplet/db/connection_pool.h>

#include <algorithm>
#include <condition_variable>
#include <mutex>
#include <stdexcept>
#include <utility>
#include <vector>

namespace droplet::db {
using Clock = std::chrono::steady_clock;
static bool expired(Clock::time_point since, std::uint64_t limit) {
  const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
      Clock::now() - since);
  return limit && std::cmp_greater_equal(elapsed.count(), limit);
}
struct PoolState {
  struct Idle {
    std::unique_ptr<DbConnection> conn;
    Clock::time_point born, returned;
  };
  PoolConfig config;
  DbConnectionFactory::ptr factory;
  mutable std::mutex mutex;
  std::condition_variable cv;
  std::vector<Idle> idle;
  std::size_t total{};
  bool closed{};
};
ConnectionPool::ConnectionPool(DbConnectionFactory::ptr factory,
                               PoolConfig config, DbExecutor::ptr executor)
    : state_(std::make_shared<PoolState>()), executor_(std::move(executor)) {
  if (!factory || !config.max_size || config.min_idle > config.max_size)
    throw std::invalid_argument("Invalid connection pool configuration");
  auto& s = *state_;
  s.factory = std::move(factory);
  s.config = config;
  s.idle.reserve(config.max_size);
  for (; s.total < config.min_idle; ++s.total) {
    auto conn = s.factory->create();
    if (!conn) break;
    s.idle.push_back({std::move(*conn), Clock::now(), Clock::now()});
  }
}
ConnectionPool::~ConnectionPool() { close(); }
PooledConnection& PooledConnection::operator=(
    PooledConnection&& other) noexcept {
  PooledConnection old(std::move(other));
  state_.swap(old.state_);
  conn_.swap(old.conn_);
  std::swap(born_, old.born_);
  return *this;
}
PooledConnection::~PooledConnection() {
  if (!conn_) return;
  auto& s = *state_;
  {
    std::lock_guard lock(s.mutex);
    if (s.closed || conn_->hasError() || conn_->inTransaction() ||
        expired(born_, s.config.max_lifetime_ms))
      --s.total;
    else
      s.idle.push_back({std::move(conn_), born_, Clock::now()});
  }
  s.cv.notify_one();
}
DbResult<PooledConnection> ConnectionPool::acquire() {
  auto& s = *state_;
  auto deadline =
      Clock::now() + std::chrono::milliseconds(s.config.acquire_timeout_ms);
  std::unique_lock lock(s.mutex);
  for (;;) {
    if (s.closed)
      return std::unexpected(
          DbError{DbErrorCode::POOL_CLOSED, 0, {}, "Pool closed"});
    PooledConnection lease;
    lease.state_ = state_;
    if (!s.idle.empty()) {
      auto entry = std::move(s.idle.back());
      s.idle.pop_back();
      if (expired(entry.born, s.config.max_lifetime_ms)) {
        --s.total;
        continue;
      }
      lease.born_ = entry.born;
      lease.conn_ = std::move(entry.conn);
      if (expired(entry.returned, s.config.ping_idle_threshold_ms)) {
        lock.unlock();
        auto ping = lease->ping();
        lock.lock();
        if (!ping) {
          lease.conn_.reset();
          --s.total;
          continue;
        }
      }
    } else if (s.total < s.config.max_size) {
      ++s.total;
      lock.unlock();
      DbResult<std::unique_ptr<DbConnection>> conn;
      try {
        conn = s.factory->create();
      } catch (...) {
        lock.lock();
        --s.total;
        s.cv.notify_one();
        throw;
      }
      lock.lock();
      if (!conn) {
        --s.total;
        s.cv.notify_one();
        return std::unexpected(conn.error());
      }
      lease.conn_ = std::move(*conn);
      lease.born_ = Clock::now();
    } else {
      if (!s.cv.wait_until(lock, deadline, [&] {
            return s.closed || !s.idle.empty() || s.total < s.config.max_size;
          }))
        return std::unexpected(
            DbError{DbErrorCode::TIMEOUT, 0, {}, "Pool acquire timed out"});
      continue;
    }
    if (s.closed) {
      lock.unlock();
      return std::unexpected(
          DbError{DbErrorCode::POOL_CLOSED, 0, {}, "Pool closed"});
    }
    return lease;
  }
}
void ConnectionPool::evictIdle() {
  auto& s = *state_;
  std::lock_guard lock(s.mutex);
  auto remaining = s.idle.size();
  std::erase_if(s.idle, [&](const PoolState::Idle& entry) {
    if (expired(entry.born, s.config.max_lifetime_ms) ||
        (remaining > s.config.min_idle &&
         expired(entry.returned, s.config.idle_timeout_ms))) {
      --remaining;
      --s.total;
      return true;
    }
    return false;
  });
  s.cv.notify_all();
}
void ConnectionPool::close() {
  auto& s = *state_;
  std::lock_guard lock(s.mutex);
  s.closed = true;
  s.total -= s.idle.size();
  s.idle.clear();
  s.cv.notify_all();
}
PoolStats ConnectionPool::stats() const {
  auto& s = *state_;
  std::lock_guard lock(s.mutex);
  return {s.total, s.idle.size(), s.total - s.idle.size()};
}
DbResult<ExecuteResult> ConnectionPool::execute(std::string_view sql) {
  auto work = [this, sql]() -> DbResult<ExecuteResult> {
    auto lease = acquire();
    if (!lease) return std::unexpected(lease.error());
    return (*lease)->execute(sql);
  };
  return executor_ ? executor_->submit(work) : work();
}
QueryResult ConnectionPool::query(std::string_view sql) {
  auto work = [this, sql]() -> QueryResult {
    auto lease = acquire();
    if (!lease) return std::unexpected(lease.error());
    return (*lease)->query(sql);
  };
  return executor_ ? executor_->submit(work) : work();
}
}  // namespace droplet::db
