#include <droplet/redis/connection.h>

#include <droplet/socket/address.h>
#include <droplet/socket/socket.h>
#include <droplet/stream/socket_stream.h>

#include <array>
#include <cerrno>
#include <system_error>

#include "redis/resp_codec.h"

namespace droplet::redis {

namespace {

Error MakeIoError(const std::error_code& ec, std::string_view context) {
  const bool is_timeout = (ec == std::errc::timed_out ||
                           ec == std::errc::resource_unavailable_try_again ||
                           ec == std::errc::operation_would_block);
  return {is_timeout ? ErrorCode::TIMEOUT : ErrorCode::IO_ERROR,
          std::string(context) + ": " + ec.message()};
}

}  // namespace

Connection::Connection(Options options) : options_(std::move(options)) {}

Connection::~Connection() { close(); }

bool Connection::isConnected() const noexcept {
  return stream_ && stream_->isConnected() && !broken_;
}

void Connection::close() noexcept {
  if (stream_) {
    stream_->close();
    stream_.reset();
  }
  read_buffer_.clear();
}

Result<void> Connection::connect() {
  close();
  broken_ = false;

  IPAddress::ptr addr = IPv4Address::Create(options_.host.c_str(), options_.port);
  if (!addr) {
    auto resolved = Address::LookupAnyIPAddress(options_.host);
    if (!resolved) {
      return std::unexpected(Error{ErrorCode::INVALID_ARGUMENT,
                                   "failed to resolve host: " + options_.host});
    }
    resolved->setPort(options_.port);
    addr = resolved;
  }

  auto sock = Socket::CreateTCP(addr);
  if (!sock) {
    return std::unexpected(
        Error{ErrorCode::IO_ERROR, "failed to create TCP socket"});
  }
  if (!sock->connect(addr, options_.connect_timeout_ms)) {
    return std::unexpected(Error{
        ErrorCode::IO_ERROR,
        "failed to connect Redis at " + options_.host + ":" +
            std::to_string(options_.port)});
  }

  sock->setRecvTimeout(options_.io_timeout_ms);
  sock->setSendTimeout(options_.io_timeout_ms);
  stream_ = std::make_shared<SocketStream>(sock, true);

  if (!options_.password.empty()) {
    auto auth = cmd("AUTH", options_.password);
    if (!auth) {
      broken_ = true;
      close();
      return std::unexpected(Error{ErrorCode::AUTH_FAILED,
                                   "Redis AUTH failed: " +
                                       auth.error().message});
    }
  }

  if (options_.db != 0) {
    auto sel = cmd("SELECT", options_.db);
    if (!sel) {
      broken_ = true;
      close();
      return std::unexpected(sel.error());
    }
  }
  return {};
}

Result<Value> Connection::command(std::span<const std::string_view> args) {
  if (args.empty()) {
    return std::unexpected(
        Error{ErrorCode::INVALID_ARGUMENT, "empty Redis command"});
  }
  if (!isConnected()) {
    return std::unexpected(
        Error{ErrorCode::DISCONNECTED, "Redis connection not connected"});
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
    return std::unexpected(Error{ErrorCode::DISCONNECTED,
                                 "peer closed while writing Redis command"});
  }

  auto reply = readReply();
  if (!reply) return reply;
  if (reply->isError()) {
    return std::unexpected(Error{ErrorCode::SERVER_ERROR, reply->asString()});
  }
  return reply;
}

Result<Value> Connection::readReply() {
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
        return std::unexpected(Error{ErrorCode::PROTOCOL_ERROR,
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
          Error{ErrorCode::DISCONNECTED, "Redis peer closed"});
    }
    read_buffer_.append(buf.data(), *n);
  }
}

Result<void> Connection::ping() {
  auto res = cmd("PING");
  if (!res) return std::unexpected(res.error());
  if (!res->isString() || res->asString() != "PONG") {
    return std::unexpected(
        Error{ErrorCode::PROTOCOL_ERROR, "unexpected PING reply"});
  }
  return {};
}

