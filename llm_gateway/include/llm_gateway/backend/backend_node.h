#pragma once

#include <atomic>
#include <utility>
#include <vector>

#include "llm_gateway/transport/upstream_client.h"

namespace llm_gateway {

struct NodeRegistration {
  std::string id, origin;
  std::vector<std::string> models;
  bool operator==(const NodeRegistration&) const = default;
};

class BackendRegistry;

class BackendNode {
 public:
  using ptr = std::shared_ptr<BackendNode>;
  BackendNode(NodeRegistration info, UpstreamClient::ptr upstream)
      : registration(std::move(info)), client(std::move(upstream)) {}

  // 注册信息保持不变；同一节点共享上游客户端及其连接池。
  const NodeRegistration registration;
  const UpstreamClient::ptr client;
  std::size_t inflight() const noexcept { return inflight_.load(); }
  bool active() const noexcept { return active_.load(); }

 private:
  friend class ScopedInflight;
  friend class BackendRegistry;
  std::atomic<std::size_t> inflight_{0};
  std::atomic<bool> active_{true};
};

// 用作用域维护在途请求数，提前返回或异常退出时也会减回。
class ScopedInflight {
 public:
  explicit ScopedInflight(BackendNode& node) : node_(node) { ++node_.inflight_; }
  ~ScopedInflight() { --node_.inflight_; }
  ScopedInflight(const ScopedInflight&) = delete;
  ScopedInflight& operator=(const ScopedInflight&) = delete;

 private:
  BackendNode& node_;
};

}  // namespace llm_gateway
