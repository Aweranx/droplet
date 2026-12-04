#include <droplet/redis/redis_pool.h>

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

struct RedisPoolState {
  struct IdleEntry {
    std::unique_ptr<RedisClient> client;
    Clock::time_point born;
    Clock::time_point idle_since;
  };

  RedisConfig redis_cfg;
  RedisPoolConfig pool_cfg;
  mutable std::mutex mutex;
  std::condition_variable cv;
  std::deque<IdleEntry> idle;
  std::size_t total{0};
  bool closed{false};

  RedisPoolState(RedisConfig rcfg, RedisPoolConfig pcfg)
      : redis_cfg(std::move(rcfg)), pool_cfg(pcfg) {
    if (pool_cfg.max_size == 0) pool_cfg.max_size = 1;
    if (pool_cfg.min_idle > pool_cfg.max_size)
      pool_cfg.min_idle = pool_cfg.max_size;
  }

  void release(std::unique_ptr<RedisClient> client, Clock::time_point born) {
    if (!client) return;
    const auto now = Clock::now();
    std::unique_lock lock(mutex);
    if (!closed && client->isConnected() && !client->hasError() &&
        !Expired(born, pool_cfg.max_lifetime_ms, now)) {
      idle.push_back({std::move(client), born, now});
    } else {
      client.reset();
      if (total > 0) --total;
    }
    lock.unlock();
    cv.notify_one();
  }
};

PooledRedis& PooledRedis::operator=(PooledRedis&& other) noexcept {
  if (this != &other) {
    if (state_ && client_) state_->release(std::move(client_), born_);
    state_ = std::move(other.state_);
    client_ = std::move(other.client_);
    born_ = other.born_;
  }
  return *this;
}

PooledRedis::~PooledRedis() {
  if (state_ && client_) state_->release(std::move(client_), born_);
}

RedisPool::RedisPool(RedisConfig redis_config, RedisPoolConfig pool_config)
    : state_(std::make_shared<RedisPoolState>(std::move(redis_config),
                                              pool_config)) {}

RedisPool::~RedisPool() { close(); }

