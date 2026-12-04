#pragma once

#include <chrono>
#include <cstddef>
#include <expected>
#include <filesystem>
#include <system_error>

#include "llm_gateway/transport/types.h"

namespace llm_gateway {

// 缺省值集中在此处，配置加载器只覆盖 YAML 中明确提供的字段。
struct AuthConfig {
  bool enabled{false};
  std::string token_salt{"droplet-gw"};
};
struct DatabaseConfig {
  bool enabled{false};
  std::string host{"127.0.0.1"};
  unsigned int port{3306};
  std::string user{"droplet"}, password, database{"droplet"};
  std::size_t pool_max_size{8}, executor_threads{4};
};
struct GatewayConfig {
  std::string host{"0.0.0.0"};
  std::uint16_t port{8080};
  std::string name{"droplet-llm-gateway"};
  bool keep_alive{true};
  struct {
    std::size_t io_threads{4}, accept_threads{1};
  } workers;
  struct {
    std::string api_prefix{"/internal/backends"};
    std::chrono::milliseconds heartbeat_ttl{15000}, evict_interval{5000};
    std::string auth_token;
  } registry;
  AuthConfig auth;
  DatabaseConfig database;
  StreamTimeouts timeouts;
  UpstreamPoolConfig upstream_pool;
};

std::expected<GatewayConfig, std::error_code> LoadGatewayConfig(
    const std::filesystem::path& path);

}  // namespace llm_gateway
