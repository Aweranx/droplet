#include "llm_gateway/proxy/gateway_proxy.h"

namespace llm_gateway {
namespace {

void stripHopHeaders(HeaderMap& headers) {
  // Connection 可以点名其他逐跳头，转发时也要一起移除。
  if (auto connection = headers.extract("Connection"); connection) {
    std::string_view tokens = connection.mapped();
    while (!tokens.empty()) {
      const auto comma = tokens.find(',');
      auto token = tokens.substr(0, comma);
      const auto first = token.find_first_not_of(" \t");
      if (first != token.npos) {
        token = token.substr(first, token.find_last_not_of(" \t") - first + 1);
        headers.erase(std::string(token));
      }
      if (comma == tokens.npos) break;
      tokens.remove_prefix(comma + 1);
    }
  }
  // 连接相关头不跨代理传递；报文长度和传输分帧由下一跳重新生成。
  for (const char* name : {"Keep-Alive", "Proxy-Connection", "Proxy-Authenticate",
                           "Proxy-Authorization", "TE", "Trailer", "Transfer-Encoding",
                           "Upgrade", "Content-Length"}) headers.erase(name);
}

bool forward(UpstreamStream& up, ResponseSink& sink) {
  auto headers = up.headers();
  stripHopHeaders(headers);
  if (sink.startStream(up.status(), headers)) {
    std::string chunk;
    // 逐块读取并写出，不缓存完整响应，也不解析 SSE 的业务内容。
    for (;;) {
      auto read = up.readChunk(chunk);
      if (!read) break;
      if (!*read) return sink.finishStream();
      if (!chunk.empty() && !sink.writeChunk(chunk)) break;
    }
  }
  // 读写中断后关闭上游；响应头已经发出，不能再补发一份 JSON 错误响应。
  up.close();
  return false;
}

}  // namespace

void GatewayProxy::handle(HttpRequestData request, ResponseSink& sink) const {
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
  auto node = router_.selectBackend(*key, registry_.getHealthyNodes(key->model));
  if (!node) {
    sink.sendJson(503, R"({"error":"no healthy backend for model"})");
    return;
  }
  // 在途计数覆盖整个响应转发过程，离开作用域时自动归还。
  ScopedInflight inflight(*node);
  stripHopHeaders(request.headers);
  // 原 Host 属于网关入口，上游 Host 由传输适配层按节点地址生成。
  request.headers.erase("Host");
  auto result = node->client->sendStream({request, timeouts_});
  bool success = false;
  if (!result) {
    sink.sendJson(result.error() == std::errc::timed_out ? 504 : 502,
                  R"({"error":"upstream request failed"})");
  } else {
    auto& up = **result;
    const int status = up.status();
    success = forward(up, sink) && status >= 200 && status < 300;
  }
  // 只有完整转发且状态为 2xx，才将这次请求作为前缀亲和的成功记录。
  router_.onRouteCompleted(*key, node, success);
}

}  // namespace llm_gateway
