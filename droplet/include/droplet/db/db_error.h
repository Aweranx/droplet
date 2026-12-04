#pragma once

#include <expected>
#include <string>

namespace droplet::db {
enum class DbErrorCode {
  OK,
  CONNECTION_FAILED,
  DISCONNECTED,
  TIMEOUT,
  POOL_EXHAUSTED,
  POOL_CLOSED,
  INVALID_ARGUMENT,
  QUERY_ERROR,
  PREPARE_ERROR,
  TRANSACTION_ERROR,
  TYPE_MISMATCH,
  NOT_IMPLEMENTED,
  INTERNAL_ERROR
};
struct DbError {
  DbErrorCode code{};
  unsigned int native_code{};
  std::string sqlstate;
  std::string message;
};
template <typename T>
using DbResult = std::expected<T, DbError>;
}  // namespace droplet::db
