#pragma once

#include <concepts>
#include <cstddef>
#include <memory>
#include <optional>
#include <string_view>
#include <type_traits>

#include "db_error.h"
#include "db_value.h"

namespace droplet::db {
struct ExecuteResult {
  std::uint64_t affected_rows{};
  std::uint64_t last_insert_id{};
};
// Columns are zero-based. A successful query owns its buffered rows.
class ResultSet {
 public:
  virtual ~ResultSet() = default;
  virtual bool next() = 0;
  virtual std::size_t columnCount() const = 0;
  virtual std::string_view columnName(std::size_t idx) const = 0;
  virtual bool isNull(std::size_t idx) const = 0;
  virtual DbResult<std::int64_t> getInt64(std::size_t idx) const = 0;
  virtual DbResult<std::uint64_t> getUint64(std::size_t idx) const = 0;
  virtual DbResult<double> getDouble(std::size_t idx) const = 0;
  virtual DbResult<std::string> getString(std::size_t idx) const = 0;
  std::optional<std::size_t> findColumn(std::string_view name) const {
    for (std::size_t i = 0; i < columnCount(); ++i)
      if (columnName(i) == name) return i;
    return {};
  }
};
using QueryResult = DbResult<std::unique_ptr<ResultSet>>;
// Parameters are one-based. String bindings are copied.
class Statement {
 public:
  virtual ~Statement() = default;
  virtual DbResult<void> bindNull(std::size_t idx) = 0;
  virtual DbResult<void> bindInt64(std::size_t idx, std::int64_t v) = 0;
  virtual DbResult<void> bindUint64(std::size_t idx, std::uint64_t v) = 0;
  virtual DbResult<void> bindDouble(std::size_t idx, double v) = 0;
  virtual DbResult<void> bindString(std::size_t idx, std::string_view v) = 0;
  virtual DbResult<ExecuteResult> execute() = 0;
  virtual QueryResult query() = 0;
  virtual DbResult<void> reset() = 0;

  template <typename T>
  DbResult<void> bind(std::size_t idx, const T& value) {
    using D = std::remove_cvref_t<T>;
    if constexpr (std::is_same_v<D, std::nullptr_t> ||
                  std::is_same_v<D, std::nullopt_t> ||
                  std::is_same_v<D, std::monostate>) {
      return bindNull(idx);
    } else if constexpr (std::is_same_v<D, DbValue>) {
      return std::visit(
          [this, idx](const auto& inner) { return bind(idx, inner); }, value);
    } else if constexpr (requires { value.has_value(); *value; }) {
      return value.has_value() ? bind(idx, *value) : bindNull(idx);
    } else if constexpr (std::is_same_v<D, bool>) {
      return bindInt64(idx, value ? 1 : 0);
    } else if constexpr (std::signed_integral<D>) {
      return bindInt64(idx, static_cast<std::int64_t>(value));
    } else if constexpr (std::unsigned_integral<D>) {
      return bindUint64(idx, static_cast<std::uint64_t>(value));
    } else if constexpr (std::floating_point<D>) {
      return bindDouble(idx, static_cast<double>(value));
    } else if constexpr (std::convertible_to<D, std::string_view>) {
      return bindString(idx, std::string_view(value));
    } else {
      static_assert(!sizeof(D), "Unsupported SQL bind parameter type");
    }
  }

  template <typename... Args>
  DbResult<void> bindAll(const Args&... args) {
    std::size_t idx = 1;
    DbResult<void> status{};
    ((status = status ? bind(idx++, args) : status), ...);
    return status;
  }
};
class Transaction {
 public:
  virtual ~Transaction() = default;
  virtual DbResult<void> commit() = 0;
  virtual DbResult<void> rollback() = 0;
};
class DbConnection {
 public:
  virtual ~DbConnection() = default;
  virtual DbResult<ExecuteResult> execute(std::string_view sql) = 0;
  virtual QueryResult query(std::string_view sql) = 0;

  template <typename... Args>
    requires(sizeof...(Args) > 0)
  DbResult<ExecuteResult> execute(std::string_view sql, const Args&... args) {
    auto stmt = prepare(sql);
    if (!stmt) return std::unexpected(stmt.error());
    if (auto r = (*stmt)->bindAll(args...); !r)
      return std::unexpected(r.error());
    return (*stmt)->execute();
  }

  template <typename... Args>
    requires(sizeof...(Args) > 0)
  QueryResult query(std::string_view sql, const Args&... args) {
    auto stmt = prepare(sql);
    if (!stmt) return std::unexpected(stmt.error());
    if (auto r = (*stmt)->bindAll(args...); !r)
      return std::unexpected(r.error());
    return (*stmt)->query();
  }
  virtual DbResult<std::unique_ptr<Statement>> prepare(
      std::string_view sql) = 0;
  virtual DbResult<std::unique_ptr<Transaction>> beginTransaction() = 0;
  virtual DbResult<void> ping() = 0;
  virtual bool inTransaction() const noexcept = 0;
  virtual bool hasError() const noexcept = 0;
  virtual void close() noexcept = 0;
};
class DbConnectionFactory {
 public:
  using ptr = std::shared_ptr<DbConnectionFactory>;
  virtual ~DbConnectionFactory() = default;
  virtual DbResult<std::unique_ptr<DbConnection>> create() = 0;
};
}  // namespace droplet::db
