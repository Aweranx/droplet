#pragma once
#include "mysql_connection.h"

namespace droplet::db::mysql {
DbResult<std::unique_ptr<Statement>> prepareStatement(SessionPtr session,
                                                      std::string_view sql);
}
