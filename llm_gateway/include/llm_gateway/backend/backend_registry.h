#pragma once

#include "llm_gateway/router/conversation_registry.h"
#include <chrono>
#include <shared_mutex>

#include "llm_gateway/backend/backend_node.h"

namespace llm_gateway {

class BackendRegistry {
 public:
  using Clock = std::chrono::steady_clock;
  using Nodes = std::vector<BackendNode::ptr>;
  BackendRegistry(UpstreamClientFactory& factory, UpstreamPoolConfig pool,
                  std::chrono::milliseconds ttl)
      : factory_(factory), pool_(pool), ttl_(ttl) {}

  // 有效租约下，相同注册信息只续租；同 id 的不同信息需要先注销或等待过期。
  std::expected<BackendNode::ptr, std::error_code> registerNode(
      NodeRegistration info, Clock::time_point now = Clock::now());
  ConversationRegistry& conversations() { return conversations_; }
  BackendNode::ptr heartbeat(std::string_view id, Clock::time_point now = Clock::now());
  BackendNode::ptr deregisterNode(std::string_view id);
  Nodes evictExpired(Clock::time_point now = Clock::now());
  Nodes getHealthyNodes(std::string_view model_filter = {},
                        Clock::time_point now = Clock::now()) const;
  // 返回当前登记项，可能包含尚未被定时清理的过期节点。
  Nodes listNodes() const;

 private:
  ConversationRegistry conversations_;
  struct Entry {
    BackendNode::ptr node;
    Clock::time_point last_seen;
  };
  UpstreamClientFactory& factory_;
  UpstreamPoolConfig pool_;
  std::chrono::milliseconds ttl_;
  mutable std::shared_mutex mutex_;
  std::map<std::string, Entry, std::less<>> nodes_;
};

}  // namespace llm_gateway
