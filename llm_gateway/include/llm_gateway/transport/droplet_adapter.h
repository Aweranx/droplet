#pragma once

#include <droplet/http.h>

#include "llm_gateway/transport/response_sink.h"
#include "llm_gateway/transport/upstream_client.h"

namespace llm_gateway {
// TODO:这里需要全量拷贝吗？HttpRequestData和HttpRequest生命周期应该是一致的
HttpRequestData fromDroplet(const droplet::http::HttpRequest& request);

// 借用当前 HTTP 上下文，生命周期限定在本次请求处理内。
class DropletResponseSink final : public ResponseSink {
 public:
  explicit DropletResponseSink(droplet::http::HttpContext& ctx) : ctx_(ctx) {}
  ~DropletResponseSink() override;
  void sendJson(int status, std::string body) override;
  void sendText(int status, std::string body) override;
  bool startStream(int status, const HeaderMap& headers) override;
  bool writeChunk(std::string_view bytes) override;
  bool finishStream() override;

 private:
  droplet::http::HttpContext& ctx_;
  bool unfinished_{false};
};

class DropletUpstreamClientFactory final : public UpstreamClientFactory {
 public:
  std::expected<UpstreamClient::ptr, std::error_code> create(
      const std::string& origin, const UpstreamPoolConfig& config) override;
};

}  // namespace llm_gateway
