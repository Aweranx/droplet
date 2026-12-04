#include "llm_gateway/proxy/forward.h"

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
  for (const char* name :
       {"Keep-Alive", "Proxy-Connection", "Proxy-Authenticate",
        "Proxy-Authorization", "TE", "Trailer", "Transfer-Encoding", "Upgrade",
        "Content-Length"})
    headers.erase(name);
}

bool forward(UpstreamStream& up, ResponseSink& sink,
             const HeaderMap& extra_response_headers) {
  auto headers = up.headers();
  stripHopHeaders(headers);
  for (const auto& [k, v] : extra_response_headers) {
    headers[k] = v;
  }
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

ForwardResult forwardRequest(const BackendNode::ptr& node,
                             HttpRequestData request,
                             const StreamTimeouts& timeouts,
                             ResponseSink& sink,
                             const HeaderMap& extra_response_headers) {
  ScopedInflight inflight(*node);
  stripHopHeaders(request.headers);
  // 原 Host 属于网关入口，上游 Host 由传输适配层按节点地址生成。
  request.headers.erase("Host");
  auto result = node->client->sendStream({request, timeouts});
  if (!result) {
    sink.sendJson(result.error() == std::errc::timed_out ? 504 : 502,
                  R"({"error":"upstream request failed"})");
  } else {
    auto& up = **result;
    const int status = up.status();
    return {status, forward(up, sink, extra_response_headers)};
  }
  return {};
}
}  // namespace llm_gateway
