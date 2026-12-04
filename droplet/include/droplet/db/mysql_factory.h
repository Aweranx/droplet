#pragma once

#include "db_connection.h"

namespace droplet::db {
struct MysqlConfig {
  std::string host{"127.0.0.1"};
  unsigned int port{3306};
  std::string user, password, database;
  std::string charset{"utf8mb4"};
  unsigned int connect_timeout_ms{5000}, read_timeout_ms{30000},
      write_timeout_ms{30000};
  bool get_server_public_key{true};
};
#ifdef DROPLET_WITH_MYSQL
DbConnectionFactory::ptr CreateMysqlFactory(MysqlConfig config);
#endif
}  // namespace droplet::db