Result<std::optional<std::string>> Connection::get(std::string_view key) {
  auto res = cmd("GET", key);
  if (!res) return std::unexpected(res.error());
  if (res->isNil()) return std::nullopt;
  if (!res->isString()) {
    return std::unexpected(
        Error{ErrorCode::TYPE_MISMATCH, "GET reply is not a string"});
  }
  return res->asString();
}

Result<void> Connection::set(std::string_view key, std::string_view value,
                             std::int64_t ttl_seconds) {
  auto res = ttl_seconds > 0 ? cmd("SET", key, value, "EX", ttl_seconds)
                             : cmd("SET", key, value);
  if (!res) return std::unexpected(res.error());
  return {};
}

Result<std::int64_t> Connection::del(std::string_view key) {
  auto res = cmd("DEL", key);
  if (!res) return std::unexpected(res.error());
  if (!res->isInteger()) {
    return std::unexpected(
        Error{ErrorCode::TYPE_MISMATCH, "DEL reply is not an integer"});
  }
  return res->asInteger();
}

Result<bool> Connection::exists(std::string_view key) {
  auto res = cmd("EXISTS", key);
  if (!res) return std::unexpected(res.error());
  if (!res->isInteger()) {
    return std::unexpected(
        Error{ErrorCode::TYPE_MISMATCH, "EXISTS reply is not an integer"});
  }
  return res->asInteger() > 0;
}

Result<bool> Connection::expire(std::string_view key,
                                std::int64_t ttl_seconds) {
  auto res = cmd("EXPIRE", key, ttl_seconds);
  if (!res) return std::unexpected(res.error());
  if (!res->isInteger()) {
    return std::unexpected(
        Error{ErrorCode::TYPE_MISMATCH, "EXPIRE reply is not an integer"});
  }
  return res->asInteger() == 1;
}

Result<std::int64_t> Connection::incr(std::string_view key) {
  auto res = cmd("INCR", key);
  if (!res) return std::unexpected(res.error());
  if (!res->isInteger()) {
    return std::unexpected(
        Error{ErrorCode::TYPE_MISMATCH, "INCR reply is not an integer"});
  }
  return res->asInteger();
}

Result<std::int64_t> Connection::incrBy(std::string_view key,
                                        std::int64_t delta) {
  auto res = cmd("INCRBY", key, delta);
  if (!res) return std::unexpected(res.error());
  if (!res->isInteger()) {
    return std::unexpected(
        Error{ErrorCode::TYPE_MISMATCH, "INCRBY reply is not an integer"});
  }
  return res->asInteger();
}

Result<std::int64_t> Connection::hset(std::string_view key,
                                      std::string_view field,
                                      std::string_view value) {
  auto res = cmd("HSET", key, field, value);
  if (!res) return std::unexpected(res.error());
  if (!res->isInteger()) {
    return std::unexpected(
        Error{ErrorCode::TYPE_MISMATCH, "HSET reply is not an integer"});
  }
  return res->asInteger();
}

Result<std::optional<std::string>> Connection::hget(std::string_view key,
                                                    std::string_view field) {
  auto res = cmd("HGET", key, field);
  if (!res) return std::unexpected(res.error());
  if (res->isNil()) return std::nullopt;
  if (!res->isString()) {
    return std::unexpected(
        Error{ErrorCode::TYPE_MISMATCH, "HGET reply is not a string"});
  }
  return res->asString();
}

Result<std::int64_t> Connection::hdel(std::string_view key,
                                      std::string_view field) {
  auto res = cmd("HDEL", key, field);
  if (!res) return std::unexpected(res.error());
  if (!res->isInteger()) {
    return std::unexpected(
        Error{ErrorCode::TYPE_MISMATCH, "HDEL reply is not an integer"});
  }
  return res->asInteger();
}

Result<Value> Connection::eval(std::string_view script,
                               std::span<const std::string_view> keys,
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
