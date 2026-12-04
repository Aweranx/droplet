#pragma once
#include <cstdint>
#include <expected>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>

namespace llm_gateway {
struct UserRecord {
  std::int64_t id{};
  std::string username, password_hash, api_token;
  bool active{true};
};
struct ApiKeyRecord {
  std::int64_t id{};
  std::int64_t user_id{};
  std::string key_hash;
  std::string key_prefix;
  std::string name;
  std::optional<std::int64_t> rpm_limit;
  std::optional<std::int64_t> tpm_limit;
  std::optional<std::string> allowed_models;
  bool active{true};
};
template <class T>
using StoreResult = std::expected<T, std::error_code>;
class UserStore {
 public:
  virtual ~UserStore() = default;
  virtual StoreResult<void> ensureSchema() = 0;
  virtual StoreResult<UserRecord> createUser(std::string_view username,
                                             std::string_view hash,
                                             std::string_view token) = 0;
  virtual StoreResult<std::optional<UserRecord>> findByUsername(
      std::string_view username) = 0;
  virtual StoreResult<std::optional<UserRecord>> findByToken(
      std::string_view token) = 0;
  virtual StoreResult<void> updateToken(std::int64_t id,
                                        std::string_view token) = 0;
  virtual StoreResult<ApiKeyRecord> createApiKey(std::int64_t user_id,
                                                 std::string_view key_hash,
                                                 std::string_view key_prefix,
                                                 std::string_view name = {}) = 0;
  virtual StoreResult<std::optional<UserRecord>> findUserByApiKeyHash(
      std::string_view key_hash) = 0;
};
class MemoryUserStore final : public UserStore {
 public:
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
  std::mutex mutex_;
  std::map<std::string, UserRecord, std::less<>> users_;
  std::map<std::string, ApiKeyRecord, std::less<>> api_keys_;
};
}  // namespace llm_gateway
