#include <errmsg.h>

#include <charconv>
#include <utility>

#include "mysql_statement.h"

namespace droplet::db::mysql {
Session::~Session() {
  if (handle) {
    initThread();
    mysql_close(handle);
  }
}
DbError Session::error(DbErrorCode code) {
  auto native = mysql_errno(handle);
  if (native == CR_SERVER_GONE_ERROR || native == CR_SERVER_LOST ||
      native == CR_COMMANDS_OUT_OF_SYNC) {
    broken = true;
    code = DbErrorCode::DISCONNECTED;
  }
  return {code, native, mysql_sqlstate(handle), mysql_error(handle)};
}
DbResult<void> Session::ready() const {
  if (closed || broken)
    return failure(DbErrorCode::DISCONNECTED, "Connection closed");
  if (!initThread())
    return failure(DbErrorCode::INTERNAL_ERROR,
                   "MySQL thread initialization failed");
  return {};
}
DbResult<void> Session::send(std::string_view sql) {
  if (auto r = ready(); !r) return r;
  if (mysql_real_query(handle, sql.empty() ? "" : sql.data(), sql.size()))
    return std::unexpected(error(DbErrorCode::QUERY_ERROR));
  return {};
}
Rows::Rows(MYSQL_RES* meta) {
  auto* fields = mysql_fetch_fields(meta);
  for (unsigned int i = 0; i < mysql_num_fields(meta); ++i)
    names_.emplace_back(fields[i].name, fields[i].name_length);
}
bool Rows::next() {
  if (cursor_ < data.size()) {
    ++cursor_;
    return true;
  }
  cursor_ = data.size() + 1;
  return false;
}
bool Rows::isNull(std::size_t i) const { return !data.at(cursor_ - 1).at(i); }
DbResult<std::string> Rows::getString(std::size_t i) const {
  if (!cursor_ || cursor_ > data.size() || i >= names_.size())
    return failure(DbErrorCode::INVALID_ARGUMENT, "Invalid row or column");
  const auto& cell = data[cursor_ - 1][i];
  if (!cell) return failure(DbErrorCode::TYPE_MISMATCH, "Column is NULL");
  return *cell;
}
template <class T>
DbResult<T> Rows::number(std::size_t i) const {
  auto str = getString(i);
  if (!str) return std::unexpected(str.error());
  T value{};
  auto end = str->data() + str->size();
  auto [ptr, ec] = std::from_chars(str->data(), end, value);
  if (ec != std::errc{} || ptr != end)
    return failure(DbErrorCode::TYPE_MISMATCH, "Invalid number");
  return value;
}
DbResult<std::int64_t> Rows::getInt64(std::size_t i) const {
  return number<std::int64_t>(i);
}
DbResult<std::uint64_t> Rows::getUint64(std::size_t i) const {
  return number<std::uint64_t>(i);
}
DbResult<double> Rows::getDouble(std::size_t i) const {
  return number<double>(i);
}

using Result = std::unique_ptr<MYSQL_RES, decltype(&mysql_free_result)>;
static DbResult<void> drain(Session& s) {
  while (mysql_more_results(s.handle)) {
    if (mysql_next_result(s.handle))
      return std::unexpected(s.error(DbErrorCode::QUERY_ERROR));
    Result extra(mysql_store_result(s.handle), mysql_free_result);
    if (!extra && mysql_field_count(s.handle))
      return std::unexpected(s.error(DbErrorCode::QUERY_ERROR));
  }
  return {};
}
DbResult<ExecuteResult> Connection::execute(std::string_view sql) {
  if (auto r = s_->send(sql); !r) return std::unexpected(r.error());
  Result result(mysql_store_result(s_->handle), mysql_free_result);
  if (!result && mysql_field_count(s_->handle))
    return std::unexpected(s_->error(DbErrorCode::QUERY_ERROR));
  ExecuteResult info{mysql_affected_rows(s_->handle),
                     mysql_insert_id(s_->handle)};
  if (auto r = drain(*s_); !r) return std::unexpected(r.error());
  return info;
}
QueryResult Connection::query(std::string_view sql) {
  if (auto r = s_->send(sql); !r) return std::unexpected(r.error());
  Result res(mysql_store_result(s_->handle), mysql_free_result);
  if (!res) return std::unexpected(s_->error(DbErrorCode::QUERY_ERROR));
  auto rows = std::make_unique<Rows>(res.get());
  while (auto fields = mysql_fetch_row(res.get())) {
    auto lengths = mysql_fetch_lengths(res.get());
    auto& row = rows->data.emplace_back(rows->columnCount());
    for (std::size_t i = 0; i < row.size(); ++i)
      if (fields[i]) row[i].emplace(fields[i], lengths[i]);
  }
  if (auto r = drain(*s_); !r) return std::unexpected(r.error());
  return rows;
}
DbResult<std::unique_ptr<Statement>> Connection::prepare(std::string_view sql) {
  if (auto r = s_->ready(); !r) return std::unexpected(r.error());
  return prepareStatement(s_, sql);
}
class Guard final : public Transaction {
 public:
  explicit Guard(SessionPtr s) : s_(std::move(s)) {}
  ~Guard() override {
    if (active_ && !rollback()) s_->broken = true;
  }
  DbResult<void> commit() override { return finish("COMMIT"); }
  DbResult<void> rollback() override { return finish("ROLLBACK"); }

 private:
  DbResult<void> finish(std::string_view command) {
    if (!active_)
      return failure(DbErrorCode::TRANSACTION_ERROR,
                     "Transaction already finished");
    auto r = s_->send(command);
    if (r)
      active_ = false;
    else
      r.error().code = DbErrorCode::TRANSACTION_ERROR;
    return r;
  }
  SessionPtr s_;
  bool active_{true};
};
DbResult<std::unique_ptr<Transaction>> Connection::beginTransaction() {
  if (inTransaction())
    return failure(DbErrorCode::TRANSACTION_ERROR, "Already in transaction");
  auto r = s_->send("START TRANSACTION");
  if (!r) return std::unexpected(r.error());
  return std::make_unique<Guard>(s_);
}
DbResult<void> Connection::ping() {
  if (auto r = s_->ready(); !r) return r;
  if (mysql_ping(s_->handle))
    return std::unexpected(s_->error(DbErrorCode::DISCONNECTED));
  return {};
}
bool Connection::inTransaction() const noexcept {
  return s_->handle && (s_->handle->server_status & SERVER_STATUS_IN_TRANS);
}
void Connection::close() noexcept {
  s_->closed = true;
  if (s_.use_count() == 1 && s_->handle) {
    initThread();
    mysql_close(std::exchange(s_->handle, nullptr));
  }
}
}  // namespace droplet::db::mysql