RedisResult<PooledRedis> RedisPool::acquire() {
  const auto deadline =
      Clock::now() + std::chrono::milliseconds(state_->pool_cfg.acquire_timeout_ms);

  for (;;) {
    std::unique_ptr<RedisClient> candidate;
    Clock::time_point born{};
    Clock::time_point idle_since{};
    bool need_create = false;

    {
      const bool in_hooked_fiber =
          (IOManager::GetThis() != nullptr && IsHookEnable());
      if (in_hooked_fiber) {
        // FOCUSPOINT: 在 IOManager 协程中禁止调用 OS 级 cv.wait_until 阻塞 IO 线程，
        // 否则当并发协程数 > max_size 时会饿死/死锁同线程上的 epoll 事件；
        // 改用被 hook 的 usleep(1ms) 挂起当前协程并让出执行权。
        for (;;) {
          {
            std::lock_guard lock(state_->mutex);
            if (state_->closed) {
              return std::unexpected(
                  RedisError{RedisErrorCode::POOL_CLOSED, "RedisPool is closed"});
            }
            if (!state_->idle.empty()) {
              auto entry = std::move(state_->idle.front());
              state_->idle.pop_front();
              candidate = std::move(entry.client);
              born = entry.born;
              idle_since = entry.idle_since;
              break;
            }
            if (state_->total < state_->pool_cfg.max_size) {
              ++state_->total;
              need_create = true;
              break;
            }
          }
          const auto now = Clock::now();
          if (now >= deadline) {
            return std::unexpected(
                RedisError{RedisErrorCode::TIMEOUT, "RedisPool acquire timed out"});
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
                 state_->total < state_->pool_cfg.max_size;
        });
        if (state_->closed) {
          return std::unexpected(
              RedisError{RedisErrorCode::POOL_CLOSED, "RedisPool is closed"});
        }
        if (!ready) {
          return std::unexpected(
              RedisError{RedisErrorCode::TIMEOUT, "RedisPool acquire timed out"});
        }
        if (!state_->idle.empty()) {
          auto entry = std::move(state_->idle.front());
          state_->idle.pop_front();
          candidate = std::move(entry.client);
          born = entry.born;
          idle_since = entry.idle_since;
        } else {
          ++state_->total;
          need_create = true;
        }
      }
    }

    if (need_create) {
      auto client = std::make_unique<RedisClient>(state_->redis_cfg);
      if (auto r = client->connect(); !r) {
        {
          std::lock_guard lock(state_->mutex);
          if (state_->total > 0) --state_->total;
        }
        state_->cv.notify_one();
        return std::unexpected(r.error());
      }
      PooledRedis lease;
      lease.state_ = state_;
      lease.client_ = std::move(client);
      lease.born_ = Clock::now();
      return lease;
    }

    const auto now = Clock::now();
    bool usable = candidate && candidate->isConnected() &&
                  !Expired(born, state_->pool_cfg.max_lifetime_ms, now);
    if (usable &&
        Expired(idle_since, state_->pool_cfg.ping_idle_threshold_ms, now)) {
      usable = candidate->ping().has_value();
    }
    if (usable) {
      PooledRedis lease;
      lease.state_ = state_;
      lease.client_ = std::move(candidate);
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

void RedisPool::evictIdle() {
  const auto now = Clock::now();
  std::deque<RedisPoolState::IdleEntry> dropped;
  {
    std::lock_guard lock(state_->mutex);
    std::deque<RedisPoolState::IdleEntry> kept;
    while (!state_->idle.empty()) {
      auto entry = std::move(state_->idle.front());
      state_->idle.pop_front();
      const bool expired_life =
          Expired(entry.born, state_->pool_cfg.max_lifetime_ms, now);
      const bool expired_idle =
          Expired(entry.idle_since, state_->pool_cfg.idle_timeout_ms, now) &&
          (kept.size() + state_->idle.size() >= state_->pool_cfg.min_idle);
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

void RedisPool::close() {
  std::deque<RedisPoolState::IdleEntry> to_close;
  {
    std::lock_guard lock(state_->mutex);
    state_->closed = true;
    state_->total -= state_->idle.size();
    to_close.swap(state_->idle);
  }
  state_->cv.notify_all();
  to_close.clear();
}

RedisPoolStats RedisPool::stats() const {
  std::lock_guard lock(state_->mutex);
  const std::size_t idle_cnt = state_->idle.size();
  return {state_->total, idle_cnt,
          state_->total >= idle_cnt ? state_->total - idle_cnt : 0};
}

RedisResult<std::optional<std::string>> RedisPool::get(std::string_view key) {
  auto c = acquire();
  if (!c) return std::unexpected(c.error());
  return (*c)->get(key);
}

RedisResult<void> RedisPool::set(std::string_view key, std::string_view value,
                                 std::int64_t ttl_seconds) {
  auto c = acquire();
  if (!c) return std::unexpected(c.error());
  return (*c)->set(key, value, ttl_seconds);
}

RedisResult<std::int64_t> RedisPool::del(std::string_view key) {
  auto c = acquire();
  if (!c) return std::unexpected(c.error());
  return (*c)->del(key);
}

RedisResult<bool> RedisPool::exists(std::string_view key) {
  auto c = acquire();
  if (!c) return std::unexpected(c.error());
  return (*c)->exists(key);
}

RedisResult<bool> RedisPool::expire(std::string_view key,
                                    std::int64_t ttl_seconds) {
  auto c = acquire();
  if (!c) return std::unexpected(c.error());
  return (*c)->expire(key, ttl_seconds);
}

RedisResult<std::int64_t> RedisPool::incr(std::string_view key) {
  auto c = acquire();
  if (!c) return std::unexpected(c.error());
  return (*c)->incr(key);
}

RedisResult<std::int64_t> RedisPool::incrBy(std::string_view key,
                                            std::int64_t delta) {
  auto c = acquire();
  if (!c) return std::unexpected(c.error());
  return (*c)->incrBy(key, delta);
}

RedisResult<RedisValue> RedisPool::eval(
    std::string_view script, std::span<const std::string_view> keys,
    std::span<const std::string_view> args) {
  auto c = acquire();
  if (!c) return std::unexpected(c.error());
  return (*c)->eval(script, keys, args);
}

}  // namespace droplet::redis
