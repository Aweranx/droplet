#pragma once
#include <shared_mutex>
#include <string>
#include <string_view>
#include <vector>

#include "llm_gateway/backend/backend_node.h"

namespace llm_gateway {
class ConversationRegistry {
 public:
  std::string generateId(std::string_view client_id) const;

  void bind(std::string_view id, const BackendNode::ptr& node,
            std::string_view client_id = {});
  BackendNode::ptr resolve(std::string_view id,
                           std::string_view client_id = {}) const;
  bool isOwnedByOther(std::string_view id,
                      std::string_view client_id) const;
  void syncNode(const BackendNode::ptr& node,
                const std::vector<std::string>& ids);
  std::size_t evictFromNode(const BackendNode::ptr& node,
                            const std::vector<std::string>& ids);
  BackendNode::ptr claim(std::string_view id, const BackendNode::ptr& selected,
                         const std::vector<BackendNode::ptr>& candidates,
                         std::string_view client_id = {});
  void removeIfOwned(std::string_view id, const BackendNode::ptr& owner);
  void remove(std::string_view id);
  void onBackendRemoved(const BackendNode::ptr& node);
  std::vector<std::string> listByClient(std::string_view client_id) const;
  std::size_t size() const;

 private:
  struct Entry {
    std::string client_id;
    std::weak_ptr<BackendNode> node;
  };

  mutable std::shared_mutex mutex_;
  std::map<std::string, Entry, std::less<>> owners_;
};
}  // namespace llm_gateway
