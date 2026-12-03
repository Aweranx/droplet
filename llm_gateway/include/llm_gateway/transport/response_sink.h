#pragma once

#include "llm_gateway/transport/types.h"

namespace llm_gateway {

// 下游响应出口：普通响应一次发送，流式响应按 start / write / finish 顺序发送。
class ResponseSink {
 public:
  virtual ~ResponseSink() = default;
  virtual void sendJson(int status, std::string body) = 0;
  virtual void sendText(int status, std::string body) = 0;
  virtual bool startStream(int status, const HeaderMap& headers) = 0;
  virtual bool writeChunk(std::string_view bytes) = 0;
  virtual bool finishStream() = 0;
};

}  // namespace llm_gateway
