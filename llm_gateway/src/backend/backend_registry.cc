#include "llm_gateway/backend/backend_registry.h"

#include <mutex>

namespace llm_gateway {

std::expected<BackendNode::ptr, std::error_code> BackendRegistry::registerNode(
    NodeRegistration info, Clock::time_point now) {
  if (info.id.empty() ||
      info.id.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrst"
                                "uvwxyz0123456789-_.") != std::string::npos ||
      info.origin.empty() || info.models.empty() ||
      std::ranges::any_of(info.models, &std::string::empty))
    return std::unexpected(std::make_error_code(std::errc::invalid_argument));

  // 模型列表排序去重，让顺序不同的同一份注册信息也能续租。
  std::ranges::sort(info.models);
  info.models.erase(std::unique(info.models.begin(), info.models.end()),
                    info.models.end());
  auto renew =
      [&](Entry& entry) -> std::expected<BackendNode::ptr, std::error_code> {
    if (entry.node->registration != info)
      return std::unexpected(std::make_error_code(std::errc::file_exists));
    entry.last_seen = std::max(entry.last_seen, now);
    return entry.node;
  };
  {
    std::unique_lock lock(mutex_);
    auto it = nodes_.find(info.id);
    if (it != nodes_.end() && now - it->second.last_seen < ttl_)
      return renew(it->second);
  }

  // 在锁外创建上游客户端，避免阻塞其他节点的心跳和查询。
  auto client = factory_.create(info.origin, pool_);
  if (!client) return std::unexpected(client.error());
  std::unique_lock lock(mutex_);
  // 创建期间可能有其他线程注册或续租，拿锁后重新检查。
  auto it = nodes_.find(info.id);
  if (it != nodes_.end() && now - it->second.last_seen < ttl_)
    return renew(it->second);
  auto node =
      std::make_shared<BackendNode>(std::move(info), std::move(*client));
  // 旧节点可能仍被进行中的请求持有，先标记下线，禁止再次选中。
  if (it != nodes_.end()) {
    it->second.node->active_ = false;
    conversations_.onBackendRemoved(it->second.node);
  }
  nodes_.insert_or_assign(node->registration.id, Entry{node, now});
  return node;
}

BackendNode::ptr BackendRegistry::heartbeat(std::string_view id, Clock::time_point now) {
  std::unique_lock lock(mutex_);
  auto it = nodes_.find(id);
  // 过期租约不能靠心跳复活，需要重新注册。
  if (it == nodes_.end() || now - it->second.last_seen >= ttl_) return {};
  it->second.last_seen = std::max(it->second.last_seen, now);
  return it->second.node;
}

BackendNode::ptr BackendRegistry::deregisterNode(std::string_view id) {
  std::unique_lock lock(mutex_);
  auto it = nodes_.find(id);
  if (it == nodes_.end()) return {};
  auto node = it->second.node;
  node->active_ = false;
  conversations_.onBackendRemoved(node);
  nodes_.erase(it);
  return node;
}

BackendRegistry::Nodes BackendRegistry::evictExpired(Clock::time_point now) {
  std::unique_lock lock(mutex_);
  Nodes removed;
  std::erase_if(nodes_, [&](const auto& item) {
    if (now - item.second.last_seen < ttl_) return false;
    removed.push_back(item.second.node);
    item.second.node->active_ = false;
    conversations_.onBackendRemoved(item.second.node);
    return true;
  });
  return removed;
}

BackendRegistry::Nodes BackendRegistry::getHealthyNodes(
    std::string_view model_filter, Clock::time_point now) const {
  std::shared_lock lock(mutex_);
  Nodes result;
  for (const auto& [id, entry] : nodes_) {
    const auto& models = entry.node->registration.models;
    // 查询时也检查过期时间，不必等待定时清理才能停止向过期节点路由。
    if (now - entry.last_seen < ttl_ &&
        (model_filter.empty() ||
         std::ranges::find(models, model_filter) != models.end()))
      result.push_back(entry.node);
  }
  return result;
}

BackendRegistry::Nodes BackendRegistry::listNodes() const {
  std::shared_lock lock(mutex_);
  Nodes result;
  for (const auto& [id, entry] : nodes_) result.push_back(entry.node);
  return result;
}

}  // namespace llm_gateway
