#include "mysql_connection.h"

namespace droplet::db::mysql {
bool initThread() noexcept {
  static const bool initialized = mysql_library_init(0, nullptr, nullptr) == 0;
  if (!initialized) return false;
  struct Thread {
    bool ok = mysql_thread_init() == 0;
    ~Thread() {
      if (ok) mysql_thread_end();
    }
  };
  thread_local Thread thread;
  return thread.ok;
}
class Factory final : public DbConnectionFactory {
 public:
  explicit Factory(MysqlConfig config) : config_(std::move(config)) {}
  DbResult<std::unique_ptr<DbConnection>> create() override {
    if (!initThread())
      return failure(DbErrorCode::INTERNAL_ERROR,
                     "MySQL initialization failed");
    auto s = std::make_shared<Session>();
    s->handle = mysql_init(nullptr);
    if (!s->handle)
      return failure(DbErrorCode::CONNECTION_FAILED, "mysql_init failed");
    const auto& c = config_;
    auto timeout = [&](mysql_option option, unsigned int ms) {
      unsigned int seconds = ms / 1000 + (ms % 1000 != 0);
      return mysql_options(s->handle, option, &seconds);
    };
    if (mysql_options(s->handle, MYSQL_SET_CHARSET_NAME, c.charset.c_str()) ||
        mysql_options(s->handle, MYSQL_OPT_GET_SERVER_PUBLIC_KEY,
                      &c.get_server_public_key) ||
        timeout(MYSQL_OPT_CONNECT_TIMEOUT, c.connect_timeout_ms) ||
        timeout(MYSQL_OPT_READ_TIMEOUT, c.read_timeout_ms) ||
        timeout(MYSQL_OPT_WRITE_TIMEOUT, c.write_timeout_ms) ||
        !mysql_real_connect(s->handle, c.host.c_str(), c.user.c_str(),
                            c.password.c_str(), c.database.c_str(), c.port,
                            nullptr, 0))
      return std::unexpected(s->error(DbErrorCode::CONNECTION_FAILED));
    return std::make_unique<Connection>(std::move(s));
  }

 private:
  MysqlConfig config_;
};
}  // namespace droplet::db::mysql
namespace droplet::db {
DbConnectionFactory::ptr CreateMysqlFactory(MysqlConfig config) {
  return std::make_shared<mysql::Factory>(std::move(config));
}
}  // namespace droplet::db
