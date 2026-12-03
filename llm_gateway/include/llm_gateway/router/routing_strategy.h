#pragma once

#include "llm_gateway/backend/backend_node.h"
#include "llm_gateway/router/prefix_extractor.h"

namespace llm_gateway {

// 选择后端与转发解耦，通过完成和下线通知维护策略内部记录。
class RoutingStrategy {
 public:
  virtual ~RoutingStrategy() = default;
  virtual BackendNode::ptr selectBackend(
      const RouteKey& key, const std::vector<BackendNode::ptr>& candidates) = 0;
  virtual void onRouteCompleted(const RouteKey& key, const BackendNode::ptr& node,
                                bool success) = 0;
  virtual void onBackendRemoved(const BackendNode::ptr& node) = 0;
};

}  // namespace llm_gateway
