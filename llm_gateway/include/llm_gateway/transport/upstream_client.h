#pragma once

#include <expected>
#include <memory>
#include <system_error>

#include "llm_gateway/transport/types.h"

namespace llm_gateway {

// 上游响应抽象：统一承载普通 JSON 与 SSE 流式响应，支持分块增量读取。
class UpstreamResponse {
 public:
  virtual ~UpstreamResponse() = default;
  virtual int status() const = 0;
  virtual HeaderMap headers() const = 0;
  // true 表示读到一块并替换 chunk，false 表示正常 EOF，unexpected 表示读取失败。
  virtual std::expected<bool, std::error_code> readChunk(
      std::string& chunk) = 0;
  virtual void close() noexcept = 0;
};

class UpstreamClient {
 public:
  using ptr = std::shared_ptr<UpstreamClient>;
  using Result =
      std::expected<std::unique_ptr<UpstreamResponse>, std::error_code>;
  virtual ~UpstreamClient() = default;
  virtual Result send(const Request& request,
                      const TimeoutOptions& timeouts) = 0;
};

class UpstreamFactory {
 public:
  virtual ~UpstreamFactory() = default;
  virtual std::expected<UpstreamClient::ptr, std::error_code> create(
      const std::string& origin, const PoolOptions& options) = 0;
};

}  // namespace llm_gateway
