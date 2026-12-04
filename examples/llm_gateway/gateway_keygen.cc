#include <iostream>
#include <string>
#include <string_view>

#include "llm_gateway/auth/auth_service.h"
#include "llm_gateway/auth/mysql_user_store.h"
#include "llm_gateway/config/gateway_config.h"

// Usage:
//   ./bin/examples/gateway_keygen <config.yml> <username> [key_name] [--create-user <password>]
// Example:
//   ./bin/examples/gateway_keygen etc/llm_gateway.yml alice default-key --create-user pass1234
//   ./bin/examples/gateway_keygen etc/llm_gateway.yml alice cli-key
int main(int argc, char** argv) {
#ifndef DROPLET_WITH_MYSQL
  std::cerr << "droplet was built without MySQL support (DROPLET_WITH_MYSQL=OFF)\n";
  return 1;
#else
  if (argc < 3) {
    std::cerr << "Usage: " << argv[0]
              << " <config.yml> <username> [key_name] [--create-user <password>]\n";
    return 1;
  }

  const std::string config_path = argv[1];
  const std::string username = argv[2];
  std::string key_name = "default";
  std::string create_password;

  for (int i = 3; i < argc; ++i) {
    const std::string_view arg(argv[i]);
    if (arg == "--create-user") {
      if (i + 1 >= argc) {
        std::cerr << "--create-user requires a password\n";
        return 1;
      }
      create_password = argv[++i];
    } else if (key_name == "default") {
      key_name = std::string(arg);
    } else {
      std::cerr << "Unknown argument: " << arg << '\n';
      return 1;
    }
  }

  auto cfg = llm_gateway::LoadGatewayConfig(config_path);
  if (!cfg) {
    std::cerr << "Failed to load config " << config_path << ": "
              << cfg.error().message() << '\n';
    return 1;
  }

  llm_gateway::MysqlUserStore store(cfg->database);
  if (auto schema = store.ensureSchema(); !schema) {
    std::cerr << "Failed to initialize DB schema: "
              << schema.error().message() << '\n';
    return 1;
  }

  auto user = store.findByUsername(username);
  if (!user) {
    std::cerr << "DB query failed: " << user.error().message() << '\n';
    return 1;
  }

  std::int64_t user_id = 0;
  if (*user) {
    user_id = (**user).id;
  } else if (!create_password.empty()) {
    const std::string pw_hash =
        llm_gateway::HashPassword(cfg->auth.token_salt, create_password);
    const std::string initial_token = llm_gateway::GenerateApiKey().substr(3);
    auto created = store.createUser(username, pw_hash, initial_token);
    if (!created) {
      std::cerr << "Failed to create user '" << username
                << "': " << created.error().message() << '\n';
      return 1;
    }
    user_id = created->id;
    std::cout << "Created user '" << username << "' (id=" << user_id << ")\n";
  } else {
    std::cerr << "User '" << username
              << "' not found. Pass --create-user <password> to create it.\n";
    return 1;
  }

  const std::string raw_key = llm_gateway::GenerateApiKey();
  const std::string key_hash = llm_gateway::HashApiKey(raw_key);
  const std::string key_prefix = llm_gateway::FormatKeyPrefix(raw_key);

  auto rec = store.createApiKey(user_id, key_hash, key_prefix, key_name);
  if (!rec) {
    std::cerr << "Failed to create API key: " << rec.error().message() << '\n';
    return 1;
  }

  std::cout << "API key created for user '" << username << "' (key_id="
            << rec->id << ", name=" << rec->name
            << ", prefix=" << rec->key_prefix << ")\n"
            << "Plaintext key (shown once): " << raw_key << '\n';
  return 0;
#endif
}
