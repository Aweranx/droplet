#pragma once

#include <expected>
#include <string>

namespace droplet::redis {

enum class RedisErrorCode {
  OK = 0,
  CONNECTION_FAILED,
  DISCONNECTED,
  TIMEOUT,
  AUTH_FAILED,
  PROTOCOL_ERROR,
  SERVER_ERROR,
  TYPE_MISMATCH,
  POOL_EXHAUSTED,
  POOL_CLOSED,
  INVALID_ARGUMENT,
};

struct RedisError {
  RedisErrorCode code{RedisErrorCode::OK};
  std::string message;
};

template <typename T>
using RedisResult = std::expected<T, RedisError>;

}  // namespace droplet::redis
