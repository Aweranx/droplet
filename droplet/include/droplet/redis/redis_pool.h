#pragma once

#include <droplet/export.h>
#include <droplet/redis/redis_client.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace droplet::redis {

struct RedisPoolConfig {
  std::size_t min_idle{0};
  std::size_t max_size{16};
  std::uint64_t acquire_timeout_ms{3000};
  std::uint64_t idle_timeout_ms{60000};
  std::uint64_t max_lifetime_ms{3600000};
  std::uint64_t ping_idle_threshold_ms{30000};
};

struct RedisPoolStats {
  std::size_t total{0};
  std::size_t idle{0};
  std::size_t in_use{0};
};

struct RedisPoolState;

class DROPLET_API PooledRedis final {
 public:
  PooledRedis(PooledRedis&&) noexcept = default;
  PooledRedis& operator=(PooledRedis&&) noexcept;
  ~PooledRedis();

  PooledRedis(const PooledRedis&) = delete;
  PooledRedis& operator=(const PooledRedis&) = delete;

  RedisClient* operator->() const noexcept { return client_.get(); }
  RedisClient& operator*() const noexcept { return *client_; }

 private:
  friend class RedisPool;
  PooledRedis() = default;

  std::shared_ptr<RedisPoolState> state_;
  std::unique_ptr<RedisClient> client_;
  std::chrono::steady_clock::time_point born_{};
};

/**
 * @brief 线程安全的 Redis 连接池（支持 RAII 自动归还、空闲探活与脏连接丢弃）。
 */
class DROPLET_API RedisPool final {
 public:
  using ptr = std::shared_ptr<RedisPool>;

  explicit RedisPool(RedisConfig redis_config,
                     RedisPoolConfig pool_config = {});
  ~RedisPool();

  RedisPool(const RedisPool&) = delete;
  RedisPool& operator=(const RedisPool&) = delete;

  [[nodiscard]] RedisResult<PooledRedis> acquire();
  void evictIdle();
  void close();
  [[nodiscard]] RedisPoolStats stats() const;

  // 便捷单行命令（自动借出、执行、归还）
  [[nodiscard]] RedisResult<std::optional<std::string>> get(
      std::string_view key);
  [[nodiscard]] RedisResult<void> set(std::string_view key,
                                      std::string_view value,
                                      std::int64_t ttl_seconds = 0);
  [[nodiscard]] RedisResult<std::int64_t> del(std::string_view key);
  [[nodiscard]] RedisResult<bool> exists(std::string_view key);
  [[nodiscard]] RedisResult<bool> expire(std::string_view key,
                                         std::int64_t ttl_seconds);
  [[nodiscard]] RedisResult<std::int64_t> incr(std::string_view key);
  [[nodiscard]] RedisResult<std::int64_t> incrBy(std::string_view key,
                                                 std::int64_t delta);
  [[nodiscard]] RedisResult<RedisValue> eval(
      std::string_view script, std::span<const std::string_view> keys,
      std::span<const std::string_view> args);

  template <typename... Args>
    requires(sizeof...(Args) > 0)
  [[nodiscard]] RedisResult<RedisValue> cmd(const Args&... args) {
    auto conn = acquire();
    if (!conn) return std::unexpected(conn.error());
    return (*conn)->cmd(args...);
  }

 private:
  std::shared_ptr<RedisPoolState> state_;
};

}  // namespace droplet::redis
