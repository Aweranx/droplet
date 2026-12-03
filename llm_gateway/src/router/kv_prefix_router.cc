#include "llm_gateway/router/kv_prefix_router.h"

namespace llm_gateway {
namespace {
constexpr std::size_t chunk_bytes = 64;
}

BackendNode::ptr KvPrefixRouter::selectBackend(
    const RouteKey& key, const std::vector<BackendNode::ptr>& candidates) {
  // 先找最少在途请求的节点，作为无前缀命中或偏好节点过载时的兜底。
  BackendNode::ptr least;
  std::size_t min_load = 0;
  for (const auto& node : candidates) {
    if (!node->active()) continue;
    const auto load = node->inflight();
    if (!least || load < min_load) {
      least = node;
      min_load = load;
    }
  }
  if (!least) return {};
  std::lock_guard lock(mutex_);
  auto length = std::min(key.prefix_key.size(), PrefixExtractor::max_prefix_bytes);
  // 从最长前缀向短前缀查找，查找边界与成功请求的分段记录方式一致。
  while (length > 0) {
    auto it = entries_.find({key.model, key.prefix_key.substr(0, length)});
    if (it != entries_.end()) {
      auto preferred = it->second.node.lock();
      if (preferred && preferred->active() &&
          std::ranges::find(candidates, preferred) != candidates.end()) {
        const auto load = preferred->inflight();
        // 允许命中节点略高于最低负载，超过容忍量则优先均衡负载。
        if (load <= min_load || load - min_load <= load_slack_) {
          recency_.splice(recency_.begin(), recency_, it->second.recency);
          return preferred;
        }
        return least;
      }
    }
    length = ((length - 1) / chunk_bytes) * chunk_bytes;
  }
  return least;
}

void KvPrefixRouter::onRouteCompleted(const RouteKey& key,
    const BackendNode::ptr& node, bool success) {
  if (!success || capacity_ == 0 || key.prefix_key.empty()) return;
  std::lock_guard lock(mutex_);
  if (!node->active()) return;
  const auto size = std::min(key.prefix_key.size(), PrefixExtractor::max_prefix_bytes);
  // 每 64 字节记录一段前缀；这里只记录路由亲和，不存储模型的 KV Cache。
  for (std::size_t offset = 0; offset < size; offset += chunk_bytes) {
    Key prefix{key.model, key.prefix_key.substr(0, std::min(offset + chunk_bytes, size))};
    auto it = entries_.find(prefix);
    if (it != entries_.end()) {
      it->second.node = node;
      recency_.splice(recency_.begin(), recency_, it->second.recency);
    } else {
      recency_.push_front(prefix);
      entries_.emplace(std::move(prefix), Entry{node, recency_.begin()});
      // 链表头为最近访问项，容量不足时从尾部淘汰。
      if (entries_.size() > capacity_) {
        entries_.erase(recency_.back());
        recency_.pop_back();
      }
    }
  }
}

void KvPrefixRouter::onBackendRemoved(const BackendNode::ptr& node) {
  std::lock_guard lock(mutex_);
  // 同时清除已失效的弱引用，并保持索引与 LRU 链表一致。
  std::erase_if(entries_, [&](const auto& item) {
    auto owner = item.second.node.lock();
    if (owner && owner != node) return false;
    recency_.erase(item.second.recency);
    return true;
  });
}

}  // namespace llm_gateway
