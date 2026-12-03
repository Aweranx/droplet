#pragma once

#include <expected>
#include <memory>
#include <system_error>

#include "llm_gateway/transport/types.h"

namespace llm_gateway {

class UpstreamStream {
 public:
  virtual ~UpstreamStream() = default;
  virtual int status() const = 0;
  virtual HeaderMap headers() const = 0;
  // true 表示读到一块并替换 chunk，false 表示正常 EOF，unexpected
  // 表示读取失败。
  virtual std::expected<bool, std::error_code> readChunk(
      std::string& chunk) = 0;
  virtual void close() noexcept = 0;
};

class UpstreamClient {
 public:
  using ptr = std::shared_ptr<UpstreamClient>;
  using Result =
      std::expected<std::unique_ptr<UpstreamStream>, std::error_code>;
  virtual ~UpstreamClient() = default;
  virtual Result sendStream(const UpstreamRequest& request) = 0;
};

class UpstreamClientFactory {
 public:
  virtual ~UpstreamClientFactory() = default;
  virtual std::expected<UpstreamClient::ptr, std::error_code> create(
      const std::string& origin, const UpstreamPoolConfig& config) = 0;
};

}  // namespace llm_gateway
