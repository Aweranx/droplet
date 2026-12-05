#pragma once

#include <droplet/http.h>

#include "llm_gateway/transport/response_writer.h"
#include "llm_gateway/transport/upstream_client.h"

namespace llm_gateway {

Request AdaptRequest(const droplet::http::HttpRequest& request);

// HTTP 接入层洋葱中间件（配合 HttpRouter::use / ctx.next 使用）
droplet::http::HttpRouter::Middleware MakeRecoveryMiddleware();
droplet::http::HttpRouter::Middleware MakeAccessLogMiddleware();

// 借用当前 HTTP 上下文，生命周期限定在本次请求处理内。
class DropletResponseWriter final : public ResponseWriter {
 public:
  explicit DropletResponseWriter(droplet::http::HttpContext& ctx) : ctx_(ctx) {}
  ~DropletResponseWriter() override;
  void sendJson(int status, std::string body) override;
  void sendText(int status, std::string body) override;
  bool startStream(int status, const HeaderMap& headers) override;
  bool writeChunk(std::string_view bytes) override;
  bool finishStream() override;

 private:
  droplet::http::HttpContext& ctx_;
  bool unfinished_{false};
};

class DropletUpstreamFactory final : public UpstreamFactory {
 public:
  std::expected<UpstreamClient::ptr, std::error_code> create(
      const std::string& origin, const PoolOptions& options) override;
};

}  // namespace llm_gateway
