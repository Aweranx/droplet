#include "mysql_statement.h"

#include <errmsg.h>

#include <algorithm>

namespace droplet::db::mysql {
class Prepared final : public Statement {
 public:
  explicit Prepared(SessionPtr session)
      : session_(std::move(session)),
        stmt_(mysql_stmt_init(session_->handle)) {}
  ~Prepared() override {
    if (stmt_) {
      initThread();
      mysql_stmt_close(stmt_);
    }
  }
  DbResult<void> prepare(std::string_view sql) {
    if (!stmt_)
      return std::unexpected(session_->error(DbErrorCode::PREPARE_ERROR));
    if (mysql_stmt_prepare(stmt_, sql.empty() ? "" : sql.data(), sql.size()))
      return std::unexpected(error(DbErrorCode::PREPARE_ERROR));
    params_.resize(mysql_stmt_param_count(stmt_));
    return {};
  }
  DbResult<void> bindNull(std::size_t idx) override {
    return bind(idx, std::monostate{});
  }
  DbResult<void> bindInt64(std::size_t idx, std::int64_t v) override {
    return bind(idx, v);
  }
  DbResult<void> bindUint64(std::size_t idx, std::uint64_t v) override {
    return bind(idx, v);
  }
  DbResult<void> bindDouble(std::size_t idx, double v) override {
    return bind(idx, v);
  }
  DbResult<void> bindString(std::size_t idx, std::string_view v) override {
    return bind(idx, std::string(v));
  }
  DbResult<void> reset() override {
    if (auto r = session_->ready(); !r) return r;
    if (mysql_stmt_reset(stmt_)) return std::unexpected(error());
    std::fill(params_.begin(), params_.end(), std::nullopt);
    return {};
  }
  DbResult<ExecuteResult> execute() override {
    if (auto r = run(); !r) return std::unexpected(r.error());
    ExecuteResult info{mysql_stmt_affected_rows(stmt_),
                       mysql_stmt_insert_id(stmt_)};
    if (auto r = finish(); !r) return std::unexpected(r.error());
    return info;
  }
  QueryResult query() override {
    if (auto r = run(); !r) return std::unexpected(r.error());
    std::unique_ptr<MYSQL_RES, decltype(&mysql_free_result)> meta(
        mysql_stmt_result_metadata(stmt_), mysql_free_result);
    if (!meta)
      return failure(DbErrorCode::QUERY_ERROR, "Statement returned no columns");
    auto rows = std::make_unique<Rows>(meta.get());
    struct Cell {
      unsigned long size{};
      bool null{}, truncated{};
      char inline_buf[64]{};
    };
    std::vector<Cell> cells(rows->columnCount());
    std::vector<MYSQL_BIND> outputs(cells.size());
    for (std::size_t i = 0; i < cells.size(); ++i) {
      auto& b = outputs[i];
      b.buffer_type = MYSQL_TYPE_STRING;
      b.buffer = cells[i].inline_buf;
      b.buffer_length = sizeof(cells[i].inline_buf);
      b.length = &cells[i].size;
      b.is_null = &cells[i].null;
      b.error = &cells[i].truncated;
    }
    if (mysql_stmt_bind_result(stmt_, outputs.data()))
      return std::unexpected(error());
    for (;;) {
      int rc = mysql_stmt_fetch(stmt_);
      if (rc == MYSQL_NO_DATA) break;
      if (rc && rc != MYSQL_DATA_TRUNCATED) return std::unexpected(error());
      auto& row = rows->data.emplace_back(cells.size());
      for (std::size_t i = 0; i < cells.size(); ++i) {
        const auto& cell = cells[i];
        if (cell.null) continue;
        if (!cell.truncated && cell.size <= sizeof(cell.inline_buf)) {
          row[i].emplace(cell.inline_buf, cell.size);
          continue;
        }
        auto& str = row[i].emplace(cell.size, '\0');
        MYSQL_BIND column{};
        column.buffer_type = MYSQL_TYPE_STRING;
        column.buffer = str.data();
        column.buffer_length = cell.size;
        if (mysql_stmt_fetch_column(stmt_, &column,
                                    static_cast<unsigned int>(i), 0))
          return std::unexpected(error());
      }
    }
    if (auto r = finish(); !r) return std::unexpected(r.error());
    return rows;
  }

 private:
  DbError error(DbErrorCode code = DbErrorCode::QUERY_ERROR) {
    auto native = mysql_stmt_errno(stmt_);
    if (native == CR_SERVER_GONE_ERROR || native == CR_SERVER_LOST ||
        native == CR_COMMANDS_OUT_OF_SYNC) {
      session_->broken = true;
      code = DbErrorCode::DISCONNECTED;
    }
    return {code, native, mysql_stmt_sqlstate(stmt_), mysql_stmt_error(stmt_)};
  }
  DbResult<void> bind(std::size_t idx, DbValue value) {
    if (!idx || idx > params_.size())
      return failure(DbErrorCode::INVALID_ARGUMENT, "Invalid parameter index");
    params_[idx - 1] = std::move(value);
    return {};
  }
  DbResult<void> finish() {
    do {
      if (mysql_stmt_free_result(stmt_)) return std::unexpected(error());
      int rc = mysql_stmt_next_result(stmt_);
      if (rc < 0) return {};
      if (rc > 0) return std::unexpected(error());
    } while (true);
  }
  DbResult<void> run() {
    if (auto r = session_->ready(); !r) return r;
    std::vector<MYSQL_BIND> bindings(params_.size());
    for (std::size_t i = 0; i < params_.size(); ++i) {
      if (!params_[i])
        return failure(DbErrorCode::INVALID_ARGUMENT, "Unbound parameter");
      auto& value = *params_[i];
      auto& b = bindings[i];
      if (auto* n = std::get_if<std::int64_t>(&value)) {
        b.buffer_type = MYSQL_TYPE_LONGLONG;
        b.buffer = n;
      } else if (auto* u = std::get_if<std::uint64_t>(&value)) {
        b.buffer_type = MYSQL_TYPE_LONGLONG;
        b.is_unsigned = true;
        b.buffer = u;
      } else if (auto* d = std::get_if<double>(&value)) {
        b.buffer_type = MYSQL_TYPE_DOUBLE;
        b.buffer = d;
      } else if (auto* str = std::get_if<std::string>(&value)) {
        b.buffer_type = MYSQL_TYPE_STRING;
        b.buffer = str->data();
        b.buffer_length = str->size();
      } else
        b.buffer_type = MYSQL_TYPE_NULL;
    }
    if (!bindings.empty() &&
#if MYSQL_VERSION_ID >= 80400
         mysql_stmt_bind_named_param(stmt_, bindings.data(),
                                     static_cast<unsigned int>(bindings.size()),
                                     nullptr))
#else
         mysql_stmt_bind_param(stmt_, bindings.data()))
#endif
      return std::unexpected(error());
    if (mysql_stmt_execute(stmt_))
      return std::unexpected(error());
    if (mysql_stmt_field_count(stmt_) && mysql_stmt_store_result(stmt_))
      return std::unexpected(error());
    return {};
  }
  SessionPtr session_;
  MYSQL_STMT* stmt_;
  std::vector<std::optional<DbValue>> params_;
};
DbResult<std::unique_ptr<Statement>> prepareStatement(SessionPtr session,
                                                      std::string_view sql) {
  auto stmt = std::make_unique<Prepared>(std::move(session));
  if (auto r = stmt->prepare(sql); !r) return std::unexpected(r.error());
  return stmt;
}
}  // namespace droplet::db::mysql
