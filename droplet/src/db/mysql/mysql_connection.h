#pragma once
#include <droplet/db/mysql_factory.h>
#include <mysql.h>

#include <optional>
#include <vector>

namespace droplet::db::mysql {
bool initThread() noexcept;
inline auto failure(DbErrorCode code, std::string message) {
  return std::unexpected(DbError{code, 0, {}, std::move(message)});
}
struct Session {
  MYSQL* handle{};
  bool closed{}, broken{};
  ~Session();
  DbError error(DbErrorCode code);
  DbResult<void> ready() const;
  DbResult<void> send(std::string_view sql);
};
using SessionPtr = std::shared_ptr<Session>;
using Row = std::vector<std::optional<std::string>>;
class Rows final : public ResultSet {
 public:
  explicit Rows(MYSQL_RES* meta);
  std::vector<Row> data;
  bool next() override;
  std::size_t columnCount() const override { return names_.size(); }
  std::string_view columnName(std::size_t i) const override {
    return names_.at(i);
  }
  bool isNull(std::size_t i) const override;
  DbResult<std::int64_t> getInt64(std::size_t i) const override;
  DbResult<std::uint64_t> getUint64(std::size_t i) const override;
  DbResult<double> getDouble(std::size_t i) const override;
  DbResult<std::string> getString(std::size_t i) const override;

 private:
  template <class T>
  DbResult<T> number(std::size_t i) const;
  std::vector<std::string> names_;
  std::size_t cursor_{};
};

class Connection final : public DbConnection {
 public:
  explicit Connection(SessionPtr session) : s_(std::move(session)) {}
  DbResult<ExecuteResult> execute(std::string_view sql) override;
  QueryResult query(std::string_view sql) override;
  DbResult<std::unique_ptr<Statement>> prepare(std::string_view sql) override;
  DbResult<std::unique_ptr<Transaction>> beginTransaction() override;
  DbResult<void> ping() override;
  bool hasError() const noexcept override {
    return s_->broken || s_->closed || s_.use_count() > 1;
  }
  bool inTransaction() const noexcept override;
  void close() noexcept override;

 private:
  SessionPtr s_;
};
}  // namespace droplet::db::mysql
