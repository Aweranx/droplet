#ifndef DROPLET_REDIS_CLIENT_H_
#define DROPLET_REDIS_CLIENT_H_

#include <droplet/redis/connection.h>

#include <chrono>
#include <cstddef>
#include <memory>

namespace droplet::redis {

struct PoolStats {
  std::size_t total{0};
  std::size_t idle{0};
  std::size_t in_use{0};
};

struct ClientState;

// RAII 独占连接租约（仅在需要单连接连续操作如 MULTI/EXEC 时通过 Client::acquire() 获取）
class PooledConnection {
 public:
  PooledConnection() = default;
  PooledConnection(PooledConnection&& other) noexcept = default;
  PooledConnection& operator=(PooledConnection&& other) noexcept;
  ~PooledConnection();

  PooledConnection(const PooledConnection&) = delete;
  PooledConnection& operator=(const PooledConnection&) = delete;

  Connection* operator->() const noexcept { return conn_.get(); }
  Connection& operator*() const noexcept { return *conn_; }
  explicit operator bool() const noexcept { return conn_ != nullptr; }

 private:
  friend class Client;
  std::shared_ptr<ClientState> state_;
  std::unique_ptr<Connection> conn_;
  std::chrono::steady_clock::time_point born_{};
};

// Redis 顶层客户端（线程安全 & IOManager 协程安全，内部自带连接池）
class Client {
 public:
  using ptr = std::shared_ptr<Client>;

  explicit Client(Options options = {});
  ~Client();

  Client(const Client&) = delete;
  Client& operator=(const Client&) = delete;

  // 借出一条独占连接（用于多命令连续执行/事务等场景，离开作用域自动归还）
  Result<PooledConnection> acquire();
  void evictIdle();
  void close();
  [[nodiscard]] PoolStats stats() const;

  // 通用变参命令入口（自动从内置连接池借还连接）
  template <typename... Args>
  Result<Value> cmd(Args&&... args) {
    auto conn = acquire();
    if (!conn) return std::unexpected(conn.error());
    return (*conn)->cmd(std::forward<Args>(args)...);
  }

  Result<void> ping();
  Result<std::optional<std::string>> get(std::string_view key);
  Result<void> set(std::string_view key, std::string_view value,
                   std::int64_t ttl_seconds = 0);
  Result<std::int64_t> del(std::string_view key);
  Result<bool> exists(std::string_view key);
  Result<bool> expire(std::string_view key, std::int64_t ttl_seconds);
  Result<std::int64_t> incr(std::string_view key);
  Result<std::int64_t> incrBy(std::string_view key, std::int64_t delta);
  Result<std::int64_t> hset(std::string_view key, std::string_view field,
                            std::string_view value);
  Result<std::optional<std::string>> hget(std::string_view key,
                                          std::string_view field);
  Result<std::int64_t> hdel(std::string_view key, std::string_view field);
  Result<Value> eval(std::string_view script,
                     std::span<const std::string_view> keys,
                     std::span<const std::string_view> args);

 private:
  std::shared_ptr<ClientState> state_;
};

}  // namespace droplet::redis

#endif  // DROPLET_REDIS_CLIENT_H_
