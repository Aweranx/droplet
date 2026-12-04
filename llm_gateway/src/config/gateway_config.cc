#include "llm_gateway/config/gateway_config.h"

#include <utility>
#include <yaml-cpp/yaml.h>

namespace llm_gateway {
namespace {

template<class T>
void read(const YAML::Node& map, const char* key, T& value) {
  if (const auto node = map[key]) value = node.as<T>();
}

template<class T>
void positive(const YAML::Node& map, const char* key, T& value) {
  if (const auto node = map[key]) {
    // 先按有符号数读取，防止负值转换为无符号配置后变成大整数。
    const auto n = node.as<std::int64_t>();
    if (n <= 0 || !std::in_range<T>(n))
      throw YAML::BadConversion(node.Mark());
    value = static_cast<T>(n);
  }
}

YAML::Node section(const YAML::Node& root, const char* name) {
  auto node = root[name];
  if (!node.IsDefined()) return YAML::Node(YAML::NodeType::Map);
  if (!node.IsMap()) throw YAML::BadConversion(node.Mark());
  return node;
}

}  // namespace

std::expected<GatewayConfig, std::error_code> LoadGatewayConfig(
    const std::filesystem::path& path) {
  try {
    // 未提供的可选字段保留结构体默认值，出现非法值则拒绝整份配置。
    GatewayConfig c;
    const auto root = YAML::LoadFile(path.string());
    const auto g = root["gateway"];
    if (!g.IsMap()) throw YAML::BadConversion(root.Mark());
    read(g, "host", c.host);
    positive(g, "port", c.port);
    read(g, "name", c.name);
    read(g, "keep_alive", c.keep_alive);
    auto auth = section(g, "auth");
    read(auth, "enabled", c.auth.enabled);
    read(auth, "token_salt", c.auth.token_salt);
    auto db = section(g, "database");
    read(db, "enabled", c.database.enabled);
    read(db, "host", c.database.host);
    read(db, "user", c.database.user);
    read(db, "password", c.database.password);
    read(db, "database", c.database.database);
    positive(db, "port", c.database.port);
    positive(db, "pool_max_size", c.database.pool_max_size);
    positive(db, "executor_threads", c.database.executor_threads);
    auto w = section(g, "workers");
    positive(w, "io_threads", c.workers.io_threads);
    positive(w, "accept_threads", c.workers.accept_threads);
    auto r = section(g, "registry");
    read(r, "api_prefix", c.registry.api_prefix);
    read(r, "auth_token", c.registry.auth_token);
    auto ttl = c.registry.heartbeat_ttl.count();
    auto interval = c.registry.evict_interval.count();
    positive(r, "heartbeat_ttl_ms", ttl);
    positive(r, "evict_interval_ms", interval);
    c.registry.heartbeat_ttl = std::chrono::milliseconds(ttl);
    c.registry.evict_interval = std::chrono::milliseconds(interval);
    auto t = section(g, "timeouts");
    positive(t, "connect_ms", c.timeouts.connect_ms);
    positive(t, "header_ms", c.timeouts.header_ms);
    positive(t, "body_idle_ms", c.timeouts.body_idle_ms);
    auto p = section(g, "upstream_pool");
    positive(p, "max_size", c.upstream_pool.max_size);
    positive(p, "max_alive_ms", c.upstream_pool.max_alive_ms);
    positive(p, "max_requests", c.upstream_pool.max_requests);
    // 管理路由会在此前缀后拼接路径，禁止尾斜杠和路由特殊字符。
    const auto& prefix = c.registry.api_prefix;
    if (c.host.empty() || c.name.empty() || !prefix.starts_with('/') ||
        prefix.ends_with('/') || prefix.find_first_of("?#:* ") != std::string::npos)
      throw YAML::BadConversion(g.Mark());
    return c;
  } catch (const YAML::BadFile&) {
    return std::unexpected(std::make_error_code(std::errc::io_error));
  } catch (const YAML::Exception&) {
    return std::unexpected(std::make_error_code(std::errc::invalid_argument));
  }
}

}  // namespace llm_gateway
