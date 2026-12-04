#include "llm_gateway/auth/mysql_user_store.h"
#ifdef DROPLET_WITH_MYSQL
namespace llm_gateway {
namespace db = droplet::db;
namespace {
auto failure(const db::DbError& e) {
  return std::unexpected(std::make_error_code(
      e.native_code == 1062 ? std::errc::file_exists : std::errc::io_error));
}
StoreResult<std::optional<UserRecord>> decode(db::QueryResult result) {
  if (!result) return failure(result.error());
  auto& rows = **result;
  if (!rows.next()) return std::nullopt;
  auto id = rows.getInt64(0);
  auto name = rows.getString(1);
  auto hash = rows.getString(2);
  auto token = rows.getString(3);
  auto active = rows.getInt64(4);
  if (!id || !name || !hash || !token || !active)
    return std::unexpected(std::make_error_code(std::errc::invalid_argument));
  return UserRecord{*id, *name, *hash, *token, *active != 0};
}
}  // namespace
MysqlUserStore::MysqlUserStore(const DatabaseConfig& c)
    : pool_(db::CreateMysqlFactory(
                {c.host, c.port, c.user, c.password, c.database}),
            db::PoolConfig{.max_size = c.pool_max_size},
            std::make_shared<db::DbExecutor>(c.executor_threads)) {}

StoreResult<void> MysqlUserStore::ensureSchema() {
  auto result = pool_.execute(
      "CREATE TABLE IF NOT EXISTS gateway_users (id BIGINT AUTO_INCREMENT "
      "PRIMARY KEY,"
      "username VARCHAR(128) NOT NULL UNIQUE,password_hash VARCHAR(128) NOT "
      "NULL,"
      "api_token VARCHAR(128) CHARACTER SET ascii COLLATE ascii_bin NOT NULL "
      "UNIQUE,"
      "active TINYINT(1) NOT NULL DEFAULT 1,created_at TIMESTAMP DEFAULT "
      "CURRENT_TIMESTAMP)");
  if (!result) return failure(result.error());
  auto keys = pool_.execute(
      "CREATE TABLE IF NOT EXISTS gateway_api_keys ("
      "id BIGINT AUTO_INCREMENT PRIMARY KEY,"
      "user_id BIGINT NOT NULL,"
      "key_hash CHAR(64) CHARACTER SET ascii COLLATE ascii_bin NOT NULL UNIQUE,"
      "key_prefix VARCHAR(32) NOT NULL,"
      "name VARCHAR(128) NOT NULL DEFAULT '',"
      "rpm_limit INT NULL,"
      "tpm_limit INT NULL,"
      "allowed_models VARCHAR(512) NULL,"
      "active TINYINT(1) NOT NULL DEFAULT 1,"
      "created_at TIMESTAMP DEFAULT CURRENT_TIMESTAMP,"
      "INDEX idx_gateway_api_keys_user_id (user_id),"
      "CONSTRAINT fk_gateway_api_keys_user "
      "FOREIGN KEY (user_id) REFERENCES gateway_users(id) ON DELETE CASCADE)");
  if (!keys) return failure(keys.error());
  return {};
}

StoreResult<UserRecord> MysqlUserStore::createUser(std::string_view username,
                                                   std::string_view hash,
                                                   std::string_view token) {
  auto result = pool_.execute(
      "INSERT INTO gateway_users(username,password_hash,api_token) "
      "VALUES(?,?,?)",
      username, hash, token);
  if (!result) return failure(result.error());
  return UserRecord{static_cast<std::int64_t>(result->last_insert_id),
                    std::string(username), std::string(hash),
                    std::string(token)};
}

StoreResult<std::optional<UserRecord>> MysqlUserStore::findByUsername(
    std::string_view username) {
  return decode(
      pool_.query("SELECT id,username,password_hash,api_token,active FROM "
                  "gateway_users WHERE username=?",
                  username));
}

StoreResult<std::optional<UserRecord>> MysqlUserStore::findByToken(
    std::string_view token) {
  return decode(
      pool_.query("SELECT id,username,password_hash,api_token,active FROM "
                  "gateway_users WHERE api_token=?",
                  token));
}

StoreResult<void> MysqlUserStore::updateToken(std::int64_t id,
                                              std::string_view token) {
  auto updated = pool_.execute(
      "UPDATE gateway_users SET api_token=? WHERE id=? AND active=1", token,
      id);
  if (!updated) return failure(updated.error());
  if (!updated->affected_rows)
    return std::unexpected(
        std::make_error_code(std::errc::no_such_file_or_directory));
  return {};
}

StoreResult<ApiKeyRecord> MysqlUserStore::createApiKey(
    std::int64_t user_id, std::string_view key_hash,
    std::string_view key_prefix, std::string_view name) {
  auto result = pool_.execute(
      "INSERT INTO gateway_api_keys(user_id,key_hash,key_prefix,name) "
      "VALUES(?,?,?,?)",
      user_id, key_hash, key_prefix, name);
  if (!result) return failure(result.error());
  ApiKeyRecord rec;
  rec.id = static_cast<std::int64_t>(result->last_insert_id);
  rec.user_id = user_id;
  rec.key_hash = std::string(key_hash);
  rec.key_prefix = std::string(key_prefix);
  rec.name = std::string(name);
  rec.active = true;
  return rec;
}

StoreResult<std::optional<UserRecord>> MysqlUserStore::findUserByApiKeyHash(
    std::string_view key_hash) {
  return decode(pool_.query(
      "SELECT u.id,u.username,u.password_hash,u.api_token,u.active "
      "FROM gateway_api_keys k "
      "JOIN gateway_users u ON k.user_id=u.id "
      "WHERE k.key_hash=? AND k.active=1 AND u.active=1",
      key_hash));
}
}  // namespace llm_gateway
#endif
