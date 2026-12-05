#ifndef DROPLET_REDIS_CONNECTION_H_
#define DROPLET_REDIS_CONNECTION_H_

#include <droplet/redis/error.h>
#include <droplet/redis/value.h>

#include <concepts>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

namespace droplet {
class SocketStream;
}

namespace droplet::redis {

// Redis 客户端统一配置（连接参数 + 内置连接池参数）
struct Options {
  std::string host{"127.0.0.1"};
  std::uint16_t port{6379};
  std::string password;
  int db{0};
  std::uint64_t connect_timeout_ms{3000};
  std::uint64_t io_timeout_ms{5000};

  // 内置连接池参数（由 Client 使用）
  std::size_t min_idle{0};
  std::size_t max_pool_size{16};
  std::uint64_t acquire_timeout_ms{3000};
  std::uint64_t idle_timeout_ms{60000};
  std::uint64_t max_lifetime_ms{3600000};
  std::uint64_t ping_idle_threshold_ms{30000};
};

namespace detail {
inline std::string ToArgString(std::string_view sv) { return std::string(sv); }
inline std::string ToArgString(const std::string& s) { return s; }
inline std::string ToArgString(const char* s) { return s ? std::string(s) : std::string(); }
template <std::integral T>
inline std::string ToArgString(T v) {
  return std::to_string(v);
}
}  // namespace detail

// 底层单条 RESP2 TCP 连接（非线程安全；业务代码优先直接使用线程安全的 Client）
class Connection {
 public:
  using ptr = std::shared_ptr<Connection>;

  explicit Connection(Options options = {});
  ~Connection();

  Connection(const Connection&) = delete;
  Connection& operator=(const Connection&) = delete;

  Result<void> connect();
  void close() noexcept;

  [[nodiscard]] bool isConnected() const noexcept;
  [[nodiscard]] bool hasError() const noexcept { return broken_; }

  // 底层通用命令入口
  Result<Value> command(std::span<const std::string_view> args);

  // 变参便捷命令，例如 conn.cmd("SET", "k", "v", "EX", 60)
  template <typename... Args>
  Result<Value> cmd(Args&&... args) {
    std::vector<std::string> storage;
    storage.reserve(sizeof...(Args));
    (storage.push_back(detail::ToArgString(std::forward<Args>(args))), ...);
    std::vector<std::string_view> views;
    views.reserve(storage.size());
    for (const auto& s : storage) views.emplace_back(s);
    return command(views);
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
  Result<Value> readReply();

  Options options_;
  std::shared_ptr<SocketStream> stream_;
  std::string read_buffer_;
  bool broken_{false};
};

}  // namespace droplet::redis

#endif  // DROPLET_REDIS_CONNECTION_H_
