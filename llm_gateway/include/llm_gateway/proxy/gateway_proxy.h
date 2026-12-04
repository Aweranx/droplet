#pragma once

#include "llm_gateway/backend/backend_registry.h"
#include "llm_gateway/router/routing_strategy.h"
#include "llm_gateway/transport/response_sink.h"

namespace llm_gateway {

// 推理入口：解析路由键、选择后端，再将上游响应逐块转发给客户端。
class GatewayProxy {
 public:
  GatewayProxy(BackendRegistry& registry, RoutingStrategy& router, StreamTimeouts timeouts)
      : registry_(registry), router_(router), timeouts_(timeouts) {}
  void handleStream(HttpRequestData request, ResponseSink& sink) const;
  void handleModels(ResponseSink& sink) const;
  void handle(HttpRequestData request, ResponseSink& sink) const;

 private:
  BackendRegistry& registry_;
  RoutingStrategy& router_;
  StreamTimeouts timeouts_;
};

}  // namespace llm_gateway
