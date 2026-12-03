#include "llm_gateway/router/prefix_extractor.h"

#include <rapidjson/document.h>
#include <rapidjson/writer.h>

namespace llm_gateway {
namespace {

// 紧凑 JSON 保留消息边界、角色及非文本内容；只截取路由前缀，不修改原请求。
// 写入时限制字节数，避免单条大消息让前缀缓冲区无限增长。
struct PrefixBuffer {
  using Ch = char;
  std::string bytes;
  void Put(char c) {
    if (bytes.size() < PrefixExtractor::max_prefix_bytes) bytes.push_back(c);
  }
  void Flush() {}
};

}  // namespace

std::expected<RouteKey, std::error_code> PrefixExtractor::extract(
    std::string_view path, std::string_view body) {
  const bool chat = path == "/v1/chat/completions";
  if (!chat && path != "/v1/completions")
    return std::unexpected(std::make_error_code(std::errc::operation_not_supported));
  const auto invalid = std::unexpected(std::make_error_code(std::errc::invalid_argument));
  // 拒绝嵌入的 NUL 和非法编码，再检查路由所需字段的类型。
  rapidjson::Document doc;
  if (body.empty() || body.contains('\0') ||
      doc.Parse<rapidjson::kParseValidateEncodingFlag>(body.data(), body.size()).HasParseError() ||
      !doc.IsObject()) return invalid;
  auto model = doc.FindMember("model");
  auto input = doc.FindMember(chat ? "messages" : "prompt");
  auto stream = doc.FindMember("stream");
  if (model == doc.MemberEnd() || !model->value.IsString() ||
      model->value.GetStringLength() == 0 || input == doc.MemberEnd() ||
      (stream != doc.MemberEnd() && !stream->value.IsBool())) return invalid;
  const auto& value = input->value;
  if (chat) {
    if (!value.IsArray() || value.Empty()) return invalid;
    for (const auto& message : value.GetArray()) {
      if (!message.IsObject() || !message.HasMember("role") ||
          !message["role"].IsString()) return invalid;
    }
  } else if (!value.IsString() && !value.IsArray()) {
    return invalid;
  }

  // 区分两类接口；模型名另作路由键的一部分，避免不同模型共用亲和记录。
  PrefixBuffer buffer{chat ? "chat:" : "prompt:"};
  rapidjson::Writer<PrefixBuffer> writer(buffer);
  value.Accept(writer);
  return RouteKey{std::string(model->value.GetString(), model->value.GetStringLength()),
                  std::move(buffer.bytes), stream != doc.MemberEnd() && stream->value.GetBool()};
}

}  // namespace llm_gateway
