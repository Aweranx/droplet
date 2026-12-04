#include "llm_gateway/auth/user_store.h"

namespace llm_gateway {
StoreResult<void> MemoryUserStore::ensureSchema() { return {}; }

StoreResult<UserRecord> MemoryUserStore::createUser(std::string_view username,
                                                    std::string_view hash,
                                                    std::string_view token) {
  std::lock_guard lock(mutex_);
  for (const auto& [name, user] : users_)
    if (name == username || user.api_token == token)
      return std::unexpected(std::make_error_code(std::errc::file_exists));
  UserRecord user{static_cast<std::int64_t>(users_.size() + 1),
                  std::string(username), std::string(hash), std::string(token)};
  users_.emplace(user.username, user);
  return user;
}

StoreResult<std::optional<UserRecord>> MemoryUserStore::findByUsername(
    std::string_view username) {
  std::lock_guard lock(mutex_);
  auto it = users_.find(username);
  if (it != users_.end()) return it->second;
  return std::nullopt;
}

StoreResult<std::optional<UserRecord>> MemoryUserStore::findByToken(
    std::string_view token) {
  std::lock_guard lock(mutex_);
  for (const auto& entry : users_)
    if (entry.second.api_token == token) return entry.second;
  return std::nullopt;
}

StoreResult<void> MemoryUserStore::updateToken(std::int64_t id,
                                               std::string_view token) {
  std::lock_guard lock(mutex_);
  UserRecord* target = nullptr;
  for (auto& [name, user] : users_) {
    if (user.id == id)
      target = &user;
    else if (user.api_token == token)
      return std::unexpected(std::make_error_code(std::errc::file_exists));
  }
  if (!target)
    return std::unexpected(
        std::make_error_code(std::errc::no_such_file_or_directory));
  target->api_token = token;
  return {};
}

StoreResult<ApiKeyRecord> MemoryUserStore::createApiKey(
    std::int64_t user_id, std::string_view key_hash,
    std::string_view key_prefix, std::string_view name) {
  std::lock_guard lock(mutex_);
  bool user_exists = false;
  for (const auto& [_, user] : users_) {
    if (user.id == user_id) {
      user_exists = true;
      break;
    }
  }
  if (!user_exists) {
    return std::unexpected(
        std::make_error_code(std::errc::no_such_file_or_directory));
  }
  if (api_keys_.contains(key_hash)) {
    return std::unexpected(std::make_error_code(std::errc::file_exists));
  }
  ApiKeyRecord rec;
  rec.id = static_cast<std::int64_t>(api_keys_.size() + 1);
  rec.user_id = user_id;
  rec.key_hash = std::string(key_hash);
  rec.key_prefix = std::string(key_prefix);
  rec.name = std::string(name);
  rec.active = true;
  api_keys_.emplace(rec.key_hash, rec);
  return rec;
}

StoreResult<std::optional<UserRecord>> MemoryUserStore::findUserByApiKeyHash(
    std::string_view key_hash) {
  std::lock_guard lock(mutex_);
  auto it = api_keys_.find(key_hash);
  if (it == api_keys_.end() || !it->second.active) return std::nullopt;
  for (const auto& [_, user] : users_) {
    if (user.id == it->second.user_id) {
      return user.active ? std::optional<UserRecord>(user) : std::nullopt;
    }
  }
  return std::nullopt;
}
}  // namespace llm_gateway
