#ifndef DROPLET_REDIS_ERROR_H_
#define DROPLET_REDIS_ERROR_H_

#include <expected>
#include <string>

namespace droplet::redis {

enum class ErrorCode {
  OK = 0,
  IO_ERROR,
  TIMEOUT,
  DISCONNECTED,
  AUTH_FAILED,
  PROTOCOL_ERROR,
  SERVER_ERROR,
  TYPE_MISMATCH,
  INVALID_ARGUMENT,
  POOL_CLOSED,
};

struct Error {
  ErrorCode code{ErrorCode::OK};
  std::string message;

  [[nodiscard]] bool ok() const noexcept { return code == ErrorCode::OK; }
};

template <typename T>
using Result = std::expected<T, Error>;

}  // namespace droplet::redis

#endif  // DROPLET_REDIS_ERROR_H_
