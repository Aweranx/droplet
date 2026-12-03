#pragma once

#include <list>
#include <mutex>

#include "llm_gateway/router/routing_strategy.h"

namespace llm_gateway {

class KvPrefixRouter final : public RoutingStrategy {
 public:
  explicit KvPrefixRouter(std::size_t capacity = 4096, std::size_t load_slack = 1)
      : capacity_(capacity), load_slack_(load_slack) {}
  BackendNode::ptr selectBackend(const RouteKey& key,
      const std::vector<BackendNode::ptr>& candidates) override;
  void onRouteCompleted(const RouteKey& key, const BackendNode::ptr& node,
                        bool success) override;
  void onBackendRemoved(const BackendNode::ptr& node) override;

 private:
  using Key = std::pair<std::string, std::string>;  // 模型名 + 请求前缀
  struct Entry {
    std::weak_ptr<BackendNode> node;  // 路由记录不延长已下线节点的生命周期
    std::list<Key>::iterator recency;
  };
  const std::size_t capacity_, load_slack_;
  std::mutex mutex_;
  std::list<Key> recency_;
  std::map<Key, Entry> entries_;
};

}  // namespace llm_gateway
