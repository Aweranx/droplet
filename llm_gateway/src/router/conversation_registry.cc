#include "llm_gateway/router/conversation_registry.h"

#include <algorithm>
#include <atomic>
#include <mutex>
#include <random>
#include <set>

namespace llm_gateway {
namespace {

bool clientMatches(std::string_view owner_client,
                   std::string_view req_client) noexcept {
  return req_client.empty() || owner_client.empty() ||
         owner_client == req_client;
}

std::string sanitizeClient(std::string_view client_id) {
  if (client_id.empty()) return "anon";
  std::string out;
  out.reserve(std::min<std::size_t>(client_id.size(), 24));
  for (char c : client_id) {
    if (out.size() >= 24) break;
    if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
        (c >= '0' && c <= '9') || c == '-' || c == '_') {
      out.push_back(c);
    }
  }
  return out.empty() ? "anon" : out;
}

}  // namespace

std::string ConversationRegistry::generateId(std::string_view client_id) const {
  static constexpr char kHex[] = "0123456789abcdef";
  static std::atomic<std::uint64_t> seq{0};
  std::random_device rd;
  std::uniform_int_distribution<unsigned> dist(0, 255);
  std::string suffix;
  suffix.reserve(16);
  for (int i = 0; i < 8; ++i) {
    const unsigned b = dist(rd);
    suffix.push_back(kHex[b >> 4]);
    suffix.push_back(kHex[b & 0x0f]);
  }
  return "conv-" + sanitizeClient(client_id) + "-" +
         std::to_string(seq.fetch_add(1, std::memory_order_relaxed) + 1) + "-" +
         suffix;
}

void ConversationRegistry::bind(std::string_view id,
                                const BackendNode::ptr& node,
                                std::string_view client_id) {
  std::unique_lock lock(mutex_);
  if (id.empty() || !node || !node->active()) return;
  auto it = owners_.find(id);
  if (it != owners_.end()) {
    it->second.node = node;
    if (!client_id.empty() && it->second.client_id.empty()) {
      it->second.client_id = std::string(client_id);
    }
    return;
  }
  owners_.emplace(std::string(id), Entry{std::string(client_id), node});
}

BackendNode::ptr ConversationRegistry::resolve(
    std::string_view id, std::string_view client_id) const {
  std::shared_lock lock(mutex_);
  auto it = owners_.find(id);
  if (it == owners_.end()) return nullptr;
  auto node = it->second.node.lock();
  if (!node || !node->active()) return nullptr;
  if (!clientMatches(it->second.client_id, client_id)) return nullptr;
  return node;
}

bool ConversationRegistry::isOwnedByOther(std::string_view id,
                                          std::string_view client_id) const {
  if (id.empty() || client_id.empty()) return false;
  std::shared_lock lock(mutex_);
  auto it = owners_.find(id);
  if (it == owners_.end()) return false;
  auto node = it->second.node.lock();
  if (!node || !node->active()) return false;
  return !it->second.client_id.empty() && it->second.client_id != client_id;
}

void ConversationRegistry::syncNode(const BackendNode::ptr& node,
                                    const std::vector<std::string>& ids) {
  std::set<std::string_view> reported(ids.begin(), ids.end());
  std::unique_lock lock(mutex_);
  if (!node || !node->active()) return;
  std::erase_if(owners_, [&](const auto& entry) {
    auto owner = entry.second.node.lock();
    return !owner || !owner->active() ||
           (owner == node && !reported.contains(entry.first));
  });
  for (const auto& id : ids) {
    if (id.empty()) continue;
    auto it = owners_.find(id);
    if (it != owners_.end()) {
      it->second.node = node;
    } else {
      owners_.emplace(id, Entry{{}, node});
    }
  }
}

std::size_t ConversationRegistry::evictFromNode(
    const BackendNode::ptr& node, const std::vector<std::string>& ids) {
  if (!node || ids.empty()) return 0;
  std::unique_lock lock(mutex_);
  std::size_t removed = 0;
  for (const auto& id : ids) {
    auto it = owners_.find(id);
    if (it != owners_.end() && it->second.node.lock() == node) {
      owners_.erase(it);
      ++removed;
    }
  }
  return removed;
}

BackendNode::ptr ConversationRegistry::claim(
    std::string_view id, const BackendNode::ptr& selected,
    const std::vector<BackendNode::ptr>& candidates,
    std::string_view client_id) {
  std::unique_lock lock(mutex_);
  auto it = owners_.find(id);
  if (it != owners_.end()) {
    auto owner = it->second.node.lock();
    if (owner && owner->active() &&
        std::ranges::find(candidates, owner) != candidates.end()) {
      if (!clientMatches(it->second.client_id, client_id)) return {};
      if (!client_id.empty() && it->second.client_id.empty()) {
        it->second.client_id = std::string(client_id);
      }
      return owner;
    }
  }
  if (!selected || !selected->active()) return {};
  owners_.insert_or_assign(std::string(id),
                           Entry{std::string(client_id), selected});
  return selected;
}

void ConversationRegistry::removeIfOwned(std::string_view id,
                                         const BackendNode::ptr& owner) {
  std::unique_lock lock(mutex_);
  auto it = owners_.find(id);
  if (it != owners_.end() && it->second.node.lock() == owner) owners_.erase(it);
}

void ConversationRegistry::remove(std::string_view id) {
  std::unique_lock lock(mutex_);
  owners_.erase(std::string(id));
}

void ConversationRegistry::onBackendRemoved(const BackendNode::ptr& node) {
  std::unique_lock lock(mutex_);
  std::erase_if(owners_, [&](const auto& entry) {
    auto owner = entry.second.node.lock();
    return !owner || owner == node;
  });
}

std::vector<std::string> ConversationRegistry::listByClient(
    std::string_view client_id) const {
  std::shared_lock lock(mutex_);
  std::vector<std::string> out;
  for (const auto& [id, entry] : owners_) {
    auto owner = entry.node.lock();
    if (owner && owner->active() && entry.client_id == client_id) {
      out.push_back(id);
    }
  }
  return out;
}

std::size_t ConversationRegistry::size() const {
  std::shared_lock lock(mutex_);
  return std::ranges::count_if(owners_, [](const auto& entry) {
    auto owner = entry.second.node.lock();
    return owner && owner->active();
  });
}
}  // namespace llm_gateway
