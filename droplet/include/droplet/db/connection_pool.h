#pragma once

#include <chrono>

#include "db_connection.h"
#include "db_executor.h"

namespace droplet::db {
struct PoolConfig {
  std::size_t min_idle{0}, max_size{8};
  std::uint64_t acquire_timeout_ms{5000}, idle_timeout_ms{60000},
      max_lifetime_ms{3600000}, ping_idle_threshold_ms{30000};
};
struct PoolStats {
  std::size_t total, idle, in_use;
};
struct PoolState;
class PooledConnection {
 public:
  PooledConnection(PooledConnection&&) noexcept = default;
  PooledConnection& operator=(PooledConnection&&) noexcept;
  ~PooledConnection();
  DbConnection* operator->() const { return conn_.get(); }
  DbConnection& operator*() const { return *conn_; }

 private:
  friend class ConnectionPool;
  PooledConnection() = default;
  std::shared_ptr<PoolState> state_;
  std::unique_ptr<DbConnection> conn_;
  std::chrono::steady_clock::time_point born_;
};
class ConnectionPool {
 public:
  ConnectionPool(DbConnectionFactory::ptr factory, PoolConfig config = {},
                 DbExecutor::ptr executor = {});
  ~ConnectionPool();
  ConnectionPool(const ConnectionPool&) = delete;
  ConnectionPool& operator=(const ConnectionPool&) = delete;
  DbResult<PooledConnection> acquire();
  DbResult<ExecuteResult> execute(std::string_view sql);
  QueryResult query(std::string_view sql);

  template <typename... Args>
    requires(sizeof...(Args) > 0)
  DbResult<ExecuteResult> execute(std::string_view sql, const Args&... args) {
    auto run = [&]() -> DbResult<ExecuteResult> {
      auto conn = acquire();
      if (!conn) return std::unexpected(conn.error());
      return (*conn)->execute(sql, args...);
    };
    return executor_ ? executor_->submit(std::move(run)) : run();
  }

  template <typename... Args>
    requires(sizeof...(Args) > 0)
  QueryResult query(std::string_view sql, const Args&... args) {
    auto run = [&]() -> QueryResult {
      auto conn = acquire();
      if (!conn) return std::unexpected(conn.error());
      return (*conn)->query(sql, args...);
    };
    return executor_ ? executor_->submit(std::move(run)) : run();
  }
  void evictIdle();
  void close();
  PoolStats stats() const;

 private:
  std::shared_ptr<PoolState> state_;
  DbExecutor::ptr executor_;
};
}  // namespace droplet::db
