#pragma once

#include <expected>
#include <string>
#include <string_view>
#include <system_error>

namespace llm_gateway {

struct RouteKey {
  std::string model, prefix_key;
  bool is_stream{false};
};

class PrefixExtractor {
 public:
  // 按序列化后的字节截断，不是 token 数，也不要求截断结果仍是完整 JSON。
  static constexpr std::size_t max_prefix_bytes = 512;
  static std::expected<RouteKey, std::error_code> extract(
      std::string_view path, std::string_view body);
};

}  // namespace llm_gateway
