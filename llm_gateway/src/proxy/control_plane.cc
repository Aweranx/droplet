#include "llm_gateway/proxy/control_plane.h"

#include <rapidjson/document.h>
#include <rapidjson/stringbuffer.h>
#include <rapidjson/writer.h>

namespace llm_gateway {
namespace {

std::string stringField(const rapidjson::Value& object, const char* name) {
  auto it = object.FindMember(name);
  if (it == object.MemberEnd() || !it->value.IsString()) return {};
  return {it->value.GetString(), it->value.GetStringLength()};
}

std::expected<NodeRegistration, std::error_code> parseRegistration(const std::string& body) {
  const auto invalid = std::unexpected(std::make_error_code(std::errc::invalid_argument));
  rapidjson::Document doc;
  if (body.contains('\0') ||
      doc.Parse<rapidjson::kParseValidateEncodingFlag>(body.data(), body.size()).HasParseError() ||
      !doc.IsObject()) return invalid;
  NodeRegistration info{stringField(doc, "id"), stringField(doc, "origin"), {}};
  auto models = doc.FindMember("models");
  if (models == doc.MemberEnd() || !models->value.IsArray()) return invalid;
  for (const auto& model : models->value.GetArray()) {
    if (!model.IsString()) return invalid;
    info.models.emplace_back(model.GetString(), model.GetStringLength());
  }
  return info;
}

std::string describe(const BackendRegistry::Nodes& nodes) {
  rapidjson::StringBuffer buffer;
  rapidjson::Writer<rapidjson::StringBuffer> out(buffer);
  auto string = [&](const std::string& value) {
    out.String(value.data(), static_cast<rapidjson::SizeType>(value.size()));
  };
  out.StartObject();
  out.Key("backends");
  out.StartArray();
  for (const auto& node : nodes) {
    out.StartObject();
    out.Key("id");
    string(node->registration.id);
    out.Key("origin");
    string(node->registration.origin);
    out.Key("models");
    out.StartArray();
    for (const auto& model : node->registration.models) string(model);
    out.EndArray();
    out.Key("inflight");
    out.Uint64(node->inflight());
    out.EndObject();
  }
  out.EndArray();
  out.EndObject();
  return {buffer.GetString(), buffer.GetSize()};
}

}  // namespace

ControlPlane::ControlPlane(BackendRegistry& registry, RoutingStrategy& router,
                           const GatewayConfig& config)
    : registry_(registry), router_(router), prefix_(config.registry.api_prefix) {
  middleware_.add(AuthMiddleware(config.registry.auth_token));
}

void ControlPlane::handle(const HttpRequestData& request, ResponseSink& sink) const {
  // 存活探针不经过管理接口鉴权，也不代表存在可用的推理后端。
  if (request.path == "/healthz" && request.method == "GET") {
    sink.sendJson(200, R"({"status":"ok"})");
    return;
  }
  middleware_.run(request, sink, [&] { dispatch(request, sink); });
}

void ControlPlane::dispatch(const HttpRequestData& request, ResponseSink& sink) const {
  if (request.path == prefix_ && request.method == "GET") {
    sink.sendJson(200, describe(registry_.listNodes()));
    return;
  }
  if (request.path == prefix_ + "/register" && request.method == "POST") {
    // JSON 校验通过后才注册节点，错误统一映射为 HTTP 响应。
    auto result = parseRegistration(request.body).and_then(
        [&](NodeRegistration info) { return registry_.registerNode(std::move(info)); });
    if (result) sink.sendJson(200, R"({"status":"registered"})");
    else if (result.error() == std::errc::file_exists)
      sink.sendJson(409, R"({"error":"backend id in use"})");
    else if (result.error() == std::errc::invalid_argument)
      sink.sendJson(400, R"({"error":"invalid backend registration"})");
    else sink.sendJson(502, R"({"error":"upstream client unavailable"})");
    return;
  }

  if (request.path.starts_with(prefix_ + "/")) {
    const auto suffix = std::string_view(request.path).substr(prefix_.size() + 1);
    if (request.method == "POST" && suffix.ends_with("/heartbeat")) {
      const auto id = suffix.substr(0, suffix.size() - std::string_view("/heartbeat").size());
      if (registry_.heartbeat(id)) {
        sink.sendJson(200, R"({"status":"ok"})");
        return;
      }
    } else if (request.method == "DELETE") {
      if (auto node = registry_.deregisterNode(suffix)) {
        // 注销同时清理前缀路由记录，避免继续偏向已经下线的节点。
        router_.onBackendRemoved(node);
        sink.sendJson(200, R"({"status":"removed"})");
        return;
      }
    }
  }
  sink.sendJson(404, R"({"error":"not found"})");
}

}  // namespace llm_gateway
