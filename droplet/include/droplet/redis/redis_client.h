#pragma once

#include <droplet/export.h>
#include <droplet/redis/redis_error.h>
#include <droplet/redis/redis_value.h>
#include <droplet/stream/socket_stream.h>
#include <droplet/utils/noncopyable.h>

#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace droplet::redis {

struct RedisConfig {
  std::string host{"127.0.0.1"};
  std::uint16_t port{6379};
  std::string password;
  int db{0};
  std::uint64_t connect_timeout_ms{3000};
  std::uint64_t io_timeout_ms{5000};
};

/**
 * @brief 原生协程非阻塞 Redis（RESP2）单连接客户端。
 *
 * 基于 droplet::SocketStream 实现，所有网络读写均通过 hook 自动在 IOManager
 * 协程上挂起/恢复，无需额外线程池。单个实例非线程安全，并发场景请配合 RedisPool。
 */
class DROPLET_API RedisClient final : public Noncopyable {
 public:
  using ptr = std::shared_ptr<RedisClient>;

  explicit RedisClient(RedisConfig config = {});
  ~RedisClient();

  [[nodiscard]] RedisResult<void> connect();
  void close() noexcept;
  [[nodiscard]] bool isConnected() const noexcept;
  [[nodiscard]] bool hasError() const noexcept { return broken_; }

  [[nodiscard]] RedisResult<RedisValue> command(
      std::span<const std::string_view> args);

  template <typename... Args>
    requires(sizeof...(Args) > 0)
  [[nodiscard]] RedisResult<RedisValue> cmd(const Args&... args) {
    std::vector<std::string> storage;
    storage.reserve(sizeof...(Args));
    (storage.push_back(ToArgString(args)), ...);
    std::vector<std::string_view> views;
    views.reserve(storage.size());
    for (const auto& s : storage) views.emplace_back(s);
    return command(views);
  }

  // 常用命令快捷接口
  [[nodiscard]] RedisResult<void> ping();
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
  [[nodiscard]] RedisResult<std::int64_t> hset(std::string_view key,
                                               std::string_view field,
                                               std::string_view value);
  [[nodiscard]] RedisResult<std::optional<std::string>> hget(
      std::string_view key, std::string_view field);
  [[nodiscard]] RedisResult<std::int64_t> hdel(std::string_view key,
                                               std::string_view field);
  [[nodiscard]] RedisResult<RedisValue> eval(
      std::string_view script, std::span<const std::string_view> keys,
      std::span<const std::string_view> args);

 private:
  template <typename T>
  static std::string ToArgString(const T& v) {
    using D = std::remove_cvref_t<T>;
    if constexpr (std::convertible_to<D, std::string_view>) {
      return std::string(std::string_view(v));
    } else {
      return std::to_string(v);
    }
  }

  [[nodiscard]] RedisResult<RedisValue> readReply();

  RedisConfig config_;
  SocketStream::ptr stream_;
  std::string read_buffer_;
  bool broken_{false};
};

}  // namespace droplet::redis
