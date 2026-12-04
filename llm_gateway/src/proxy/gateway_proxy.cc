#include "llm_gateway/proxy/gateway_proxy.h"

#include <rapidjson/stringbuffer.h>
#include <rapidjson/writer.h>

#include <charconv>
#include <optional>
#include <set>

#include "llm_gateway/proxy/forward.h"

namespace llm_gateway {
namespace {
std::optional<std::string> decodeField(std::string_view value) {
  std::string decoded;
  while (!value.empty()) {
    if (value.front() != '%') {
      decoded.push_back(value.front() == '+' ? ' ' : value.front());
      value.remove_prefix(1);
      continue;
    }
    if (value.size() < 3) return std::nullopt;
    unsigned int byte{};
    auto [end, error] =
        std::from_chars(value.data() + 1, value.data() + 3, byte, 16);
    if (error != std::errc{} || end != value.data() + 3) return std::nullopt;
    decoded.push_back(static_cast<char>(byte));
    value.remove_prefix(3);
  }
  return decoded;
}

std::optional<std::string> conversationId(std::string_view query) {
  std::optional<std::string> id;
  while (!query.empty()) {
    auto end = query.find('&');
    auto field = query.substr(0, end);
    auto split = field.find('=');
    auto key = decodeField(field.substr(0, split));
    if (!key) return std::nullopt;
    if (*key == "conv_id") {
      if (id || split == field.npos) return std::nullopt;
      id = decodeField(field.substr(split + 1));
      if (!id) return std::nullopt;
    }
    if (end == query.npos) break;
    query.remove_prefix(end + 1);
  }
  return id.value_or("");
}
}  // namespace

void GatewayProxy::handle(HttpRequestData request, ResponseSink& sink) const {
  if (request.path == "/v1/models" && request.method == "GET")
    return handleModels(sink);
  if (request.path == "/v1/stream")
    return handleStream(std::move(request), sink);
  if (request.method != "POST") {
    sink.sendJson(405, R"({"error":"POST required"})");
    return;
  }
  auto key = PrefixExtractor::extract(request.path, request.body);
  if (!key) {
    sink.sendJson(key.error() == std::errc::operation_not_supported ? 404 : 400,
                  R"({"error":"invalid completion request"})");
    return;
  }
  // 先按模型和租约筛选候选节点，再由路由策略权衡前缀亲和与负载。
  const auto candidates = registry_.getHealthyNodes(key->model);
  const std::string client_id =
      request.client_id.empty() ? std::string("anonymous") : request.client_id;
  const auto header = request.headers.find("X-Conversation-Id");
  std::string conv_id =
      (header == request.headers.end() || header->second.empty())
          ? registry_.conversations().generateId(client_id)
          : header->second;
  if (registry_.conversations().isOwnedByOther(conv_id, client_id)) {
    sink.sendJson(403, R"({"error":"conversation belongs to another client"})");
    return;
  }
  request.headers["X-Conversation-Id"] = conv_id;

  auto node = registry_.conversations().resolve(conv_id, client_id);
  if (!node || std::ranges::find(candidates, node) == candidates.end()) {
    node = router_.selectBackend(*key, candidates);
    if (node) {
      node = registry_.conversations().claim(conv_id, node, candidates,
                                             client_id);
    }
  }
  if (!node) {
    sink.sendJson(503, R"({"error":"no healthy backend for model"})");
    return;
  }
  // 响应头回传网关分配或确认的 X-Conversation-Id，便于客户端断连后补拉。
  const HeaderMap extra_headers{{"X-Conversation-Id", conv_id}};
  // 在途计数覆盖整个响应转发过程，离开作用域时自动归还。
  const auto result =
      forwardRequest(node, std::move(request), timeouts_, sink, extra_headers);
  // 只有完整转发且状态为 2xx，才将这次请求作为前缀亲和的成功记录。
  router_.onRouteCompleted(
      *key, node,
      result.complete && result.status >= 200 && result.status < 300);
}

void GatewayProxy::handleStream(HttpRequestData request,
                                ResponseSink& sink) const {
  if (request.method != "GET" && request.method != "DELETE") {
    sink.sendJson(405, R"({"error":"GET or DELETE required"})");
    return;
  }
  const auto id = conversationId(request.query);
  if (!id) {
    sink.sendJson(400, R"({"error":"invalid conversation query"})");
    return;
  }
  if (!request.client_id.empty() &&
      registry_.conversations().isOwnedByOther(*id, request.client_id)) {
    sink.sendJson(403, R"({"error":"conversation belongs to another client"})");
    return;
  }
  auto node = registry_.conversations().resolve(*id, request.client_id);
  if (!node) {
    sink.sendJson(404, R"({"error":"unknown conversation"})");
    return;
  }
  const bool cancel = request.method == "DELETE";
  const auto result = forwardRequest(node, std::move(request), timeouts_, sink);
  if (cancel &&
      ((result.status >= 200 && result.status < 300) || result.status == 404))
    registry_.conversations().removeIfOwned(*id, node);
}

void GatewayProxy::handleModels(ResponseSink& sink) const {
  std::set<std::string> models;
  for (const auto& node : registry_.getHealthyNodes())
    models.insert(node->registration.models.begin(),
                  node->registration.models.end());
  rapidjson::StringBuffer buffer;
  rapidjson::Writer<rapidjson::StringBuffer> out(buffer);
  out.StartObject();
  out.Key("object");
  out.String("list");
  out.Key("data");
  out.StartArray();
  for (const auto& model : models) {
    out.StartObject();
    out.Key("id");
    out.String(model.data(), model.size());
    out.Key("object");
    out.String("model");
    out.Key("owned_by");
    out.String("llm_gateway");
    out.EndObject();
  }
  out.EndArray();
  out.EndObject();
  sink.sendJson(200, buffer.GetString());
}
}  // namespace llm_gateway
