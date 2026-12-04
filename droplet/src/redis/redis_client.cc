#include <droplet/redis/redis_client.h>
#include <droplet/socket/address.h>
#include <droplet/socket/socket.h>

#include <array>
#include <system_error>

#include "redis/resp_codec.h"

namespace droplet::redis {
namespace {

bool IsTimeoutError(std::error_code ec) noexcept {
  return ec == std::errc::timed_out ||
         ec == std::errc::resource_unavailable_try_again ||
         ec == std::errc::operation_would_block;
}

RedisError MakeIoError(std::error_code ec, std::string_view prefix) {
  return {IsTimeoutError(ec) ? RedisErrorCode::TIMEOUT
                             : RedisErrorCode::DISCONNECTED,
          std::string(prefix) + ": " + ec.message()};
}

}  // namespace

RedisClient::RedisClient(RedisConfig config) : config_(std::move(config)) {
  read_buffer_.reserve(4096);
}

RedisClient::~RedisClient() { close(); }

bool RedisClient::isConnected() const noexcept {
  return stream_ && stream_->isConnected() && !broken_;
}

void RedisClient::close() noexcept {
  if (stream_) {
    stream_->close();
    stream_.reset();
  }
  read_buffer_.clear();
}

RedisResult<void> RedisClient::connect() {
  close();
  broken_ = false;

  Address::ptr addr = IPAddress::Create(config_.host.c_str(), config_.port);
  if (!addr) {
    addr = Address::LookupAnyIPAddress(config_.host);
    if (addr) {
      if (auto ip = std::dynamic_pointer_cast<IPAddress>(addr)) {
        ip->setPort(config_.port);
      }
    }
  }
  if (!addr) {
    broken_ = true;
    return std::unexpected(
        RedisError{RedisErrorCode::CONNECTION_FAILED,
                   "cannot resolve Redis host: " + config_.host});
  }

  auto sock = Socket::CreateTCP(addr);
  if (!sock || !sock->connect(addr, config_.connect_timeout_ms)) {
    broken_ = true;
    return std::unexpected(
        RedisError{RedisErrorCode::CONNECTION_FAILED,
                   "connect to Redis " + addr->toString() + " failed"});
  }
  sock->setRecvTimeout(static_cast<i64>(config_.io_timeout_ms));
  sock->setSendTimeout(static_cast<i64>(config_.io_timeout_ms));
  stream_ = std::make_shared<SocketStream>(std::move(sock), true);

  if (!config_.password.empty()) {
    auto auth = cmd("AUTH", config_.password);
    if (!auth) {
      broken_ = true;
      close();
      return std::unexpected(RedisError{RedisErrorCode::AUTH_FAILED,
                                        "Redis AUTH failed: " +
                                            auth.error().message});
    }
  }

  if (config_.db != 0) {
    auto sel = cmd("SELECT", config_.db);
    if (!sel) {
      broken_ = true;
      close();
      return std::unexpected(sel.error());
    }
  }
  return {};
}

RedisResult<RedisValue> RedisClient::command(
    std::span<const std::string_view> args) {
  if (args.empty()) {
    return std::unexpected(
        RedisError{RedisErrorCode::INVALID_ARGUMENT, "empty Redis command"});
  }
  if (!isConnected()) {
    return std::unexpected(
        RedisError{RedisErrorCode::DISCONNECTED, "Redis client not connected"});
  }

  const std::string wire = detail::EncodeCommand(args);
  const auto written = stream_->writeFixSize(wire.data(), wire.size());
  if (!written) {
    broken_ = true;
    close();
    return std::unexpected(MakeIoError(written.error(), "Redis write failed"));
  }
  if (*written != wire.size()) {
    broken_ = true;
    close();
    return std::unexpected(RedisError{RedisErrorCode::DISCONNECTED,
                                      "peer closed while writing Redis command"});
  }

  auto reply = readReply();
  if (!reply) return reply;
  if (reply->isError()) {
    return std::unexpected(
        RedisError{RedisErrorCode::SERVER_ERROR, reply->asString()});
  }
  return reply;
}

RedisResult<RedisValue> RedisClient::readReply() {
  std::array<char, 4096> buf{};
  for (;;) {
    if (!read_buffer_.empty()) {
      auto decoded = detail::DecodeValue(read_buffer_);
      if (decoded.status == detail::DecodeStatus::COMPLETE) {
        read_buffer_.erase(0, decoded.consumed);
        return std::move(decoded.value);
      }
      if (decoded.status == detail::DecodeStatus::ERROR) {
        broken_ = true;
        close();
        return std::unexpected(RedisError{RedisErrorCode::PROTOCOL_ERROR,
                                          std::move(decoded.error_message)});
      }
    }

    const auto n = stream_->read(buf.data(), buf.size());
    if (!n) {
      broken_ = true;
      close();
      return std::unexpected(MakeIoError(n.error(), "Redis read failed"));
    }
    if (*n == 0) {
      broken_ = true;
      close();
      return std::unexpected(
          RedisError{RedisErrorCode::DISCONNECTED, "Redis peer closed"});
    }
    read_buffer_.append(buf.data(), *n);
  }
}

RedisResult<void> RedisClient::ping() {
  auto res = cmd("PING");
  if (!res) return std::unexpected(res.error());
  if (!res->isString() || res->asString() != "PONG") {
    return std::unexpected(RedisError{RedisErrorCode::PROTOCOL_ERROR,
                                      "unexpected PING reply"});
  }
  return {};
}

RedisResult<std::optional<std::string>> RedisClient::get(std::string_view key) {
  auto res = cmd("GET", key);
  if (!res) return std::unexpected(res.error());
  if (res->isNil()) return std::nullopt;
  if (!res->isString()) {
    return std::unexpected(
        RedisError{RedisErrorCode::TYPE_MISMATCH, "GET reply is not a string"});
  }
  return res->asString();
}

RedisResult<void> RedisClient::set(std::string_view key, std::string_view value,
                                   std::int64_t ttl_seconds) {
  auto res = ttl_seconds > 0 ? cmd("SET", key, value, "EX", ttl_seconds)
                             : cmd("SET", key, value);
  if (!res) return std::unexpected(res.error());
  return {};
}

RedisResult<std::int64_t> RedisClient::del(std::string_view key) {
  auto res = cmd("DEL", key);
  if (!res) return std::unexpected(res.error());
  if (!res->isInteger()) {
    return std::unexpected(RedisError{RedisErrorCode::TYPE_MISMATCH,
                                      "DEL reply is not an integer"});
  }
  return res->asInteger();
}

RedisResult<bool> RedisClient::exists(std::string_view key) {
  auto res = cmd("EXISTS", key);
  if (!res) return std::unexpected(res.error());
  if (!res->isInteger()) {
    return std::unexpected(RedisError{RedisErrorCode::TYPE_MISMATCH,
                                      "EXISTS reply is not an integer"});
  }
  return res->asInteger() > 0;
}

RedisResult<bool> RedisClient::expire(std::string_view key,
                                      std::int64_t ttl_seconds) {
  auto res = cmd("EXPIRE", key, ttl_seconds);
  if (!res) return std::unexpected(res.error());
  if (!res->isInteger()) {
    return std::unexpected(RedisError{RedisErrorCode::TYPE_MISMATCH,
                                      "EXPIRE reply is not an integer"});
  }
  return res->asInteger() == 1;
}

RedisResult<std::int64_t> RedisClient::incr(std::string_view key) {
  auto res = cmd("INCR", key);
  if (!res) return std::unexpected(res.error());
  if (!res->isInteger()) {
    return std::unexpected(RedisError{RedisErrorCode::TYPE_MISMATCH,
                                      "INCR reply is not an integer"});
  }
  return res->asInteger();
}

RedisResult<std::int64_t> RedisClient::incrBy(std::string_view key,
                                              std::int64_t delta) {
  auto res = cmd("INCRBY", key, delta);
  if (!res) return std::unexpected(res.error());
  if (!res->isInteger()) {
    return std::unexpected(RedisError{RedisErrorCode::TYPE_MISMATCH,
                                      "INCRBY reply is not an integer"});
  }
  return res->asInteger();
}

RedisResult<std::int64_t> RedisClient::hset(std::string_view key,
                                            std::string_view field,
                                            std::string_view value) {
  auto res = cmd("HSET", key, field, value);
  if (!res) return std::unexpected(res.error());
  if (!res->isInteger()) {
    return std::unexpected(RedisError{RedisErrorCode::TYPE_MISMATCH,
                                      "HSET reply is not an integer"});
  }
  return res->asInteger();
}

RedisResult<std::optional<std::string>> RedisClient::hget(
    std::string_view key, std::string_view field) {
  auto res = cmd("HGET", key, field);
  if (!res) return std::unexpected(res.error());
  if (res->isNil()) return std::nullopt;
  if (!res->isString()) {
    return std::unexpected(RedisError{RedisErrorCode::TYPE_MISMATCH,
                                      "HGET reply is not a string"});
  }
  return res->asString();
}

RedisResult<std::int64_t> RedisClient::hdel(std::string_view key,
                                            std::string_view field) {
  auto res = cmd("HDEL", key, field);
  if (!res) return std::unexpected(res.error());
  if (!res->isInteger()) {
    return std::unexpected(RedisError{RedisErrorCode::TYPE_MISMATCH,
                                      "HDEL reply is not an integer"});
  }
  return res->asInteger();
}

RedisResult<RedisValue> RedisClient::eval(
    std::string_view script, std::span<const std::string_view> keys,
    std::span<const std::string_view> args) {
  const std::string num_keys = std::to_string(keys.size());
  std::vector<std::string_view> argv;
  argv.reserve(3 + keys.size() + args.size());
  argv.push_back("EVAL");
  argv.push_back(script);
  argv.push_back(num_keys);
  for (auto k : keys) argv.push_back(k);
  for (auto a : args) argv.push_back(a);
  return command(argv);
}

}  // namespace droplet::redis
