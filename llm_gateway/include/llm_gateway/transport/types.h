#pragma once

#include <algorithm>
#include <cstdint>
#include <map>
#include <string>
#include <string_view>

namespace llm_gateway {

// HTTP 头名按 ASCII 忽略大小写比较，支持 string_view 直接查找。
struct HeaderLess {
  using is_transparent = void;
  bool operator()(std::string_view a, std::string_view b) const noexcept {
    auto fold = [](unsigned char c) {
      return c >= 'A' && c <= 'Z' ? c + ('a' - 'A') : static_cast<int>(c);
    };
    return std::lexicographical_compare(
        a.begin(), a.end(), b.begin(), b.end(),
        [&](char x, char y) { return fold(x) < fold(y); });
  }
};
using HeaderMap = std::map<std::string, std::string, HeaderLess>;

struct HttpRequestData {
  std::string method, path, query;
  HeaderMap headers;
  // 只读零拷贝视图：调用方需保证底层请求缓冲在本次同步/协程 handle() 期间存活。
  std::string_view body{};
  std::string client_id{};
};

// 分别限制连接、响应头等待和正文读取空闲时间，不是整个推理请求的总时限。
struct StreamTimeouts {
  std::uint64_t connect_ms{3000}, header_ms{30000}, body_idle_ms{30000};
};

struct UpstreamPoolConfig {
  std::uint32_t max_size{32};
  std::uint64_t max_alive_ms{60000};
  std::uint32_t max_requests{1000};
};

// 仅在 sendStream 调用期间借用，请求对象与超时配置必须在此期间有效。
struct UpstreamRequest {
  const HttpRequestData& request;
  const StreamTimeouts& timeouts;
};

}  // namespace llm_gateway
