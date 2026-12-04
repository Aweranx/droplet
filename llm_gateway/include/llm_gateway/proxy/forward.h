#pragma once
#include "llm_gateway/backend/backend_node.h"
#include "llm_gateway/transport/response_sink.h"
namespace llm_gateway {
struct ForwardResult {
  int status{};
  bool complete{};
};
ForwardResult forwardRequest(const BackendNode::ptr&, HttpRequestData,
                             const StreamTimeouts&, ResponseSink&,
                             const HeaderMap& extra_response_headers = {});
}  // namespace llm_gateway
