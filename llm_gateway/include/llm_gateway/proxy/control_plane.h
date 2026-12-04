#pragma once

#include "llm_gateway/backend/backend_registry.h"
#include "llm_gateway/config/gateway_config.h"
#include "llm_gateway/middleware/middleware.h"
#include "llm_gateway/router/routing_strategy.h"

namespace llm_gateway {

// 管理节点注册、心跳和注销；管理接口通过中间件鉴权。
class ControlPlane {
 public:
  ControlPlane(BackendRegistry& registry, RoutingStrategy& router, const GatewayConfig& config);
  void handle(const HttpRequestData& request, ResponseSink& sink) const;

 private:
  void dispatch(const HttpRequestData& request, ResponseSink& sink) const;
  BackendRegistry& registry_;
  RoutingStrategy& router_;
  std::string prefix_;
  StreamTimeouts timeouts_;
  MiddlewareChain middleware_;
};

}  // namespace llm_gateway
