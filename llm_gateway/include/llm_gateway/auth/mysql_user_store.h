#pragma once
#ifdef DROPLET_WITH_MYSQL
#include <droplet/db.h>

#include "llm_gateway/auth/user_store.h"
#include "llm_gateway/config/gateway_config.h"
namespace llm_gateway {
class MysqlUserStore final : public UserStore {
 public:
  explicit MysqlUserStore(const DatabaseConfig& config);
  StoreResult<void> ensureSchema() override;
  StoreResult<UserRecord> createUser(std::string_view username,
                                     std::string_view hash,
                                     std::string_view token) override;
  StoreResult<std::optional<UserRecord>> findByUsername(
      std::string_view username) override;
  StoreResult<std::optional<UserRecord>> findByToken(
      std::string_view token) override;
  StoreResult<void> updateToken(std::int64_t id,
                                std::string_view token) override;
  StoreResult<ApiKeyRecord> createApiKey(std::int64_t user_id,
                                         std::string_view key_hash,
                                         std::string_view key_prefix,
                                         std::string_view name = {}) override;
  StoreResult<std::optional<UserRecord>> findUserByApiKeyHash(
      std::string_view key_hash) override;

 private:
  droplet::db::ConnectionPool pool_;
};
}  // namespace llm_gateway
#endif
