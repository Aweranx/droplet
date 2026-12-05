#include <droplet/redis/client.h>

#include <droplet/hook/hook.h>
#include <droplet/scheduler/iomanager.h>
#include <unistd.h>

#include <algorithm>
#include <condition_variable>
#include <deque>
#include <mutex>

namespace droplet::redis {

namespace {
using Clock = std::chrono::steady_clock;

bool Expired(Clock::time_point since, std::uint64_t ms, Clock::time_point now) {
  return ms > 0 &&
         std::chrono::duration_cast<std::chrono::milliseconds>(now - since)
                 .count() >= static_cast<std::int64_t>(ms);
}
}  // namespace

struct ClientState {
  struct IdleEntry {
    std::unique_ptr<Connection> conn;
    Clock::time_point born;
    Clock::time_point idle_since;
  };

  Options options;
  mutable std::mutex mutex;
  std::condition_variable cv;
  std::deque<IdleEntry> idle;
  std::size_t total{0};
  bool closed{false};

  explicit ClientState(Options opts) : options(std::move(opts)) {
    if (options.max_pool_size == 0) options.max_pool_size = 1;
    if (options.min_idle > options.max_pool_size) {
      options.min_idle = options.max_pool_size;
    }
  }

  void release(std::unique_ptr<Connection> conn, Clock::time_point born) {
    if (!conn) return;
    const auto now = Clock::now();
    std::unique_lock lock(mutex);
    if (!closed && conn->isConnected() && !conn->hasError() &&
        !Expired(born, options.max_lifetime_ms, now)) {
      idle.push_back({std::move(conn), born, now});
    } else {
      conn.reset();
      if (total > 0) --total;
    }
    lock.unlock();
    cv.notify_one();
  }
};

PooledConnection& PooledConnection::operator=(
    PooledConnection&& other) noexcept {
  if (this != &other) {
    if (state_ && conn_) state_->release(std::move(conn_), born_);
    state_ = std::move(other.state_);
    conn_ = std::move(other.conn_);
    born_ = other.born_;
  }
  return *this;
}

PooledConnection::~PooledConnection() {
  if (state_ && conn_) state_->release(std::move(conn_), born_);
}

Client::Client(Options options)
    : state_(std::make_shared<ClientState>(std::move(options))) {}

Client::~Client() { close(); }

Result<PooledConnection> Client::acquire() {
  const auto deadline =
      Clock::now() + std::chrono::milliseconds(state_->options.acquire_timeout_ms);

  for (;;) {
    std::unique_ptr<Connection> candidate;
    Clock::time_point born{};
    Clock::time_point idle_since{};
    bool need_create = false;

    {
      const bool in_hooked_fiber =
          (IOManager::GetThis() != nullptr && IsHookEnable());
      if (in_hooked_fiber) {
        // FOCUSPOINT: 在 IOManager 协程中禁止调用 OS 级 cv.wait_until 阻塞 IO 线程，
        // 否则当并发协程数 > max_pool_size 时会饿死/死锁同线程上的 epoll 事件；
        // 改用被 hook 的 usleep 挂起当前协程并让出执行权。
        for (;;) {
          {
            std::lock_guard lock(state_->mutex);
            if (state_->closed) {
              return std::unexpected(
                  Error{ErrorCode::POOL_CLOSED, "Redis Client is closed"});
            }
            if (!state_->idle.empty()) {
              auto entry = std::move(state_->idle.front());
              state_->idle.pop_front();
              candidate = std::move(entry.conn);
              born = entry.born;
              idle_since = entry.idle_since;
              break;
            }
            if (state_->total < state_->options.max_pool_size) {
              ++state_->total;
              need_create = true;
              break;
            }
          }
          const auto now = Clock::now();
          if (now >= deadline) {
            return std::unexpected(
                Error{ErrorCode::TIMEOUT, "Redis Client acquire timed out"});
          }
          const auto remain_us =
              std::chrono::duration_cast<std::chrono::microseconds>(deadline - now)
                  .count();
          const auto sleep_us = static_cast<useconds_t>(
              std::clamp<std::int64_t>(remain_us, 100, 1000));
          ::usleep(sleep_us);
        }
      } else {
        std::unique_lock lock(state_->mutex);
        const bool ready = state_->cv.wait_until(lock, deadline, [&] {
          return state_->closed || !state_->idle.empty() ||
                 state_->total < state_->options.max_pool_size;
        });
        if (state_->closed) {
          return std::unexpected(
              Error{ErrorCode::POOL_CLOSED, "Redis Client is closed"});
        }
        if (!ready) {
          return std::unexpected(
              Error{ErrorCode::TIMEOUT, "Redis Client acquire timed out"});
        }
        if (!state_->idle.empty()) {
          auto entry = std::move(state_->idle.front());
          state_->idle.pop_front();
          candidate = std::move(entry.conn);
          born = entry.born;
          idle_since = entry.idle_since;
        } else {
          ++state_->total;
          need_create = true;
        }
      }
    }

    if (need_create) {
      auto conn = std::make_unique<Connection>(state_->options);
      if (auto r = conn->connect(); !r) {
        {
          std::lock_guard lock(state_->mutex);
          if (state_->total > 0) --state_->total;
        }
        state_->cv.notify_one();
        return std::unexpected(r.error());
      }
      PooledConnection lease;
      lease.state_ = state_;
      lease.conn_ = std::move(conn);
      lease.born_ = Clock::now();
      return lease;
    }

    const auto now = Clock::now();
    bool usable = candidate && candidate->isConnected() &&
                  !Expired(born, state_->options.max_lifetime_ms, now);
    if (usable &&
        Expired(idle_since, state_->options.ping_idle_threshold_ms, now)) {
      usable = candidate->ping().has_value();
    }
    if (usable) {
      PooledConnection lease;
      lease.state_ = state_;
      lease.conn_ = std::move(candidate);
      lease.born_ = born;
      return lease;
    }

    // 失效连接直接销毁并扣减名额后继续下一轮借出/重建
    candidate.reset();
    {
      std::lock_guard lock(state_->mutex);
      if (state_->total > 0) --state_->total;
    }
    state_->cv.notify_one();
  }
}

void Client::evictIdle() {
  const auto now = Clock::now();
  std::deque<ClientState::IdleEntry> dropped;
  {
    std::lock_guard lock(state_->mutex);
    std::deque<ClientState::IdleEntry> kept;
    while (!state_->idle.empty()) {
      auto entry = std::move(state_->idle.front());
      state_->idle.pop_front();
      const bool expired_life =
          Expired(entry.born, state_->options.max_lifetime_ms, now);
      const bool expired_idle =
          Expired(entry.idle_since, state_->options.idle_timeout_ms, now) &&
          (kept.size() + state_->idle.size() >= state_->options.min_idle);
      if (expired_life || expired_idle) {
        if (state_->total > 0) --state_->total;
        dropped.push_back(std::move(entry));
      } else {
        kept.push_back(std::move(entry));
      }
    }
    state_->idle = std::move(kept);
  }
  if (!dropped.empty()) state_->cv.notify_all();
}

void Client::close() {
  std::deque<ClientState::IdleEntry> to_close;
  {
    std::lock_guard lock(state_->mutex);
    state_->closed = true;
    state_->total -= state_->idle.size();
    to_close.swap(state_->idle);
  }
  state_->cv.notify_all();
  to_close.clear();
}

PoolStats Client::stats() const {
  std::lock_guard lock(state_->mutex);
  const std::size_t idle_cnt = state_->idle.size();
  return {state_->total, idle_cnt,
          state_->total >= idle_cnt ? state_->total - idle_cnt : 0};
}

Result<void> Client::ping() {
  auto c = acquire();
  if (!c) return std::unexpected(c.error());
  return (*c)->ping();
}

Result<std::optional<std::string>> Client::get(std::string_view key) {
  auto c = acquire();
  if (!c) return std::unexpected(c.error());
  return (*c)->get(key);
}

Result<void> Client::set(std::string_view key, std::string_view value,
                         std::int64_t ttl_seconds) {
  auto c = acquire();
  if (!c) return std::unexpected(c.error());
  return (*c)->set(key, value, ttl_seconds);
}

Result<std::int64_t> Client::del(std::string_view key) {
  auto c = acquire();
  if (!c) return std::unexpected(c.error());
  return (*c)->del(key);
}

Result<bool> Client::exists(std::string_view key) {
  auto c = acquire();
  if (!c) return std::unexpected(c.error());
  return (*c)->exists(key);
}

Result<bool> Client::expire(std::string_view key, std::int64_t ttl_seconds) {
  auto c = acquire();
  if (!c) return std::unexpected(c.error());
  return (*c)->expire(key, ttl_seconds);
}

Result<std::int64_t> Client::incr(std::string_view key) {
  auto c = acquire();
  if (!c) return std::unexpected(c.error());
  return (*c)->incr(key);
}

Result<std::int64_t> Client::incrBy(std::string_view key, std::int64_t delta) {
  auto c = acquire();
  if (!c) return std::unexpected(c.error());
  return (*c)->incrBy(key, delta);
}

Result<std::int64_t> Client::hset(std::string_view key, std::string_view field,
                                  std::string_view value) {
  auto c = acquire();
  if (!c) return std::unexpected(c.error());
  return (*c)->hset(key, field, value);
}

Result<std::optional<std::string>> Client::hget(std::string_view key,
                                                std::string_view field) {
  auto c = acquire();
  if (!c) return std::unexpected(c.error());
  return (*c)->hget(key, field);
}

Result<std::int64_t> Client::hdel(std::string_view key,
                                  std::string_view field) {
  auto c = acquire();
  if (!c) return std::unexpected(c.error());
  return (*c)->hdel(key, field);
}

Result<Value> Client::eval(std::string_view script,
                           std::span<const std::string_view> keys,
                           std::span<const std::string_view> args) {
  auto c = acquire();
  if (!c) return std::unexpected(c.error());
  return (*c)->eval(script, keys, args);
}

}  // namespace droplet::redis
